# Cross-compile for 64-bit Windows from Linux or macOS with clang-cl and lld-link, against the
# MSVC CRT and Windows SDK in $WINSDK_DIR, laid out as `xwin splat --preserve-ms-arch-notation`
# makes it (the Nix dev shell provides one). The result links like an MSVC build.
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_VERSION 10.0)
set(CMAKE_SYSTEM_PROCESSOR AMD64)

set(CMAKE_C_COMPILER clang-cl)
set(CMAKE_CXX_COMPILER clang-cl)
set(CMAKE_LINKER lld-link)
set(CMAKE_RC_COMPILER llvm-rc)
set(CMAKE_MT llvm-mt)
set(CMAKE_C_COMPILER_TARGET x86_64-pc-windows-msvc)
set(CMAKE_CXX_COMPILER_TARGET x86_64-pc-windows-msvc)

set(sdk "$ENV{WINSDK_DIR}")
if(NOT IS_DIRECTORY "${sdk}/crt/include" OR NOT IS_DIRECTORY "${sdk}/sdk/include/um")
  message(
    FATAL_ERROR
    "WINSDK_DIR must point at a splatted MSVC CRT and Windows SDK (got '${sdk}'); use the Nix dev shell or `xwin splat`"
  )
endif()

set(flags "")
foreach(dir crt/include sdk/include/ucrt sdk/include/um sdk/include/shared)
  string(APPEND flags " /imsvc \"${sdk}/${dir}\"")
endforeach()
set(CMAKE_C_FLAGS_INIT "${flags}")
set(CMAKE_CXX_FLAGS_INIT "${flags}")

set(libpaths "")
foreach(dir crt/lib/x64 sdk/lib/um/x64 sdk/lib/ucrt/x64)
  string(APPEND libpaths " /libpath:\"${sdk}/${dir}\"")
endforeach()
set(CMAKE_EXE_LINKER_FLAGS_INIT "${libpaths}")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "${libpaths}")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "${libpaths}")

set(CMAKE_FIND_ROOT_PATH "${sdk}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)

# The splatted SDK has no debug CRT (msvcrtd.lib and friends): check the compiler with a release
# configuration, and build RelWithDebInfo or Release.
set(CMAKE_TRY_COMPILE_CONFIGURATION Release)
