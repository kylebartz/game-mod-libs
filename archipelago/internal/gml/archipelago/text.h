// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

// Helpers shared by the library's text files (check log, location cache, save binding): word
// splitting, %XX escaping, and durable writes. Internal.
#ifndef ARCHIPELAGO_INTERNAL_GML_ARCHIPELAGO_TEXT_H_
#define ARCHIPELAGO_INTERNAL_GML_ARCHIPELAGO_TEXT_H_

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
std::string Encode(std::string_view in, bool allow_inner_spaces = false);
std::optional<std::string> Decode(std::string_view in);

std::vector<std::string_view> SplitWords(std::string_view line);
// Splits text into lines (LF or CRLF), skipping a UTF-8 BOM. `ends_with_newline` is false if the
// last line has no line ending.
std::vector<std::string_view> SplitLines(std::string_view text, bool& ends_with_newline);
bool ValidUtf8(std::string_view s);
bool ValidTime(std::string_view t);  // YYYY-MM-DDTHH:MM:SSZ
std::string NowUtc();

template <typename T>
bool ParseInt(std::string_view s, T& out, int base = 10) {
  const char* const end = std::to_address(s.end());
  auto [ptr, ec] = std::from_chars(std::to_address(s.begin()), end, out, base);
  return ec == std::errc() && ptr == end;
}

// Safe in file names on every platform: [A-Za-z0-9._-] kept, the rest %XX.
std::string FileSafe(std::string_view in);

std::FILE* OpenFile(const std::filesystem::path& path, const char* mode);  // shared on Windows
bool WriteAll(std::FILE* f, std::string_view data);  // writes, flushes, syncs, closes
std::optional<std::string> ReadFile(const std::filesystem::path& path);
// Writes `data` to path.tmp, syncs it, and renames it over `path`.
bool ReplaceFileContents(const std::filesystem::path& path, std::string_view data,
                         std::string& error);

}  // namespace gml::archipelago::text

#endif  // ARCHIPELAGO_INTERNAL_GML_ARCHIPELAGO_TEXT_H_
