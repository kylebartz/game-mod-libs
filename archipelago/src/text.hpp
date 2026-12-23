// Helpers shared by the library's text files (check log, location cache, save binding): word
// splitting, %XX escaping, and durable writes. Internal.
#pragma once

#include <charconv>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gml::archipelago::text {

// %XX-encodes '%', control characters, and spaces (all of them, or only leading and trailing
// ones when `allow_inner_spaces`). Everything else, UTF-8 included, is kept as is.
std::string encode(std::string_view in, bool allow_inner_spaces = false);
std::optional<std::string> decode(std::string_view in);

std::vector<std::string_view> split_words(std::string_view line);
// Splits text into lines (LF or CRLF), skipping a UTF-8 BOM. `ends_with_newline` is false if the
// last line has no line ending.
std::vector<std::string_view> split_lines(std::string_view text, bool& ends_with_newline);
bool valid_utf8(std::string_view s);
bool valid_time(std::string_view t);  // YYYY-MM-DDTHH:MM:SSZ
std::string now_utc();

template <typename T>
bool parse_int(std::string_view s, T& out, int base = 10) {
  const char* const end = std::to_address(s.end());
  auto [ptr, ec] = std::from_chars(std::to_address(s.begin()), end, out, base);
  return ec == std::errc() && ptr == end;
}

// Safe in file names on every platform: [A-Za-z0-9._-] kept, the rest %XX.
std::string file_safe(std::string_view in);

std::FILE* open_file(const std::filesystem::path& path, const char* mode);  // shared on Windows
bool write_all(std::FILE* f, std::string_view data);  // writes, flushes, syncs, closes
std::optional<std::string> read_file(const std::filesystem::path& path);
// Writes `data` to path.tmp, syncs it, and renames it over `path`.
bool replace_file(const std::filesystem::path& path, std::string_view data, std::string& error);

}  // namespace gml::archipelago::text
