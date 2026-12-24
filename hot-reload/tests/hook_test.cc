// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

// The host's hooks (internal/gml/host/hooks.h) on hand-assembled x64 functions in a page of our
// own, each with an unwind entry so the guard sees its extent as it would in a game's image. The
// cases are those code-vein-ap's evaluation of safetyhook names (kylebartz/code-vein-ap#36): a jmp
// stub, a rip-relative first instruction, a short jcc, a VEX prologue, a function shorter than the
// jump with a neighbour after it or padding, and hooking and unhooking (HookSet, as the host does)
// while other threads call the function; and the host's own: a stuck hook and a call blocked in a
// detour across a reload (#18), a thread stopped inside the patched bytes (#17), a call that
// returns inside them (#27), and the original published before the jump (#28).

#include <windows.h>

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <memory>
#include <print>
#include <semaphore>
#include <span>
#include <thread>
#include <vector>

#include "gml/host/hooks.h"

namespace {

// Counts into the `failures` of the function it is in.
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- it prints the expression and its line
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
      : page_(static_cast<uint8_t*>(
                  VirtualAlloc(nullptr, kSize, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)),
              kSize) {
    std::memset(page_.data(), 0xCC, page_.size());
    std::memset(page_.subspan(kFlagAt, kFlags).data(), 0, kFlags);
    // UNWIND_INFO version 1, no prologue, no codes: a leaf function
    constexpr std::array<uint8_t, 4> kLeaf{0x01, 0x00, 0x00, 0x00};
    std::memcpy(page_.subspan(kUnwindAt).data(), kLeaf.data(), kLeaf.size());
  }
  ~CodePage() {
    if (registered_) RtlDeleteFunctionTable(functions_.data());
    VirtualFree(page_.data(), 0, MEM_RELEASE);
  }
  CodePage(const CodePage&) = delete;
  CodePage& operator=(const CodePage&) = delete;
  CodePage(CodePage&&) = delete;
  CodePage& operator=(CodePage&&) = delete;

  // Places `code` at the next 16-byte boundary, or right after the last function with `adjacent`.
  uint8_t* Add(std::span<const uint8_t> code, bool adjacent = false) {
    if (!adjacent) next_ = (next_ + 15) & ~size_t{15};
    uint8_t* at = page_.subspan(next_).data();
    std::memcpy(at, code.data(), code.size());

    functions_.at(count_++) = RUNTIME_FUNCTION{
        .BeginAddress = static_cast<DWORD>(next_),
        .EndAddress = static_cast<DWORD>(next_ + code.size()),
        .UnwindData = static_cast<DWORD>(kUnwindAt),
    };
    next_ += code.size();
    return at;
  }

  uint8_t* Data(int32_t value) {
    uint8_t* at = page_.subspan(kDataAt).data();
    std::memcpy(at, &value, sizeof value);
    return at;
  }

  // One of a few bytes, each zero until the test or the code sets it; apart from Data's.
  uint8_t* Flag(size_t index) { return page_.subspan(kFlagAt, kFlags).subspan(index, 1).data(); }

  // After the last add: the unwind table is sorted by address, as the functions were added.
  void Publish() {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- the table's address type
    const auto base = reinterpret_cast<DWORD64>(page_.data());
    registered_ = RtlAddFunctionTable(functions_.data(), static_cast<DWORD>(count_), base) != FALSE;
    FlushInstructionCache(GetCurrentProcess(), page_.data(), page_.size());
  }

 private:
  static constexpr size_t kSize = 4096;
  static constexpr size_t kUnwindAt = 4096 - 16;
  static constexpr size_t kDataAt = 4096 - 32;
  static constexpr size_t kFlagAt = 4096 - 24;
  static constexpr size_t kFlags = 8;
  std::span<uint8_t> page_;
  size_t next_ = 0;
  std::array<RUNTIME_FUNCTION, 32> functions_{};
  size_t count_ = 0;
  bool registered_ = false;
};

// NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- the bytes are a function
Fn AsFn(uint8_t* code) { return reinterpret_cast<Fn>(code); }

