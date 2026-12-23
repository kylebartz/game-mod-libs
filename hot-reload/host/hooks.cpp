#include "hooks.hpp"

#include <windows.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <string>
#include <utility>

#include <safetyhook.hpp>

namespace gml::host {

namespace {

// NOLINTBEGIN(*-pro-type-union-access) -- safetyhook's error holds the address in a union
std::string describe(const safetyhook::InlineHook::Error& error) {
  using Error = safetyhook::InlineHook::Error;
  switch (error.type) {
    case Error::BAD_ALLOCATION:
      return "no memory for the trampoline near the target";
    case Error::FAILED_TO_DECODE_INSTRUCTION:
      return std::format("an instruction at {} can't be decoded", static_cast<void*>(error.ip));
    case Error::SHORT_JUMP_IN_TRAMPOLINE:
      return std::format("a short jump at {} can't be moved", static_cast<void*>(error.ip));
    case Error::IP_RELATIVE_INSTRUCTION_OUT_OF_RANGE:
      return std::format("an IP-relative instruction at {} is out of range",
                         static_cast<void*>(error.ip));
    case Error::UNSUPPORTED_INSTRUCTION_IN_TRAMPOLINE:
      return std::format("an instruction at {} can't be moved", static_cast<void*>(error.ip));
    case Error::FAILED_TO_UNPROTECT:
      return std::format("the code at {} can't be made writable", static_cast<void*>(error.ip));
    case Error::NOT_ENOUGH_SPACE:
      return std::format("no room for the jump at {}", static_cast<void*>(error.ip));
  }
  return "unknown safetyhook error";
}
// NOLINTEND(*-pro-type-union-access)

bool is_padding(std::uint8_t byte) { return byte == 0xCC || byte == 0x90 || byte == 0x00; }

}  // namespace

bool patch_fits(const std::uint8_t* target, std::size_t size) {
  // NOLINTBEGIN(*-pro-type-reinterpret-cast,performance-no-int-to-ptr) -- unwind table addresses
  const auto address = reinterpret_cast<DWORD64>(target);
  DWORD64 image = 0;
  const RUNTIME_FUNCTION* function = RtlLookupFunctionEntry(address, &image, nullptr);
  if (function == nullptr) return true;
  const DWORD64 end = image + function->EndAddress;
  for (DWORD64 at = std::max(end, address); at < address + size; ++at) {
    if (!is_padding(*reinterpret_cast<const std::uint8_t*>(at))) return false;
  }
  return true;
  // NOLINTEND(*-pro-type-reinterpret-cast,performance-no-int-to-ptr)
}

std::expected<safetyhook::InlineHook, std::string> create_hook(void* target, void* detour) {
  auto hook = safetyhook::InlineHook::create(target, detour, safetyhook::InlineHook::StartDisabled);
  if (!hook) return std::unexpected(describe(hook.error()));
  const std::size_t patched = hook->original_bytes().size();
  if (!patch_fits(hook->target(), patched)) {
    return std::unexpected(std::format(
        "its {}-byte patch would overwrite code after the function's end (a function shorter "
        "than the jump)",
        patched));
  }
  if (auto enabled = hook->enable(); !enabled) return std::unexpected(describe(enabled.error()));
  return std::move(*hook);
}

}  // namespace gml::host
