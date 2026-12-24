// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

#include "gml/host/hooks.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <format>
#include <limits>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "safetyhook.hpp"  // NOLINT(build/include_subdir) -- the amalgamation, at its root

#include "Zydis.h"  // NOLINT(build/include_subdir) -- safetyhook's amalgamation, at its root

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

// Refuses a call among the instructions a jump overwrites that returns inside them, as a 2-byte
// `call rax` first would (#27). A thread in its callee when the jump is written has the return
// address on its stack, where moving instruction pointers (Patch) doesn't reach, and would return
// into the middle of the jump. safetyhook 0.8.0 copies such a call into the trampoline and moves
// only instruction pointers too. A call that ends with the overwritten bytes returns past the jump.
[[nodiscard]] std::expected<void, std::string> CheckCalls(std::span<const uint8_t> patch) {
  ZydisDecoder decoder{};
  if (!ZYAN_SUCCESS(ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64))) {
    return std::unexpected("the disassembler can't be set up");
  }

  ZydisDecodedInstruction instruction{};
  for (size_t at = 0; at < patch.size(); at += instruction.length) {
    const std::span<const uint8_t> rest = patch.subspan(at);
    if (!ZYAN_SUCCESS(ZydisDecoderDecodeInstruction(&decoder, nullptr, rest.data(), rest.size(),
                                                    &instruction))) {
      return std::unexpected(std::format("an instruction at {} can't be decoded",
                                         static_cast<const void*>(rest.data())));
    }
    if (instruction.meta.category == ZYDIS_CATEGORY_CALL && instruction.length < rest.size()) {
      return std::unexpected(
          std::format("a call at {} would return into the middle of the {}-byte patch (hook its "
                      "caller instead)",
                      static_cast<const void*>(rest.data()), patch.size()));
    }
  }
  return {};
}

// The jumps (Intel SDM vol. 2A, JMP): E9 rel32, from the end of its 5 bytes; and FF 25 with a
// rel32 of 0, which jumps to the 8-byte address right after its 6 bytes.
constexpr uint8_t kJmpRel32 = 0xE9;
constexpr size_t kJmpRel32Size = 5;
constexpr std::array<uint8_t, 6> kJmpRipIndirect{0xFF, 0x25, 0x00, 0x00, 0x00, 0x00};
constexpr size_t kAbsoluteJumpSize = kJmpRipIndirect.size() + sizeof(uint64_t);
// What fills the rest of the overwritten instructions: no thread can get there, and one that did
// would stop at once.
constexpr uint8_t kInt3 = 0xCC;

void PutAbsoluteJump(std::span<uint8_t> at, const void* to) {
  std::ranges::copy(kJmpRipIndirect, at.begin());
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- the jump holds the address
  const auto address = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(to));
  std::memcpy(at.subspan(kJmpRipIndirect.size()).data(), &address, sizeof address);
}

// `jmp rel32` to `to`, to be written over `over`, followed by int3 to its end; empty if `to` is out
// of reach.
std::vector<uint8_t> RelativeJump(std::span<const uint8_t> over, const void* to) {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- the jump spans two addresses
  const auto end = reinterpret_cast<uintptr_t>(over.data()) + kJmpRel32Size;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- the jump spans two addresses
  const auto distance = static_cast<int64_t>(reinterpret_cast<uintptr_t>(to) - end);
  if (distance < std::numeric_limits<int32_t>::min() ||
      distance > std::numeric_limits<int32_t>::max()) {
    return {};
  }

  std::vector<uint8_t> jump(over.size(), kInt3);
  jump.front() = kJmpRel32;
  const auto rel32 = static_cast<int32_t>(distance);
  std::memcpy(std::span(jump).subspan(1).data(), &rel32, sizeof rel32);
  return jump;
}

// ntdll's iterator over a process's threads: opens the one after `thread` (null: the first), or
// returns STATUS_NO_MORE_ENTRIES after the last. Undocumented, in ntdll since Windows Vista, and
// declared in phnt's ntpsapi.h. It is a system call, so it allocates nothing in the process, as a
// Toolhelp snapshot would. A thread can start during a walk; SuspendedThreads walks again until a
// walk finds none it hasn't seen, rather than count on where a new thread goes in the list.
using NtGetNextThreadFn = LONG(NTAPI*)(HANDLE process, HANDLE thread, ACCESS_MASK access,
                                       ULONG attributes, ULONG flags, HANDLE* next);
