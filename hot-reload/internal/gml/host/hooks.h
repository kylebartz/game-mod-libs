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
// trampoline, and a call can stay in a detour for as long as the detour likes (a lock, I/O, a long
// frame) before it calls the original. So no trampoline is ever freed while the process may still
// call it: a removed hook, disabled or not, is kept for the life of the HookSet, which in the host
// is the life of the process. That costs one small trampoline for every hook a mod ever adds,
// through unhooks and reloads.
class HookSet {
 public:
  // Hooks `target` to `detour`; the result is the original (the code that was there, callable).
  [[nodiscard]] std::expected<void*, std::string> Add(void* target, void* detour);

  enum class Removed : uint8_t {
    kRemoved,  // disabled: calls to the target run its own code again
    kNone,     // no hook on that target
    kStuck,    // could not be disabled: still patched, calls still go to the detour
  };
  // Disables the hook on `target`.
  [[nodiscard]] Removed Remove(void* target);
  [[nodiscard]] size_t Size() const;

  struct Cleared {
    size_t removed = 0;        // disabled
    std::vector<void*> stuck;  // could not be disabled: still patched
  };
  // Disables every hook.
  [[nodiscard]] Cleared Clear();

 private:
  mutable std::mutex mutex_;
  // Under mutex_.
  std::vector<safetyhook::InlineHook> installed_;
  std::vector<safetyhook::InlineHook> removed_;  // disabled or stuck; never freed
};

}  // namespace gml::host

#endif  // HOT_RELOAD_INTERNAL_GML_HOST_HOOKS_H_
