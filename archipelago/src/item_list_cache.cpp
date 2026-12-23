#include "gml/archipelago/item_list_cache.hpp"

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

#include "gml/archipelago/items.hpp"
#include "text.hpp"

namespace gml::archipelago {

namespace fs = std::filesystem;

namespace {
constexpr const char* kMagic = "archipelago-items";

bool same(const Item& a, const Item& b) {
  return a.item == b.item && a.location == b.location && a.player == b.player && a.flags == b.flags;
}
}  // namespace

std::string ItemListCache::file_name(std::string_view seed, int slot) {
  return "items-" + text::file_safe(seed) + "-" + std::to_string(slot) + ".txt";
}

std::string ItemListCache::old_file_name(std::string_view seed, int slot, int n) {
  return "items-" + text::file_safe(seed) + "-" + std::to_string(slot) + ".old-" +
         std::to_string(n) + ".txt";
}

// archipelago-items 1
// seed <seed> slot <n>
// <index> <item> <location> <player> <flags>
std::string ItemListCache::format_header(std::string_view seed, int slot) {
  return std::string(kMagic) + " 1\nseed " + text::encode(seed) + " slot " + std::to_string(slot) +
         "\n";
}

std::string ItemListCache::format_entry(const Item& item) {
  return std::to_string(item.index) + " " + std::to_string(item.item) + " " +
         std::to_string(item.location) + " " + std::to_string(item.player) + " " +
         std::to_string(item.flags) + "\n";
}

ItemListCache::Parsed ItemListCache::parse(std::string_view input, std::string_view seed,
                                           int slot) {
  Parsed out;
  bool ends_with_newline = true;
  auto lines = text::split_lines(input, ends_with_newline);
  if (!ends_with_newline && !lines.empty()) {
    out.torn_at = static_cast<size_t>(lines.back().data() - input.data());
    lines.pop_back();  // a torn last line is ignored, as in the check log
  }

  if (lines.size() < 2 ||
      text::split_words(lines[0]) != std::vector<std::string_view>{kMagic, "1"}) {
    out.error = "not an item list cache";
    return out;
  }

  auto head = text::split_words(lines[1]);
  int file_slot = -1;
  if (head.size() != 4 || head[0] != "seed" || text::decode(head[1]) != std::string(seed) ||
      head[2] != "slot" || !text::parse_int(head[3], file_slot) || file_slot != slot) {
    out.error = "not the item list cache of this seed and slot";
    return out;
  }

  out.header_ok = true;
  for (size_t i = 2; i < lines.size(); ++i) {
    auto w = text::split_words(lines[i]);
    if (w.empty() || w[0][0] == '#') continue;
    Item e;
    if (w.size() != 5 || !text::parse_int(w[0], e.index) || !text::parse_int(w[1], e.item) ||
        !text::parse_int(w[2], e.location) || !text::parse_int(w[3], e.player) ||
        !text::parse_int(w[4], e.flags) || std::cmp_not_equal(e.index, out.items.size())) {
      out.damaged = true;
      out.error =
          "line " + std::to_string(i + 1) + " is not entry " + std::to_string(out.items.size());
      return out;
    }
    out.items.push_back(e);
  }
  return out;
}

void ItemListCache::open(const fs::path& dir, std::string_view seed, int slot) {
  *this = ItemListCache();
  dir_ = dir;
  seed_ = seed;
  slot_ = slot;
  path_ = dir / file_name(seed, slot);
  open_ = true;

  std::error_code ec;
  fs::create_directories(dir, ec);
  if (!fs::exists(path_, ec)) {
    start();
    return;
  }

  auto content = text::read_file(path_);
  if (!content) {
    warnings_.push_back("can't read " + path_.string() + "; the item list is not cached");
    return;
  }

  auto parsed = parse(*content, seed, slot);
  if (!parsed.header_ok || parsed.damaged) {
    warnings_.push_back(path_.filename().string() + ": " + parsed.error +
                        "; kept under an old name, and a new cache started");
    if (archive()) start();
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

void ItemListCache::update(std::span<const Item> server) {
  if (!open_ || !writable_) return;

  size_t const common = std::min(items_.size(), server.size());
  for (size_t k = 0; k < common; ++k) {
    if (same(items_[k], server[k])) continue;
    warnings_.push_back("the server's item list no longer matches " + path_.filename().string() +
                        " from entry " + std::to_string(k) +
                        "; it is kept under an old name, and a new cache started");
    if (!archive() || !start()) return;
    break;
  }

  if (server.size() > items_.size()) append(server.subspan(items_.size()));
}

bool ItemListCache::archive() {
  std::error_code ec;
  for (int n = 1;; ++n) {
    auto target = dir_ / old_file_name(seed_, slot_, n);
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

bool ItemListCache::start() {
  items_.clear();
  auto* f = text::open_file(path_, "wb");
  writable_ = (f != nullptr) && text::write_all(f, format_header(seed_, slot_));
  if (!writable_) warnings_.push_back("can't write " + path_.string());
  return writable_;
}

bool ItemListCache::append(std::span<const Item> items) {
  std::string lines;
  lines.reserve(items.size() * 24);
  for (auto e : items) {
    e.index = static_cast<int64_t>(items_.size());
    lines += format_entry(e);
    items_.push_back(e);
  }

  auto* f = text::open_file(path_, "ab");
  if ((f == nullptr) || !text::write_all(f, lines)) {
    warnings_.push_back("can't append to " + path_.string() + "; the item list is not cached");
    writable_ = false;
    return false;
  }
  return true;
}

std::vector<std::string> ItemListCache::take_warnings() { return std::exchange(warnings_, {}); }

std::optional<std::vector<Item>> ItemListCache::load(const fs::path& dir, std::string_view seed,
                                                     int slot) {
  auto content = text::read_file(dir / file_name(seed, slot));
  if (!content) return std::nullopt;
  auto parsed = parse(*content, seed, slot);
  if (!parsed.header_ok) return std::nullopt;
  return std::move(parsed.items);
}

std::vector<std::vector<Item>> ItemListCache::load_all(const fs::path& dir, std::string_view seed,
                                                       int slot) {
  std::vector<std::vector<Item>> out;
  auto add = [&](const fs::path& path) {
    auto content = text::read_file(path);
    if (!content) return false;
    auto parsed = parse(*content, seed, slot);
    if (parsed.header_ok) out.push_back(std::move(parsed.items));
    return true;
  };

  add(dir / file_name(seed, slot));

  // old-<n> files in order of n, gaps allowed
  std::string prefix = old_file_name(seed, slot, 0);
  prefix.resize(prefix.size() - 5);  // "...old-"

  std::vector<std::pair<int, fs::path>> old;
  std::error_code ec;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    auto name = it->path().filename().string();
    int n = 0;
    if (name.size() > prefix.size() + 4 && name.starts_with(prefix) && name.ends_with(".txt") &&
        text::parse_int(
            std::string_view(name).substr(prefix.size(), name.size() - prefix.size() - 4), n)) {
      old.emplace_back(n, it->path());
    }
  }

  std::ranges::sort(old);
  for (const auto& [n, path] : old) add(path);
  return out;
}

}  // namespace gml::archipelago
