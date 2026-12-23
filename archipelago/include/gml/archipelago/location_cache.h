// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

// What the server placed at each of a slot's locations, from one LocationScouts at connect,
// kept on disk for offline play. See SPEC.md ("Location contents"). A cache that is damaged (a
// bad line, a wrong count, another seed or slot) is not used at all.
#ifndef ARCHIPELAGO_INCLUDE_GML_ARCHIPELAGO_LOCATION_CACHE_H_
#define ARCHIPELAGO_INCLUDE_GML_ARCHIPELAGO_LOCATION_CACHE_H_

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace gml::archipelago {

struct LocationContents {
  int64_t location = 0;
  int64_t item = 0;
  int player = 0;          // the slot receiving it
  unsigned flags = 0;      // 1 progression, 2 useful, 4 trap
  bool own_world = false;  // player is this slot
  std::string item_name;   // from the data package ("" until it is known)
  std::string player_name;
  std::string game;  // the receiving player's game
};

class LocationCache {
 public:
  // locations-<seed>-<slot>.txt
  static std::string FileName(std::string_view seed, int slot);

  static std::string Format(std::string_view seed, int slot,
                            const std::vector<LocationContents>& entries);
  // nullopt if the text isn't a whole cache for this seed and slot.
  static std::optional<std::vector<LocationContents>> Parse(std::string_view seed, int slot,
                                                            std::string_view input);

  // Reads the cache at `path`. False (and empty) if it is missing, damaged or for another slot.
  // Later stores go to `path`.
  bool Load(const std::filesystem::path& path, std::string_view seed, int slot);
  void Clear();
  // Replaces the contents and writes them (temp file + rename). False if writing failed.
  [[nodiscard]] bool Store(std::vector<LocationContents> entries, std::string& error);
  // Adds or replaces these locations' entries, and writes the cache.
  [[nodiscard]] bool Merge(std::vector<LocationContents> entries, std::string& error);
  // Fills in item names that are still empty, from `name` (nullopt: still unknown). Returns how
  // many it filled; Write() keeps them.
  size_t FillNames(
      const std::function<std::optional<std::string>(int64_t item, const std::string& game)>& name);
  // The receivers' games of entries whose item name is still empty.
  [[nodiscard]] std::vector<std::string> GamesWithoutNames() const;
  [[nodiscard]] bool Write(std::string& error);

  [[nodiscard]] std::optional<LocationContents> Lookup(int64_t location) const;
  [[nodiscard]] size_t Size() const { return by_location_.size(); }
  [[nodiscard]] std::vector<int64_t> Locations() const;  // sorted

 private:
  std::filesystem::path path_;
  std::string seed_;
  int slot_ = -1;
  std::unordered_map<int64_t, LocationContents> by_location_;
};

}  // namespace gml::archipelago

#endif  // ARCHIPELAGO_INCLUDE_GML_ARCHIPELAGO_LOCATION_CACHE_H_
