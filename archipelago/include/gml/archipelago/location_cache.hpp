// What the server placed at each of a slot's locations, from one LocationScouts at connect, and
// the slot's item list as last received, kept on disk for offline play. See SPEC.md
// ("Location contents"). A cache that is damaged (a bad line, a wrong count, another seed or
// slot) is not used at all.
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "gml/archipelago/items.hpp"

namespace gml::archipelago {

struct LocationContents {
  int64_t location = 0;
  int64_t item = 0;
  int player = 0;          // the slot receiving it
  unsigned flags = 0;      // 1 progression, 2 useful, 4 trap
  bool own_world = false;  // player is this slot
  std::string item_name;   // from the data package, resolved when scouted ("" if unknown)
  std::string player_name;
  std::string game;  // the receiving player's game
};

class LocationCache {
 public:
  // locations-<seed>-<slot>.txt
  static std::string file_name(std::string_view seed, int slot);

  static std::string format(std::string_view seed, int slot,
                            const std::vector<LocationContents>& entries);
  // nullopt if the text isn't a whole cache for this seed and slot.
  static std::optional<std::vector<LocationContents>> parse(std::string_view text,
                                                            std::string_view seed, int slot);

  // Reads the cache at `path`. False (and empty) if it is missing, damaged or for another slot.
  // Later stores go to `path`.
  bool load(const std::filesystem::path& path, std::string_view seed, int slot);
  void clear();
  // Replaces the contents and writes them (temp file + rename). False if writing failed.
  bool store(std::vector<LocationContents> entries, std::string& error);

  std::optional<LocationContents> lookup(int64_t location) const;
  size_t size() const { return by_location_.size(); }
  std::vector<int64_t> locations() const;  // sorted

 private:
  std::filesystem::path path_;
  std::string seed_;
  int slot_ = -1;
  std::unordered_map<int64_t, LocationContents> by_location_;
};

// The slot's item list (ReceivedItems) as last received: items-<seed>-<slot>.txt.
struct ItemListCache {
  static std::string file_name(std::string_view seed, int slot);
  static std::string format(std::string_view seed, int slot, std::span<const Item> items);
  static std::optional<std::vector<Item>> parse(std::string_view text, std::string_view seed,
                                                int slot);
  static std::optional<std::vector<Item>> load(const std::filesystem::path& path,
                                               std::string_view seed, int slot);
  static bool store(const std::filesystem::path& path, std::string_view seed, int slot,
                    std::span<const Item> items, std::string& error);
};

}  // namespace gml::archipelago
