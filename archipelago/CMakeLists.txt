# Portable C++20: builds for Windows (msvc, cross presets) and natively (native preset), where
# the tests run. Third-party code is fetched pinned and built into static libraries; nothing is
# installed. The MSVC runtime follows the including project's CMAKE_MSVC_RUNTIME_LIBRARY.
include(FetchContent)

# --- the core: check log, save binding, item ledger (no dependencies) ---
add_library(
  gml_archipelago_core
  STATIC
  src/check_log.cc
  src/item_list_cache.cc
  src/items.cc
  src/location_cache.cc
  src/text.cc
)
add_library(gml::archipelago-core ALIAS gml_archipelago_core)
# internal/: the headers the client's own sources share (text.h), out of consumers' reach.
target_include_directories(
  gml_archipelago_core
  PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/internal
)
target_compile_features(gml_archipelago_core PUBLIC cxx_std_20)
target_link_libraries(gml_archipelago_core PRIVATE gml_options gml_library_options)

# --- third-party code (see README.md for licenses) ---
# SOURCE_SUBDIR points at a folder that doesn't exist where we compile the sources ourselves,
# so their own CMake builds (and install rules) stay out.
FetchContent_Declare(
  gml_archipelago_zlib
  URL https://github.com/madler/zlib/releases/download/v1.4/zlib-1.4.tar.xz
  URL_HASH SHA256=4f11c512053d7bab8d9e9b89bde3575add3e4c50a383b42ef6cb837035fc5a7c
  SOURCE_SUBDIR no-cmake
)
FetchContent_Declare(
  gml_archipelago_mbedtls
  URL https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.8/mbedtls-3.6.8.tar.bz2
  URL_HASH SHA256=bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b
  SOURCE_SUBDIR no-cmake
)
FetchContent_Declare(
  gml_archipelago_ixwebsocket
  URL https://github.com/machinezone/IXWebSocket/archive/refs/tags/v13.0.0.tar.gz
  URL_HASH SHA256=39620f5b7f85f806e8189cffde9c3ffbb37f8374fccf57d3e5aaced929690ea3
  SOURCE_SUBDIR no-cmake
)
FetchContent_Declare(
  gml_archipelago_json
  URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz
  URL_HASH SHA256=42f6e95cad6ec532fd372391373363b62a14af6d771056dbfc86160e6dfff7aa
  SOURCE_SUBDIR no-cmake
)
FetchContent_Declare(
  gml_archipelago_apclientpp
  URL https://github.com/black-sliver/apclientpp/archive/refs/tags/v0.6.6.tar.gz
  URL_HASH SHA256=bf5390051c078c9ed43a2e135a315e589ca6e2427b4623a2ad391ae21b5ba1c0
  SOURCE_SUBDIR no-cmake
)

FetchContent_MakeAvailable(
  gml_archipelago_zlib
  gml_archipelago_mbedtls
  gml_archipelago_ixwebsocket
  gml_archipelago_json
  gml_archipelago_apclientpp
)

# zlib: just what permessage-deflate needs (no gz* file functions).
set(z ${gml_archipelago_zlib_SOURCE_DIR})
add_library(
  gml_archipelago_zlib
  STATIC
  ${z}/adler32.c
  ${z}/compress.c
  ${z}/crc32.c
  ${z}/deflate.c
  ${z}/infback.c
  ${z}/inffast.c
  ${z}/inflate.c
  ${z}/inftrees.c
  ${z}/trees.c
  ${z}/uncompr.c
  ${z}/zutil.c
)
target_include_directories(gml_archipelago_zlib SYSTEM PUBLIC ${z})
gml_third_party(gml_archipelago_zlib)