constexpr LONG kStatusNoMoreEntries = static_cast<LONG>(0x8000001A);

NtGetNextThreadFn LookUpNtGetNextThread() {
  auto* const found = GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtGetNextThread");
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- GetProcAddress gives a FARPROC
  return reinterpret_cast<NtGetNextThreadFn>(found);
}

// Called before any thread is suspended: a static's first initialization takes a lock.
NtGetNextThreadFn NtGetNextThread() {
  static NtGetNextThreadFn function = LookUpNtGetNextThread();
  return function;
}

// Held from suspending the threads to resuming them, so two threads writing hooks at once don't
// suspend each other. Never destroyed, like the host's globals.
std::mutex& WriteMutex() {
  static auto& mutex = *new std::mutex;
  return mutex;
}

}  // namespace

// Every other thread of the process, suspended by Suspend() until Resume() or the destructor. In
// between, the caller allocates nothing and takes no lock: a suspended thread may hold one (the
// heap's, the CRT's, the loader's), and this thread would wait for it forever. So the threads go
// in storage reserved beforehand, and Suspend() says when it is full instead of growing it.
class SuspendedThreads {
 public:
  enum class Outcome : uint8_t {
    kSuspended,
    kFull,    // more threads than the capacity: resume, and try again with more
    kFailed,  // a thread could not be listed, or one still running could not be suspended
  };

  struct Thread {
    HANDLE handle = nullptr;
    DWORD id = 0;
    bool suspended = false;  // not this thread, nor one that had exited
    DWORD64 moved_from = 0;  // where MoveThreads found it, if it moved it
  };

  explicit SuspendedThreads(size_t capacity) { threads_.reserve(capacity); }
  SuspendedThreads(const SuspendedThreads&) = delete;
  SuspendedThreads& operator=(const SuspendedThreads&) = delete;
  SuspendedThreads(SuspendedThreads&&) = delete;
  SuspendedThreads& operator=(SuspendedThreads&&) = delete;
  ~SuspendedThreads() { Resume(); }

  [[nodiscard]] Outcome Suspend(NtGetNextThreadFn next_thread);
  void Resume();
  [[nodiscard]] std::span<Thread> Threads() { return threads_; }
  [[nodiscard]] size_t Capacity() const { return threads_.capacity(); }

 private:
  // One walk of the process's threads, suspending each one not seen before.
  [[nodiscard]] Outcome Walk(NtGetNextThreadFn next_thread);
  [[nodiscard]] Outcome Add(HANDLE thread, DWORD id);
  [[nodiscard]] bool Seen(DWORD id) const;

  std::vector<Thread> threads_;
};

SuspendedThreads::Outcome SuspendedThreads::Suspend(NtGetNextThreadFn next_thread) {
  // Each walk that finds a new thread is followed by another: that thread may have started one
  // before it was suspended. Once every thread but this one is suspended, none can start.
  while (true) {
    const size_t before = threads_.size();
    if (const Outcome walked = Walk(next_thread); walked != Outcome::kSuspended) return walked;
    if (threads_.size() == before) return Outcome::kSuspended;
  }
}

SuspendedThreads::Outcome SuspendedThreads::Walk(NtGetNextThreadFn next_thread) {
  constexpr ACCESS_MASK kAccess = THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT |
                                  THREAD_QUERY_LIMITED_INFORMATION;
  HANDLE previous = nullptr;
  bool previous_kept = false;  // in threads_, closed by Resume()
  while (true) {
    HANDLE thread = nullptr;
    const LONG status = next_thread(GetCurrentProcess(), previous, kAccess, 0, 0, &thread);
    if (previous != nullptr && !previous_kept) CloseHandle(previous);
    if (status == kStatusNoMoreEntries) return Outcome::kSuspended;
    if (status < 0) return Outcome::kFailed;

    previous = thread;
    const DWORD id = GetThreadId(thread);
    previous_kept = !Seen(id);
    if (!previous_kept) continue;
    if (const Outcome added = Add(thread, id); added != Outcome::kSuspended) {
      if (added == Outcome::kFull) CloseHandle(thread);
      return added;
    }
  }
}

SuspendedThreads::Outcome SuspendedThreads::Add(HANDLE thread, DWORD id) {
  if (threads_.size() == threads_.capacity()) return Outcome::kFull;
  threads_.push_back({.handle = thread, .id = id});
  if (id == GetCurrentThreadId()) return Outcome::kSuspended;

  if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
    threads_.back().suspended = true;
    return Outcome::kSuspended;
  }
  DWORD exit_code = 0;
  const bool exited = GetExitCodeThread(thread, &exit_code) != FALSE && exit_code != STILL_ACTIVE;
  return exited ? Outcome::kSuspended : Outcome::kFailed;
}

