// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

#include "gml/archipelago/item_list_cache.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "gml/archipelago/items.h"
#include "gml/archipelago/text.h"

namespace gml::archipelago {

namespace fs = std::filesystem;

namespace {
constexpr const char* kMagic = "archipelago-items";

bool Same(const Item& a, const Item& b) {
  return a.item == b.item && a.location == b.location && a.player == b.player && a.flags == b.flags;
}
}  // namespace

std::string ItemListCache::FileName(std::string_view seed, int slot) {
  return "items-" + text::FileSafe(seed) + "-" + std::to_string(slot) + ".txt";
}

std::string ItemListCache::OldFileName(std::string_view seed, int slot, int n) {
  return "items-" + text::FileSafe(seed) + "-" + std::to_string(slot) + ".old-" +
         std::to_string(n) + ".txt";
}

// archipelago-items 1
// seed <seed> slot <n>
// <index> <item> <location> <player> <flags>
std::string ItemListCache::FormatHeader(std::string_view seed, int slot) {
  return std::string(kMagic) + " 1\nseed " + text::Encode(seed) + " slot " + std::to_string(slot) +
         "\n";
}

std::string ItemListCache::FormatEntry(const Item& item) {
  return std::to_string(item.index) + " " + std::to_string(item.item) + " " +
         std::to_string(item.location) + " " + std::to_string(item.player) + " " +
         std::to_string(item.flags) + "\n";
}

ItemListCache::Parsed ItemListCache::Parse(std::string_view seed, int slot,
                                           std::string_view input) {
  Parsed out;
  bool ends_with_newline = true;
  auto lines = text::SplitLines(input, ends_with_newline);
  if (!ends_with_newline && !lines.empty()) {
    out.torn_at = static_cast<size_t>(lines.back().data() - input.data());
    lines.pop_back();  // a torn last line is ignored, as in the check log
  }

  if (lines.size() < 2 ||
      text::SplitWords(lines[0]) != std::vector<std::string_view>{kMagic, "1"}) {
    out.error = "not an item list cache";
    return out;
  }

  auto head = text::SplitWords(lines[1]);
  int file_slot = -1;
  if (head.size() != 4 || head[0] != "seed" || text::Decode(head[1]) != std::string(seed) ||
      head[2] != "slot" || !text::ParseInt(head[3], file_slot) || file_slot != slot) {
    out.error = "not the item list cache of this seed and slot";
    return out;
  }

  out.header_ok = true;
  for (size_t i = 2; i < lines.size(); ++i) {
    auto w = text::SplitWords(lines[i]);
    if (w.empty() || w[0][0] == '#') continue;
    Item e;
    if (w.size() != 5 || !text::ParseInt(w[0], e.index) || !text::ParseInt(w[1], e.item) ||
        !text::ParseInt(w[2], e.location) || !text::ParseInt(w[3], e.player) ||
        !text::ParseInt(w[4], e.flags) || std::cmp_not_equal(e.index, out.items.size())) {
      out.damaged = true;
      out.error =
          "line " + std::to_string(i + 1) + " is not entry " + std::to_string(out.items.size());
      return out;
    }
    out.items.push_back(e);
  }
  return out;
}

void ItemListCache::Open(const fs::path& dir, std::string_view seed, int slot) {
  *this = ItemListCache();
  dir_ = dir;
  seed_ = seed;
  slot_ = slot;
  path_ = dir / FileName(seed, slot);
  open_ = true;

  std::error_code ec;
  fs::create_directories(dir, ec);
  if (!fs::exists(path_, ec)) {
    Start();
    return;
  }

  auto content = text::ReadFile(path_);
  if (!content) {
    warnings_.push_back("can't read " + path_.string() + "; the item list is not cached");
    return;
  }

  auto parsed = Parse(seed, slot, *content);
  if (!parsed.header_ok || parsed.damaged) {
    warnings_.push_back(path_.filename().string() + ": " + parsed.error +
                        "; kept under an old name, and a new cache started");
    if (Archive()) Start();
    return;
  }

  if (parsed.torn_at != std::string_view::npos) {
    fs::resize_file(path_, parsed.torn_at, ec);  // cut the torn line, so appends stay clean
    if (ec) {
      warnings_.push_back("can't cut the torn last line of " + path_.string() + ": " +
                          ec.message() + "; the item list is not cached");
      return;
    }
  }

  items_ = std::move(parsed.items);
  writable_ = true;
}

void ItemListCache::Update(std::span<const Item> server) {
  if (!open_ || !writable_) return;

  size_t const common = std::min(items_.size(), server.size());
  for (size_t k = 0; k < common; ++k) {
    if (Same(items_[k], server[k])) continue;
    warnings_.push_back("the server's item list no longer matches " + path_.filename().string() +
                        " from entry " + std::to_string(k) +
                        "; it is kept under an old name, and a new cache started");
    if (!Archive() || !Start()) return;
    break;
  }

  if (server.size() > items_.size()) Append(server.subspan(items_.size()));
}

bool ItemListCache::Archive() {
  std::error_code ec;
  for (int n = 1;; ++n) {
    auto target = dir_ / OldFileName(seed_, slot_, n);
    if (fs::exists(target, ec)) continue;
    fs::rename(path_, target, ec);
    if (ec) {
      warnings_.push_back("can't rename " + path_.string() + ": " + ec.message() +
                          "; the item list is not cached");
      writable_ = false;
      return false;
    }
    return true;
  }
}

bool ItemListCache::Start() {
  items_.clear();
  auto* f = text::OpenFile(path_, "wb");
  writable_ = (f != nullptr) && text::WriteAll(f, FormatHeader(seed_, slot_));
  if (!writable_) warnings_.push_back("can't write " + path_.string());
  return writable_;
}

bool ItemListCache::Append(std::span<const Item> items) {
  std::string lines;
  lines.reserve(items.size() * 24);
  for (auto e : items) {
    e.index = static_cast<int64_t>(items_.size());
    lines += FormatEntry(e);
    items_.push_back(e);
  }

  auto* f = text::OpenFile(path_, "ab");
  if ((f == nullptr) || !text::WriteAll(f, lines)) {
    warnings_.push_back("can't append to " + path_.string() + "; the item list is not cached");
    writable_ = false;
    return false;
  }
  return true;
}

std::vector<std::string> ItemListCache::TakeWarnings() { return std::exchange(warnings_, {}); }

std::optional<std::vector<Item>> ItemListCache::Load(const fs::path& dir, std::string_view seed,
                                                     int slot) {
  auto content = text::ReadFile(dir / FileName(seed, slot));
  if (!content) return std::nullopt;
  auto parsed = Parse(seed, slot, *content);
  if (!parsed.header_ok) return std::nullopt;
  return std::move(parsed.items);
}

std::vector<std::vector<Item>> ItemListCache::LoadAll(const fs::path& dir, std::string_view seed,
                                                      int slot) {
  std::vector<std::vector<Item>> out;
  auto add = [&](const fs::path& path) {
    auto content = text::ReadFile(path);
    if (!content) return false;
    auto parsed = Parse(seed, slot, *content);
    if (parsed.header_ok) out.push_back(std::move(parsed.items));
    return true;
  };

  add(dir / FileName(seed, slot));

  // old-<n> files in order of n, gaps allowed
  std::string prefix = OldFileName(seed, slot, 0);
  prefix.resize(prefix.size() - 5);  // "...old-"

  std::vector<std::pair<int, fs::path>> old;
  std::error_code ec;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    auto name = it->path().filename().string();
    int n = 0;
    if (name.size() > prefix.size() + 4 && name.starts_with(prefix) && name.ends_with(".txt") &&
        text::ParseInt(
            std::string_view(name).substr(prefix.size(), name.size() - prefix.size() - 4), n)) {
      old.emplace_back(n, it->path());
    }
  }

  std::ranges::sort(old);
  for (const auto& [n, path] : old) add(path);
  return out;
}

}  // namespace gml::archipelago
