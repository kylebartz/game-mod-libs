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
// mod: hooks (removed by the host on unload), and state blocks (kept across reloads). Old copies
// of the mod are never unmapped, because a game thread may still be running their code.

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <MinHook.h>

#include <climits>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <share.h>
#include <string>
#include <vector>

#include "gml/mod.h"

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
constexpr size_t recent_max = 1000;

void log_line(const char* level, const char* source, const char* message) {
  SYSTEMTIME t;
  GetLocalTime(&t);
  char line[1400];
  std::snprintf(line, sizeof line, "%02u:%02u:%02u.%03u %-5s %-4s %s", t.wHour, t.wMinute,
                t.wSecond, t.wMilliseconds, level, source, message);
  std::lock_guard lock(log_mutex);
  if (log_file) {
    std::fputs(line, log_file);
    std::fputc('\n', log_file);
    std::fflush(log_file);
  }
  recent.emplace_back(line);
  if (recent.size() > recent_max) recent.pop_front();
}

void logf(const char* level, const char* format, ...) {
  char message[1200];
  va_list args;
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
  int size = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0,
                                 nullptr, nullptr);
  std::string out(size > 0 ? size : 0, '\0');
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
std::vector<void*> hooks;  // targets hooked by the loaded mod

void host_log(void*, gml_mod_log_level level, const char* message) {
  log_line(level_name(level), "mod", message ? message : "");
}

int host_hook(void*, void* target, void* detour, void** original) {
  std::lock_guard lock(hook_mutex);
  MH_STATUS status = MH_CreateHook(target, detour, original);
  if (status == MH_OK) {
    status = MH_EnableHook(target);
    if (status != MH_OK) MH_RemoveHook(target);
  }
  if (status != MH_OK) {
    logf("ERROR", "hook at %p failed: %s", target, MH_StatusToString(status));
    return static_cast<int>(status);
  }
  hooks.push_back(target);
  return 0;
}

int host_unhook(void*, void* target) {
  std::lock_guard lock(hook_mutex);
  for (auto it = hooks.begin(); it != hooks.end(); ++it) {
    if (*it != target) continue;
    MH_DisableHook(target);
    MH_RemoveHook(target);
    hooks.erase(it);
    return 0;
  }
  return -1;
}

void* host_state(void*, const char* name, size_t size) {
  if (!name) return nullptr;
  std::lock_guard lock(state_mutex);
  if (auto it = blocks.find(name); it != blocks.end()) {
    return it->second.size == size ? it->second.data : nullptr;
  }
  // VirtualAlloc memory is zero-filled and lives as long as the process
  void* data = VirtualAlloc(nullptr, size ? size : 1, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
  if (data) blocks.emplace(name, Block{data, size});
  return data;
}

void remove_all_hooks() {
  std::vector<void*> targets;
  {
    std::lock_guard lock(hook_mutex);
    targets.swap(hooks);
  }
  if (targets.empty()) return;
  // Disabling restores the original bytes (MinHook also moves any thread that is in the middle
  // of them). Then give calls already inside a trampoline time to leave it before freeing it.
  for (void* target : targets) MH_DisableHook(target);
  Sleep(100);
  for (void* target : targets) MH_RemoveHook(target);
  logf("INFO", "removed the mod's %zu hook(s)", targets.size());
}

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
  va_list args;
  va_start(args, format);
  std::vsnprintf(message, sizeof message, format, args);
  va_end(args);
  last_error = message;
  log_line("ERROR", "host", message);
  return false;
}

