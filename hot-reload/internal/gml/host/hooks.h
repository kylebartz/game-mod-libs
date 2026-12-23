// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

// The host's hooks: safetyhook's inline hooks, refused where the patch would overwrite code after
// the end of the hooked function. Windows only; used by host.cc and tests/hook_test.cc.
#ifndef HOT_RELOAD_INTERNAL_GML_HOST_HOOKS_H_
#define HOT_RELOAD_INTERNAL_GML_HOST_HOOKS_H_

#include <cstddef>
#include <cstdint>
#include <expected>
#include <mutex>
#include <string>
#include <vector>

#include "safetyhook.hpp"  // NOLINT(build/include_subdir) -- the amalgamation, at its root

namespace gml::host {

// Whether a patch of `size` bytes at `target` stays inside target's function, or runs on past its
// end only over padding (int3, nop, zero). The function's extent is its unwind entry
// (RtlLookupFunctionEntry); without one (a leaf function with no unwind data, generated code) the
// extent is unknown and the patch is allowed.
[[nodiscard]] bool PatchFits(const uint8_t* target, size_t size);

// A hook from `target` to `detour`, enabled. Built disabled first, so nothing is written when
// PatchFits refuses it; the error says why it failed.
[[nodiscard]] std::expected<safetyhook::InlineHook, std::string> CreateHook(void* target,
                                                                            void* detour);

// The hooks a mod installed, by target; thread-safe. Every call through a hook passes through its
// trampoline, so a thread can be inside one when the hook is disabled: Remove() disables a hook
// at once and keeps its trampoline, and Clear() frees trampolines only after calls have had time
// to leave them.
class HookSet {
 public:
  // Hooks `target` to `detour`; the result is the original (the code that was there, callable).
  [[nodiscard]] std::expected<void*, std::string> Add(void* target, void* detour);
  // Disables the hook on `target`; false if there is none (or it could not be disabled).
  bool Remove(void* target);
  [[nodiscard]] size_t Size() const;

  struct Cleared {
    size_t removed = 0;
    std::vector<void*> stuck;  // could not be disabled; still patched, their trampolines kept
  };
  // Disables every hook, waits for calls in the trampolines to leave and frees them.
  Cleared Clear();

 private:
  mutable std::mutex mutex_;
  std::vector<safetyhook::InlineHook> installed_;
  std::vector<safetyhook::InlineHook> retired_;  // disabled; freed by Clear()
  std::vector<safetyhook::InlineHook> stuck_;    // never freed
};

}  // namespace gml::host

#endif  // HOT_RELOAD_INTERNAL_GML_HOST_HOOKS_H_
