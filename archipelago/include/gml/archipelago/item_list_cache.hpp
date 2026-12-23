// The slot's item list (ReceivedItems) as last received, kept on disk: for pickup grants offline,
// and as the old list a re-sync matches against after a server rollback. See SPEC.md ("The item
// list cache").
//
// The server's list only grows, so the file only grows: new entries are appended, it is never
// rewritten. When the server's list stops matching it (a rollback), the file is kept under an old
// name and a new one starts.
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "items.hpp"

namespace gml::archipelago {

class ItemListCache {
 public:
  // items-<seed>-<slot>.txt, and items-<seed>-<slot>.old-<n>.txt for lists it replaced (n from 1)
  static std::string file_name(std::string_view seed, int slot);
  static std::string old_file_name(std::string_view seed, int slot, int n);

  static std::string format_header(std::string_view seed, int slot);
  static std::string format_entry(const Item& item);  // one line; item.index is the position

  struct Parsed {
    bool header_ok = false;   // the file is a cache for this seed and slot
    std::vector<Item> items;  // the valid entries, from the start
    bool damaged = false;     // a bad line follows `items` (the entries after it are ignored)
    std::string error;
    size_t torn_at = std::string_view::npos;  // byte offset of a last line with no line ending
  };
  static Parsed parse(std::string_view input, std::string_view seed, int slot);

  // Opens the current file in `dir`, creating it (and `dir`). A torn last line is cut off; a
  // damaged or foreign file is kept under an old name and a new one starts.
  void open(const std::filesystem::path& dir, std::string_view seed, int slot);
  // Brings the file in step with the server's list: appends what is new, or, if the list no
  // longer matches the file, keeps the file under an old name and starts a new one with it.
  void update(std::span<const Item> server);
  bool is_open() const { return open_; }
  const std::vector<Item>& items() const { return items_; }
  std::vector<std::string> take_warnings();

  // The current file's valid entries (nullopt if missing or not a cache for this slot).
  static std::optional<std::vector<Item>> load(const std::filesystem::path& dir,
                                               std::string_view seed, int slot);
  // Every list on disk for this slot, current first, then old ones: their valid entries.
  static std::vector<std::vector<Item>> load_all(const std::filesystem::path& dir,
                                                 std::string_view seed, int slot);

 private:
  bool archive();  // renames the current file to the next old name
  bool start();    // a new file with just the header
  bool append(std::span<const Item> items);

  std::filesystem::path dir_, path_;
  std::string seed_;
  int slot_ = -1;
  bool open_ = false;
  bool writable_ = false;
  std::vector<Item> items_;
  std::vector<std::string> warnings_;
};

}  // namespace gml::archipelago
