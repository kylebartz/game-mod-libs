// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

// hot-reload-host.dll: loaded into a game (by any DLL loader), it loads one mod DLL and reloads it
// while the game runs: when the mod file changes, or on a command sent to a localhost port.
//
// Configured by hot-reload-host.ini next to this DLL:
//   [hot-reload]
//   mod   = mod.dll   ; the mod, relative to this DLL's folder
//   port  = 27050     ; command port on 127.0.0.1 (missing or 0: off)
//   watch = 1         ; reload when the mod file changes
//
// Reloading is safe because the host, not the mod, owns everything that outlives a call into the
// mod: hooks (removed by the host on unload), state blocks (kept across reloads) and the mod's
// command handler (forgotten on unload). Old copies of the mod are never unmapped, because a game
// thread may still be running their code.
//
// Commands the host doesn't know itself go to the mod's command handler, if it set one.

#include <winsock2.h>
#include <windows.h>
#include <share.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "gml/host/hooks.h"
#include "gml/mod_abi.h"

namespace fs = std::filesystem;

// The host's types are in a named namespace, so the host is the same in any build folder (see
// the top-level CMakeLists.txt). clang-cl names a type in an anonymous namespace after the source
// file's path as CMake passes it, which is absolute; that name goes into the PDB, from which
// lld-link derives the DLL's PDB GUID and timestamp, and into RTTI. Lambdas inside functions of
// the anonymous namespace are such types too. Variables and plain functions are fine there; add
// new types here.
namespace gml::host {

struct Config {
  fs::path mod;
  int port = 0;  // off unless the ini turns it on
  bool watch = true;
};

struct Block {
  void* data;
  size_t size;
};

// Everything the host keeps. It lives as long as the process, and the host's threads may still
// run while the process exits, so Global() makes it with new and never destroys it (Google's
// guide, "Static and Global Variables").
struct Globals {
  // Set by DllMain (self) and the startup thread (the rest), before it starts the other threads
  // or loads the mod; read-only after that.
  HMODULE self = nullptr;
  fs::path self_dir;
  Config config;

  // The log: a file next to the host, and the recent lines for the `log` command. Both under
  // log_mutex (the startup thread opens the file before anything logs).
  std::mutex log_mutex;
  FILE* log_file = nullptr;
  std::deque<std::string> recent;

  // What the host gives the mod: state blocks under state_mutex, and the hooks the loaded mod
  // installed (HookSet locks itself).
  std::mutex state_mutex;
  std::map<std::string, Block> blocks;
  HookSet hooks;

  // The mod's command handler (set from init, or from any of the mod's threads), under
  // command_mutex.
  std::mutex command_mutex;
  gml_mod_command_fn command_handler = nullptr;
  void* command_user = nullptr;

  // The mod, under mod_mutex: load, unload and reload run one at a time.
  std::recursive_mutex mod_mutex;
  HMODULE mod_module = nullptr;
  gml_mod_shutdown_fn mod_shutdown = nullptr;
  bool mod_loaded = false;
  unsigned generation = 0;  // successful loads so far
  unsigned attempts = 0;    // load attempts so far (each gets its own copy folder)
  std::string last_error;
  FILETIME attempted_write_time{};  // the mod file version last loaded (or tried)
  gml_mod_host current_host{};
};

}  // namespace gml::host

namespace {

using gml::host::Block;
using gml::host::Globals;
using gml::host::HookSet;

Globals& Global() {
  static auto& globals = *new Globals;
  return globals;
}

// --- log: a file next to the host, and the recent lines for the `log` command ---

constexpr size_t kRecentMax = 1000;
constexpr size_t kLineMax = 1400;  // a mod's line is cut here, so `recent` stays bounded

void LogLine(std::string_view level, std::string_view source, std::string_view message) {
  SYSTEMTIME t;
  GetLocalTime(&t);
  std::string line = std::format("{:02}:{:02}:{:02}.{:03} {:<5} {:<4} {}", t.wHour, t.wMinute,
                                 t.wSecond, t.wMilliseconds, level, source, message);
  if (line.size() > kLineMax) line.resize(kLineMax);

  std::scoped_lock const lock(Global().log_mutex);
  if (Global().log_file != nullptr) {
    std::fputs(line.c_str(), Global().log_file);
    std::fputc('\n', Global().log_file);
    std::fflush(Global().log_file);
  }

  Global().recent.push_back(std::move(line));
  if (Global().recent.size() > kRecentMax) Global().recent.pop_front();
}

template <class... Args>
void Logf(std::string_view level, std::format_string<Args...> format, Args&&... args) {
  LogLine(level, "host", std::format(format, std::forward<Args>(args)...));
}

const char* LevelName(gml_mod_log_level level) {
  switch (level) {
    case GML_MOD_LOG_DEBUG:
      return "DEBUG";
    case GML_MOD_LOG_INFO:
      return "INFO";
    case GML_MOD_LOG_WARN:
      return "WARN";
    default:
      return "ERROR";
  }
}

// a path as UTF-8, for logs and replies
std::string Narrow(const fs::path& path) {
  const std::wstring& wide = path.native();
  int const size = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                                       nullptr, 0, nullptr, nullptr);

