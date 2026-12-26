// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

#include "gml/archipelago/text.h"

#include <array>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <share.h>

#include <sys/stat.h>
#else
#include <unistd.h>
#endif

namespace gml::archipelago::text {
namespace fs = std::filesystem;

namespace {
constexpr std::string_view kHex = "0123456789ABCDEF";

void PutHex(std::string& out, unsigned char c) {
  out += '%';
  out += kHex[c >> 4];
  out += kHex[c & 15];
}

int HexValue(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// How many continuation bytes follow a UTF-8 sequence's first byte `c`; 4 if it can't start one.
size_t ContinuationBytes(unsigned char c) {
  if (c < 0x80) return 0;
  if ((c >> 5) == 6) return 1;
  if ((c >> 4) == 14) return 2;
  if ((c >> 3) == 30) return 3;
  return 4;
}

// The separator at index `i` of "2026-01-02T03:04:05Z", or '\0' where a digit goes.
char TimeSeparator(size_t i) {
  switch (i) {
    case 4:
    case 7:
      return '-';
    case 10:
      return 'T';
    case 13:
    case 16:
      return ':';
    case 19:
      return 'Z';
    default:
      return '\0';
  }
}

}  // namespace

std::string Encode(std::string_view in, bool allow_inner_spaces) {
  std::string out;
  for (size_t i = 0; i < in.size(); ++i) {
    auto c = static_cast<unsigned char>(in[i]);
    bool const edge = i == 0 || i + 1 == in.size();  // keep edge spaces visible to editors
    bool const space_ok = allow_inner_spaces && !edge;
    if (c == '%' || c < 0x20 || c == 0x7f || (c == ' ' && !space_ok)) {
      PutHex(out, c);
    } else {
      out += static_cast<char>(c);
    }
  }
  return out;
}

std::optional<std::string> Decode(std::string_view in) {
  std::string out;
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] != '%') {
      out += in[i];
      continue;
    }
    if (i + 2 >= in.size()) return std::nullopt;
    int const hi = HexValue(in[i + 1]);
    int const lo = HexValue(in[i + 2]);
    if (hi < 0 || lo < 0) return std::nullopt;
    out += static_cast<char>((hi * 16) + lo);
    i += 2;
  }
  return out;
}