// rel32 from the end of a `length`-byte instruction at `from` to `to`
void PutRel32(uint8_t* from, size_t length, const uint8_t* to) {
  const std::span<uint8_t> instruction(from, length);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic) -- a rel32 is a distance
  const auto rel = static_cast<int32_t>(to - std::to_address(instruction.end()));
  std::memcpy(instruction.last(4).data(), &rel, sizeof rel);
}

// The disp32 of a `op [rip + disp32], imm8` instruction (opcode, ModRM, disp32, imm8): from the
// end of the instruction to `to`.
void PutDisp32(std::span<uint8_t> instruction, const uint8_t* to) {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic) -- a disp32 is a distance
  const auto rel = static_cast<int32_t>(to - std::to_address(instruction.end()));
  std::memcpy(instruction.subspan(2, 4).data(), &rel, sizeof rel);
}

int DetourSeven(int /*unused*/) { return 7; }

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) -- a detour has no context
Fn original_of_jcc;
int DetourJcc(int x) { return original_of_jcc(x) + 100; }

// A detour that a call stays in until the test lets it go, then calls the original.
struct Slow {
  Fn original = nullptr;
  std::binary_semaphore entered{0};
  std::binary_semaphore may_leave{0};
};
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) -- a detour has no context
Slow slow_detour;
int DetourSlow(int x) {
  slow_detour.entered.release();
  slow_detour.may_leave.acquire();
  return slow_detour.original(x) + 100;
}

// A detour that calls the original through the pointer the hook published, as a mod's does, and
// counts the calls that found it still null.
struct Published {
  Fn original = nullptr;  // written by the hook, read through atomic_ref
  std::atomic<int> calls{0};
  std::atomic<int> null_calls{0};
};
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) -- a detour has no context
Published published;
int DetourPublished(int x) {
  published.calls.fetch_add(1);
  const Fn original = std::atomic_ref(published.original).load(std::memory_order_acquire);
  if (original == nullptr) {
    published.null_calls.fetch_add(1);
    return 0;
  }
  return original(x) + 100;
}