  std::string out(size > 0 ? static_cast<size_t>(size) : 0, '\0');
  if (size > 0) {
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), size,
                        nullptr, nullptr);
  }
  return out;
}

// --- what the host gives the mod ---

void HostLog(void* /*unused*/, gml_mod_log_level level, const char* message) {
  LogLine(LevelName(level), "mod", (message != nullptr) ? message : "");
}

int HostHook(void* /*unused*/, void* target, void* detour, void** original) {
  if (target == nullptr || detour == nullptr || original == nullptr) return -1;

  // HookSet sets *original before the jump is written (mod_abi.h).
  auto added = Global().hooks.Add(target, detour, original);
  if (!added) {
    Logf("ERROR", "hook at {} failed: {}", target, added.error());
    return -1;
  }
  return 0;
}

int HostUnhook(void* /*unused*/, void* target) {
  switch (Global().hooks.Remove(target)) {
    case HookSet::Removed::kRemoved:
      return 0;
    case HookSet::Removed::kNone:
      return -1;
    case HookSet::Removed::kStuck:
      Logf("ERROR", "unhooking {} failed: it stays hooked", target);
      return -1;
  }
  return -1;
}

void* HostState(void* /*unused*/, const char* name, size_t size) {
  if (name == nullptr) return nullptr;

  std::scoped_lock const lock(Global().state_mutex);
  if (auto it = Global().blocks.find(name); it != Global().blocks.end()) {
    return it->second.size == size ? it->second.data : nullptr;
  }

  // VirtualAlloc memory is zero-filled and lives as long as the process
  void* data =
      VirtualAlloc(nullptr, (size != 0U) ? size : 1, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
  if (data != nullptr) Global().blocks.emplace(name, Block{.data = data, .size = size});
  return data;
}

void RemoveAllHooks() {
  const auto cleared = Global().hooks.Clear();
  for (const void* target : cleared.stuck) {
    Logf("ERROR", "unhooking {} failed: it stays hooked", target);
  }
  if (cleared.removed != 0) Logf("INFO", "removed the mod's {} hook(s)", cleared.removed);
}

// --- the mod's command handler (set from init, or from any of the mod's threads) ---

void HostSetCommandHandler(void* /*unused*/, gml_mod_command_fn handler, void* user) {
  std::scoped_lock const lock(Global().command_mutex);
  Global().command_handler = handler;
  Global().command_user = (handler != nullptr) ? user : nullptr;
}

void ForgetCommandHandler() { HostSetCommandHandler(nullptr, nullptr, nullptr); }

// --- the mod ---

// SEH wrappers: a crash in the mod's init or shutdown is reported instead of taking the game
// down. (No C++ objects with destructors may live in a function with __try.)
int CallInit(gml_mod_init_fn init, const gml_mod_host* host, DWORD* exception) {
  __try {
    return init(host);
  } __except (EXCEPTION_EXECUTE_HANDLER) {  // NOLINT(whitespace/parens) -- clang-format spaces it
    *exception = GetExceptionCode();
    return INT_MIN;
  }
}

int CallCommand(gml_mod_command_fn handler, void* user, const char* line, gml_mod_reply_fn reply,
                void* reply_ctx, DWORD* exception) {
  __try {
    return handler(user, line, reply, reply_ctx);
  } __except (EXCEPTION_EXECUTE_HANDLER) {  // NOLINT(whitespace/parens) -- clang-format spaces it
    *exception = GetExceptionCode();
    return INT_MIN;
  }
}

bool CallShutdown(gml_mod_shutdown_fn shutdown, DWORD* exception) {
  __try {
    shutdown();
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {  // NOLINT(whitespace/parens) -- clang-format spaces it
    *exception = GetExceptionCode();
    return false;
  }
}

template <class... Args>
bool Fail(std::format_string<Args...> format, Args&&... args) {
  Global().last_error = std::format(format, std::forward<Args>(args)...);
  LogLine("ERROR", "host", Global().last_error);
  return false;
}

bool FileWriteTime(const fs::path& path, FILETIME* time, ULONGLONG* size = nullptr) {
  WIN32_FILE_ATTRIBUTE_DATA data;
  if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data) == 0) return false;
  *time = data.ftLastWriteTime;
  if (size != nullptr) {
    *size = (static_cast<ULONGLONG>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
  }
  return true;
}

bool Load() {
  std::scoped_lock const lock(Global().mod_mutex);
  if (Global().mod_loaded) return true;
  if (Global().config.mod.empty()) {
    return Fail("no mod configured (mod = ... in hot-reload-host.ini)");
  }
  if (!FileWriteTime(Global().config.mod, &Global().attempted_write_time)) {
    return Fail("no mod at {}", Narrow(Global().config.mod));
  }

  // Load a copy, so the build can overwrite the original while this one is in use. Each attempt
  // gets its own folder, keeping the file name (and the PDB beside it) intact for debuggers.
  std::error_code ec;
  fs::path const dir = fs::temp_directory_path(ec) / "gml-hot-reload" /
                       std::to_string(GetCurrentProcessId()) / std::to_string(Global().attempts++);
  fs::create_directories(dir, ec);
  fs::path const copy = dir / Global().config.mod.filename();
  if (!fs::copy_file(Global().config.mod, copy, fs::copy_options::overwrite_existing, ec)) {
    return Fail("copying the mod to {} failed: {}", Narrow(copy), ec.message());
  }
  fs::path const pdb = fs::path(Global().config.mod).replace_extension(".pdb");
  if (fs::exists(pdb, ec)) {
    fs::copy_file(pdb, dir / pdb.filename(), fs::copy_options::overwrite_existing, ec);
  }

  HMODULE module = LoadLibraryW(copy.c_str());
  if (module == nullptr) return Fail("loading {} failed (error {})", Narrow(copy), GetLastError());
  // GetProcAddress gives a FARPROC; the exports have mod_abi.h's types.
  auto* const init_export = GetProcAddress(module, GML_MOD_INIT_NAME);
  auto* const shutdown_export = GetProcAddress(module, GML_MOD_SHUTDOWN_NAME);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- GetProcAddress gives a FARPROC
  auto init = reinterpret_cast<gml_mod_init_fn>(init_export);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- GetProcAddress gives a FARPROC
  auto shutdown = reinterpret_cast<gml_mod_shutdown_fn>(shutdown_export);
  if ((init == nullptr) || (shutdown == nullptr)) {
    FreeLibrary(module);  // none of its code has run yet
    return Fail("{} does not export {} and {}", Narrow(Global().config.mod.filename()),
                GML_MOD_INIT_NAME, GML_MOD_SHUTDOWN_NAME);
  }

  Global().current_host = gml_mod_host{
      GML_MOD_ABI_VERSION, Global().generation,  nullptr, HostLog, HostHook, HostUnhook,
      HostState,           HostSetCommandHandler};
  DWORD exception = 0;
  int const result = CallInit(init, &Global().current_host, &exception);
  if ((exception != 0U) || result != 0) {
    RemoveAllHooks();  // the module stays mapped: hooks or threads may have run its code
    ForgetCommandHandler();
    if (exception != 0U) {
      return Fail("the mod crashed in {} (exception {:#010x})", GML_MOD_INIT_NAME, exception);
    }
    return Fail("the mod's {} returned {}", GML_MOD_INIT_NAME, result);
  }

  Global().mod_module = module;
  Global().mod_shutdown = shutdown;
  Global().mod_loaded = true;
  Global().last_error.clear();
  Logf("INFO", "loaded {} (generation {})", Narrow(Global().config.mod.filename()),
       Global().generation);
  ++Global().generation;
  return true;
}

void Unload() {
  std::scoped_lock const lock(Global().mod_mutex);
  if (!Global().mod_loaded) return;

  DWORD exception = 0;
  if (!CallShutdown(Global().mod_shutdown, &exception)) {
    Logf("ERROR", "the mod crashed in {} (exception {:#010x})", GML_MOD_SHUTDOWN_NAME, exception);
  }

  RemoveAllHooks();
  ForgetCommandHandler();

  // The module is deliberately not freed (see the top of this file).
  Global().mod_module = nullptr;
  Global().mod_shutdown = nullptr;
  Global().mod_loaded = false;
  Logf("INFO", "unloaded the mod");
}

bool Reload() {
  std::scoped_lock const lock(Global().mod_mutex);
  Unload();
  return Load();
}

// --- watching the mod file ---

DWORD WINAPI WatchThread(LPVOID /*unused*/) {
  FILETIME candidate{};
  ULONGLONG candidate_size = 0;
  DWORD candidate_since = 0;

  for (;;) {
    // NOLINTNEXTLINE(bugprone-unsafe-functions) -- pacing: the watcher polls the mod file
    Sleep(250);

    FILETIME time;
    ULONGLONG size = 0;
    if (!FileWriteTime(Global().config.mod, &time, &size)) continue;  // mid-deploy, or removed

    FILETIME attempted;
    {
      std::scoped_lock const lock(Global().mod_mutex);
      attempted = Global().attempted_write_time;
    }
    if (CompareFileTime(&time, &attempted) == 0) continue;

    // a new version: wait until it has stopped changing, so a copy in progress isn't loaded
    if (CompareFileTime(&time, &candidate) != 0 || size != candidate_size) {
      candidate = time;
      candidate_size = size;
      candidate_since = GetTickCount();
      continue;
    }

    if (GetTickCount() - candidate_since < 750) continue;
    Logf("INFO", "the mod file changed: reloading");
    Reload();
  }
}

// --- commands on 127.0.0.1:port, one per connection: send a line, read the reply ---

std::string JsonString(const std::string& s) {
  std::string out = "\"";
  for (char const c : s) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          out += std::format("\\u{:04x}", static_cast<unsigned>(c));
        } else {
          out += c;
        }
    }
  }
  return out + "\"";
}

