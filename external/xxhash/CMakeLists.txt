# Vendored xxHash (BSD-2), header only: projects/hba/src/hash.cpp includes it with XXH_INLINE_ALL.
# A SYSTEM include, so its own warnings stay out of the first-party warning level (the MSBuild
# project builds hash.cpp at /W1 for the same reason). Added for HBA-0071 (CMake build).

add_library(xxhash INTERFACE)
target_include_directories(xxhash SYSTEM INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
