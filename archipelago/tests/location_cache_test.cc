// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

#include "gml/archipelago/location_cache.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <string>
#include <vector>

#include "doctest/doctest.h"

using gml::archipelago::LocationCache;
using gml::archipelago::LocationContents;

TEST_CASE("location_cache_round_trips") {
  std::vector<LocationContents> const entries{
      {.location = 5900012,
       .item = 77,
       .player = 2,
       .flags = 1,
       .own_world = true,
       .item_name = "Key of Light",
       .player_name = "Player One",
       .game = "My Game"},
      {.location = 5900013,
       .item = 12,
       .player = 3,
       .flags = 4,
       .own_world = false,
       .item_name = "",
       .player_name = "Other",
       .game = "Some 100% Game"},
  };

  auto text = LocationCache::Format("38274619283746", 2, entries);
  CHECK(text.find("5900012 77 2 1 Key%20of%20Light Player%20One My%20Game\n") != std::string::npos);

  auto back = LocationCache::Parse("38274619283746", 2, text);
  REQUIRE(back);
  REQUIRE(back->size() == 2);
  CHECK_EQ((*back)[0].item_name, "Key of Light");
  CHECK((*back)[0].own_world);
  CHECK((*back)[1].item_name.empty());
  CHECK(!(*back)[1].own_world);
  CHECK_EQ((*back)[1].flags, 4);
  CHECK_EQ((*back)[1].game, "Some 100% Game");

  CHECK(!LocationCache::Parse("other", 2, text));
  CHECK(!LocationCache::Parse("38274619283746", 3, text));
}

TEST_CASE("location_cache_stores_and_loads") {
  auto dir = std::filesystem::temp_directory_path() /
             ("gml-archipelago-test-loc-" +
              std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  auto path = dir / LocationCache::FileName("9", 1);

  {
    LocationCache cache;
    cache.Load(path, "9", 1);
    CHECK_EQ(cache.Size(), 0);

    std::string error;
    CHECK(cache.Store({{10, 1, 1, 2, true, "Sword", "P", "G"}}, error));
    auto sword = cache.Lookup(10);
    REQUIRE(sword);
    CHECK_EQ(sword->item_name, "Sword");
  }

  LocationCache again;
  again.Load(path, "9", 1);
  auto sword = again.Lookup(10);
  CHECK((sword && sword->flags == 2 && !again.Lookup(11)));
  CHECK(again.Locations() == std::vector<int64_t>{10});
}

TEST_CASE("location_cache_rejects_a_damaged_file") {
  std::vector<LocationContents> entries{{.location = 1,
                                         .item = 2,
                                         .player = 1,
                                         .flags = 0,
                                         .own_world = true,
                                         .item_name = "A",
                                         .player_name = "P",
                                         .game = "G"},
                                        {.location = 3,
                                         .item = 4,
                                         .player = 1,
                                         .flags = 0,
                                         .own_world = true,
                                         .item_name = "B",
                                         .player_name = "P",
                                         .game = "G"}};
  auto text = LocationCache::Format("9", 1, entries);
  CHECK_EQ(text.rfind("archipelago-locations 1\nseed 9 slot 1 count 2\n", 0), 0);
  CHECK(LocationCache::Parse("9", 1, text));

  CHECK(!LocationCache::Parse("9", 1, text.substr(0, text.size() - 1)));  // cut short
  auto last = text.rfind("3 4");
  CHECK(!LocationCache::Parse("9", 1, text.substr(0, last)));  // a line missing
  std::string bad = text;
  bad.replace(last, 1, "x");
  CHECK(!LocationCache::Parse("9", 1, bad));                       // a bad line
  CHECK(!LocationCache::Parse("9", 1, text + "5 6 1 0 C P G\n"));  // more than counted

  auto dir = std::filesystem::temp_directory_path() /
             ("gml-archipelago-test-dmg-" +
              std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  auto path = dir / "locations.txt";
  std::ofstream(path, std::ios::binary)
      << LocationCache::Format("9", 1, {entries[0], entries[0]});  // one location twice

  LocationCache cache;
  CHECK((!cache.Load(path, "9", 1) && cache.Size() == 0));
  std::filesystem::remove_all(dir);
}

TEST_CASE("location_cache_fills_names_that_come_late") {
  LocationCache cache;  // in memory
  std::string error;
  CHECK(cache.Store({{1, 7, 1, 0, true, "", "P", "Mine"}, {2, 8, 2, 0, false, "", "O", "Theirs"}},
                    error));
  CHECK((cache.GamesWithoutNames() == std::vector<std::string>{"Mine", "Theirs"}));

  auto names = [](int64_t item, const std::string& game) -> std::optional<std::string> {
    if (game == "Mine" && item == 7) return "Sword";
    return std::nullopt;  // the other game's package is missing
  };
  CHECK_EQ(cache.FillNames(names), 1);
  auto sword = cache.Lookup(1);
  auto bow = cache.Lookup(2);
  REQUIRE(sword);
  REQUIRE(bow);
  CHECK((sword->item_name == "Sword" && bow->item_name.empty()));
  CHECK(cache.GamesWithoutNames() == std::vector<std::string>{"Theirs"});

  // the missing package comes later: the name is filled then
  CHECK_EQ(cache.FillNames([](int64_t, const std::string& game) -> std::optional<std::string> {
    return game == "Theirs" ? std::optional<std::string>("Bow") : std::nullopt;
  }),
           1);
  bow = cache.Lookup(2);
  REQUIRE(bow);
  CHECK((bow->item_name == "Bow" && cache.GamesWithoutNames().empty()));
}

TEST_CASE("location_cache_merge_keeps_other_locations_and_known_names") {
  LocationCache cache;
  std::string error;
  CHECK(cache.Store({{1, 7, 1, 0, true, "Sword", "P", "G"}, {2, 8, 2, 0, false, "Bow", "O", "G"}},
                    error));

  // a partial answer (a hint scout) without names: the rest stays, names learned before too
  CHECK(cache.Merge({{2, 8, 2, 0, false, "", "O", "G"}}, error));

  auto sword = cache.Lookup(1);
  auto bow = cache.Lookup(2);
  REQUIRE((sword && bow));
  CHECK((cache.Size() == 2 && sword->item_name == "Sword"));
  CHECK_EQ(bow->item_name, "Bow");
}
