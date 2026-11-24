## Linux and CMake support, layered mounting with whiteouts, and a documented write API

**Added**
- The C++ library and `hbacli` build and run on Linux (GCC) as well as Windows, and a CMake build sits next to the Visual Studio one; archives are byte-compatible between the two.
- Several archives can be mounted as a stack, so a patch or mod archive overrides the same paths in the base set; both libraries can tell which archive served a path.
- A patch archive can delete a path from the layers below it with a whiteout entry (`hbacli whiteout` / `hbacs whiteout`), and `stack list` / `stack find` show the result.
- The C++ write API for packers is documented, with a working example.

**Changed**
- Programs that link the C++ library must rebuild against the new headers; code that handles every entry type needs a case for whiteouts.
- Archives holding a whiteout are marked as a newer minor version, so readers must be updated before they load patch archives; archives without whiteouts are unchanged.
- Two programs saving the same archive at the same moment is not supported; a save now refuses to overwrite a temporary file it did not create.

Summary: The library now runs on Linux, supports MPQ-style patch and mod layering, and documents how to write archives from your own tools. (2026-11-24)
