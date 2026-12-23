// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

#include "gml/host/hooks.h"

#include <windows.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "safetyhook.hpp"  // NOLINT(build/include_subdir) -- the amalgamation, at its root

namespace gml::host {

namespace {

std::string Describe(const safetyhook::InlineHook::Error& error) {
  using Error = safetyhook::InlineHook::Error;
  if (error.type == Error::BAD_ALLOCATION) return "no memory for the trampoline near the target";

  // Every other error holds the instruction's address in the error's union.
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access) -- safetyhook's error type
  const void* const ip = error.ip;
  switch (error.type) {
    case Error::BAD_ALLOCATION:
      break;
    case Error::FAILED_TO_DECODE_INSTRUCTION:
      return std::format("an instruction at {} can't be decoded", ip);
    case Error::SHORT_JUMP_IN_TRAMPOLINE:
      return std::format("a short jump at {} can't be moved", ip);
    case Error::IP_RELATIVE_INSTRUCTION_OUT_OF_RANGE:
      return std::format("an IP-relative instruction at {} is out of range", ip);
    case Error::UNSUPPORTED_INSTRUCTION_IN_TRAMPOLINE:
      return std::format("an instruction at {} can't be moved", ip);
    case Error::FAILED_TO_UNPROTECT:
      return std::format("the code at {} can't be made writable", ip);
    case Error::NOT_ENOUGH_SPACE:
      return std::format("no room for the jump at {}", ip);
  }
  return "unknown safetyhook error";
}

bool IsPadding(uint8_t byte) { return byte == 0xCC || byte == 0x90 || byte == 0x00; }

}  // namespace

bool PatchFits(const uint8_t* target, size_t size) {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- the unwind table's address type
  const auto address = reinterpret_cast<DWORD64>(target);
  DWORD64 image = 0;
  const RUNTIME_FUNCTION* function = RtlLookupFunctionEntry(address, &image, nullptr);
  if (function == nullptr) return true;

  // The patched bytes past the end of the function must be padding.
  const DWORD64 end = image + function->EndAddress;
  const std::span<const uint8_t> patch(target, size);
  const size_t inside = end > address ? static_cast<size_t>(end - address) : 0;
  return std::ranges::all_of(patch.subspan(std::min(inside, size)), IsPadding);
}

std::expected<safetyhook::InlineHook, std::string> CreateHook(void* target, void* detour) {
  auto hook = safetyhook::InlineHook::create(target, detour, safetyhook::InlineHook::StartDisabled);
  if (!hook) return std::unexpected(Describe(hook.error()));

  const size_t patched = hook->original_bytes().size();
  if (!PatchFits(hook->target(), patched)) {
    return std::unexpected(std::format(
        "its {}-byte patch would overwrite code after the function's end (a function shorter "
        "than the jump)",
        patched));
  }

  if (auto enabled = hook->enable(); !enabled) return std::unexpected(Describe(enabled.error()));
  return std::move(*hook);
}

std::expected<void*, std::string> HookSet::Add(void* target, void* detour) {
  std::scoped_lock const lock(mutex_);
  auto hook = CreateHook(target, detour);
  if (!hook) return std::unexpected(std::move(hook.error()));
  installed_.push_back(std::move(*hook));
  return installed_.back().original<void*>();
}

bool HookSet::Remove(void* target) {
  std::scoped_lock const lock(mutex_);
  auto it =
      std::ranges::find(installed_, static_cast<uint8_t*>(target), &safetyhook::InlineHook::target);
  if (it == installed_.end()) return false;

  const bool disabled = it->disable().has_value();
  (disabled ? retired_ : stuck_).push_back(std::move(*it));
  installed_.erase(it);
  return disabled;
}

size_t HookSet::Size() const {
  std::scoped_lock const lock(mutex_);
  return installed_.size();
}

HookSet::Cleared HookSet::Clear() {
  std::vector<safetyhook::InlineHook> installed;
  std::vector<safetyhook::InlineHook> retired;
  {
    std::scoped_lock const lock(mutex_);
    installed.swap(installed_);
    retired.swap(retired_);
  }

  Cleared cleared{.removed = installed.size(), .stuck = {}};
  // Disabling restores the original bytes (and moves any thread in the middle of them).
  for (auto& hook : installed) {
    if (hook.disable()) {
      retired.push_back(std::move(hook));
    } else {
      cleared.stuck.push_back(hook.target());
      std::scoped_lock const lock(mutex_);
      stuck_.push_back(std::move(hook));
    }
  }

  if (retired.empty()) return cleared;
  // NOLINTNEXTLINE(bugprone-unsafe-functions) -- pacing: the time calls need to leave a trampoline
  Sleep(100);
  retired.clear();  // frees the trampolines
  return cleared;
}

}  // namespace gml::host
