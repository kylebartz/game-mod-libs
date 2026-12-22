#include "gml/archipelago/location_cache.hpp"

#include <algorithm>

#include "text.hpp"

namespace gml::archipelago {

namespace {
constexpr char kMagic[] = "archipelago-locations";
constexpr char kItemsMagic[] = "archipelago-items";

// Lines 1 and 2 of a cache: "<magic> 1" and "seed <seed> slot <n> count <c>". Returns the count.
std::optional<size_t> parse_head(const std::vector<std::string_view>& lines, std::string_view magic,
                                 std::string_view seed, int slot) {
  if (lines.size() < 2 ||
      text::split_words(lines[0]) != std::vector<std::string_view>{magic, "1"}) {
    return std::nullopt;
  }
  auto head = text::split_words(lines[1]);
  int file_slot = -1;
  size_t count = 0;
  if (head.size() != 6 || head[0] != "seed" || text::decode(head[1]) != std::string(seed) ||
      head[2] != "slot" || !text::parse_int(head[3], file_slot) || file_slot != slot ||
      head[4] != "count" || !text::parse_int(head[5], count) || lines.size() - 2 != count) {
    return std::nullopt;
  }
  return count;
}

std::string format_head(std::string_view magic, std::string_view seed, int slot, size_t count) {
  return std::string(magic) + " 1\nseed " + text::encode(seed) + " slot " + std::to_string(slot) +
         " count " + std::to_string(count) + "\n";
}
}  // namespace

std::string LocationCache::file_name(std::string_view seed, int slot) {
  return "locations-" + text::file_safe(seed) + "-" + std::to_string(slot) + ".txt";
}

// archipelago-locations 1
// seed <seed> slot <n> count <entries>
// <location> <item> <player> <flags> <item name> <player name> <game>   (names %XX-escaped)
std::string LocationCache::format(std::string_view seed, int slot,
                                  const std::vector<LocationContents>& entries) {
  std::string out = format_head(kMagic, seed, slot, entries.size());
  auto word = [](const std::string& s) { return s.empty() ? std::string("-") : text::encode(s); };
  for (const auto& e : entries) {
    out += std::to_string(e.location) + " " + std::to_string(e.item) + " " +
           std::to_string(e.player) + " " + std::to_string(e.flags) + " " + word(e.item_name) +
           " " + word(e.player_name) + " " + word(e.game) + "\n";
  }
  return out;
}

std::optional<std::vector<LocationContents>> LocationCache::parse(std::string_view input,
                                                                  std::string_view seed, int slot) {
  bool ends_with_newline = true;
  auto lines = text::split_lines(input, ends_with_newline);
  if (!ends_with_newline || !parse_head(lines, kMagic, seed, slot)) return std::nullopt;
  std::vector<LocationContents> out;
  auto word = [](std::string_view w) -> std::optional<std::string> {
    if (w == "-") return std::string();
    return text::decode(w);
  };
  for (size_t i = 2; i < lines.size(); ++i) {
    auto w = text::split_words(lines[i]);
    LocationContents e;
    if (w.size() != 7 || !text::parse_int(w[0], e.location) || !text::parse_int(w[1], e.item) ||
        !text::parse_int(w[2], e.player) || !text::parse_int(w[3], e.flags)) {
      return std::nullopt;  // a damaged cache is not used at all
    }
    auto item = word(w[4]), player = word(w[5]), game = word(w[6]);
    if (!item || !player || !game) return std::nullopt;
    e.item_name = *item;
    e.player_name = *player;
    e.game = *game;
    e.own_world = e.player == slot;
    out.push_back(std::move(e));
  }
  return out;
}

bool LocationCache::load(const std::filesystem::path& path, std::string_view seed, int slot) {
  path_ = path;
  seed_ = seed;
  slot_ = slot;
  by_location_.clear();
  auto content = text::read_file(path);
  if (!content) return false;
  auto entries = parse(*content, seed, slot);
  if (!entries) return false;
  for (auto& e : *entries) {
    if (!by_location_.emplace(e.location, e).second) {  // a location twice: damaged
      by_location_.clear();
      return false;
    }
  }
  return true;
}

void LocationCache::clear() {
  path_.clear();
  seed_.clear();
  slot_ = -1;
  by_location_.clear();
}

bool LocationCache::store(std::vector<LocationContents> entries, std::string& error) {
  std::sort(entries.begin(), entries.end(),
            [](const auto& a, const auto& b) { return a.location < b.location; });
  by_location_.clear();
  for (const auto& e : entries) by_location_[e.location] = e;
  if (path_.empty()) return true;
  std::error_code ec;
  if (path_.has_parent_path()) std::filesystem::create_directories(path_.parent_path(), ec);
  return text::replace_file(path_, format(seed_, slot_, entries), error);
}

std::vector<int64_t> LocationCache::locations() const {
  std::vector<int64_t> out;
  for (const auto& [id, e] : by_location_) out.push_back(id);
  std::sort(out.begin(), out.end());
  return out;
}

std::optional<LocationContents> LocationCache::lookup(int64_t location) const {
  auto it = by_location_.find(location);
  if (it == by_location_.end()) return std::nullopt;
  return it->second;
}

std::string ItemListCache::file_name(std::string_view seed, int slot) {
  return "items-" + text::file_safe(seed) + "-" + std::to_string(slot) + ".txt";
}

// archipelago-items 1
// seed <seed> slot <n> count <entries>
// <item> <location> <player> <flags>      (line k + 3 is entry k)
std::string ItemListCache::format(std::string_view seed, int slot, std::span<const Item> items) {
  std::string out = format_head(kItemsMagic, seed, slot, items.size());
  out.reserve(out.size() + items.size() * 24);
  for (const auto& e : items) {
    out += std::to_string(e.item) + " " + std::to_string(e.location) + " " +
           std::to_string(e.player) + " " + std::to_string(e.flags) + "\n";
  }
  return out;
}

std::optional<std::vector<Item>> ItemListCache::parse(std::string_view input, std::string_view seed,
                                                      int slot) {
  bool ends_with_newline = true;
  auto lines = text::split_lines(input, ends_with_newline);
  if (!ends_with_newline || !parse_head(lines, kItemsMagic, seed, slot)) return std::nullopt;
  std::vector<Item> out;
  out.reserve(lines.size() - 2);
  for (size_t i = 2; i < lines.size(); ++i) {
    auto w = text::split_words(lines[i]);
    Item e;
    e.index = static_cast<int64_t>(i - 2);
    if (w.size() != 4 || !text::parse_int(w[0], e.item) || !text::parse_int(w[1], e.location) ||
        !text::parse_int(w[2], e.player) || !text::parse_int(w[3], e.flags)) {
      return std::nullopt;
    }
    out.push_back(e);
  }
  return out;
}

std::optional<std::vector<Item>> ItemListCache::load(const std::filesystem::path& path,
                                                     std::string_view seed, int slot) {
  auto content = text::read_file(path);
  if (!content) return std::nullopt;
  return parse(*content, seed, slot);
}

bool ItemListCache::store(const std::filesystem::path& path, std::string_view seed, int slot,
                          std::span<const Item> items, std::string& error) {
  std::error_code ec;
  if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
  return text::replace_file(path, format(seed, slot, items), error);
}

}  // namespace gml::archipelago
