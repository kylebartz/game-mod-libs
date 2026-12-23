#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <sstream>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gml/archipelago/item_list_cache.hpp>

#include "gml/archipelago/items.hpp"

using gml::archipelago::Item;
using gml::archipelago::ItemListCache;
namespace fs = std::filesystem;

namespace {

fs::path temp_dir() {
  static int n = 0;
  auto dir = fs::temp_directory_path() /
             ("gml-archipelago-test-items-" +
              std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
              std::to_string(++n));
  fs::create_directories(dir);
  return dir;
}

std::string read(const fs::path& path) {
  std::ifstream const in(path, std::ios::binary);
  std::stringstream s;
  s << in.rdbuf();
  return s.str();
}

std::vector<Item> list(const std::vector<int64_t>& ids) {
  std::vector<Item> out;
  int64_t index = 0;
  out.reserve(ids.size());
  for (auto id : ids)
    out.push_back({.index = index++,
                   .item = id,
                   .location = id > 0 ? 100 + id : -2,
                   .player = id > 0 ? 2 : 0,
                   .flags = 0});
  return out;
}

}  // namespace

TEST_CASE("item_cache_only_appends") {
  auto dir = temp_dir();
  auto path = dir / ItemListCache::file_name("9", 1);
  ItemListCache cache;
  cache.open(dir, "9", 1);
  CHECK(read(path) == "archipelago-items 1\nseed 9 slot 1\n");

  cache.update(list({0, 0, 7}));
  auto first = read(path);
  CHECK(first == "archipelago-items 1\nseed 9 slot 1\n0 0 -2 0 0\n1 0 -2 0 0\n2 7 107 2 0\n");

  cache.update(list({0, 0, 7, 8}));
  auto second = read(path);
  CHECK(second.size() > first.size());
  CHECK(second.compare(0, first.size(), first) == 0);

  cache.update(list({0, 0}));  // shorter, but no contradiction: nothing to do
  CHECK(read(path) == second);
  CHECK(cache.take_warnings().empty());

  ItemListCache again;
  again.open(dir, "9", 1);
  CHECK((again.items().size() == 4 && again.items()[3].item == 8 && again.items()[3].index == 3));
  fs::remove_all(dir);
}

TEST_CASE("item_cache_cuts_a_torn_last_line") {
  auto dir = temp_dir();
  auto path = dir / ItemListCache::file_name("9", 1);
  std::ofstream(path, std::ios::binary)
      << "archipelago-items 1\r\nseed 9 slot 1\r\n0 0 -2 0 0\r\n1 7 1";

  auto parsed = ItemListCache::parse(read(path), "9", 1);
  CHECK(parsed.header_ok);
  CHECK(!parsed.damaged);
  CHECK(parsed.items.size() == 1);

  ItemListCache cache;
  cache.open(dir, "9", 1);
  CHECK((cache.items().size() == 1 && cache.take_warnings().empty()));

  cache.update(list({0, 7}));
  auto again = ItemListCache::parse(read(path), "9", 1);
  CHECK((again.header_ok && !again.damaged && again.items.size() == 2 && again.items[1].item == 7));
  fs::remove_all(dir);
}

TEST_CASE("item_cache_keeps_a_damaged_file_and_starts_a_new_one") {
  auto dir = temp_dir();
  auto path = dir / ItemListCache::file_name("9", 1);
  std::string const damaged = "archipelago-items 1\nseed 9 slot 1\n0 0 -2 0 0\n5 7 107 2 0\n";
  std::ofstream(path, std::ios::binary) << damaged;

  auto parsed = ItemListCache::parse(damaged, "9", 1);
  CHECK((parsed.header_ok && parsed.damaged && parsed.items.size() == 1));
  CHECK(!ItemListCache::parse(damaged, "9", 2).header_ok);
  CHECK(!ItemListCache::parse("hello\n", "9", 1).header_ok);

  ItemListCache cache;
  cache.open(dir, "9", 1);
  CHECK((cache.take_warnings().size() == 1 && cache.items().empty()));
  CHECK(read(dir / ItemListCache::old_file_name("9", 1, 1)) == damaged);  // kept as it was
  CHECK(read(path) == ItemListCache::format_header("9", 1));

  auto all = ItemListCache::load_all(dir, "9", 1);
  CHECK((all.size() == 2 && all[0].empty() && all[1].size() == 1));  // the valid prefix
  fs::remove_all(dir);
}

TEST_CASE("item_cache_keeps_the_old_list_when_the_server_rolls_back") {
  auto dir = temp_dir();
  ItemListCache cache;
  cache.open(dir, "9", 1);

  cache.update(list({0, 7, 8}));
  cache.update(list({0, 9}));  // entry 1 differs: another list
  CHECK(cache.take_warnings().size() == 1);
  CHECK((cache.items().size() == 2 && cache.items()[1].item == 9));

  cache.update(list({0, 7}));  // back again (the newer backup restored)
  cache.take_warnings();

  auto all = ItemListCache::load_all(dir, "9", 1);
  CHECK(all.size() == 3);
  CHECK((all[0].size() == 2 && all[0][1].item == 7));  // current
  CHECK((all[1].size() == 3 && all[1][2].item == 8));  // old-1: never overwritten
  CHECK((all[2].size() == 2 && all[2][1].item == 9));  // old-2

  auto current = ItemListCache::load(dir, "9", 1);
  REQUIRE(current);
  CHECK(current->size() == 2);
  CHECK(!ItemListCache::load(dir, "9", 2));
  fs::remove_all(dir);
}
