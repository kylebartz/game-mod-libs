# The contract mods build against: headers only, usable on any platform.
add_library(gml_mod INTERFACE)
add_library(gml::mod ALIAS gml_mod)
target_include_directories(gml_mod INTERFACE $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_compile_features(gml_mod INTERFACE cxx_std_17)

# mod.hpp's std::format-style logging (GML_MOD_FORMAT), on every platform.
if(GML_BUILD_EXAMPLES)
  add_executable(gml-mod-log-format-test tests/log_format_test.cpp)
  target_link_libraries(gml-mod-log-format-test PRIVATE gml_mod gml_options)
  add_test(NAME gml-mod-log-format-test COMMAND gml-mod-log-format-test)
endif()

if(NOT WIN32)
  return() # the host and examples are Windows DLLs: use the msvc or cross preset
endif()

# MinHook, compiled into the host directly (its own CMake build would add install rules).
include(FetchContent)
FetchContent_Declare(
  minhook
  URL https://github.com/TsudaKageyu/minhook/archive/refs/tags/v1.3.4.tar.gz
  URL_HASH SHA256=1aebeae4ca898330c507860acc2fca2eb335fe446a3a2b8444c3bf8b2660a14e
  SOURCE_SUBDIR no-cmake
)
FetchContent_MakeAvailable(minhook)
add_library(
  gml_minhook
  STATIC
  ${minhook_SOURCE_DIR}/src/buffer.c
  ${minhook_SOURCE_DIR}/src/hook.c
  ${minhook_SOURCE_DIR}/src/trampoline.c
  ${minhook_SOURCE_DIR}/src/hde/hde64.c
  ${minhook_SOURCE_DIR}/src/hde/hde32.c
)
target_include_directories(gml_minhook SYSTEM PUBLIC ${minhook_SOURCE_DIR}/include)
gml_third_party(gml_minhook)

set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# The host: a DLL any loader can put into a game.
add_library(gml_hot_reload_host SHARED host/host.cpp)
add_library(gml::hot-reload-host ALIAS gml_hot_reload_host)
set_target_properties(gml_hot_reload_host PROPERTIES OUTPUT_NAME hot-reload-host)
target_link_libraries(gml_hot_reload_host PRIVATE gml_mod gml_minhook ws2_32 gml_options)
target_compile_definitions(
  gml_hot_reload_host
  PRIVATE WIN32_LEAN_AND_MEAN UNICODE _UNICODE GML_VERSION="${game-mod-libs_VERSION}"
)

# gml_install_hot_reload_host(DESTINATION <dir> [NAME <file>] MOD <path> [PORT <n>] [WATCH ON|OFF])
#   Installs the host as <dir>/<file> (default hot-reload-host.dll; hot-reload-host.asi for
#   Ultimate ASI Loader) with a hot-reload-host.ini that loads MOD (relative to <dir>). Commands
#   on 127.0.0.1 are off unless PORT is given. The host is a development tool: never install it
#   in a release build.
function(gml_install_hot_reload_host)
  cmake_parse_arguments(arg "" "DESTINATION;NAME;MOD;PORT;WATCH" "" ${ARGN})
  if(NOT arg_DESTINATION OR NOT arg_MOD)
    message(FATAL_ERROR "gml_install_hot_reload_host needs DESTINATION and MOD")
  endif()
  if(NOT arg_NAME)
    set(arg_NAME hot-reload-host.dll)
  endif()
  if(NOT DEFINED arg_PORT)
    set(arg_PORT 0)
  endif()
  if(NOT DEFINED arg_WATCH OR arg_WATCH)
    set(watch 1)
  else()
    set(watch 0)
  endif()
  set(ini "${CMAKE_CURRENT_BINARY_DIR}/hot-reload-host-${arg_NAME}.ini")
  file(
    WRITE "${ini}"
    "[hot-reload]\r\nmod = ${arg_MOD}\r\nport = ${arg_PORT}\r\nwatch = ${watch}\r\n"
  )
  install(
    FILES $<TARGET_FILE:gml::hot-reload-host>
    DESTINATION "${arg_DESTINATION}"
    RENAME "${arg_NAME}"
  )
  install(FILES $<TARGET_PDB_FILE:gml::hot-reload-host> DESTINATION "${arg_DESTINATION}" OPTIONAL)
  install(FILES "${ini}" DESTINATION "${arg_DESTINATION}" RENAME hot-reload-host.ini)
endfunction()

if(GML_BUILD_EXAMPLES)
  add_executable(fake-game examples/fake-game/main.cpp)
  target_link_libraries(fake-game PRIVATE gml_options)

  foreach(bonus 1 2)
    set(target sample-mod-${bonus})
    add_library(${target} SHARED examples/sample-mod/mod.cpp)
    target_link_libraries(${target} PRIVATE gml::mod gml_options)
    target_compile_definitions(${target} PRIVATE WIN32_LEAN_AND_MEAN SAMPLE_BONUS=${bonus})
  endforeach()

  # bin/: the fake game, the host set up to load sample-mod.dll, and both sample builds
  install(TARGETS fake-game sample-mod-1 sample-mod-2 RUNTIME DESTINATION bin)
  install(FILES $<TARGET_FILE:sample-mod-1> DESTINATION bin RENAME sample-mod.dll)
  gml_install_hot_reload_host(DESTINATION bin MOD sample-mod.dll PORT 27050)
  install(FILES tests/reload-test.ps1 DESTINATION bin)
endif()
