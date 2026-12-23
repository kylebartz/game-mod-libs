# cmake -DFILE=<binary> -P check-reproducible.cmake: fails if a Windows binary holds a name from an
# anonymous namespace. MSVC's mangling (?A0x<hash>) hashes the source file's absolute path, so such
# a binary differs by build folder (docs/ARCHITECTURE.md, "Reproducible builds"). The names arrive
# through RTTI (std::function, shared_ptr, exceptions).
file(STRINGS "${FILE}" anonymous REGEX "@\\?A0x[0-9A-Fa-f]+@")
if(anonymous)
  list(GET anonymous 0 first)
  message(
    FATAL_ERROR
    "${FILE} has names from anonymous namespaces, so it depends on the build folder: ${first}. "
    "Move the type (or the function holding the lambda) into a named namespace."
  )
endif()