void AppendReply(void* reply, const char* text) {
  if (text != nullptr) static_cast<std::string*>(reply)->append(text);
}

constexpr const char* kHostCommands = "status, reload, load, unload, log [lines]";

// A command the host doesn't know goes to the mod's handler, under mod_mutex: never while the
// mod is being loaded, unloaded or reloaded, and one at a time.
std::string RunModCommand(const std::string& line) {
  std::scoped_lock const lock(Global().mod_mutex);
  gml_mod_command_fn handler = nullptr;
  void* user = nullptr;
  {
    std::scoped_lock const handler_lock(Global().command_mutex);
    handler = Global().mod_loaded ? Global().command_handler : nullptr;
    user = Global().command_user;
  }

  if (handler == nullptr) {
    return std::string("error: unknown command; host commands: ") + kHostCommands +
           (Global().mod_loaded ? "; the mod takes none" : "; no mod loaded") + "\n";
  }

  std::string reply;
  DWORD exception = 0;
  int const result = CallCommand(handler, user, line.c_str(), AppendReply, &reply, &exception);
  if (exception != 0U) {
    Logf("ERROR", "the mod crashed handling the command \"{}\" (exception {:#010x})", line,
         exception);
    return std::format("error: the mod crashed (exception {:#010x})\n", exception);
  }
  if (result != 0) {
    return std::string("error: unknown command; host commands: ") + kHostCommands +
           "; the mod doesn't know it either\n";
  }

  if (reply.empty() || reply.back() != '\n') reply += '\n';
  return reply;
}

