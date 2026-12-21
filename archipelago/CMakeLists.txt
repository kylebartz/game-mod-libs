# Portable C++20: builds for Windows (msvc, cross presets) and natively (native preset), where
# the tests run. The MSVC runtime follows the including project's CMAKE_MSVC_RUNTIME_LIBRARY.

function(apc_warnings target)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W4 /utf-8)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra)
  endif()
endfunction()

# --- the core: check log, save binding, item ledger (no dependencies) ---
add_library(apc_core STATIC src/check_log.cpp src/items.cpp)
add_library(gml::archipelago-core ALIAS apc_core)
target_include_directories(apc_core PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_compile_features(apc_core PUBLIC cxx_std_20)
apc_warnings(apc_core)

if(GML_BUILD_EXAMPLES)
  add_executable(apc-unit-tests tests/check_log_test.cpp tests/items_test.cpp tests/main.cpp)
  target_link_libraries(apc-unit-tests PRIVATE apc_core)
  apc_warnings(apc-unit-tests)
  add_test(NAME apc-unit-tests COMMAND apc-unit-tests)
  install(TARGETS apc-unit-tests RUNTIME DESTINATION bin)
endif()