bool file_write_time(const fs::path& path, FILETIME* time, ULONGLONG* size = nullptr) {
  WIN32_FILE_ATTRIBUTE_DATA data;
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return false;
  *time = data.ftLastWriteTime;
  if (size) *size = (ULONGLONG(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
  return true;
}

bool load() {
  std::lock_guard lock(mod_mutex);
  if (mod_loaded) return true;
  if (config.mod.empty()) return fail("no mod configured (mod = ... in hot-reload-host.ini)");
  if (!file_write_time(config.mod, &attempted_write_time)) {
    return fail("no mod at %s", narrow(config.mod).c_str());
  }

  // Load a copy, so the build can overwrite the original while this one is in use. Each attempt
  // gets its own folder, keeping the file name (and the PDB beside it) intact for debuggers.
  std::error_code ec;
  fs::path dir = fs::temp_directory_path(ec) / "gml-hot-reload" /
                 std::to_string(GetCurrentProcessId()) / std::to_string(attempts++);
  fs::create_directories(dir, ec);
  fs::path copy = dir / config.mod.filename();
  if (!fs::copy_file(config.mod, copy, fs::copy_options::overwrite_existing, ec)) {
    return fail("copying the mod to %s failed: %s", narrow(copy).c_str(), ec.message().c_str());
  }
  fs::path pdb = fs::path(config.mod).replace_extension(".pdb");
  if (fs::exists(pdb, ec)) {
    fs::copy_file(pdb, dir / pdb.filename(), fs::copy_options::overwrite_existing, ec);
  }

  HMODULE module = LoadLibraryW(copy.c_str());
  if (!module) return fail("loading %s failed (error %lu)", narrow(copy).c_str(), GetLastError());
  auto init = reinterpret_cast<gml_mod_init_fn>(GetProcAddress(module, GML_MOD_INIT_NAME));
  auto shutdown =
      reinterpret_cast<gml_mod_shutdown_fn>(GetProcAddress(module, GML_MOD_SHUTDOWN_NAME));
  if (!init || !shutdown) {
    FreeLibrary(module);  // none of its code has run yet
    return fail("%s does not export %s and %s", narrow(config.mod.filename()).c_str(),
                GML_MOD_INIT_NAME, GML_MOD_SHUTDOWN_NAME);
  }

  current_host = gml_mod_host{GML_MOD_ABI_VERSION, generation,  nullptr,   host_log,
                              host_hook,           host_unhook, host_state};
  DWORD exception = 0;
  int result = call_init(init, &current_host, &exception);
  if (exception || result != 0) {
    remove_all_hooks();  // the module stays mapped: hooks or threads may have run its code
    if (exception)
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
  std::lock_guard lock(mod_mutex);
  if (!mod_loaded) return;
  DWORD exception = 0;
  if (!call_shutdown(mod_shutdown, &exception)) {
    logf("ERROR", "the mod crashed in %s (exception 0x%08lx)", GML_MOD_SHUTDOWN_NAME, exception);
  }
  remove_all_hooks();
  // The module is deliberately not freed (see the top of this file).
  mod_module = nullptr;
  mod_shutdown = nullptr;
  mod_loaded = false;
  logf("INFO", "unloaded the mod");
}

bool reload() {
  std::lock_guard lock(mod_mutex);
  unload();
  return load();
}

// --- watching the mod file ---

DWORD WINAPI watch_thread(LPVOID) {
  FILETIME candidate{};
  ULONGLONG candidate_size = 0;
  DWORD candidate_since = 0;
  for (;;) {
    Sleep(250);
    FILETIME time;
    ULONGLONG size;
    if (!file_write_time(config.mod, &time, &size)) continue;  // mid-deploy, or removed
    FILETIME attempted;
    {
      std::lock_guard lock(mod_mutex);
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
  for (char c : s) {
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

std::string run_command(const std::string& line) {
  std::string command = line.substr(0, line.find(' '));
  std::string argument = line.find(' ') == std::string::npos ? "" : line.substr(line.find(' ') + 1);

  if (command == "status") {
    std::lock_guard lock(mod_mutex);
    size_t hook_count;
    {
      std::lock_guard hooks_lock(hook_mutex);
      hook_count = hooks.size();
    }
    char numbers[160];
    std::snprintf(numbers, sizeof numbers,
                  "\"loaded\":%s,\"generation\":%u,\"hooks\":%zu,\"pid\":%lu,\"abi\":%d",
                  mod_loaded ? "true" : "false", mod_loaded ? generation - 1 : generation,
                  hook_count, GetCurrentProcessId(), GML_MOD_ABI_VERSION);
    return "{\"mod\":" + json_string(narrow(config.mod)) + "," + numbers +
           ",\"lastError\":" + json_string(last_error) + "}\n";
  }
  if (command == "reload" || command == "load") {
    bool ok = command == "reload" ? reload() : load();
    std::lock_guard lock(mod_mutex);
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
    std::lock_guard lock(log_mutex);
    std::string out;
    size_t start = recent.size() > count ? recent.size() - count : 0;
    for (size_t i = start; i < recent.size(); ++i) out += recent[i] + "\n";
    return out;
  }
  return "error: unknown command; commands: status, reload, load, unload, log [lines]\n";
}

void serve(SOCKET client) {
  DWORD timeout = 5000;
  setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout),
             sizeof timeout);
  std::string line;
  char buffer[256];
  while (line.find('\n') == std::string::npos && line.size() < 1024) {
    int n = recv(client, buffer, sizeof buffer, 0);
    if (n <= 0) break;
    line.append(buffer, n);
  }
  line = line.substr(0, line.find('\n'));
  while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
  std::string reply = run_command(line);
  for (size_t sent = 0; sent < reply.size();) {
    int n = send(client, reply.data() + sent, static_cast<int>(reply.size() - sent), 0);
    if (n <= 0) break;
    sent += n;
  }
}

DWORD WINAPI server_thread(LPVOID) {
  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return logf("ERROR", "WSAStartup failed"), 0;
  SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  BOOL exclusive = TRUE;
  setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive),
             sizeof exclusive);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<u_short>(config.port));
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0 ||
      listen(listener, 4) != 0) {
    logf("ERROR", "cannot listen on 127.0.0.1:%d (error %d)", config.port, WSAGetLastError());
    closesocket(listener);
    return 0;
  }
  logf("INFO", "commands on 127.0.0.1:%d", config.port);
  for (;;) {
    SOCKET client = accept(listener, nullptr, nullptr);
    if (client == INVALID_SOCKET) continue;
    serve(client);
    closesocket(client);
  }
}

// --- startup ---

void read_config() {
  fs::path ini = self_dir / "hot-reload-host.ini";
  wchar_t value[MAX_PATH];
  GetPrivateProfileStringW(L"hot-reload", L"mod", L"", value, MAX_PATH, ini.c_str());
  if (*value) config.mod = (self_dir / value).lexically_normal();
  config.port =
      static_cast<int>(GetPrivateProfileIntW(L"hot-reload", L"port", config.port, ini.c_str()));
  config.watch = GetPrivateProfileIntW(L"hot-reload", L"watch", 1, ini.c_str()) != 0;
  if (!fs::exists(ini)) logf("WARN", "no %s: using defaults", narrow(ini).c_str());
}

DWORD WINAPI start(LPVOID) {
  wchar_t path[MAX_PATH];
  DWORD n = GetModuleFileNameW(self, path, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return 0;
  fs::path self_path(path);
  self_dir = self_path.parent_path();
  log_file = _wfsopen((self_dir / self_path.stem()).concat(L".log").c_str(), L"w", _SH_DENYWR);

  logf("INFO", "hot-reload host " GML_VERSION " in pid %lu", GetCurrentProcessId());
  read_config();
  if (MH_Initialize() != MH_OK) return logf("ERROR", "MinHook failed to initialize"), 0;
  load();
  if (config.port) CloseHandle(CreateThread(nullptr, 0, server_thread, nullptr, 0, nullptr));
  if (config.watch) CloseHandle(CreateThread(nullptr, 0, watch_thread, nullptr, 0, nullptr));
  return 0;
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    self = module;
    DisableThreadLibraryCalls(module);
    // nothing else may happen under the loader lock: the work runs on its own thread
    if (HANDLE thread = CreateThread(nullptr, 0, start, nullptr, 0, nullptr)) CloseHandle(thread);
  }
  return TRUE;
}
