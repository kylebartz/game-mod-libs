// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

#include "gml/archipelago/item_list_cache.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <sstream>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "gml/archipelago/items.h"

using gml::archipelago::Item;
using gml::archipelago::ItemListCache;
namespace fs = std::filesystem;

namespace {

fs::path MakeTempDir() {
  static int n = 0;
  auto dir = fs::temp_directory_path() /
             ("gml-archipelago-test-items-" +
              std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
              std::to_string(++n));
  fs::create_directories(dir);
  return dir;
}

std::string Read(const fs::path& path) {
  std::ifstream const in(path, std::ios::binary);
  std::stringstream s;
  s << in.rdbuf();
  return s.str();
}

std::vector<Item> List(const std::vector<int64_t>& ids) {
  std::vector<Item> out;
  int64_t index = 0;
  out.reserve(ids.size());
  for (auto id : ids) {
    out.push_back({.index = index++,
                   .item = id,
                   .location = id > 0 ? 100 + id : -2,
                   .player = id > 0 ? 2 : 0,
                   .flags = 0});
  }
  return out;
}

}  // namespace

TEST_CASE("item_cache_only_appends") {
  auto dir = MakeTempDir();
  auto path = dir / ItemListCache::FileName("9", 1);
  ItemListCache cache;
  cache.Open(dir, "9", 1);
  CHECK_EQ(Read(path), "archipelago-items 1\nseed 9 slot 1\n");

  cache.Update(List({0, 0, 7}));
  auto first = Read(path);
  CHECK_EQ(first, "archipelago-items 1\nseed 9 slot 1\n0 0 -2 0 0\n1 0 -2 0 0\n2 7 107 2 0\n");

  cache.Update(List({0, 0, 7, 8}));
  auto second = Read(path);
  CHECK(second.size() > first.size());
  CHECK_EQ(second.compare(0, first.size(), first), 0);

  cache.Update(List({0, 0}));  // shorter, but no contradiction: nothing to do
  CHECK(Read(path) == second);
  CHECK(cache.TakeWarnings().empty());

  ItemListCache again;
  again.Open(dir, "9", 1);
  CHECK((again.Items().size() == 4 && again.Items()[3].item == 8 && again.Items()[3].index == 3));
  fs::remove_all(dir);
}

TEST_CASE("item_cache_cuts_a_torn_last_line") {
  auto dir = MakeTempDir();
  auto path = dir / ItemListCache::FileName("9", 1);
  std::ofstream(path, std::ios::binary)
      << "archipelago-items 1\r\nseed 9 slot 1\r\n0 0 -2 0 0\r\n1 7 1";

  auto parsed = ItemListCache::Parse("9", 1, Read(path));
  CHECK(parsed.header_ok);
  CHECK(!parsed.damaged);
  CHECK_EQ(parsed.items.size(), 1);

  ItemListCache cache;
  cache.Open(dir, "9", 1);
  CHECK((cache.Items().size() == 1 && cache.TakeWarnings().empty()));

  cache.Update(List({0, 7}));
  auto again = ItemListCache::Parse("9", 1, Read(path));
  CHECK((again.header_ok && !again.damaged && again.items.size() == 2 && again.items[1].item == 7));
  fs::remove_all(dir);
}

TEST_CASE("item_cache_keeps_a_damaged_file_and_starts_a_new_one") {
  auto dir = MakeTempDir();
  auto path = dir / ItemListCache::FileName("9", 1);
  std::string const damaged = "archipelago-items 1\nseed 9 slot 1\n0 0 -2 0 0\n5 7 107 2 0\n";
  std::ofstream(path, std::ios::binary) << damaged;

  auto parsed = ItemListCache::Parse("9", 1, damaged);
  CHECK((parsed.header_ok && parsed.damaged && parsed.items.size() == 1));
  CHECK(!ItemListCache::Parse("9", 2, damaged).header_ok);
  CHECK(!ItemListCache::Parse("9", 1, "hello\n").header_ok);

  ItemListCache cache;
  cache.Open(dir, "9", 1);
  CHECK((cache.TakeWarnings().size() == 1 && cache.Items().empty()));
  CHECK(Read(dir / ItemListCache::OldFileName("9", 1, 1)) == damaged);  // kept as it was
  CHECK(Read(path) == ItemListCache::FormatHeader("9", 1));

  auto all = ItemListCache::LoadAll(dir, "9", 1);
  CHECK((all.size() == 2 && all[0].empty() && all[1].size() == 1));  // the valid prefix
  fs::remove_all(dir);
}

TEST_CASE("item_cache_keeps_the_old_list_when_the_server_rolls_back") {
  auto dir = MakeTempDir();
  ItemListCache cache;
  cache.Open(dir, "9", 1);

  cache.Update(List({0, 7, 8}));
  cache.Update(List({0, 9}));  // entry 1 differs: another list
  CHECK_EQ(cache.TakeWarnings().size(), 1);
  CHECK((cache.Items().size() == 2 && cache.Items()[1].item == 9));

  cache.Update(List({0, 7}));  // back again (the newer backup restored)
  cache.TakeWarnings();

  auto all = ItemListCache::LoadAll(dir, "9", 1);
  CHECK_EQ(all.size(), 3);
  CHECK((all[0].size() == 2 && all[0][1].item == 7));  // current
  CHECK((all[1].size() == 3 && all[1][2].item == 8));  // old-1: never overwritten
  CHECK((all[2].size() == 2 && all[2][1].item == 9));  // old-2

  auto current = ItemListCache::Load(dir, "9", 1);
  REQUIRE(current);
  CHECK_EQ(current->size(), 2);
  CHECK(!ItemListCache::Load(dir, "9", 2));
  fs::remove_all(dir);
}
