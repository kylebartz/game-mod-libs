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
#include <climits>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <safetyhook.hpp>

#include "gml/mod.h"
#include "hooks.hpp"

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

}  // namespace gml::host

namespace {

using gml::host::Block;
using gml::host::Config;

HMODULE self;
fs::path self_dir;
Config config;

// --- log: a file next to the host, and the recent lines for the `log` command ---

std::mutex log_mutex;
FILE* log_file;
std::deque<std::string> recent;
constexpr size_t kRecentMax = 1000;

void log_line(const char* level, const char* source, const char* message) {
  SYSTEMTIME t;
  GetLocalTime(&t);
  char line[1400];
  std::snprintf(line, sizeof line, "%02u:%02u:%02u.%03u %-5s %-4s %s", t.wHour, t.wMinute,
                t.wSecond, t.wMilliseconds, level, source, message);
  std::scoped_lock const lock(log_mutex);
  if (log_file != nullptr) {
    std::fputs(line, log_file);
    std::fputc('\n', log_file);
    std::fflush(log_file);
  }
  recent.emplace_back(line);
  if (recent.size() > kRecentMax) recent.pop_front();
}

void logf(const char* level, const char* format, ...) {
  char message[1200];
  va_list args;  // NOLINT(cppcoreguidelines-init-variables) -- va_start initialises it
  va_start(args, format);
  std::vsnprintf(message, sizeof message, format, args);
  va_end(args);
  log_line(level, "host", message);
}

const char* level_name(gml_mod_log_level level) {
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
std::string narrow(const fs::path& path) {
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

std::mutex state_mutex;
std::map<std::string, Block> blocks;

std::mutex hook_mutex;
std::vector<safetyhook::InlineHook> hooks;  // installed by the loaded mod

void host_log(void* /*unused*/, gml_mod_log_level level, const char* message) {
  log_line(level_name(level), "mod", (message != nullptr) ? message : "");
}

int host_hook(void* /*unused*/, void* target, void* detour, void** original) {
  if (target == nullptr || detour == nullptr || original == nullptr) return -1;
  std::scoped_lock const lock(hook_mutex);
  auto hook = gml::host::create_hook(target, detour);
  if (!hook) {
    logf("ERROR", "hook at %p failed: %s", target, hook.error().c_str());
    return -1;
  }
  *original = hook->original<void*>();
  hooks.push_back(std::move(*hook));
  return 0;
}

int host_unhook(void* /*unused*/, void* target) {
  std::scoped_lock const lock(hook_mutex);
  auto it =
      std::ranges::find(hooks, static_cast<std::uint8_t*>(target), &safetyhook::InlineHook::target);
  if (it == hooks.end()) return -1;
  hooks.erase(it);  // the hook's destructor puts the original bytes back
  return 0;
}

void* host_state(void* /*unused*/, const char* name, size_t size) {
  if (name == nullptr) return nullptr;
  std::scoped_lock const lock(state_mutex);
  if (auto it = blocks.find(name); it != blocks.end()) {
    return it->second.size == size ? it->second.data : nullptr;
  }
  // VirtualAlloc memory is zero-filled and lives as long as the process
  void* data =
      VirtualAlloc(nullptr, (size != 0U) ? size : 1, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
  if (data != nullptr) blocks.emplace(name, Block{.data = data, .size = size});
  return data;
}

void remove_all_hooks() {
  std::vector<safetyhook::InlineHook> removed;
  {
    std::scoped_lock const lock(hook_mutex);
    removed.swap(hooks);
  }
  if (removed.empty()) return;
  // Disabling restores the original bytes (safetyhook also moves any thread that is in the middle
  // of them). Then give calls already inside a trampoline time to leave it before freeing it.
  for (auto& hook : removed) {
    if (!hook.disable()) logf("ERROR", "unhooking %p failed", static_cast<void*>(hook.target()));
  }
  // NOLINTNEXTLINE(bugprone-unsafe-functions) -- pacing: the time calls need to leave a trampoline
  Sleep(100);
  const size_t count = removed.size();
  removed.clear();
  logf("INFO", "removed the mod's %zu hook(s)", count);
}

// --- the mod's command handler (set from init, or from any of the mod's threads) ---

std::mutex command_mutex;
gml_mod_command_fn command_handler;
void* command_user;

void host_set_command_handler(void* /*unused*/, gml_mod_command_fn handler, void* user) {
  std::scoped_lock const lock(command_mutex);
  command_handler = handler;
  command_user = (handler != nullptr) ? user : nullptr;
}

void forget_command_handler() { host_set_command_handler(nullptr, nullptr, nullptr); }

// --- the mod ---

std::recursive_mutex mod_mutex;  // load, unload and reload run one at a time
HMODULE mod_module;
gml_mod_shutdown_fn mod_shutdown;
bool mod_loaded;
unsigned generation;  // successful loads so far
unsigned attempts;    // load attempts so far (each gets its own copy folder)
std::string last_error;
FILETIME attempted_write_time;  // the mod file version last loaded (or tried)
gml_mod_host current_host;

// SEH wrappers: a crash in the mod's init or shutdown is reported instead of taking the game
// down. (No C++ objects with destructors may live in a function with __try.)
int call_init(gml_mod_init_fn init, const gml_mod_host* host, DWORD* exception) {
  __try {
    return init(host);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    *exception = GetExceptionCode();
    return INT_MIN;
  }
}

int call_command(gml_mod_command_fn handler, void* user, const char* line, gml_mod_reply_fn reply,
                 void* reply_ctx, DWORD* exception) {
  __try {
    return handler(user, line, reply, reply_ctx);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    *exception = GetExceptionCode();
    return INT_MIN;
  }
}

bool call_shutdown(gml_mod_shutdown_fn shutdown, DWORD* exception) {
  __try {
    shutdown();
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    *exception = GetExceptionCode();
    return false;
  }
}

bool fail(const char* format, ...) {
  char message[1200];
  va_list args;  // NOLINT(cppcoreguidelines-init-variables) -- va_start initialises it
  va_start(args, format);
  std::vsnprintf(message, sizeof message, format, args);
  va_end(args);
  last_error = message;
  log_line("ERROR", "host", message);
  return false;
}

bool file_write_time(const fs::path& path, FILETIME* time, ULONGLONG* size = nullptr) {
  WIN32_FILE_ATTRIBUTE_DATA data;
  if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data) == 0) return false;
  *time = data.ftLastWriteTime;
  if (size != nullptr) *size = (ULONGLONG(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
  return true;
}

bool load() {
  std::scoped_lock const lock(mod_mutex);
  if (mod_loaded) return true;
  if (config.mod.empty()) return fail("no mod configured (mod = ... in hot-reload-host.ini)");
  if (!file_write_time(config.mod, &attempted_write_time)) {
    return fail("no mod at %s", narrow(config.mod).c_str());
  }

  // Load a copy, so the build can overwrite the original while this one is in use. Each attempt
  // gets its own folder, keeping the file name (and the PDB beside it) intact for debuggers.
  std::error_code ec;
  fs::path const dir = fs::temp_directory_path(ec) / "gml-hot-reload" /
                       std::to_string(GetCurrentProcessId()) / std::to_string(attempts++);
  fs::create_directories(dir, ec);
  fs::path const copy = dir / config.mod.filename();
  if (!fs::copy_file(config.mod, copy, fs::copy_options::overwrite_existing, ec)) {
    return fail("copying the mod to %s failed: %s", narrow(copy).c_str(), ec.message().c_str());
  }
  fs::path const pdb = fs::path(config.mod).replace_extension(".pdb");
  if (fs::exists(pdb, ec)) {
    fs::copy_file(pdb, dir / pdb.filename(), fs::copy_options::overwrite_existing, ec);
  }

  HMODULE module = LoadLibraryW(copy.c_str());
  if (module == nullptr)
    return fail("loading %s failed (error %lu)", narrow(copy).c_str(), GetLastError());
  // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast) -- exports have mod.h's types
  auto init = reinterpret_cast<gml_mod_init_fn>(GetProcAddress(module, GML_MOD_INIT_NAME));
  auto shutdown =
      reinterpret_cast<gml_mod_shutdown_fn>(GetProcAddress(module, GML_MOD_SHUTDOWN_NAME));
  // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
  if ((init == nullptr) || (shutdown == nullptr)) {
    FreeLibrary(module);  // none of its code has run yet
    return fail("%s does not export %s and %s", narrow(config.mod.filename()).c_str(),
                GML_MOD_INIT_NAME, GML_MOD_SHUTDOWN_NAME);
  }

  current_host =
      gml_mod_host{GML_MOD_ABI_VERSION, generation,  nullptr,    host_log,
                   host_hook,           host_unhook, host_state, host_set_command_handler};
  DWORD exception = 0;
  int const result = call_init(init, &current_host, &exception);
  if ((exception != 0U) || result != 0) {
    remove_all_hooks();  // the module stays mapped: hooks or threads may have run its code
    forget_command_handler();
    if (exception != 0U)
      return fail("the mod crashed in %s (exception 0x%08lx)", GML_MOD_INIT_NAME, exception);
    return fail("the mod's %s returned %d", GML_MOD_INIT_NAME, result);
  }

  mod_module = module;
  mod_shutdown = shutdown;
  mod_loaded = true;
  last_error.clear();
  logf("INFO", "loaded %s (generation %u)", narrow(config.mod.filename()).c_str(), generation);
  ++generation;
  return true;
}

void unload() {
  std::scoped_lock const lock(mod_mutex);
  if (!mod_loaded) return;
  DWORD exception = 0;
  if (!call_shutdown(mod_shutdown, &exception)) {
    logf("ERROR", "the mod crashed in %s (exception 0x%08lx)", GML_MOD_SHUTDOWN_NAME, exception);
  }
  remove_all_hooks();
  forget_command_handler();
  // The module is deliberately not freed (see the top of this file).
  mod_module = nullptr;
  mod_shutdown = nullptr;
  mod_loaded = false;
  logf("INFO", "unloaded the mod");
}

bool reload() {
  std::scoped_lock const lock(mod_mutex);
  unload();
  return load();
}

// --- watching the mod file ---

DWORD WINAPI watch_thread(LPVOID /*unused*/) {
  FILETIME candidate{};
  ULONGLONG candidate_size = 0;
  DWORD candidate_since = 0;
  for (;;) {
    // NOLINTNEXTLINE(bugprone-unsafe-functions) -- pacing: the watcher polls the mod file
    Sleep(250);
    FILETIME time;
    ULONGLONG size = 0;
    if (!file_write_time(config.mod, &time, &size)) continue;  // mid-deploy, or removed
    FILETIME attempted;
    {
      std::scoped_lock const lock(mod_mutex);
      attempted = attempted_write_time;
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
    logf("INFO", "the mod file changed: reloading");
    reload();
  }
}

// --- commands on 127.0.0.1:port, one per connection: send a line, read the reply ---

std::string json_string(const std::string& s) {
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
          char escaped[8];
          std::snprintf(escaped, sizeof escaped, "\\u%04x", c);
          out += escaped;
        } else {
          out += c;
        }
    }
  }
  return out + "\"";
}

void append_reply(void* reply, const char* text) {
  if (text != nullptr) static_cast<std::string*>(reply)->append(text);
}

constexpr const char* kHostCommands = "status, reload, load, unload, log [lines]";

// A command the host doesn't know goes to the mod's handler, under mod_mutex: never while the
// mod is being loaded, unloaded or reloaded, and one at a time.
std::string run_mod_command(const std::string& line) {
  std::scoped_lock const lock(mod_mutex);
  gml_mod_command_fn handler = nullptr;
  void* user = nullptr;
  {
    std::scoped_lock const handler_lock(command_mutex);
    handler = mod_loaded ? command_handler : nullptr;
    user = command_user;
  }
  if (handler == nullptr) {
    return std::string("error: unknown command; host commands: ") + kHostCommands +
           (mod_loaded ? "; the mod takes none" : "; no mod loaded") + "\n";
  }
  std::string reply;
  DWORD exception = 0;
  int const result = call_command(handler, user, line.c_str(), append_reply, &reply, &exception);
  if (exception != 0U) {
    logf("ERROR", "the mod crashed handling the command \"%s\" (exception 0x%08lx)", line.c_str(),
         exception);
    char error[96];
    std::snprintf(error, sizeof error, "error: the mod crashed (exception 0x%08lx)\n", exception);
    return error;
  }
  if (result != 0) {
    return std::string("error: unknown command; host commands: ") + kHostCommands +
           "; the mod doesn't know it either\n";
  }
  if (reply.empty() || reply.back() != '\n') reply += '\n';
  return reply;
}

std::string run_command(const std::string& line) {
  std::string const command = line.substr(0, line.find(' '));
  std::string const argument =
      line.find(' ') == std::string::npos ? "" : line.substr(line.find(' ') + 1);

  if (command == "status") {
    std::scoped_lock const lock(mod_mutex);
    size_t hook_count = 0;
    {
      std::scoped_lock const hooks_lock(hook_mutex);
      hook_count = hooks.size();
    }
    bool commands = false;
    {
      std::scoped_lock const handler_lock(command_mutex);
      commands = command_handler != nullptr;
    }
    char numbers[192];
    std::snprintf(numbers, sizeof numbers,
                  "\"loaded\":%s,\"generation\":%u,\"hooks\":%zu,\"commands\":%s,\"pid\":%lu,"
                  "\"abi\":%d",
                  mod_loaded ? "true" : "false", mod_loaded ? generation - 1 : generation,
                  hook_count, commands ? "true" : "false", GetCurrentProcessId(),
                  GML_MOD_ABI_VERSION);
    return "{\"mod\":" + json_string(narrow(config.mod)) + "," + numbers +
           ",\"lastError\":" + json_string(last_error) + "}\n";
  }
  if (command == "reload" || command == "load") {
    bool const ok = command == "reload" ? reload() : load();
    std::scoped_lock const lock(mod_mutex);
    return ok ? "ok: generation " + std::to_string(generation - 1) + "\n"
              : "error: " + last_error + "\n";
  }
  if (command == "unload") {
    unload();
    return "ok\n";
  }
  if (command == "log") {
    size_t count = 50;
    if (!argument.empty()) count = std::strtoul(argument.c_str(), nullptr, 10);
    std::scoped_lock const lock(log_mutex);
    std::string out;
    size_t const start = recent.size() > count ? recent.size() - count : 0;
    for (size_t i = start; i < recent.size(); ++i) out += recent[i] + "\n";
    return out;
  }
  return run_mod_command(line);
}

void serve(SOCKET client) {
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
  std::string const reply = run_command(line);
  for (size_t sent = 0; sent < reply.size();) {
    int const n = send(client, &reply[sent], static_cast<int>(reply.size() - sent), 0);
    if (n <= 0) break;
    sent += static_cast<size_t>(n);
  }
}

DWORD WINAPI server_thread(LPVOID /*unused*/) {
  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return logf("ERROR", "WSAStartup failed"), 0;
  SOCKET const listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  BOOL exclusive = TRUE;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- Winsock takes options as char*
  setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive),
             sizeof exclusive);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<u_short>(config.port));
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- the sockets API's address type
  if (bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0 ||
      listen(listener, 4) != 0) {
    logf("ERROR", "cannot listen on 127.0.0.1:%d (error %d)", config.port, WSAGetLastError());
    closesocket(listener);
    return 0;
  }
  logf("INFO", "commands on 127.0.0.1:%d", config.port);
  for (;;) {
    SOCKET const client = accept(listener, nullptr, nullptr);
    // NOLINTNEXTLINE(modernize-use-integer-sign-comparison) -- INVALID_SOCKET is (SOCKET)~0
    if (client == INVALID_SOCKET) continue;
    serve(client);
    closesocket(client);
  }
}