int RunCases() {
  int failures = 0;
  CodePage page;
  // For the hooks whose original the case reads another way.
  // NOLINTNEXTLINE(misc-const-correctness) -- written by the hooks through a void**
  void* unused_original = nullptr;

  // mov eax, 42 ; ret
  constexpr std::array<uint8_t, 6> kReturn42{0xB8, 0x2A, 0x00, 0x00, 0x00, 0xC3};
  const uint8_t* forty_two = page.Add(kReturn42);

  // jmp forty_two
  constexpr std::array<uint8_t, 5> kJmp{0xE9, 0x00, 0x00, 0x00, 0x00};
  uint8_t* stub = page.Add(kJmp);
  PutRel32(stub, kJmp.size(), forty_two);

  // mov eax, [rip + value] ; ret
  constexpr std::array<uint8_t, 7> kRipLoad{0x8B, 0x05, 0x00, 0x00, 0x00, 0x00, 0xC3};
  uint8_t* rip_load = page.Add(kRipLoad);
  PutRel32(rip_load, 6, page.Data(1234));

  // test ecx, ecx ; jz zero ; mov eax, 1 ; ret ; zero: xor eax, eax ; ret
  constexpr std::array<uint8_t, 13> kJcc{0x85, 0xC9, 0x74, 0x06, 0xB8, 0x01, 0x00,
                                         0x00, 0x00, 0xC3, 0x31, 0xC0, 0xC3};
  uint8_t* jcc = page.Add(kJcc);

  // vzeroupper ; mov eax, 5 ; ret
  constexpr std::array<uint8_t, 9> kVex{0xC5, 0xF8, 0x77, 0xB8, 0x05, 0x00, 0x00, 0x00, 0xC3};
  uint8_t* vex = page.Add(kVex);

  // lea eax, [rcx + 1] ; ret -- 4 bytes, shorter than the 5-byte jump
  constexpr std::array<uint8_t, 4> kPlusOne{0x8D, 0x41, 0x01, 0xC3};
  // lea eax, [rcx + 2] ; ret
  constexpr std::array<uint8_t, 4> kPlusTwo{0x8D, 0x41, 0x02, 0xC3};
  uint8_t* crowded = page.Add(kPlusOne);
  uint8_t* neighbour = page.Add(kPlusTwo, true);
  uint8_t* padded = page.Add(kPlusOne);

  // mov eax, ecx ; add eax, 1 ; ret
  constexpr std::array<uint8_t, 6> kBusy{0x89, 0xC8, 0x83, 0xC0, 0x01, 0xC3};
  uint8_t* busy = page.Add(kBusy);
  uint8_t* published_target = page.Add(kBusy);
  uint8_t* interrupted = page.Add(kBusy);

  // sub rsp, 0x28 ; mov ecx, 1 ; spin: cmp byte [rip + flag], 0 ; je spin ; call interrupted ;
  // add rsp, 0x28 ; ret -- the test stops a thread in the spin and moves it into `interrupted`
  constexpr std::array<uint8_t, 28> kCaller{
      0x48, 0x83, 0xEC, 0x28, 0xB9, 0x01, 0x00, 0x00, 0x00, 0x80, 0x3D, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x74, 0xF7, 0xE8, 0x00, 0x00, 0x00, 0x00, 0x48, 0x83, 0xC4, 0x28, 0xC3};
  constexpr size_t kSpinAt = 9;  // the cmp, 7 bytes, and the je, 2
  constexpr size_t kSpinSize = 9;
  constexpr size_t kCallAt = 18;
  uint8_t* calls_interrupted = page.Add(kCaller);
  const std::span<uint8_t> caller_code(calls_interrupted, kCaller.size());
  PutDisp32(caller_code.subspan(kSpinAt, 7), page.Flag(0));
  PutRel32(caller_code.subspan(kCallAt).data(), 5, interrupted);
  uint8_t* slow = page.Add(kBusy);
  uint8_t* kept = page.Add(kBusy);
  uint8_t* reloaded = page.Add(kReturn42);

  // mov byte [rip + entered], 1 ; spin: cmp byte [rip + go], 0 ; je spin ; mov eax, 1 ; ret
  constexpr std::array<uint8_t, 22> kWaits{0xC6, 0x05, 0x00, 0x00, 0x00, 0x00, 0x01, 0x80,
                                           0x3D, 0x00, 0x00, 0x00, 0x00, 0x00, 0x74, 0xF7,
                                           0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3};
  uint8_t* waits = page.Add(kWaits);
  const std::span<uint8_t> waits_code(waits, kWaits.size());
  PutDisp32(waits_code.subspan(0, 7), page.Flag(1));
  PutDisp32(waits_code.subspan(7, 7), page.Flag(2));
  // call rcx ; add eax, 1 ; ret -- the call returns 2 bytes in, inside a hook's 5-byte jump
  constexpr std::array<uint8_t, 6> kCallFirst{0xFF, 0xD1, 0x83, 0xC0, 0x01, 0xC3};
  uint8_t* call_first = page.Add(kCallFirst);
  // sub rsp, 0x28 ; call rcx ; add rsp, 0x28 ; ret -- the call returns right after the jump
  constexpr std::array<uint8_t, 11> kCallLast{0x48, 0x83, 0xEC, 0x28, 0xFF, 0xD1,
                                              0x48, 0x83, 0xC4, 0x28, 0xC3};
  uint8_t* call_last = page.Add(kCallLast);

  page.Publish();

  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- hooks take code as void*
  auto* detour = reinterpret_cast<void*>(&DetourSeven);

  {  // a jmp stub: the trampoline's jmp still reaches the function
    auto hook = gml::host::Hook::Create(stub, detour, &unused_original);
    EXPECT(hook.has_value());
    if (hook) {
      EXPECT(AsFn(stub)(0) == 7);
      EXPECT(hook->Original<Fn>()(0) == 42);
    }
  }
  EXPECT(AsFn(stub)(0) == 42);

  {  // a rip-relative load: the trampoline still reads the same value
    auto hook = gml::host::Hook::Create(rip_load, detour, &unused_original);
    EXPECT(hook.has_value());
    if (hook) {
      EXPECT(AsFn(rip_load)(0) == 7);
      EXPECT(hook->Original<Fn>()(0) == 1234);
    }
  }

  {  // a short jcc in the patched bytes: both branches still go where they did
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- hooks take code as void*
    auto* const jcc_detour = reinterpret_cast<void*>(&DetourJcc);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- as mod.h passes it
    auto** const jcc_original = reinterpret_cast<void**>(&original_of_jcc);
    auto hook = gml::host::Hook::Create(jcc, jcc_detour, jcc_original);
    EXPECT(hook.has_value());
    if (hook) {
      EXPECT(original_of_jcc == hook->Original<Fn>());
      EXPECT(AsFn(jcc)(0) == 100);
      EXPECT(AsFn(jcc)(5) == 101);
    }
  }
  EXPECT(AsFn(jcc)(0) == 0 && AsFn(jcc)(5) == 1);

  {  // a VEX instruction first
    auto hook = gml::host::Hook::Create(vex, detour, &unused_original);
    EXPECT(hook.has_value());
    if (hook) {
      EXPECT(AsFn(vex)(0) == 7);
      EXPECT(hook->Original<Fn>()(0) == 5);
    }
  }

  {  // shorter than the jump, with a function right after: refused, and nothing written
    auto hook = gml::host::Hook::Create(crowded, detour, &unused_original);
    EXPECT(!hook.has_value());
    EXPECT(std::memcmp(crowded, kPlusOne.data(), kPlusOne.size()) == 0);
    const bool intact = std::memcmp(neighbour, kPlusTwo.data(), kPlusTwo.size()) == 0;
    EXPECT(intact);
    if (intact) EXPECT(AsFn(neighbour)(1) == 3);  // overwritten, it would crash
  }

  {  // shorter than the jump, with padding after it: allowed
    auto hook = gml::host::Hook::Create(padded, detour, &unused_original);
    EXPECT(hook.has_value());
    if (hook) {
      EXPECT(AsFn(padded)(1) == 7);
      EXPECT(hook->Original<Fn>()(1) == 2);
    }
  }
  EXPECT(AsFn(padded)(1) == 2);

  {  // hooked and unhooked as the host does it, while other threads call the function: every call
     // returns one or the other, and no call runs into a freed trampoline
    gml::host::HookSet hooks;
    std::atomic<bool> stop{false};
    std::atomic<int> wrong{0};
    std::vector<std::thread> callers;
    callers.reserve(4);
    for (int i = 0; i < 4; ++i) {
      callers.emplace_back([&] {
        volatile Fn call = AsFn(busy);
        while (!stop.load(std::memory_order_relaxed)) {
          const int result = call(1);
          if (result != 2 && result != 7) wrong.fetch_add(1);
        }
      });
    }

    for (int cycle = 0; cycle < 200; ++cycle) {
      const auto added = hooks.Add(busy, detour, &unused_original);
      EXPECT(added.has_value());
      if (!added) break;
      EXPECT(hooks.Remove(busy) == gml::host::HookSet::Removed::kRemoved);
    }

    EXPECT(hooks.Add(busy, detour, &unused_original)
               .has_value());  // installed when the mod is unloaded
    const auto cleared = hooks.Clear();
    stop = true;
    for (auto& caller : callers) caller.join();

    EXPECT(cleared.removed == 1);
    EXPECT(cleared.stuck.empty());
    EXPECT(hooks.Size() == 0);
    EXPECT(wrong.load() == 0);
    EXPECT(AsFn(busy)(1) == 2);
  }

  {  // a hook that can't be disabled (its code is gone) is reported as stuck, not as removed
    auto* lone = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    const std::span<uint8_t> code(lone, 4096);
    uint8_t* first = code.data();
    uint8_t* second = code.subspan(16).data();
    std::memcpy(first, kBusy.data(), kBusy.size());
    std::memcpy(second, kBusy.data(), kBusy.size());
    gml::host::HookSet hooks;
    EXPECT(hooks.Add(first, detour, &unused_original).has_value());
    EXPECT(hooks.Add(second, detour, &unused_original).has_value());
    VirtualFree(lone, 0, MEM_RELEASE);

    using Removed = gml::host::HookSet::Removed;
    EXPECT(hooks.Remove(first) == Removed::kStuck);
    EXPECT(hooks.Remove(first) == Removed::kNone);
    const auto cleared = hooks.Clear();
    EXPECT(cleared.removed == 0);
    EXPECT(cleared.stuck.size() == 1 && cleared.stuck.front() == second);
    EXPECT(hooks.Size() == 0);
  }

  {  // a call still in the old mod's detour, blocked for longer than any pause, while the mod is
     // reloaded (its hooks cleared, the new copy's installed) still runs the original code it
     // hooked
    // A freed trampoline only goes wrong once its memory is reused: safetyhook 0.8.0 keeps a trap
    // on a freed trampoline that sends a late call to the target, and drops it when the memory is
    // handed out again (forget_traps). Its global allocator keeps a freed block for reuse only
    // while another allocation keeps the allocator alive: here the game's hook, and the reloaded
    // copy's hook is the one that reuses the block.
    gml::host::HookSet game;
    EXPECT(game.Add(kept, detour, &unused_original).has_value());
    gml::host::HookSet hooks;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- hooks take code as void*
    auto* const slow_detour_address = reinterpret_cast<void*>(&DetourSlow);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- as mod.h passes it
    auto** const slow_original = reinterpret_cast<void**>(&slow_detour.original);
    const auto added = hooks.Add(slow, slow_detour_address, slow_original);
    EXPECT(added.has_value());
    if (added) {
      int result = 0;
      std::thread caller([&] { result = AsFn(slow)(1); });
      slow_detour.entered.acquire();
      const auto cleared = hooks.Clear();
      EXPECT(cleared.removed == 1);
      EXPECT(hooks.Add(reloaded, detour, &unused_original).has_value());  // the new copy's hook
      slow_detour.may_leave.release();
      caller.join();
      EXPECT(result == 102);
      EXPECT(AsFn(slow)(1) == 2);
    }
  }

  {  // a thread that stopped between two of the instructions the jump overwrites (preempted there,
     // so it fetches nothing while the hook is written) runs the rest of the original code when it
     // goes on, and the call returns what the function computes: 1 + 1
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- the bytes are a function
    auto* const procedure = reinterpret_cast<int (*)()>(calls_interrupted);
    int result = 0;
    std::thread thread([&] { result = procedure(); });
    auto* const handle = static_cast<HANDLE>(thread.native_handle());
    const auto* const spin = caller_code.subspan(kSpinAt, kSpinSize).data();
    alignas(16) CONTEXT context{};
    bool stopped = false;
    for (const ULONGLONG give_up = GetTickCount64() + 10000; GetTickCount64() < give_up;) {
      if (SuspendThread(handle) == static_cast<DWORD>(-1)) break;
      context.ContextFlags = CONTEXT_FULL;
      if (GetThreadContext(handle, &context) == FALSE) break;
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- Rip is an address
      const auto rip = reinterpret_cast<uintptr_t>(spin);
      stopped = context.Rip >= rip && context.Rip < rip + kSpinSize;
      if (stopped) break;
      ResumeThread(handle);
      SwitchToThread();
    }
    EXPECT(stopped);
    if (stopped) {
      // As if it had made the call and run `mov eax, ecx`: the return address pushed, eax = 1,
      // and the next instruction `add eax, 1`, 2 bytes in.
      const uint8_t* back = caller_code.subspan(kCallAt + 5).data();
      context.Rsp -= sizeof back;
      // NOLINTNEXTLINE(performance-no-int-to-ptr) -- Rsp is the thread's stack
      std::memcpy(std::bit_cast<void*>(context.Rsp), static_cast<const void*>(&back), sizeof back);
      context.Rax = 1;
      const uint8_t* add = std::span(interrupted, kBusy.size()).subspan(2).data();
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- Rip is an address
      context.Rip = reinterpret_cast<uintptr_t>(add);
      EXPECT(SetThreadContext(handle, &context) != FALSE);

      gml::host::HookSet hooks;
      EXPECT(hooks.Add(interrupted, detour, &unused_original).has_value());
      ResumeThread(handle);
      thread.join();
      EXPECT(result == 2);
      EXPECT(AsFn(interrupted)(1) == 7);
      const auto cleared = hooks.Clear();
      EXPECT(cleared.removed == 1);
    } else {
      std::atomic_ref(*page.Flag(0)).store(1);  // lets it out of the spin
      ResumeThread(handle);
      thread.join();
    }
  }

  {  // a call among the instructions the jump would overwrite, returning inside them: refused,
     // with nothing written, since a thread in the callee would return into the middle of the
     // jump; the thread waiting in the callee returns to the original code: 1 + 1
    using CallsFn = int (*)(const void*);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- the bytes are a function
    auto* const procedure = reinterpret_cast<CallsFn>(call_first);
    int result = 0;
    std::thread thread([&] { result = procedure(waits); });
    // Gives up after 10 s, which only a failure reaches.
    const ULONGLONG give_up = GetTickCount64() + 10000;
    while (std::atomic_ref(*page.Flag(1)).load() == 0 && GetTickCount64() < give_up) {
      std::this_thread::yield();
    }
    EXPECT(std::atomic_ref(*page.Flag(1)).load() == 1);

    gml::host::HookSet hooks;
    EXPECT(!hooks.Add(call_first, detour, &unused_original).has_value());
    EXPECT(std::memcmp(call_first, kCallFirst.data(), kCallFirst.size()) == 0);
    std::atomic_ref(*page.Flag(2)).store(1);  // lets it return
    thread.join();
    EXPECT(result == 2);
  }

  {  // a call that is the last instruction the jump overwrites returns after it: allowed
    auto hook = gml::host::Hook::Create(call_last, detour, &unused_original);
    EXPECT(hook.has_value());
    if (hook) EXPECT(AsFn(call_last)(0) == 7);
  }

  {  // a hook publishes the original before its jump can run: a thread calling the target the
     // whole time never finds the original null in the detour
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- hooks take code as void*
    auto* const published_detour = reinterpret_cast<void*>(&DetourPublished);
    for (int cycle = 0; cycle < 20; ++cycle) {
      std::atomic_ref(published.original).store(nullptr);
      published.calls = 0;
      std::atomic<bool> started{false};
      std::atomic<bool> stop{false};
      std::thread caller([&] {
        volatile Fn call = AsFn(published_target);
        while (!stop.load(std::memory_order_relaxed)) {
          call(1);
          started.store(true, std::memory_order_relaxed);
        }
      });
      // Each wait gives up after 10 s, which only a failure reaches.
      const ULONGLONG give_up = GetTickCount64() + 10000;
      while (!started.load() && GetTickCount64() < give_up) std::this_thread::yield();

      gml::host::HookSet hooks;
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- as mod.h passes it
      auto* const slot = reinterpret_cast<void**>(&published.original);
      const bool added = hooks.Add(published_target, published_detour, slot).has_value();
      EXPECT(added);
      while (added && published.calls.load() == 0 && GetTickCount64() < give_up) {
        std::this_thread::yield();
      }
      EXPECT(published.calls.load() != 0);
      stop = true;
      caller.join();
      const auto cleared = hooks.Clear();
      EXPECT(cleared.removed == 1);
    }
    EXPECT(published.null_calls.load() == 0);
  }

  std::println("{}", failures == 0 ? "hook test passed" : "hook test FAILED");
  return failures == 0 ? 0 : 1;
}

}  // namespace

int main() {
  try {
    return RunCases();
  } catch (const std::exception& e) {
    std::fputs("hook test FAILED: ", stderr);
    std::fputs(e.what(), stderr);
    std::fputc('\n', stderr);
    return 1;
  }
}
