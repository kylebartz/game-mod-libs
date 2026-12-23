# The contract mods build against: headers only, usable on any platform.
add_library(gml_mod INTERFACE)
add_library(gml::mod ALIAS gml_mod)
target_include_directories(gml_mod INTERFACE $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_compile_features(gml_mod INTERFACE cxx_std_20)

# mod.h's logging, on every platform.
if(GML_BUILD_EXAMPLES)
  add_executable(gml-mod-log-format-test tests/log_format_test.cc)
  target_link_libraries(gml-mod-log-format-test PRIVATE gml_mod gml_options)
  add_test(NAME gml-mod-log-format-test COMMAND gml-mod-log-format-test)
endif()

if(NOT WIN32)
  return() # the host and examples are Windows DLLs: use the msvc or cross preset
endif()

# The host and everything in it use the static runtime.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# safetyhook with Zydis, its disassembler: the release's amalgamation, compiled into the host
# directly (Zydis.h makes it a static build).
include(FetchContent)
FetchContent_Declare(
  safetyhook
  URL https://github.com/cursey/safetyhook/releases/download/v0.8.0/safetyhook-amalgamated-zydis.zip
  URL_HASH SHA256=b2389535b819c75cd06c185fabc924c19d95075c46ad4def887b0aa0e0010827
)
FetchContent_MakeAvailable(safetyhook)
add_library(
  gml_safetyhook
  STATIC
  ${safetyhook_SOURCE_DIR}/safetyhook.cpp
  ${safetyhook_SOURCE_DIR}/Zydis.c
)
target_include_directories(gml_safetyhook SYSTEM PUBLIC ${safetyhook_SOURCE_DIR})
target_compile_features(gml_safetyhook PUBLIC cxx_std_23)
gml_third_party(gml_safetyhook)

# The host: a DLL any loader can put into a game.
add_library(gml_hot_reload_host SHARED host/host.cc host/hooks.cc)
add_library(gml::hot-reload-host ALIAS gml_hot_reload_host)
set_target_properties(gml_hot_reload_host PROPERTIES OUTPUT_NAME hot-reload-host)
target_include_directories(gml_hot_reload_host PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/internal)
target_link_libraries(
  gml_hot_reload_host
  PRIVATE gml_mod gml_safetyhook ws2_32 gml_options gml_library_options
)
target_compile_definitions(
  gml_hot_reload_host
  PRIVATE WIN32_LEAN_AND_MEAN UNICODE _UNICODE GML_VERSION="${game-mod-libs_VERSION}"
)
# The host must build the same bytes in any folder (docs/ARCHITECTURE.md): checked on each build.
add_custom_command(
  TARGET gml_hot_reload_host
  POST_BUILD
  COMMAND
    ${CMAKE_COMMAND} -DFILE=$<TARGET_FILE:gml_hot_reload_host> -P
    ${game-mod-libs_SOURCE_DIR}/cmake/check-reproducible.cmake
  VERBATIM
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
  add_executable(fake-game examples/fake-game/main.cc)
  target_link_libraries(fake-game PRIVATE gml_options gml_library_options)

  add_executable(gml-hook-test tests/hook_test.cc host/hooks.cc)
  target_include_directories(gml-hook-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/internal)
  target_link_libraries(gml-hook-test PRIVATE gml_safetyhook gml_options)
  target_compile_definitions(gml-hook-test PRIVATE WIN32_LEAN_AND_MEAN)
  add_test(NAME gml-hook-test COMMAND gml-hook-test)

  foreach(bonus 1 2)
    set(target sample-mod-${bonus})
    add_library(${target} SHARED examples/sample-mod/sample_mod.cc)
    target_link_libraries(${target} PRIVATE gml::mod gml_options gml_library_options)
    target_compile_definitions(${target} PRIVATE WIN32_LEAN_AND_MEAN SAMPLE_BONUS=${bonus})
  endforeach()

  # bin/: the fake game, the host set up to load sample-mod.dll, and both sample builds
  install(TARGETS fake-game sample-mod-1 sample-mod-2 RUNTIME DESTINATION bin)
  install(FILES $<TARGET_FILE:sample-mod-1> DESTINATION bin RENAME sample-mod.dll)
  gml_install_hot_reload_host(DESTINATION bin MOD sample-mod.dll PORT 27050)
  install(FILES tests/reload-test.ps1 DESTINATION bin)
endif()