std::vector<std::string_view> SplitWords(std::string_view line) {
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

std::vector<std::string_view> SplitLines(std::string_view text, bool& ends_with_newline) {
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

bool ValidUtf8(std::string_view s) {
  for (size_t i = 0; i < s.size();) {
    size_t const extra = ContinuationBytes(static_cast<unsigned char>(s[i]));
    if (extra == 4 || i + extra >= s.size()) return false;
    for (size_t k = 1; k <= extra; ++k) {
      if ((static_cast<unsigned char>(s[i + k]) >> 6) != 2) return false;
    }
    i += extra + 1;
  }
  return true;
}

bool ValidTime(std::string_view t) {
  if (t.size() != 20) return false;
  for (size_t i = 0; i < t.size(); ++i) {
    char const want = TimeSeparator(i);
    if ((want != 0) ? t[i] != want : (t[i] < '0' || t[i] > '9')) return false;
  }
  return true;
}

std::string NowUtc() {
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

std::string FileSafe(std::string_view in) {
  std::string out;
  for (char const c : in) {
    bool const ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    c == '-' || c == '_' || c == '.';
    if (ok) {
      out += c;
    } else {
      PutHex(out, static_cast<unsigned char>(c));
    }
  }
  return out;
}

std::string Narrow(const fs::path& path) {
  try {
    const auto utf8 = path.u8string();
    return {utf8.begin(), utf8.end()};
  } catch (const std::system_error&) {
    // MSVC's u8string() throws for the unpaired surrogate in
    // check_log_test.cc's log_reports_failed_creation_when_the_path_is_not_valid_unicode.
    return "<path unavailable as UTF-8>";
  }
}

std::FILE* OpenFile(const fs::path& path, const char* mode) {
#ifdef _WIN32
  std::string_view const narrow_mode(mode);
  std::wstring const wmode(narrow_mode.begin(), narrow_mode.end());
  return _wfsopen(path.c_str(), wmode.c_str(), _SH_DENYNO);  // others may read and write
#else
  return std::fopen(path.c_str(), mode);
#endif
}

WriteNewResult WriteNewFile(const fs::path& path, std::string_view data) {
#ifdef _WIN32
  // The static Windows CRT rejects _wfopen_s mode "wbx" (issue #37).
  // https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/sopen-s-wsopen-s
  // NOLINTNEXTLINE(misc-const-correctness) -- _wsopen_s writes the descriptor here.
  int fd = -1;
  if (_wsopen_s(&fd, path.c_str(), _O_WRONLY | _O_BINARY | _O_CREAT | _O_EXCL, _SH_SECURE,
                _S_IREAD | _S_IWRITE) == 0) {
    // Write without allocating a stream after creation. _write counts bytes in an int.
    // https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/write
    while (!data.empty()) {
      const auto chunk = data.substr(0, static_cast<size_t>(std::numeric_limits<int>::max()));
      const int written = _write(fd, chunk.data(), static_cast<unsigned int>(chunk.size()));
      if (written <= 0) break;
      data.remove_prefix(static_cast<size_t>(written));
    }
    const bool synced = data.empty() && _commit(fd) == 0;
    return _close(fd) == 0 && synced ? WriteNewResult::kWritten : WriteNewResult::kWriteFailed;
  }
#else
  if (auto* file = OpenFile(path, "wbx")) {
    return WriteAll(file, data) ? WriteNewResult::kWritten : WriteNewResult::kWriteFailed;
  }
#endif
  std::error_code ec;
  return fs::exists(fs::symlink_status(path, ec)) ? WriteNewResult::kOccupied
                                                  : WriteNewResult::kOpenFailed;
}

bool WriteAll(std::FILE* f, std::string_view data) {
  bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size() && std::fflush(f) == 0;
#ifdef _WIN32
  ok = ok && _commit(_fileno(f)) == 0;
#else
  ok = ok && fsync(fileno(f)) == 0;
#endif
  // NOLINTNEXTLINE(cppcoreguidelines-owning-memory) -- WriteAll closes the FILE it is handed
  return std::fclose(f) == 0 && ok;
}

std::optional<std::string> ReadFile(const fs::path& path) {
  const std::unique_ptr<std::FILE, int (*)(std::FILE*)> in(OpenFile(path, "rb"), &std::fclose);
  if (!in) return std::nullopt;

  std::string content;
  std::array<char, 8192> buffer{};
  for (;;) {
    const auto count = std::fread(buffer.data(), 1, buffer.size(), in.get());
    content.append(buffer.data(), count);
    if (count < buffer.size()) break;
  }
  if (std::ferror(in.get()) != 0) return std::nullopt;
  return content;
}

std::optional<FileState> ReadFileState(const fs::path& path) {
  std::error_code ec;
  const bool exists = fs::exists(path, ec);
  if (ec) return std::nullopt;
  if (!exists) return FileState{};

  const auto size = fs::file_size(path, ec);
  if (ec) return std::nullopt;
  const auto modified = fs::last_write_time(path, ec);
  if (ec) return std::nullopt;
  return FileState{.exists = true, .size = size, .modified = modified};
}

std::optional<FileState> ReplaceFileContents(const fs::path& path, std::string_view data,
                                             std::string& error,
                                             std::optional<FileState> expected) {
  fs::path tmp = path;
  tmp += ".tmp";
  auto result = WriteNewFile(tmp, data);
  std::error_code ec;
  for (size_t suffix = 2; result == WriteNewResult::kOccupied; ++suffix) {
    tmp = path;
    tmp += ".tmp." + std::to_string(suffix);
    result = WriteNewFile(tmp, data);
  }
  if (result == WriteNewResult::kOpenFailed) {
    error = "can't create " + Narrow(tmp);
    return std::nullopt;
  }

  const auto prepared = result == WriteNewResult::kWritten ? ReadFileState(tmp) : std::nullopt;
  const bool written = prepared && prepared->exists && prepared->size == data.size();
  const bool changed = written && expected && ReadFileState(path) != expected;
  if (written && !changed) {
    fs::rename(tmp, path, ec);
    if (!ec) return prepared;
  }

  // Remove the temporary we created before converting paths or building an error string.
  std::error_code remove_error;
  fs::remove(tmp, remove_error);
  if (!written) {
    error = "can't write " + Narrow(tmp);
  } else if (changed) {
    error = Narrow(path) + " changed while it was being replaced";
  } else {
    error = "can't replace " + Narrow(path) + " (" + ec.message() + ")";
  }
  if (remove_error) {
    error += ". Can't remove " + Narrow(tmp) + " (" + remove_error.message() + ")";
  }
  return std::nullopt;
}

}  // namespace gml::archipelago::text
