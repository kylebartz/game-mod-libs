// The host's hooks: safetyhook's inline hooks, refused where the patch would overwrite code after
// the end of the hooked function. Windows only; used by host.cpp and tests/hook_test.cpp.
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <mutex>
#include <string>
#include <vector>

#include <safetyhook.hpp>

namespace gml::host {

// Whether a patch of `size` bytes at `target` stays inside target's function, or runs on past its
// end only over padding (int3, nop, zero). The function's extent is its unwind entry
// (RtlLookupFunctionEntry); without one (a leaf function with no unwind data, generated code) the
// extent is unknown and the patch is allowed.
[[nodiscard]] bool patch_fits(const std::uint8_t* target, std::size_t size);

// A hook from `target` to `detour`, enabled. Built disabled first, so nothing is written when
// patch_fits refuses it; the error says why it failed.
[[nodiscard]] std::expected<safetyhook::InlineHook, std::string> create_hook(void* target,
                                                                             void* detour);

// The hooks a mod installed, by target; thread-safe. Every call through a hook passes through its
// trampoline, so a thread can be inside one when the hook is disabled: remove() disables a hook
// at once and keeps its trampoline, and clear() frees trampolines only after calls have had time
// to leave them.
class HookSet {
 public:
  // Hooks `target` to `detour`; the result is the original (the code that was there, callable).
  [[nodiscard]] std::expected<void*, std::string> add(void* target, void* detour);
  // Disables the hook on `target`; false if there is none (or it could not be disabled).
  bool remove(void* target);
  [[nodiscard]] std::size_t size() const;

  struct Cleared {
    std::size_t removed = 0;
    std::vector<void*> stuck;  // could not be disabled; still patched, their trampolines kept
  };
  // Disables every hook, waits for calls in the trampolines to leave and frees them.
  Cleared clear();

 private:
  mutable std::mutex mutex_;
  std::vector<safetyhook::InlineHook> installed_;
  std::vector<safetyhook::InlineHook> retired_;  // disabled; freed by clear()
  std::vector<safetyhook::InlineHook> stuck_;    // never freed
};

}  // namespace gml::host
