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
  # Debt (#8, .clang-tidy): the host's logging and apclientpp's redirect pass their format on (3
  # places); with the host on std::format, this goes.
  -Wno-format-nonliteral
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

# Third-party sources compiled into our static targets: their warnings are theirs.
function(gml_third_party target)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W0)
  else()
    target_compile_options(${target} PRIVATE -w)
  endif()
endfunction()
