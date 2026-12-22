#include <gml/archipelago/location_cache.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>

#include "check.hpp"

using gml::archipelago::ItemListCache;
using gml::archipelago::LocationCache;
using gml::archipelago::LocationContents;

TEST(location_cache_round_trips) {
  std::vector<LocationContents> entries{
      {5900012, 77, 2, 1, true, "Key of Light", "Player One", "My Game"},
      {5900013, 12, 3, 4, false, "", "Other", "Some 100% Game"},
  };
  auto text = LocationCache::format("38274619283746", 2, entries);
  CHECK(text.find("5900012 77 2 1 Key%20of%20Light Player%20One My%20Game\n") != std::string::npos);
  auto back = LocationCache::parse(text, "38274619283746", 2);
  CHECK(back && back->size() == 2);
  CHECK((*back)[0].item_name == "Key of Light" && (*back)[0].own_world);
  CHECK((*back)[1].item_name.empty() && !(*back)[1].own_world && (*back)[1].flags == 4);
  CHECK((*back)[1].game == "Some 100% Game");
  CHECK(!LocationCache::parse(text, "other", 2));
  CHECK(!LocationCache::parse(text, "38274619283746", 3));
}

TEST(location_cache_stores_and_loads) {
  auto dir = std::filesystem::temp_directory_path() /
             ("gml-archipelago-test-loc-" +
              std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  auto path = dir / LocationCache::file_name("9", 1);
  {
    LocationCache cache;
    cache.load(path, "9", 1);
    CHECK(cache.size() == 0);
    std::string error;
    CHECK(cache.store({{10, 1, 1, 2, true, "Sword", "P", "G"}}, error));
    CHECK(cache.lookup(10) && cache.lookup(10)->item_name == "Sword");
  }
  LocationCache again;
  again.load(path, "9", 1);
  CHECK(again.lookup(10) && again.lookup(10)->flags == 2 && !again.lookup(11));
  CHECK(again.locations() == std::vector<int64_t>{10});
}

TEST(location_cache_rejects_a_damaged_file) {
  std::vector<LocationContents> entries{{1, 2, 1, 0, true, "A", "P", "G"},
                                        {3, 4, 1, 0, true, "B", "P", "G"}};
  auto text = LocationCache::format("9", 1, entries);
  CHECK(text.rfind("archipelago-locations 1\nseed 9 slot 1 count 2\n", 0) == 0);
  CHECK(LocationCache::parse(text, "9", 1));
  CHECK(!LocationCache::parse(text.substr(0, text.size() - 1), "9", 1));  // cut short
  auto last = text.rfind("3 4");
  CHECK(!LocationCache::parse(text.substr(0, last), "9", 1));  // a line missing
  std::string bad = text;
  bad.replace(last, 1, "x");
  CHECK(!LocationCache::parse(bad, "9", 1));                       // a bad line
  CHECK(!LocationCache::parse(text + "5 6 1 0 C P G\n", "9", 1));  // more than counted

  auto dir = std::filesystem::temp_directory_path() /
             ("gml-archipelago-test-dmg-" +
              std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  auto path = dir / "locations.txt";
  std::ofstream(path, std::ios::binary)
      << LocationCache::format("9", 1, {entries[0], entries[0]});  // one location twice
  LocationCache cache;
  CHECK(!cache.load(path, "9", 1) && cache.size() == 0);
  std::filesystem::remove_all(dir);
}

TEST(item_list_cache_round_trips_and_rejects_damage) {
  std::vector<gml::archipelago::Item> items{
      {0, 5, -2, 0, 0}, {1, 5, -2, 0, 0}, {2, 77, 1234, 3, 1}};
  auto text = ItemListCache::format("seed x", 2, items);
  auto back = ItemListCache::parse(text, "seed x", 2);
  CHECK(back && back->size() == 3 && (*back)[1].index == 1 && (*back)[1].item == 5 &&
        (*back)[2].location == 1234 && (*back)[2].player == 3 && (*back)[2].flags == 1);
  CHECK(!ItemListCache::parse(text, "seed x", 1));
  CHECK(!ItemListCache::parse(text, "seed y", 2));
  CHECK(!ItemListCache::parse(text.substr(0, text.size() - 9), "seed x", 2));
  CHECK(ItemListCache::parse(ItemListCache::format("1", 1, {}), "1", 1)->empty());
}