std::string RunCommand(const std::string& line) {
  std::string const command = line.substr(0, line.find(' '));
  std::string const argument =
      line.find(' ') == std::string::npos ? "" : line.substr(line.find(' ') + 1);

  if (command == "status") {
    std::scoped_lock const lock(Global().mod_mutex);
    size_t const hook_count = Global().hooks.Size();
    bool commands = false;
    {
      std::scoped_lock const handler_lock(Global().command_mutex);
      commands = Global().command_handler != nullptr;
    }

    std::string const numbers = std::format(
        R"("loaded":{},"generation":{},"hooks":{},"commands":{},"pid":{},"abi":{})",
        Global().mod_loaded, Global().mod_loaded ? Global().generation - 1 : Global().generation,
        hook_count, commands, GetCurrentProcessId(), GML_MOD_ABI_VERSION);
    return "{\"mod\":" + JsonString(Narrow(Global().config.mod)) + "," + numbers +
           ",\"lastError\":" + JsonString(Global().last_error) + "}\n";
  }
  if (command == "reload" || command == "load") {
    bool const ok = command == "reload" ? Reload() : Load();
    std::scoped_lock const lock(Global().mod_mutex);
    return ok ? "ok: generation " + std::to_string(Global().generation - 1) + "\n"
              : "error: " + Global().last_error + "\n";
  }
  if (command == "unload") {
    Unload();
    return "ok\n";
  }
  if (command == "log") {
    size_t count = 50;
    std::from_chars(std::to_address(argument.begin()), std::to_address(argument.end()),
                    count);  // else 50

    std::scoped_lock const lock(Global().log_mutex);
    std::string out;
    size_t const start = Global().recent.size() > count ? Global().recent.size() - count : 0;
    for (size_t i = start; i < Global().recent.size(); ++i) out += Global().recent[i] + "\n";
    return out;
  }
  return RunModCommand(line);
}

