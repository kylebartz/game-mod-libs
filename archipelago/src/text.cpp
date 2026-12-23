#include "text.hpp"

#include <array>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <io.h>
#include <share.h>
#else
#include <unistd.h>
#endif

namespace gml::archipelago::text {
namespace fs = std::filesystem;

namespace {
constexpr std::string_view kHex = "0123456789ABCDEF";

void put_hex(std::string& out, unsigned char c) {
  out += '%';
  out += kHex[c >> 4];
  out += kHex[c & 15];
}

int hex_value(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}
}  // namespace

std::string encode(std::string_view in, bool allow_inner_spaces) {
  std::string out;
  for (size_t i = 0; i < in.size(); ++i) {
    auto c = static_cast<unsigned char>(in[i]);
    bool const edge = i == 0 || i + 1 == in.size();  // keep edge spaces visible to editors
    bool const space_ok = allow_inner_spaces && !edge;
    if (c == '%' || c < 0x20 || c == 0x7f || (c == ' ' && !space_ok)) {
      put_hex(out, c);
    } else {
      out += static_cast<char>(c);
    }
  }
  return out;
}

std::optional<std::string> decode(std::string_view in) {
  std::string out;
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] != '%') {
      out += in[i];
      continue;
    }
    if (i + 2 >= in.size()) return std::nullopt;
    int const hi = hex_value(in[i + 1]);
    int const lo = hex_value(in[i + 2]);
    if (hi < 0 || lo < 0) return std::nullopt;
    out += static_cast<char>((hi * 16) + lo);
    i += 2;
  }
  return out;
}

std::vector<std::string_view> split_words(std::string_view line) {
  std::vector<std::string_view> words;
  size_t i = 0;
  while (i < line.size()) {
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    size_t const start = i;
    while (i < line.size() && line[i] != ' ' && line[i] != '\t') ++i;
    if (i > start) words.push_back(line.substr(start, i - start));
  }
  return words;
}

std::vector<std::string_view> split_lines(std::string_view text, bool& ends_with_newline) {
  if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
  std::vector<std::string_view> lines;
  ends_with_newline = true;
  size_t start = 0;

  while (start < text.size()) {
    size_t const end = text.find('\n', start);
    if (end == std::string_view::npos) {
      lines.push_back(text.substr(start));
      ends_with_newline = false;
      break;
    }
    lines.push_back(text.substr(start, end - start));
    start = end + 1;
  }

  for (auto& line : lines) {
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
  }
  return lines;
}

bool valid_utf8(std::string_view s) {
  for (size_t i = 0; i < s.size();) {
    auto c = static_cast<unsigned char>(s[i]);
    size_t const extra = c < 0x80         ? 0
                         : (c >> 5) == 6  ? 1
                         : (c >> 4) == 14 ? 2
                         : (c >> 3) == 30 ? 3
                                          : 4;
    if (extra == 4 || i + extra >= s.size()) return false;
    for (size_t k = 1; k <= extra; ++k) {
      if ((static_cast<unsigned char>(s[i + k]) >> 6) != 2) return false;
    }
    i += extra + 1;
  }
  return true;
}

bool valid_time(std::string_view t) {
  if (t.size() != 20) return false;
  for (size_t i = 0; i < t.size(); ++i) {
    char const want = i == 4 || i == 7     ? '-'
                      : i == 10            ? 'T'
                      : i == 13 || i == 16 ? ':'
                      : i == 19            ? 'Z'
                                           : '\0';
    if ((want != 0) ? t[i] != want : (t[i] < '0' || t[i] > '9')) return false;
  }
  return true;
}

std::string now_utc() {
  std::time_t const t = std::time(nullptr);
  std::tm tm{};
#ifdef _WIN32
  gmtime_s(&tm, &t);
#else
  gmtime_r(&t, &tm);
#endif

  std::array<char, 32> buf{};
  std::strftime(buf.data(), buf.size(), "%Y-%m-%dT%H:%M:%SZ", &tm);
  return buf.data();
}

std::string file_safe(std::string_view in) {
  std::string out;
  for (char const c : in) {
    bool const ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    c == '-' || c == '_' || c == '.';
    if (ok) {
      out += c;
    } else {
      put_hex(out, static_cast<unsigned char>(c));
    }
  }
  return out;
}

std::FILE* open_file(const fs::path& path, const char* mode) {
#ifdef _WIN32
  std::string_view const narrow_mode(mode);
  std::wstring const wmode(narrow_mode.begin(), narrow_mode.end());
  return _wfsopen(path.c_str(), wmode.c_str(), _SH_DENYNO);  // others may read and write
#else
  return std::fopen(path.c_str(), mode);
#endif
}

bool write_all(std::FILE* f, std::string_view data) {
  bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size() && std::fflush(f) == 0;
#ifdef _WIN32
  ok = ok && _commit(_fileno(f)) == 0;
#else
  ok = ok && fsync(fileno(f)) == 0;
#endif
  return std::fclose(f) == 0 && ok;
}

std::optional<std::string> read_file(const fs::path& path) {
  std::ifstream const in(path, std::ios::binary);
  if (!in) return std::nullopt;
  std::ostringstream ss;
  ss << in.rdbuf();
  return std::move(ss).str();
}

bool replace_file(const fs::path& path, std::string_view data, std::string& error) {
  fs::path tmp = path;
  tmp += ".tmp";
  std::FILE* f = open_file(tmp, "wb");
  if ((f == nullptr) || !write_all(f, data)) {
    error = "can't write " + tmp.string();
    return false;
  }

  std::error_code ec;
  fs::rename(tmp, path, ec);
  if (ec) {
    error = "can't replace " + path.string() + " (" + ec.message() + ")";
    return false;
  }
  return true;
}

}  // namespace gml::archipelago::text
