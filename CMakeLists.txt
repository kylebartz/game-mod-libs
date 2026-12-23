cmake_minimum_required(VERSION 3.25)
project(game-mod-libs VERSION 0.2.0 LANGUAGES C CXX)

if(PROJECT_IS_TOP_LEVEL AND CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
  message(FATAL_ERROR "Build in a folder of its own: cmake --preset <name> (README, \"Building\")")
endif()

# Each library is optional, so a game project only builds (and downloads dependencies for) what
# it uses. Turn off what you don't need before FetchContent_MakeAvailable(game-mod-libs).
option(GML_HOT_RELOAD "Build hot-reload: reload a mod DLL inside a running game" ON)
option(GML_ARCHIPELAGO "Build archipelago: an Archipelago multiworld client core" ON)
option(GML_BUILD_EXAMPLES "Build the examples and test programs" ${PROJECT_IS_TOP_LEVEL})

if(PROJECT_IS_TOP_LEVEL)
  enable_testing()
endif()

# Sanitizers and coverage for this repository's own builds (the native, native-tsan,
# native-coverage and msvc-asan presets): a list of -fsanitize= values (address, undefined,
# thread), or address alone with MSVC.
set(GML_SANITIZE "" CACHE STRING "Sanitizers for everything built here, e.g. address;undefined")
option(GML_COVERAGE "gcc coverage for everything built here (the native-coverage preset)" OFF)

# CMake 4.5 discourages directory-wide options (CMD_NON_TARGET_DIRECTIVE, an error in the strict
# presets). The reproducibility options below are directory-wide on purpose, so that the
# dependencies compiled into our targets get them too; our own options are on targets
# (gml_options). The setting applies to this directory and below.
if(CMAKE_VERSION VERSION_GREATER_EQUAL 4.5)
  cmake_diagnostic(SET CMD_NON_TARGET_DIRECTIVE IGNORE)
endif()

# Reproducible Windows builds: the same commit gives the same bytes in any build folder.
# - /Brepro: no timestamps in objects; the link derives the PE timestamp and PDB GUID from a hash
#   of the output (lld-link: of the PDB). /PDBALTPATH records only the PDB's file name instead of
#   its absolute path; debuggers find it next to the DLL. clang-cl sets MSVC too.
# - clang-cl: keep the build's absolute paths out of the debug info, since lld-link hashes it.
#   lld-link needs an absolute base for relative paths; /pdbsourcepath gives a fixed one.
# Types in anonymous namespaces (lambdas in their functions too) still differ by folder: clang-cl
# names them after a hash of the source file's absolute path. Code that must be reproducible keeps
# its types in named namespaces (see hot-reload/host/host.cpp). The examples and tests don't.
if(MSVC)
  add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:/Brepro>)
  add_link_options(/Brepro "/PDBALTPATH:%_PDB%")
  if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    add_compile_options(
      "$<$<COMPILE_LANGUAGE:C,CXX>:/clang:-ffile-prefix-map=${CMAKE_SOURCE_DIR}=.;/clang:-ffile-prefix-map=${CMAKE_BINARY_DIR}=build;/clang:-fdebug-compilation-dir=.>"
      # only where there is debug info: elsewhere clang warns that it's unused
      "$<$<AND:$<COMPILE_LANGUAGE:C,CXX>,$<CONFIG:Debug,RelWithDebInfo>>:/clang:-gno-codeview-command-line>"
    )
    add_link_options("/pdbsourcepath:C:/src")
  endif()
endif()

include(cmake/options.cmake)

if(GML_HOT_RELOAD)
  add_subdirectory(hot-reload)
endif()
if(GML_ARCHIPELAGO)
  add_subdirectory(archipelago)
endif()
