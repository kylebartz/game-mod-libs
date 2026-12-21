#include "apc/items.hpp"

#include <charconv>
#include <unordered_map>

namespace apc {
namespace {

std::string_view next_word(std::string_view& s) {
  while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
  size_t end = s.find(' ');
  auto word = s.substr(0, end);
  s.remove_prefix(end == std::string_view::npos ? s.size() : end);
  return word;
}

template <typename T>
bool parse_int(std::string_view s, T& out) {
  auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
  return ec == std::errc() && ptr == s.data() + s.size();
}

}  // namespace

// The seed never holds spaces (AP generates digits); the name is the rest of the line.
std::string SaveBinding::encode() const {
  return "apc-binding 1 applied " + std::to_string(applied_count) + " slot " +
         std::to_string(slot) + " seed " + (seed.empty() ? "-" : seed) + " name " + slot_name;
}

std::optional<SaveBinding> SaveBinding::decode(std::string_view text) {
  SaveBinding b;
  if (next_word(text) != "apc-binding" || next_word(text) != "1") return std::nullopt;
  if (next_word(text) != "applied" || !parse_int(next_word(text), b.applied_count)) {
    return std::nullopt;
  }
  if (next_word(text) != "slot" || !parse_int(next_word(text), b.slot)) return std::nullopt;
  if (next_word(text) != "seed") return std::nullopt;
  b.seed = next_word(text);
  if (b.seed == "-") b.seed.clear();
  if (next_word(text) != "name") return std::nullopt;
  if (!text.empty()) text.remove_prefix(1);  // the one space after "name"
  b.slot_name = text;
  if (b.applied_count < 0) return std::nullopt;
  return b;
}

void ItemLedger::on_connected() {
  items_.clear();
  known_ = true;
  catch_up_end_ = 0;
}

ItemLedger::Result ItemLedger::on_received(int64_t index, std::span<const Item> items) {
  if (index == 0) {  // the complete list: replace ours
    items_.assign(items.begin(), items.end());
    known_ = true;
    catch_up_end_ = items_.size();
    return Result::Applied;
  }
  auto size = static_cast<int64_t>(items_.size());
  if (!known_ || index > size) return Result::NeedSync;
  // index == size appends; index < size overlaps what we have: keep only the new tail. Never
  // compare contents: identical entries are distinct items.
  for (size_t i = 0; i < items.size(); ++i) {
    if (index + static_cast<int64_t>(i) >= static_cast<int64_t>(items_.size())) {
      items_.push_back(items[i]);
    }
  }
  return Result::Applied;
}

void ItemLedger::reset() {
  items_.clear();
  known_ = false;
  catch_up_end_ = 0;
}

ItemBatch ItemLedger::take(int64_t applied_count, size_t max) const {
  ItemBatch batch;
  auto pend = pending(applied_count);
  if (pend.empty()) return batch;
  auto first = static_cast<size_t>(applied_count);
  size_t n = pend.size();
  if (first < catch_up_end_) {
    batch.mode = ItemBatch::Mode::CatchUp;
    n = catch_up_end_ - first;
  }
  n = n < max ? n : max;
  batch.items.assign(pend.begin(), pend.begin() + static_cast<std::ptrdiff_t>(n));
  batch.remaining = pend.size() - n;
  return batch;
}

std::vector<std::pair<int64_t, int64_t>> count_by_item(std::span<const Item> items) {
  std::vector<std::pair<int64_t, int64_t>> counts;
  std::unordered_map<int64_t, size_t> at;
  for (const auto& item : items) {
    auto [it, added] = at.try_emplace(item.item, counts.size());
    if (added) {
      counts.emplace_back(item.item, 1);
    } else {
      ++counts[it->second].second;
    }
  }
  return counts;
}

std::span<const Item> ItemLedger::pending(int64_t applied_count) const {
  if (!known_ || applied_count < 0 || rolled_back(applied_count)) return {};
  return std::span<const Item>(items_).subspan(static_cast<size_t>(applied_count));
}

bool ItemLedger::rolled_back(int64_t applied_count) const {
  return known_ && applied_count > static_cast<int64_t>(items_.size());
}

}  // namespace apc
