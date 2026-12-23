// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

// The slot's item list (ReceivedItems) as last received, kept on disk: for pickup grants offline,
// and as the old list a re-sync matches against after a server rollback. See SPEC.md ("The item
// list cache").
//
// The server's list only grows, so the file only grows: new entries are appended, it is never
// rewritten. When the server's list stops matching it (a rollback), the file is kept under an old
// name and a new one starts.
#ifndef ARCHIPELAGO_INCLUDE_GML_ARCHIPELAGO_ITEM_LIST_CACHE_H_
#define ARCHIPELAGO_INCLUDE_GML_ARCHIPELAGO_ITEM_LIST_CACHE_H_

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "gml/archipelago/items.h"

namespace gml::archipelago {

class ItemListCache {
 public:
  // items-<seed>-<slot>.txt, and items-<seed>-<slot>.old-<n>.txt for lists it replaced (n from 1)
  static std::string FileName(std::string_view seed, int slot);
  static std::string OldFileName(std::string_view seed, int slot, int n);

  static std::string FormatHeader(std::string_view seed, int slot);
  static std::string FormatEntry(const Item& item);  // one line; item.index is the position

  struct Parsed {
    bool header_ok = false;   // the file is a cache for this seed and slot
    std::vector<Item> items;  // the valid entries, from the start
    bool damaged = false;     // a bad line follows `items` (the entries after it are ignored)
    std::string error;
    size_t torn_at = std::string_view::npos;  // byte offset of a last line with no line ending
  };
  static Parsed Parse(std::string_view seed, int slot, std::string_view input);

  // Opens the current file in `dir`, creating it (and `dir`). A torn last line is cut off; a
  // damaged or foreign file is kept under an old name and a new one starts.
  void Open(const std::filesystem::path& dir, std::string_view seed, int slot);
  // Brings the file in step with the server's list: appends what is new, or, if the list no
  // longer matches the file, keeps the file under an old name and starts a new one with it.
  void Update(std::span<const Item> server);
  [[nodiscard]] bool IsOpen() const { return open_; }
  [[nodiscard]] const std::vector<Item>& Items() const { return items_; }
  std::vector<std::string> TakeWarnings();

  // The current file's valid entries (nullopt if missing or not a cache for this slot).
  static std::optional<std::vector<Item>> Load(const std::filesystem::path& dir,
                                               std::string_view seed, int slot);
  // Every list on disk for this slot, current first, then old ones: their valid entries.
  static std::vector<std::vector<Item>> LoadAll(const std::filesystem::path& dir,
                                                std::string_view seed, int slot);

 private:
  bool Archive();  // renames the current file to the next old name
  bool Start();    // a new file with just the header
  bool Append(std::span<const Item> items);

  std::filesystem::path dir_, path_;
  std::string seed_;
  int slot_ = -1;
  bool open_ = false;
  bool writable_ = false;
  std::vector<Item> items_;
  std::vector<std::string> warnings_;
};

}  // namespace gml::archipelago

#endif  // ARCHIPELAGO_INCLUDE_GML_ARCHIPELAGO_ITEM_LIST_CACHE_H_
