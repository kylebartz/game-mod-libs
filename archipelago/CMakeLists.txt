# Portable C++20: builds for Windows (msvc, cross presets) and natively (native preset), where
# the tests run. Third-party code is fetched pinned and built into static libraries; nothing is
# installed. The MSVC runtime follows the including project's CMAKE_MSVC_RUNTIME_LIBRARY.
include(FetchContent)

function(apc_warnings target)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W4 /utf-8)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra)
  endif()
endfunction()

# Third-party warnings are theirs.
function(apc_quiet target)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W0)
  else()
    target_compile_options(${target} PRIVATE -w)
  endif()
endfunction()

# --- the core: check log, save binding, item ledger (no dependencies) ---
add_library(apc_core STATIC src/check_log.cpp src/items.cpp src/location_cache.cpp src/text.cpp)
add_library(gml::archipelago-core ALIAS apc_core)
target_include_directories(apc_core PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_compile_features(apc_core PUBLIC cxx_std_20)
apc_warnings(apc_core)

# --- third-party code (see README.md for licenses) ---
# SOURCE_SUBDIR points at a folder that doesn't exist where we compile the sources ourselves,
# so their own CMake builds (and install rules) stay out.
FetchContent_Declare(apc_zlib
  URL https://github.com/madler/zlib/releases/download/v1.3.2/zlib-1.3.2.tar.xz
  URL_HASH SHA256=d7a0654783a4da529d1bb793b7ad9c3318020af77667bcae35f95d0e42a792f3
  SOURCE_SUBDIR no-cmake)
FetchContent_Declare(apc_mbedtls
  URL https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.8/mbedtls-3.6.8.tar.bz2
  URL_HASH SHA256=bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b
  SOURCE_SUBDIR no-cmake)
FetchContent_Declare(apc_ixwebsocket
  URL https://github.com/machinezone/IXWebSocket/archive/refs/tags/v13.0.0.tar.gz
  URL_HASH SHA256=39620f5b7f85f806e8189cffde9c3ffbb37f8374fccf57d3e5aaced929690ea3
  SOURCE_SUBDIR no-cmake)
FetchContent_Declare(apc_json
  URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz
  URL_HASH SHA256=42f6e95cad6ec532fd372391373363b62a14af6d771056dbfc86160e6dfff7aa
  SOURCE_SUBDIR no-cmake)
FetchContent_Declare(apc_apclientpp
  URL https://github.com/black-sliver/apclientpp/archive/refs/tags/v0.6.6.tar.gz
  URL_HASH SHA256=bf5390051c078c9ed43a2e135a315e589ca6e2427b4623a2ad391ae21b5ba1c0
  SOURCE_SUBDIR no-cmake)

FetchContent_MakeAvailable(apc_zlib apc_mbedtls apc_ixwebsocket apc_json apc_apclientpp)

# zlib: just what permessage-deflate needs (no gz* file functions).
set(z ${apc_zlib_SOURCE_DIR})
add_library(apc_zlib STATIC
  ${z}/adler32.c ${z}/compress.c ${z}/crc32.c ${z}/deflate.c ${z}/infback.c ${z}/inffast.c
  ${z}/inflate.c ${z}/inftrees.c ${z}/trees.c ${z}/uncompr.c ${z}/zutil.c)
target_include_directories(apc_zlib PUBLIC ${z})
apc_quiet(apc_zlib)

# Mbed TLS 3 (TLS for wss://), with its default configuration. The release archive carries its
# generated sources, so no Python or Perl is needed.
file(GLOB apc_mbedtls_sources ${apc_mbedtls_SOURCE_DIR}/library/*.c)
add_library(apc_mbedtls STATIC ${apc_mbedtls_sources})
target_include_directories(apc_mbedtls PUBLIC ${apc_mbedtls_SOURCE_DIR}/include
  PRIVATE ${apc_mbedtls_SOURCE_DIR}/library)
if(WIN32)
  target_link_libraries(apc_mbedtls PUBLIC bcrypt)
endif()
apc_quiet(apc_mbedtls)

# IXWebSocket: the client half, with Mbed TLS and zlib.
set(ix ${apc_ixwebsocket_SOURCE_DIR}/ixwebsocket)
add_library(apc_ixwebsocket STATIC
  ${ix}/IXBench.cpp ${ix}/IXCancellationRequest.cpp ${ix}/IXConnectionState.cpp
  ${ix}/IXDNSLookup.cpp ${ix}/IXExponentialBackoff.cpp ${ix}/IXGetFreePort.cpp
  ${ix}/IXGzipCodec.cpp ${ix}/IXHttp.cpp ${ix}/IXHttpClient.cpp ${ix}/IXHttpServer.cpp
  ${ix}/IXNetSystem.cpp ${ix}/IXSelectInterrupt.cpp ${ix}/IXSelectInterruptFactory.cpp
  ${ix}/IXSelectInterruptPipe.cpp ${ix}/IXSelectInterruptEvent.cpp ${ix}/IXSetThreadName.cpp
  ${ix}/IXSocket.cpp ${ix}/IXSocketConnect.cpp ${ix}/IXSocketFactory.cpp
  ${ix}/IXSocketServer.cpp ${ix}/IXSocketTLSOptions.cpp ${ix}/IXSocks5.cpp
  ${ix}/IXStrCaseCompare.cpp ${ix}/IXUdpSocket.cpp ${ix}/IXUrlParser.cpp ${ix}/IXUuid.cpp
  ${ix}/IXUserAgent.cpp ${ix}/IXWebSocket.cpp ${ix}/IXWebSocketCloseConstants.cpp
  ${ix}/IXWebSocketHandshake.cpp ${ix}/IXWebSocketHttpHeaders.cpp
  ${ix}/IXWebSocketPerMessageDeflate.cpp ${ix}/IXWebSocketPerMessageDeflateCodec.cpp
  ${ix}/IXWebSocketPerMessageDeflateOptions.cpp ${ix}/IXWebSocketProxyServer.cpp
  ${ix}/IXWebSocketServer.cpp ${ix}/IXWebSocketTransport.cpp ${ix}/IXSocketMbedTLS.cpp)
# What IXWebSocket's CMake generates from IXWebSocketCodecConfig.h.in
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/ix/ixwebsocket/IXWebSocketCodecConfig.h
  "#pragma once\n#define IXWEBSOCKET_CODEC_USE_ZLIB 1\n")
target_include_directories(apc_ixwebsocket PUBLIC
  ${apc_ixwebsocket_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR}/ix ${CMAKE_CURRENT_BINARY_DIR}/ix/ixwebsocket)
target_compile_definitions(apc_ixwebsocket PUBLIC
  IXWEBSOCKET_USE_TLS IXWEBSOCKET_USE_MBED_TLS IXWEBSOCKET_USE_ZLIB
  PRIVATE IXWEBSOCKET_USE_MBED_TLS_MIN_VERSION_3)
target_compile_features(apc_ixwebsocket PUBLIC cxx_std_11)
target_link_libraries(apc_ixwebsocket PUBLIC apc_zlib PRIVATE apc_mbedtls)
if(WIN32)
  target_compile_definitions(apc_ixwebsocket PRIVATE _CRT_SECURE_NO_WARNINGS)
  target_link_libraries(apc_ixwebsocket PRIVATE ws2_32 shlwapi crypt32)
else()
  find_package(Threads REQUIRED)
  target_link_libraries(apc_ixwebsocket PUBLIC Threads::Threads)
endif()
apc_quiet(apc_ixwebsocket)

# --- the client: apclientpp over IXWebSocket, on its own I/O thread ---
add_library(apc_client STATIC src/client.cpp)
add_library(gml::archipelago ALIAS apc_client)
# src/wswrap first: our wswrap.hpp replaces apclientpp's websocketpp-based one.
target_include_directories(apc_client PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src/wswrap ${apc_apclientpp_SOURCE_DIR} ${apc_json_SOURCE_DIR}/include)
target_link_libraries(apc_client PUBLIC apc_core PRIVATE apc_ixwebsocket)
if(WIN32)
  target_compile_definitions(apc_client PRIVATE NOMINMAX)
  target_link_libraries(apc_client PRIVATE shell32 ole32)
endif()
apc_warnings(apc_client)

if(GML_BUILD_EXAMPLES)
  add_executable(apc-unit-tests tests/check_log_test.cpp tests/items_test.cpp
    tests/location_cache_test.cpp tests/main.cpp)
  target_link_libraries(apc-unit-tests PRIVATE apc_core)
  apc_warnings(apc-unit-tests)
  add_test(NAME apc-unit-tests COMMAND apc-unit-tests)

  add_executable(apc-smoke tests/smoke.cpp)
  target_link_libraries(apc-smoke PRIVATE apc_client)
  apc_warnings(apc-smoke)

  install(TARGETS apc-unit-tests apc-smoke RUNTIME DESTINATION bin)
  install(PROGRAMS tests/smoke-test.sh DESTINATION bin)
endif()
