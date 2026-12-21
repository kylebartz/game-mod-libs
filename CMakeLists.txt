cmake_minimum_required(VERSION 3.25)
project(mod-hot-reload VERSION 0.1.0 LANGUAGES C CXX)

# The contract mods build against: headers only, usable on any platform.
add_library(mhr_sdk INTERFACE)
add_library(mhr::sdk ALIAS mhr_sdk)
target_include_directories(mhr_sdk INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_compile_features(mhr_sdk INTERFACE cxx_std_17)

if(NOT WIN32)
  return()  # the host and examples are Windows DLLs: use the msvc or cross preset
endif()

option(MHR_BUILD_EXAMPLES "Build the fake game and sample mod" ${PROJECT_IS_TOP_LEVEL})

# MinHook, compiled into the host directly (its own CMake build would add install rules).
include(FetchContent)
FetchContent_Declare(minhook
  URL https://github.com/TsudaKageyu/minhook/archive/refs/tags/v1.3.4.tar.gz
  URL_HASH SHA256=1aebeae4ca898330c507860acc2fca2eb335fe446a3a2b8444c3bf8b2660a14e
  SOURCE_SUBDIR no-cmake)
FetchContent_MakeAvailable(minhook)
add_library(mhr_minhook STATIC
  ${minhook_SOURCE_DIR}/src/buffer.c
  ${minhook_SOURCE_DIR}/src/hook.c
  ${minhook_SOURCE_DIR}/src/trampoline.c
  ${minhook_SOURCE_DIR}/src/hde/hde64.c
  ${minhook_SOURCE_DIR}/src/hde/hde32.c)
target_include_directories(mhr_minhook PUBLIC ${minhook_SOURCE_DIR}/include)

set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# The host: a DLL any loader can put into a game.
add_library(mhr_host SHARED host/host.cpp)
add_library(mhr::host ALIAS mhr_host)
set_target_properties(mhr_host PROPERTIES OUTPUT_NAME mhr-host CXX_STANDARD 20)
target_link_libraries(mhr_host PRIVATE mhr_sdk mhr_minhook ws2_32)
target_compile_definitions(mhr_host PRIVATE
  WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE MHR_VERSION="${PROJECT_VERSION}")
target_compile_options(mhr_host PRIVATE /W4 /utf-8)

# mhr_install_host(DESTINATION <dir> [NAME <file>] MOD <path> [PORT <n>] [WATCH ON|OFF])
#   Installs the host as <dir>/<file> (default mhr-host.dll; mhr-host.asi for Ultimate ASI
#   Loader) with an mhr-host.ini that loads MOD (relative to <dir>).
function(mhr_install_host)
  cmake_parse_arguments(arg "" "DESTINATION;NAME;MOD;PORT;WATCH" "" ${ARGN})
  if(NOT arg_DESTINATION OR NOT arg_MOD)
    message(FATAL_ERROR "mhr_install_host needs DESTINATION and MOD")
  endif()
  if(NOT arg_NAME)
    set(arg_NAME mhr-host.dll)
  endif()
  if(NOT DEFINED arg_PORT)
    set(arg_PORT 27050)
  endif()
  if(NOT DEFINED arg_WATCH OR arg_WATCH)
    set(watch 1)
  else()
    set(watch 0)
  endif()
  set(ini "${CMAKE_CURRENT_BINARY_DIR}/mhr-host-${arg_NAME}.ini")
  file(WRITE "${ini}" "[mhr]\r\nmod = ${arg_MOD}\r\nport = ${arg_PORT}\r\nwatch = ${watch}\r\n")
  install(FILES $<TARGET_FILE:mhr::host> DESTINATION "${arg_DESTINATION}" RENAME "${arg_NAME}")
  install(FILES $<TARGET_PDB_FILE:mhr::host> DESTINATION "${arg_DESTINATION}" OPTIONAL)
  install(FILES "${ini}" DESTINATION "${arg_DESTINATION}" RENAME mhr-host.ini)
endfunction()

if(MHR_BUILD_EXAMPLES)
  add_executable(fake-game examples/fake-game/main.cpp)
  target_compile_options(fake-game PRIVATE /W4)

  foreach(bonus 1 2)
    set(target sample-mod-${bonus})
    add_library(${target} SHARED examples/sample-mod/mod.cpp)
    target_link_libraries(${target} PRIVATE mhr::sdk)
    target_compile_definitions(${target} PRIVATE WIN32_LEAN_AND_MEAN SAMPLE_BONUS=${bonus})
    target_compile_options(${target} PRIVATE /W4)
    set_target_properties(${target} PROPERTIES CXX_STANDARD 20)
  endforeach()

  # bin/: the fake game, the host set up to load sample-mod.dll, and both sample builds
  install(TARGETS fake-game sample-mod-1 sample-mod-2 RUNTIME DESTINATION bin)
  install(FILES $<TARGET_FILE:sample-mod-1> DESTINATION bin RENAME sample-mod.dll)
  mhr_install_host(DESTINATION bin MOD sample-mod.dll PORT 27050)
  install(FILES tests/reload-test.ps1 DESTINATION bin)
endif()