bool SuspendedThreads::Seen(DWORD id) const {
  return std::ranges::any_of(threads_, [id](const Thread& thread) { return thread.id == id; });
}

void SuspendedThreads::Resume() {
  for (const Thread& thread : threads_) {
    if (thread.suspended) ResumeThread(thread.handle);
    CloseHandle(thread.handle);
  }
  threads_.clear();
}

enum class Written : uint8_t {
  kWritten,
  kThreadInside,  // a thread is stopped inside the bytes, where it can't be moved: try again
  kNoContext,     // a thread's instruction pointer could not be read or set: try again
  kNoThreads,     // the threads could not be suspended
  kNotWritable,
};

// The bytes a write replaces, and where a thread stopped inside them goes: the same instruction
// in the trampoline. Only a thread within `movable` bytes of the start can be moved: up to the
// first instruction safetyhook rewrote, the trampoline is the target's bytes as they were, so the
// same offset is the same instruction.
struct Patch {
  DWORD64 start = 0;
  size_t size = 0;
  DWORD64 trampoline = 0;
  size_t movable = 0;

  [[nodiscard]] bool Inside(DWORD64 rip) const { return rip > start && rip < start + size; }
};

namespace {

// SuspendThread only asks for the suspension; GetThreadContext returns once the thread has
// stopped, with its instruction pointer (The Old New Thing, "The SuspendThread function suspends
// a thread, but it does so asynchronously", 2015).
bool InstructionPointer(HANDLE thread, DWORD64& rip) {
  alignas(16) CONTEXT context{};
  context.ContextFlags = CONTEXT_CONTROL;
  if (GetThreadContext(thread, &context) == FALSE) return false;
  rip = context.Rip;
  return true;
}

bool SetInstructionPointer(HANDLE thread, DWORD64 rip) {
  alignas(16) CONTEXT context{};
  context.ContextFlags = CONTEXT_CONTROL;
  if (GetThreadContext(thread, &context) == FALSE) return false;
  context.Rip = rip;
  return SetThreadContext(thread, &context) != FALSE;
}

// Every suspended thread is outside the bytes or movable, checked before any is moved, so a write
// that doesn't happen has moved nobody.
Written CheckThreads(SuspendedThreads& threads, const Patch& patch) {
  for (const auto& thread : threads.Threads()) {
    if (!thread.suspended) continue;
    DWORD64 rip = 0;
    if (!InstructionPointer(thread.handle, rip)) return Written::kNoContext;
    if (patch.Inside(rip) && rip - patch.start > patch.movable) return Written::kThreadInside;
  }
  return Written::kWritten;
}

void UndoMoves(SuspendedThreads& threads) {
  for (auto& thread : threads.Threads()) {
    if (thread.moved_from == 0) continue;
    // Its context was just set, so it can be set back.
    SetInstructionPointer(thread.handle, thread.moved_from);
    thread.moved_from = 0;
  }
}

bool MoveThreads(SuspendedThreads& threads, const Patch& patch) {
  for (auto& thread : threads.Threads()) {
    DWORD64 rip = 0;
    if (!thread.suspended || !InstructionPointer(thread.handle, rip) || !patch.Inside(rip)) {
      continue;
    }
    if (!SetInstructionPointer(thread.handle, patch.trampoline + (rip - patch.start))) {
      UndoMoves(threads);
      return false;
    }
    thread.moved_from = rip;
  }
  return true;
}

// With every other thread suspended: moves each one stopped inside the bytes (Patch) and writes
// them. Allocates nothing (SuspendedThreads). A write that fails moves nobody, so no thread is
// left in a trampoline that a failed hook then frees.
Written MoveThreadsAndWrite(SuspendedThreads& threads, uint8_t* target,
                            std::span<const uint8_t> bytes, const Patch& patch) {
  if (const Written checked = CheckThreads(threads, patch); checked != Written::kWritten) {
    return checked;
  }
  DWORD protection = 0;
  if (VirtualProtect(target, bytes.size(), PAGE_EXECUTE_READWRITE, &protection) == FALSE) {
    return Written::kNotWritable;
  }
  Written written = Written::kNoContext;
  if (MoveThreads(threads, patch)) {
    // The kernel copies, so no instrumented store touches the code (or AddressSanitizer's
    // shadow of it) while threads are suspended.
    SIZE_T copied = 0;
    const bool wrote = WriteProcessMemory(GetCurrentProcess(), target, bytes.data(), bytes.size(),
                                          &copied) != FALSE &&
                       copied == bytes.size();
    if (!wrote) UndoMoves(threads);
    written = wrote ? Written::kWritten : Written::kNotWritable;
  }
  VirtualProtect(target, bytes.size(), protection, &protection);
  FlushInstructionCache(GetCurrentProcess(), target, bytes.size());
  return written;
}

// Writes `bytes` over `target` with every other thread suspended, so none runs them half
// written, and none stopped between two of the old instructions goes on in the middle of a new
// one (Patch). When a thread can't be moved, or its instruction pointer can't be read or set,
// the threads are let go to run on and the write is tried again.
std::expected<void, std::string> WriteSuspended(uint8_t* target, std::span<const uint8_t> bytes,
                                                const Patch& patch) {
  // Enough for a thread to leave a few instructions, unless it is held there (a debugger).
  constexpr int kAttempts = 100;
  NtGetNextThreadFn next_thread = NtGetNextThread();
  if (next_thread == nullptr) return std::unexpected("ntdll has no NtGetNextThread");

  const auto* const at = static_cast<const void*>(target);
  size_t capacity = 64;
  Written written = Written::kNoThreads;
  for (int attempt = 0; attempt < kAttempts;) {
    written = Written::kNoThreads;
    {
      std::scoped_lock const lock(WriteMutex());
      SuspendedThreads threads(capacity);
      switch (threads.Suspend(next_thread)) {
        case SuspendedThreads::Outcome::kSuspended:
          written = MoveThreadsAndWrite(threads, target, bytes, patch);
          break;
        case SuspendedThreads::Outcome::kFull:
          capacity = threads.Capacity() * 2;
          continue;
        case SuspendedThreads::Outcome::kFailed:
          break;
      }
    }
    switch (written) {
      case Written::kWritten:
        return {};
      case Written::kThreadInside:
      case Written::kNoContext:
        ++attempt;
        // Lets the threads run on, out of the bytes. Pacing between attempts, not a wait for an
        // event: the next attempt checks again.
        SwitchToThread();
        break;
      case Written::kNoThreads:
        return std::unexpected("the process's threads can't be suspended");
      case Written::kNotWritable:
        return std::unexpected(std::format("the code at {} can't be written", at));
    }
  }
  if (written == Written::kNoContext) {
    return std::unexpected("a thread's instruction pointer can't be read or set");
  }
  return std::unexpected(std::format("a thread stays stopped inside the code at {}", at));
}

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

std::expected<Hook, std::string> Hook::Create(void* target, void* detour, void** original) {
  // Disabled, so safetyhook writes nothing: it only builds the trampoline.
  auto relocated =
      safetyhook::InlineHook::create(target, detour, safetyhook::InlineHook::StartDisabled);
  if (!relocated) return std::unexpected(Describe(relocated.error()));

  uint8_t* const at = relocated->target();
  const size_t patched = relocated->original_bytes().size();
  if (!PatchFits(at, patched)) {
    return std::unexpected(std::format(
        "its {}-byte patch would overwrite code after the function's end (a function shorter "
        "than the jump)",
        patched));
  }
  if (auto calls = CheckCalls(std::span(at, patched)); !calls) {
    return std::unexpected(std::move(calls.error()));
  }

  // A 5-byte jump to an absolute jump near the target (the detour is usually too far for a
  // rel32), or, where there is no memory near it, the absolute jump at the target, as safetyhook
  // does when it can only place the trampoline far away (and then has moved 14 bytes for it).
  auto nearby = safetyhook::Allocator::global()->allocate_near({at}, kAbsoluteJumpSize);
  safetyhook::Allocation relay;
  std::vector<uint8_t> jump;
  if (nearby) jump = RelativeJump(std::span(at, patched), nearby->data());
  if (!jump.empty()) {
    relay = std::move(*nearby);
    PutAbsoluteJump(std::span(relay.data(), kAbsoluteJumpSize), detour);
  } else if (patched >= kAbsoluteJumpSize) {
    jump.assign(patched, kInt3);
    PutAbsoluteJump(jump, detour);
  } else {
    return std::unexpected("no memory near the target for the jump to the detour");
  }

  Hook hook(std::move(*relocated), std::move(relay), std::move(jump));
  // Published before the jump is written (mod_abi.h's hook): a call that reaches the detour may
  // call the original at once. No C++ atomic orders this plain store with the kernel's write of
  // the jump, so the order comes from the platform. The store comes first in program order, and
  // the compiler can't move it past WriteSuspended's calls, which could read it. x64 makes stores
  // visible in the order they were made (Intel SDM vol. 3A, "Memory Ordering in P6 and More
  // Recent Processor Families"). And every other thread is suspended while the jump is written,
  // and resumed only after.
  void* const before = *original;
  *original = hook.Original<void*>();
  if (auto enabled = hook.Enable(); !enabled) {
    *original = before;
    return std::unexpected(std::move(enabled.error()));
  }
  return hook;
}

Hook::Hook(safetyhook::InlineHook relocated, safetyhook::Allocation relay,
           std::vector<uint8_t> jump)
    : relocated_(std::move(relocated)), relay_(std::move(relay)), jump_(std::move(jump)) {}

Hook::Hook(Hook&& other) noexcept
    : relocated_(std::move(other.relocated_)),
      relay_(std::move(other.relay_)),
      jump_(std::move(other.jump_)),
      enabled_(std::exchange(other.enabled_, false)) {}

Hook& Hook::operator=(Hook&& other) noexcept {
  if (this != &other) {
    if (enabled_) {
      [[maybe_unused]] const auto disabled = Disable();
    }
    relocated_ = std::move(other.relocated_);
    relay_ = std::move(other.relay_);
    jump_ = std::move(other.jump_);
    enabled_ = std::exchange(other.enabled_, false);
  }
  return *this;
}

// A failure can't be reported here, and leaves the target jumping to a freed relay: the host
// never destroys a hook (HookSet keeps them all), so only the tests do.
Hook::~Hook() {
  if (enabled_) {
    [[maybe_unused]] const auto disabled = Disable();
  }
}

std::expected<void, std::string> Hook::Enable() {
  // How far the trampoline starts with the target's own bytes (Patch).
  const auto& original = relocated_.original_bytes();
  const std::span<uint8_t> trampoline(relocated_.trampoline().data(),
                                      relocated_.trampoline().size());
  const auto same = std::ranges::mismatch(original, trampoline);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- instruction pointers
  const Patch patch{.start = reinterpret_cast<DWORD64>(Target()),
                    .size = jump_.size(),
                    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- the same
                    .trampoline = reinterpret_cast<DWORD64>(trampoline.data()),
                    .movable = static_cast<size_t>(same.in1 - original.begin())};

  auto written = WriteSuspended(Target(), jump_, patch);
  if (written) enabled_ = true;
  return written;
}

std::expected<void, std::string> Hook::Disable() {
  if (!enabled_) return {};
  // No thread can be stopped inside the jump (Enable moved them out); one that were would be
  // waited for, not moved.
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- an instruction pointer
  const Patch patch{.start = reinterpret_cast<DWORD64>(Target()), .size = jump_.size()};
  auto written = WriteSuspended(Target(), relocated_.original_bytes(), patch);
  if (written) enabled_ = false;
  return written;
}

std::expected<void, std::string> HookSet::Add(void* target, void* detour, void** original) {
  std::scoped_lock const lock(mutex_);
  auto hook = Hook::Create(target, detour, original);
  if (!hook) return std::unexpected(std::move(hook.error()));
  installed_.push_back(std::move(*hook));
  return {};
}

HookSet::Removed HookSet::Remove(void* target) {
  std::scoped_lock const lock(mutex_);
  auto it = std::ranges::find(installed_, static_cast<uint8_t*>(target), &Hook::Target);
  if (it == installed_.end()) return Removed::kNone;

  const bool disabled = it->Disable().has_value();
  removed_.push_back(std::move(*it));
  installed_.erase(it);
  return disabled ? Removed::kRemoved : Removed::kStuck;
}

size_t HookSet::Size() const {
  std::scoped_lock const lock(mutex_);
  return installed_.size();
}

HookSet::Cleared HookSet::Clear() {
  std::scoped_lock const lock(mutex_);
  Cleared cleared;
  for (auto& hook : installed_) {
    if (hook.Disable()) {
      ++cleared.removed;
    } else {
      cleared.stuck.push_back(hook.Target());
    }
    removed_.push_back(std::move(hook));
  }
  installed_.clear();
  return cleared;
}

}  // namespace gml::host
