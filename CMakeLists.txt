cmake_minimum_required(VERSION 3.25)
project(game-mod-libs VERSION 0.1.0 LANGUAGES C CXX)

# Each library is optional, so a game project only builds (and downloads dependencies for) what
# it uses. Turn off what you don't need before FetchContent_MakeAvailable(game-mod-libs).
option(GML_HOT_RELOAD "Build hot-reload: reload a mod DLL inside a running game" ON)
option(GML_ARCHIPELAGO "Build archipelago: an Archipelago multiworld client core" ON)
option(GML_BUILD_EXAMPLES "Build the examples and test programs" ${PROJECT_IS_TOP_LEVEL})

if(PROJECT_IS_TOP_LEVEL)
  enable_testing()
endif()

if(GML_HOT_RELOAD)
  add_subdirectory(hot-reload)
endif()
if(GML_ARCHIPELAGO)
  add_subdirectory(archipelago)
endif()