void Serve(SOCKET client) {
  DWORD timeout = 5000;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- Winsock takes options as char*
  setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout),
             sizeof timeout);

  std::string line;
  std::array<char, 256> buffer{};
  while (line.find('\n') == std::string::npos && line.size() < 1024) {
    int const n = recv(client, buffer.data(), static_cast<int>(buffer.size()), 0);
    if (n <= 0) break;
    line.append(buffer.data(), static_cast<size_t>(n));
  }
  line = line.substr(0, line.find('\n'));
  while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();

  std::string const reply = RunCommand(line);
  for (size_t sent = 0; sent < reply.size();) {
    int const n = send(client, &reply[sent], static_cast<int>(reply.size() - sent), 0);
    if (n <= 0) break;
    sent += static_cast<size_t>(n);
  }
}

DWORD WINAPI ServerThread(LPVOID /*unused*/) {
  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return Logf("ERROR", "WSAStartup failed"), 0;

  SOCKET const listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  BOOL exclusive = TRUE;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- Winsock takes options as char*
  setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive),
             sizeof exclusive);

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<u_short>(Global().config.port));
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- the sockets API's address type
  if (bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0 ||
      listen(listener, 4) != 0) {
    Logf("ERROR", "cannot listen on 127.0.0.1:{} (error {})", Global().config.port,
         WSAGetLastError());
    closesocket(listener);
    return 0;
  }

  Logf("INFO", "commands on 127.0.0.1:{}", Global().config.port);
  for (;;) {
    SOCKET const client = accept(listener, nullptr, nullptr);
    // NOLINTNEXTLINE(modernize-use-integer-sign-comparison) -- INVALID_SOCKET is (SOCKET)~0
    if (client == INVALID_SOCKET) continue;
    Serve(client);
    closesocket(client);
  }
}

// --- startup ---

void ReadConfig() {
  fs::path const ini = Global().self_dir / "hot-reload-host.ini";
  std::array<wchar_t, MAX_PATH> value{};
  GetPrivateProfileStringW(L"hot-reload", L"mod", L"", value.data(), MAX_PATH, ini.c_str());
  if (value[0] != L'\0') {
    Global().config.mod = (Global().self_dir / value.data()).lexically_normal();
  }
  Global().config.port = static_cast<int>(
      GetPrivateProfileIntW(L"hot-reload", L"port", Global().config.port, ini.c_str()));
  Global().config.watch = GetPrivateProfileIntW(L"hot-reload", L"watch", 1, ini.c_str()) != 0;

  std::error_code ec;
  if (!fs::exists(ini, ec)) Logf("WARN", "no {}: using defaults", Narrow(ini));
}

DWORD WINAPI StartupThread(LPVOID /*unused*/) {
  std::array<wchar_t, MAX_PATH> path{};
  DWORD const n = GetModuleFileNameW(Global().self, path.data(), MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return 0;
  fs::path const self_path(path.data());
  Global().self_dir = self_path.parent_path();
  Global().log_file =
      _wfsopen((Global().self_dir / self_path.stem()).concat(L".log").c_str(), L"w", _SH_DENYWR);

  Logf("INFO", "hot-reload host " GML_VERSION " in pid {}", GetCurrentProcessId());
  ReadConfig();
  Load();

  // Both threads run until the process exits: nothing unloads the host.
  if (Global().config.port != 0) {
    // NOLINTNEXTLINE(bugprone-unsafe-functions) -- it runs as long as the process
    CloseHandle(CreateThread(nullptr, 0, ServerThread, nullptr, 0, nullptr));
  }
  if (Global().config.watch) {
    // NOLINTNEXTLINE(bugprone-unsafe-functions) -- it runs as long as the process
    CloseHandle(CreateThread(nullptr, 0, WatchThread, nullptr, 0, nullptr));
  }
  return 0;
}

}  // namespace

// NOLINTNEXTLINE(misc-use-internal-linkage,readability-identifier-naming) -- the loader's entry
BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID /*unused*/) {
  if (reason == DLL_PROCESS_ATTACH) {
    Global().self = module;
    DisableThreadLibraryCalls(module);
    // nothing else may happen under the loader lock: the work runs on its own thread
    // NOLINTNEXTLINE(bugprone-unsafe-functions) -- lives as long as the process, like its threads
    if (HANDLE thread = CreateThread(nullptr, 0, StartupThread, nullptr, 0, nullptr)) {
      CloseHandle(thread);
    }
  }
  return TRUE;
}
