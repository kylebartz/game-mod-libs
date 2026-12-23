// The host's hooks (host/hooks.hpp) on hand-assembled x64 functions in a page of our own, each
// with an unwind entry so the guard sees its extent as it would in a game's image. The cases are
// those code-vein-ap's evaluation of safetyhook names (kylebartz/code-vein-ap#36): a jmp stub, a
// rip-relative first instruction, a short jcc, a VEX prologue, a function shorter than the jump
// with a neighbour after it or padding, and hooking and unhooking (HookSet, as the host does)
// while other threads call the function.

#include <windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <print>
#include <span>
#include <thread>
#include <vector>

#include "../host/hooks.hpp"

// NOLINTBEGIN(*-pro-bounds-pointer-arithmetic,*-pro-type-reinterpret-cast) -- machine code

namespace {

int failures = 0;

#define EXPECT(condition)                                                 \
  do {                                                                    \
    if (!(condition)) {                                                   \
      std::println("{}:{}: expected {}", __FILE__, __LINE__, #condition); \
      ++failures;                                                         \
    }                                                                     \
  } while (false)

using Fn = int (*)(int);

// A page of code: functions placed one after another, each with a leaf unwind entry.
class CodePage {
 public:
  CodePage()
      : base_(static_cast<std::uint8_t*>(
            VirtualAlloc(nullptr, kSize, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE))) {
    std::memset(base_, 0xCC, kSize);
    // UNWIND_INFO version 1, no prologue, no codes: a leaf function
    constexpr std::array<std::uint8_t, 4> kLeaf{0x01, 0x00, 0x00, 0x00};
    std::memcpy(base_ + kUnwindAt, kLeaf.data(), kLeaf.size());
  }
  ~CodePage() {
    if (registered_) RtlDeleteFunctionTable(functions_.data());
    VirtualFree(base_, 0, MEM_RELEASE);
  }
  CodePage(const CodePage&) = delete;
  CodePage& operator=(const CodePage&) = delete;
  CodePage(CodePage&&) = delete;
  CodePage& operator=(CodePage&&) = delete;

  // Places `code` at the next 16-byte boundary, or right after the last function with `adjacent`.
  std::uint8_t* add(std::span<const std::uint8_t> code, bool adjacent = false) {
    if (!adjacent) next_ = (next_ + 15) & ~std::size_t{15};
    std::uint8_t* at = base_ + next_;
    std::memcpy(at, code.data(), code.size());

    functions_[count_++] = RUNTIME_FUNCTION{
        .BeginAddress = static_cast<DWORD>(next_),
        .EndAddress = static_cast<DWORD>(next_ + code.size()),
        .UnwindData = static_cast<DWORD>(kUnwindAt),
    };
    next_ += code.size();
    return at;
  }

  std::uint8_t* data(std::int32_t value) {
    std::uint8_t* at = base_ + kDataAt;
    std::memcpy(at, &value, sizeof value);
    return at;
  }

  // After the last add: the unwind table is sorted by address, as the functions were added.
  void publish() {
    registered_ = RtlAddFunctionTable(functions_.data(), static_cast<DWORD>(count_),
                                      reinterpret_cast<DWORD64>(base_)) != FALSE;
    FlushInstructionCache(GetCurrentProcess(), base_, kSize);
  }

 private:
  static constexpr std::size_t kSize = 4096;
  static constexpr std::size_t kUnwindAt = 4096 - 16;
  static constexpr std::size_t kDataAt = 4096 - 32;
  std::uint8_t* base_;
  std::size_t next_ = 0;
  std::array<RUNTIME_FUNCTION, 16> functions_{};
  std::size_t count_ = 0;
  bool registered_ = false;
};

Fn as_fn(std::uint8_t* code) { return reinterpret_cast<Fn>(code); }

// rel32 from the end of a `length`-byte instruction at `from` to `to`
void put_rel32(std::uint8_t* from, std::size_t length, const std::uint8_t* to) {
  const auto rel = static_cast<std::int32_t>(to - (from + length));
  std::memcpy(from + length - 4, &rel, sizeof rel);
}

int detour_seven(int /*unused*/) { return 7; }

Fn original_of_jcc;
int detour_jcc(int x) { return original_of_jcc(x) + 100; }

int run_cases() {
  CodePage page;

  // mov eax, 42 ; ret
  constexpr std::array<std::uint8_t, 6> kReturn42{0xB8, 0x2A, 0x00, 0x00, 0x00, 0xC3};
  const std::uint8_t* forty_two = page.add(kReturn42);

  // jmp forty_two
  constexpr std::array<std::uint8_t, 5> kJmp{0xE9, 0x00, 0x00, 0x00, 0x00};
  std::uint8_t* stub = page.add(kJmp);
  put_rel32(stub, kJmp.size(), forty_two);

  // mov eax, [rip + value] ; ret
  constexpr std::array<std::uint8_t, 7> kRipLoad{0x8B, 0x05, 0x00, 0x00, 0x00, 0x00, 0xC3};
  std::uint8_t* rip_load = page.add(kRipLoad);
  put_rel32(rip_load, 6, page.data(1234));

  // test ecx, ecx ; jz zero ; mov eax, 1 ; ret ; zero: xor eax, eax ; ret
  constexpr std::array<std::uint8_t, 13> kJcc{0x85, 0xC9, 0x74, 0x06, 0xB8, 0x01, 0x00,
                                              0x00, 0x00, 0xC3, 0x31, 0xC0, 0xC3};
  std::uint8_t* jcc = page.add(kJcc);

  // vzeroupper ; mov eax, 5 ; ret
  constexpr std::array<std::uint8_t, 9> kVex{0xC5, 0xF8, 0x77, 0xB8, 0x05, 0x00, 0x00, 0x00, 0xC3};
  std::uint8_t* vex = page.add(kVex);

  // lea eax, [rcx + 1] ; ret -- 4 bytes, shorter than the 5-byte jump
  constexpr std::array<std::uint8_t, 4> kPlusOne{0x8D, 0x41, 0x01, 0xC3};
  // lea eax, [rcx + 2] ; ret
  constexpr std::array<std::uint8_t, 4> kPlusTwo{0x8D, 0x41, 0x02, 0xC3};
  std::uint8_t* crowded = page.add(kPlusOne);
  std::uint8_t* neighbour = page.add(kPlusTwo, true);
  std::uint8_t* padded = page.add(kPlusOne);

  // mov eax, ecx ; add eax, 1 ; ret
  constexpr std::array<std::uint8_t, 6> kBusy{0x89, 0xC8, 0x83, 0xC0, 0x01, 0xC3};
  std::uint8_t* busy = page.add(kBusy);

  page.publish();

  auto* detour = reinterpret_cast<void*>(&detour_seven);

  {  // a jmp stub: the trampoline's jmp still reaches the function
    auto hook = gml::host::create_hook(stub, detour);
    EXPECT(hook.has_value());
    if (hook) {
      EXPECT(as_fn(stub)(0) == 7);
      EXPECT(hook->original<Fn>()(0) == 42);
    }
  }
  EXPECT(as_fn(stub)(0) == 42);

  {  // a rip-relative load: the trampoline still reads the same value
    auto hook = gml::host::create_hook(rip_load, detour);
    EXPECT(hook.has_value());
    if (hook) {
      EXPECT(as_fn(rip_load)(0) == 7);
      EXPECT(hook->original<Fn>()(0) == 1234);
    }
  }

  {  // a short jcc in the patched bytes: both branches still go where they did
    auto hook = gml::host::create_hook(jcc, reinterpret_cast<void*>(&detour_jcc));
    EXPECT(hook.has_value());
    if (hook) {
      original_of_jcc = hook->original<Fn>();
      EXPECT(as_fn(jcc)(0) == 100);
      EXPECT(as_fn(jcc)(5) == 101);
    }
  }
  EXPECT(as_fn(jcc)(0) == 0 && as_fn(jcc)(5) == 1);

  {  // a VEX instruction first
    auto hook = gml::host::create_hook(vex, detour);
    EXPECT(hook.has_value());
    if (hook) {
      EXPECT(as_fn(vex)(0) == 7);
      EXPECT(hook->original<Fn>()(0) == 5);
    }
  }

  {  // shorter than the jump, with a function right after: refused, and nothing written
    auto hook = gml::host::create_hook(crowded, detour);
    EXPECT(!hook.has_value());
    EXPECT(std::memcmp(crowded, kPlusOne.data(), kPlusOne.size()) == 0);
    const bool intact = std::memcmp(neighbour, kPlusTwo.data(), kPlusTwo.size()) == 0;
    EXPECT(intact);
    if (intact) EXPECT(as_fn(neighbour)(1) == 3);  // overwritten, it would crash
  }

  {  // shorter than the jump, with padding after it: allowed
    auto hook = gml::host::create_hook(padded, detour);
    EXPECT(hook.has_value());
    if (hook) {
      EXPECT(as_fn(padded)(1) == 7);
      EXPECT(hook->original<Fn>()(1) == 2);
    }
  }
  EXPECT(as_fn(padded)(1) == 2);

  {  // hooked and unhooked as the host does it, while other threads call the function: every call
     // returns one or the other, and no call runs into a freed trampoline
    gml::host::HookSet hooks;
    std::atomic<bool> stop{false};
    std::atomic<int> wrong{0};
    std::vector<std::thread> callers;
    callers.reserve(4);
    for (int i = 0; i < 4; ++i) {
      callers.emplace_back([&] {
        volatile Fn call = as_fn(busy);
        while (!stop.load(std::memory_order_relaxed)) {
          const int result = call(1);
          if (result != 2 && result != 7) wrong.fetch_add(1);
        }
      });
    }

    for (int cycle = 0; cycle < 200; ++cycle) {
      auto original = hooks.add(busy, detour);
      EXPECT(original.has_value());
      if (!original) break;
      EXPECT(hooks.remove(busy));
    }

    EXPECT(hooks.add(busy, detour).has_value());  // installed when the mod is unloaded
    const auto cleared = hooks.clear();
    stop = true;
    for (auto& caller : callers) caller.join();

    EXPECT(cleared.removed == 1);
    EXPECT(cleared.stuck.empty());
    EXPECT(hooks.size() == 0);
    EXPECT(wrong.load() == 0);
    EXPECT(as_fn(busy)(1) == 2);
  }

  std::println("{}", failures == 0 ? "hook test passed" : "hook test FAILED");
  return failures == 0 ? 0 : 1;
}

}  // namespace

int main() {
  try {
    return run_cases();
  } catch (const std::exception& e) {
    std::fputs("hook test FAILED: ", stderr);
    std::fputs(e.what(), stderr);
    std::fputc('\n', stderr);
    return 1;
  }
}
// NOLINTEND(*-pro-bounds-pointer-arithmetic,*-pro-type-reinterpret-cast)
