# gml_options: the language level, warnings and definitions of this repository's own targets,
# linked PRIVATE by each of them. Dependencies' targets and consumers never see these (the global
# flags in the top-level CMakeLists.txt are only the reproducibility ones). A target's public
# requirements (the standard its headers need) stay on the target itself.
add_library(gml_options INTERFACE)
target_compile_features(gml_options INTERFACE cxx_std_20)
if(WIN32)
  target_compile_definitions(gml_options INTERFACE NOMINMAX)
endif()

# Warnings. Each compiler gets its own list for the same intent: conversions that lose data,
# shadowing, missing override and virtual destructors, fallthrough, old-style casts, format strings.
set(
  gml_clang_gcc_warnings
  -Wshadow
  -Wimplicit-fallthrough
  -Wold-style-cast
  -Wnon-virtual-dtor
  -Woverloaded-virtual
  -Wextra-semi
  -Wformat=2
  -Wnull-dereference
  -Wconversion
  -Wsign-conversion
)
if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
  target_compile_options(
    gml_options
    INTERFACE
      /W4
      /permissive-
      /Zc:__cplusplus
      /utf-8
      # SYSTEM include directories (the dependencies') are external: no warnings from them
      /external:W0
      /w14242 # conversion, possible loss of data
      /w14254 # larger bit field to smaller, possible loss of data
      /w14263 # member function doesn't override a base class virtual function
      /w14265 # class has virtual functions but a non-virtual destructor
      /w14287 # unsigned/negative constant mismatch
      /we4289 # loop variable used outside the loop
      /w14296 # expression is always true or false
      /w14311 # pointer truncation
      /w14545 # expression before comma evaluates to a function missing an argument list
      /w14546 # function call before comma missing an argument list
      /w14547 # operator before comma has no effect
      /w14549 # operator before comma has no effect
      /w14555 # expression has no effect
      /w14640 # thread-unsafe static member initialization
      /w14826 # sign-extending conversion
      /w14905 # wide string literal cast to LPSTR
      /w14906 # string literal cast to LPWSTR
      /w14928 # illegal copy-initialization
  )
elseif(MSVC) # clang-cl
  target_compile_options(gml_options INTERFACE /W4 /permissive- /utf-8 ${gml_clang_gcc_warnings})
else() # the native build: gcc or clang
  target_compile_options(gml_options INTERFACE -Wall -Wextra -Wpedantic ${gml_clang_gcc_warnings})
endif()

# gml_library_options: what the libraries' and examples' own code adds, linked PRIVATE with
# gml_options: no global whose constructor or destructor runs at load or exit (Google's guide,
# "Static and Global Variables"). clang's warnings only, which gcc doesn't have. Not the tests':
# doctest registers each test case through a global.
add_library(gml_library_options INTERFACE)
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
  target_compile_options(
    gml_library_options
    INTERFACE -Wexit-time-destructors -Wglobal-constructors
  )
endif()

# Sanitizers and coverage (GML_SANITIZE, GML_COVERAGE in the top-level CMakeLists.txt), compiled
# and linked: gml_instrumentation, which our targets get through gml_options and the third-party
# code built into them gets too, since ThreadSanitizer only sees the synchronisation of code it
# instruments (IXWebSocket's thread).
add_library(gml_instrumentation INTERFACE)
if(GML_SANITIZE)
  if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(gml_instrumentation INTERFACE /fsanitize=address)
  else()
    list(JOIN GML_SANITIZE "," sanitizers)
    target_compile_options(
      gml_instrumentation
      INTERFACE -fsanitize=${sanitizers} -fno-sanitize-recover=all -fno-omit-frame-pointer
    )
    target_link_options(gml_instrumentation INTERFACE -fsanitize=${sanitizers})
    if("undefined" IN_LIST GML_SANITIZE)
      # UBSan checks signed overflow only where it is undefined: this undoes the
      # -fno-strict-overflow some compilers add by default (Nix's "strictoverflow" hardening).
      target_compile_options(gml_instrumentation INTERFACE -fstrict-overflow)
    endif()
  endif()
endif()
if(GML_COVERAGE)
  target_compile_options(gml_instrumentation INTERFACE --coverage)
  target_link_options(gml_instrumentation INTERFACE --coverage)
endif()
target_link_libraries(gml_options INTERFACE gml_instrumentation)

# Third-party sources compiled into our static targets: their warnings are theirs.
function(gml_third_party target)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W0)
  else()
    target_compile_options(${target} PRIVATE -w)
  endif()
  target_link_libraries(${target} PRIVATE gml_instrumentation)
endfunction()