# Mbed TLS 3 (TLS for wss://), with its default configuration. The release archive carries its
# generated sources, so no Python or Perl is needed. Its sources are the archive's library/*.c: a
# glob over an archive pinned by hash is as fixed as a list, and needs no change on an update.
file(GLOB gml_archipelago_mbedtls_sources ${gml_archipelago_mbedtls_SOURCE_DIR}/library/*.c)
add_library(gml_archipelago_mbedtls STATIC ${gml_archipelago_mbedtls_sources})
target_include_directories(
  gml_archipelago_mbedtls
  SYSTEM
  PUBLIC ${gml_archipelago_mbedtls_SOURCE_DIR}/include
)
target_include_directories(
  gml_archipelago_mbedtls
  PRIVATE ${gml_archipelago_mbedtls_SOURCE_DIR}/library
)
if(WIN32)
  target_link_libraries(gml_archipelago_mbedtls PUBLIC bcrypt)
endif()
gml_third_party(gml_archipelago_mbedtls)

# IXWebSocket: the client half, with Mbed TLS and zlib.
set(ix ${gml_archipelago_ixwebsocket_SOURCE_DIR}/ixwebsocket)
add_library(
  gml_archipelago_ixwebsocket
  STATIC
  ${ix}/IXBench.cpp
  ${ix}/IXCancellationRequest.cpp
  ${ix}/IXConnectionState.cpp
  ${ix}/IXDNSLookup.cpp
  ${ix}/IXExponentialBackoff.cpp
  ${ix}/IXGetFreePort.cpp
  ${ix}/IXGzipCodec.cpp
  ${ix}/IXHttp.cpp
  ${ix}/IXHttpClient.cpp
  ${ix}/IXHttpServer.cpp
  ${ix}/IXNetSystem.cpp
  ${ix}/IXSelectInterrupt.cpp
  ${ix}/IXSelectInterruptFactory.cpp
  ${ix}/IXSelectInterruptPipe.cpp
  ${ix}/IXSelectInterruptEvent.cpp
  ${ix}/IXSetThreadName.cpp
  ${ix}/IXSocket.cpp
  ${ix}/IXSocketConnect.cpp
  ${ix}/IXSocketFactory.cpp
  ${ix}/IXSocketServer.cpp
  ${ix}/IXSocketTLSOptions.cpp
  ${ix}/IXSocks5.cpp
  ${ix}/IXStrCaseCompare.cpp
  ${ix}/IXUdpSocket.cpp
  ${ix}/IXUrlParser.cpp
  ${ix}/IXUuid.cpp
  ${ix}/IXUserAgent.cpp
  ${ix}/IXWebSocket.cpp
  ${ix}/IXWebSocketCloseConstants.cpp
  ${ix}/IXWebSocketHandshake.cpp
  ${ix}/IXWebSocketHttpHeaders.cpp
  ${ix}/IXWebSocketPerMessageDeflate.cpp
  ${ix}/IXWebSocketPerMessageDeflateCodec.cpp
  ${ix}/IXWebSocketPerMessageDeflateOptions.cpp
  ${ix}/IXWebSocketProxyServer.cpp
  ${ix}/IXWebSocketServer.cpp
  ${ix}/IXWebSocketTransport.cpp
  ${ix}/IXSocketMbedTLS.cpp
)
# What IXWebSocket's CMake generates from IXWebSocketCodecConfig.h.in
file(
  WRITE ${CMAKE_CURRENT_BINARY_DIR}/ix/ixwebsocket/IXWebSocketCodecConfig.h
  "#pragma once\n#define IXWEBSOCKET_CODEC_USE_ZLIB 1\n"
)
target_include_directories(
  gml_archipelago_ixwebsocket
  SYSTEM
  PUBLIC
    ${gml_archipelago_ixwebsocket_SOURCE_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}/ix
    ${CMAKE_CURRENT_BINARY_DIR}/ix/ixwebsocket
)
target_compile_definitions(
  gml_archipelago_ixwebsocket
  PUBLIC IXWEBSOCKET_USE_TLS IXWEBSOCKET_USE_MBED_TLS IXWEBSOCKET_USE_ZLIB
  PRIVATE IXWEBSOCKET_USE_MBED_TLS_MIN_VERSION_3
)
target_compile_features(gml_archipelago_ixwebsocket PUBLIC cxx_std_11)
target_link_libraries(
  gml_archipelago_ixwebsocket
  PUBLIC gml_archipelago_zlib
  PRIVATE gml_archipelago_mbedtls
)
if(WIN32)
  target_compile_definitions(gml_archipelago_ixwebsocket PRIVATE _CRT_SECURE_NO_WARNINGS)
  target_link_libraries(gml_archipelago_ixwebsocket PRIVATE ws2_32 shlwapi crypt32)
else()
  find_package(Threads REQUIRED)
  target_link_libraries(gml_archipelago_ixwebsocket PUBLIC Threads::Threads)
endif()
gml_third_party(gml_archipelago_ixwebsocket)

# --- the session: apclientpp over IXWebSocket, on its own I/O thread ---
add_library(gml_archipelago_session STATIC src/session.cc)
add_library(gml::archipelago-session ALIAS gml_archipelago_session)
# src/wswrap first: our wswrap.hpp replaces apclientpp's websocketpp-based one. (SYSTEM folders
# are searched after the others, so it stays first.)
target_include_directories(
  gml_archipelago_session
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/wswrap ${CMAKE_CURRENT_SOURCE_DIR}/internal
)
target_include_directories(
  gml_archipelago_session
  SYSTEM
  PRIVATE ${gml_archipelago_apclientpp_SOURCE_DIR} ${gml_archipelago_json_SOURCE_DIR}/include
)
target_link_libraries(
  gml_archipelago_session
  PUBLIC gml_archipelago_core
  PRIVATE gml_archipelago_ixwebsocket gml_options gml_library_options
)
if(WIN32)
  target_link_libraries(gml_archipelago_session PRIVATE shell32 ole32)
endif()

# --- the client: the session and the core, with the correctness rules between them ---
add_library(gml_archipelago_client STATIC src/client.cc)
add_library(gml::archipelago ALIAS gml_archipelago_client)
target_include_directories(gml_archipelago_client PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/internal)
target_include_directories(
  gml_archipelago_client
  SYSTEM
  PRIVATE ${gml_archipelago_json_SOURCE_DIR}/include
)
target_link_libraries(
  gml_archipelago_client
  PUBLIC gml_archipelago_session gml_archipelago_core
  PRIVATE gml_options gml_library_options
)

if(GML_BUILD_EXAMPLES)
  # doctest, one header: fetched only for the tests. Its implementation is in tests/main.cc.
  FetchContent_Declare(
    gml_archipelago_doctest
    URL https://github.com/doctest/doctest/releases/download/v2.5.3/doctest-v2.5.3.tar.gz
    URL_HASH SHA256=eb4a39729d091e43d4d593888bf4d145ee9a0f0e13f7404484b6f2fb60d5d50f
    SOURCE_SUBDIR no-cmake
  )
  FetchContent_MakeAvailable(gml_archipelago_doctest)
  add_library(gml_archipelago_doctest INTERFACE)
  target_include_directories(
    gml_archipelago_doctest
    SYSTEM
    INTERFACE ${gml_archipelago_doctest_SOURCE_DIR}
  )
  # doctest prints std::string_view through <ostream>, which the MSVC STL's <string_view> lacks.
  target_compile_definitions(gml_archipelago_doctest INTERFACE DOCTEST_CONFIG_USE_STD_HEADERS)

  add_executable(
    gml-archipelago-unit-tests
    tests/check_log_test.cc
    tests/items_test.cc
    tests/item_list_cache_test.cc
    tests/location_cache_test.cc
    tests/main.cc
  )
  # check_log_test uses text.h's file functions.
  target_include_directories(
    gml-archipelago-unit-tests
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/internal
  )
  target_link_libraries(
    gml-archipelago-unit-tests
    PRIVATE gml_archipelago_core gml_archipelago_doctest gml_options
  )
  add_test(NAME gml-archipelago-unit-tests COMMAND gml-archipelago-unit-tests)

  # The client against a scripted fake server in the same process (127.0.0.1 only).
  add_executable(
    gml-archipelago-fake-server-tests
    tests/fake_server.cc
    tests/fake_server_test.cc
    tests/main.cc
  )
  # fake_server.h is included by its path from the repository root, as Google's guide names headers.
  target_include_directories(gml-archipelago-fake-server-tests PRIVATE ${game-mod-libs_SOURCE_DIR})
  target_include_directories(
    gml-archipelago-fake-server-tests
    SYSTEM
    PRIVATE ${gml_archipelago_json_SOURCE_DIR}/include
  )
  target_link_libraries(
    gml-archipelago-fake-server-tests
    PRIVATE gml_archipelago_client gml_archipelago_ixwebsocket gml_archipelago_doctest gml_options
  )
  if(WIN32)
    target_link_libraries(gml-archipelago-fake-server-tests PRIVATE psapi)
  endif()
  # One test for each test case, so ctest runs them side by side (the test presets' jobs): each
  # case starts its own fake server, on a port the OS picks, in a directory of its own, and most
  # spend their time waiting on it. fake_large_backlog runs alone: it bounds how long 10,000 items
  # take, and other tests on the same cores would slow it. The cases are read from the source
  # (doctest's own discovery runs the program at build time, which the cross build can't), and
  # the last test checks that the program has as many.
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS tests/fake_server_test.cc)
  file(STRINGS tests/fake_server_test.cc fake_server_cases REGEX "^TEST_CASE\\(\"[^\"]+\"\\)")
  list(LENGTH fake_server_cases fake_server_case_count)
  foreach(line IN LISTS fake_server_cases)
    string(REGEX REPLACE "^TEST_CASE\\(\"([^\"]+)\"\\).*" "\\1" name "${line}")
    add_test(
      NAME gml-archipelago-fake-server-tests/${name}
      COMMAND gml-archipelago-fake-server-tests --test-case=${name}
    )
    set_tests_properties(gml-archipelago-fake-server-tests/${name} PROPERTIES TIMEOUT 120)
    if(name STREQUAL "fake_large_backlog")
      set_tests_properties(gml-archipelago-fake-server-tests/${name} PROPERTIES RUN_SERIAL TRUE)
    endif()
  endforeach()
  add_test(
    NAME gml-archipelago-fake-server-tests/count
    COMMAND gml-archipelago-fake-server-tests --count
  )
  set_tests_properties(
    gml-archipelago-fake-server-tests/count
    PROPERTIES
      PASS_REGULAR_EXPRESSION "test cases passing the current filters: ${fake_server_case_count}\n"
  )

  add_executable(gml-archipelago-smoke tests/smoke.cc)
  target_include_directories(gml-archipelago-smoke PRIVATE ${game-mod-libs_SOURCE_DIR})
  target_link_libraries(gml-archipelago-smoke PRIVATE gml_archipelago_client gml_options)

  install(
    TARGETS gml-archipelago-unit-tests gml-archipelago-fake-server-tests gml-archipelago-smoke
    RUNTIME DESTINATION bin
  )
  install(PROGRAMS tests/smoke-test.sh DESTINATION bin)
endif()
