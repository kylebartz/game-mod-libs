// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

// The host's hooks: inline hooks with safetyhook's trampolines, refused where the patch would
// overwrite code after the end of the hooked function, or a call that returns inside the patch.
// Windows only; used by host.cc and tests/hook_test.cc.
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

// A hook from a target to a detour. safetyhook builds the trampoline (the target's first
// instructions, moved, then a jump back to the rest), and the host writes the jump at the target
// itself, with every other thread of the process suspended: safetyhook writes it while they run,
// and a thread stopped between two of the instructions the jump overwrites would go on in the
// middle of the jump (#17).
class Hook {
 public:
  // Enabled. `*original` gets the trampoline before the jump is written, so a call that reaches
  // the detour at once can call it (#28). Nothing is written when it fails, as when PatchFits
  // refuses it or a call among the overwritten instructions would return inside them (#27), and
  // `*original` is left as it was; the error says why.
  [[nodiscard]] static std::expected<Hook, std::string> Create(void* target, void* detour,
                                                               void** original);

  Hook(Hook&& other) noexcept;
  // Disables this hook first, if it is enabled.
  Hook& operator=(Hook&& other) noexcept;
  Hook(const Hook&) = delete;
  Hook& operator=(const Hook&) = delete;
  // Disables it, if it is enabled, and frees its trampoline: only for a hook no thread can be in.
  ~Hook();

  // Puts the target's own instructions back. The trampoline still runs them.
  [[nodiscard]] std::expected<void, std::string> Disable();

  [[nodiscard]] uint8_t* Target() const { return relocated_.target(); }
  // The trampoline: the code that was at the target, callable.
  template <typename T>
  [[nodiscard]] T Original() const {
    return relocated_.original<T>();
  }

 private:
  Hook(safetyhook::InlineHook relocated, safetyhook::Allocation relay, std::vector<uint8_t> jump);
  [[nodiscard]] std::expected<void, std::string> Enable();

  safetyhook::InlineHook relocated_;  // never enabled by safetyhook: only its trampoline is used
  safetyhook::Allocation relay_;      // a jump to the detour near the target, or none
  std::vector<uint8_t> jump_;         // written over the target's first instructions
  bool enabled_ = false;
};

// The hooks a mod installed, by target; thread-safe. Every call through a hook passes through its
// trampoline, and a call can stay in a detour for as long as the detour likes (a lock, I/O, a long
// frame) before it calls the original. So no trampoline is ever freed while the process may still
// call it: a removed hook, disabled or not, is kept for the life of the HookSet, which in the host
// is the life of the process. That costs one small trampoline for every hook a mod ever adds,
// through unhooks and reloads.
class HookSet {
 public:
  // Hooks `target` to `detour`, with the original (the code that was there, callable) in
  // `*original` before any call can reach the detour, as Hook::Create does.
  [[nodiscard]] std::expected<void, std::string> Add(void* target, void* detour, void** original);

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
  std::vector<Hook> installed_;
  std::vector<Hook> removed_;  // disabled or stuck; never freed
};

}  // namespace gml::host

#endif  // HOT_RELOAD_INTERNAL_GML_HOST_HOOKS_H_
