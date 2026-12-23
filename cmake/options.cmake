# gml_options: the language level, warnings and definitions of this repository's own targets,
# linked PRIVATE by each of them. Dependencies' targets and consumers never see these (the global
# flags in the top-level CMakeLists.txt are only the reproducibility ones). A target's public
# requirements (the standard its headers need) stay on the target itself.
add_library(gml_options INTERFACE)
target_compile_features(gml_options INTERFACE cxx_std_20)
if(WIN32)
  target_compile_definitions(gml_options INTERFACE NOMINMAX)
endif()

if(MSVC) # cl and clang-cl
  target_compile_options(gml_options INTERFACE /W4 /utf-8)
  if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    # SYSTEM include directories (the dependencies') are external: no warnings from them
    target_compile_options(gml_options INTERFACE /external:W0)
  endif()
else() # the native build: gcc or clang
  target_compile_options(gml_options INTERFACE -Wall -Wextra)
endif()

# Third-party sources compiled into our static targets: their warnings are theirs.
function(gml_third_party target)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W0)
  else()
    target_compile_options(${target} PRIVATE -w)
  endif()
endfunction()