// --- startup ---

void read_config() {
  fs::path const ini = self_dir / "hot-reload-host.ini";
  std::array<wchar_t, MAX_PATH> value{};
  GetPrivateProfileStringW(L"hot-reload", L"mod", L"", value.data(), MAX_PATH, ini.c_str());
  if (value[0] != L'\0') config.mod = (self_dir / value.data()).lexically_normal();
  config.port =
      static_cast<int>(GetPrivateProfileIntW(L"hot-reload", L"port", config.port, ini.c_str()));
  config.watch = GetPrivateProfileIntW(L"hot-reload", L"watch", 1, ini.c_str()) != 0;
  std::error_code ec;
  if (!fs::exists(ini, ec)) logf("WARN", "no %s: using defaults", narrow(ini).c_str());
}

DWORD WINAPI startup_thread(LPVOID /*unused*/) {
  std::array<wchar_t, MAX_PATH> path{};
  DWORD const n = GetModuleFileNameW(self, path.data(), MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return 0;
  fs::path const self_path(path.data());
  self_dir = self_path.parent_path();
  log_file = _wfsopen((self_dir / self_path.stem()).concat(L".log").c_str(), L"w", _SH_DENYWR);

  logf("INFO", "hot-reload host " GML_VERSION " in pid %lu", GetCurrentProcessId());
  read_config();
  load();
  // Both threads run until the process exits: nothing unloads the host.
  // NOLINTBEGIN(bugprone-unsafe-functions) -- the host's threads live as long as the process
  if (config.port != 0) CloseHandle(CreateThread(nullptr, 0, server_thread, nullptr, 0, nullptr));
  if (config.watch) CloseHandle(CreateThread(nullptr, 0, watch_thread, nullptr, 0, nullptr));
  // NOLINTEND(bugprone-unsafe-functions)
  return 0;
}

}  // namespace

// NOLINTNEXTLINE(misc-use-internal-linkage,readability-identifier-naming) -- the loader's entry
BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID /*unused*/) {
  if (reason == DLL_PROCESS_ATTACH) {
    self = module;
    DisableThreadLibraryCalls(module);
    // nothing else may happen under the loader lock: the work runs on its own thread
    // NOLINTNEXTLINE(bugprone-unsafe-functions) -- lives as long as the process, like its threads
    if (HANDLE thread = CreateThread(nullptr, 0, startup_thread, nullptr, 0, nullptr))
      CloseHandle(thread);
  }
  return TRUE;
}
