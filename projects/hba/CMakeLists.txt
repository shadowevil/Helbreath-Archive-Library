# hb::hba - the .hba archive library (static). Same sources and settings as hba.vcxproj. The
# platform backends are chosen inside the sources (#ifdef _WIN32): Win32 file IO and CNG on Windows,
# POSIX file IO and OpenSSL libcrypto elsewhere, so the library links bcrypt or OpenSSL::Crypto.

set(hba_sources
	src/archive.cpp
	src/codec.cpp
	src/durable_file.cpp
	src/mounted_file.cpp
	src/mount_stack.cpp
	src/profile.cpp
)
set(hba_hash_source src/hash.cpp)

add_library(hba STATIC ${hba_sources} ${hba_hash_source})
add_library(hb::hba ALIAS hba)
hba_first_party_options(hba)

target_include_directories(hba
	PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
	PRIVATE ${PROJECT_SOURCE_DIR}/projects) # shared/util/claude_testing.h
target_link_libraries(hba PRIVATE zstd xxhash Threads::Threads)
if(WIN32)
	target_link_libraries(hba PRIVATE bcrypt)
else()
	target_link_libraries(hba PRIVATE OpenSSL::Crypto)
endif()

# hash.cpp builds optimised in Debug too (HBA-0029: unoptimised xxHash made Debug materialize 25-33%
# slower), as in hba.vcxproj; the content-hash check itself is unchanged. MSVC cannot put /O2
# beside the default /Od /RTC1, so this folder's Debug flags keep only the debug info and each
# source gets its optimisation back as a source option.
set_source_files_properties(${hba_hash_source} PROPERTIES COMPILE_DEFINITIONS $<$<CXX_COMPILER_ID:MSVC>:_CRT_SECURE_NO_WARNINGS>)
if(MSVC)
	set(CMAKE_CXX_FLAGS_DEBUG "/Zi")
	set_source_files_properties(${hba_sources} PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Debug>:/Od;/Ob0;/RTC1>")
	set_source_files_properties(${hba_hash_source} PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Debug>:/O2;/Ob2;/Oi>")
else()
	set_source_files_properties(${hba_hash_source} PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Debug>:-O2>")
endif()

# The minimal packer from the toolkit docs (docs/hba/examples/pack_example.cpp, PM-owned: built
# here, never edited), as a check that the documented write API compiles and runs. Off by default.
option(HBA_BUILD_PACK_EXAMPLE "Build docs/hba/examples/pack_example.cpp as hba_pack_example" OFF)
if(HBA_BUILD_PACK_EXAMPLE)
	add_executable(hba_pack_example ${PROJECT_SOURCE_DIR}/docs/hba/examples/pack_example.cpp)
	hba_first_party_options(hba_pack_example)
	target_link_libraries(hba_pack_example PRIVATE hb::hba)
endif()
