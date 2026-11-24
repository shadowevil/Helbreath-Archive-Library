# hba-lib - CMake build of the C++ side (hb::hba, hbacli and the vendored zstd / xxHash /
# nlohmann_json), for Linux (GCC, Clang) and Windows (MSVC). It sits alongside hba_full.slnx, which
# stays the Windows build of record; nothing here changes the MSBuild projects.
#
# One build folder per platform and configuration, under the gitignored build/:
#   cmake -S . -B build/cmake-linux-debug -DCMAKE_BUILD_TYPE=Debug
#   cmake --build build/cmake-linux-debug -j
#   cmake -S . -B build/cmake-windows -G "Visual Studio 18 2026" -A x64   (multi-config)
#   cmake --build build/cmake-windows --config Release
#
# Settings mirror projects/props/common.props: C++20 without extensions, warnings at /W4 or
# -Wall -Wextra, _DEBUG in Debug (shared/util/claude_testing.h derives the Debug-only test hooks
# from it), NDEBUG in Release. zstd and hash.cpp build optimised in every configuration, as in
# the MSBuild projects (external/zstd/CMakeLists.txt, projects/hba/CMakeLists.txt).

cmake_minimum_required(VERSION 3.24)
project(hba_lib LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

get_property(hba_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(NOT hba_multi_config AND NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Debug CACHE STRING "Debug or Release" FORCE)
endif()

# Outputs beside each other in the build folder: <build>/bin (multi-config: <build>/bin/<Config>).
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

# The compile settings of every first-party target (not the vendored ones, which build at their
# own relaxed level as in the MSBuild projects).
function(hba_first_party_options target)
	if(MSVC)
		target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8 /sdl /MP)
		target_compile_definitions(${target} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
	else()
		target_compile_options(${target} PRIVATE -Wall -Wextra)
	endif()
	target_compile_definitions(${target} PRIVATE $<$<CONFIG:Debug>:_DEBUG>)
endfunction()

find_package(Threads REQUIRED)
if(NOT WIN32)
	# AES-256-GCM on POSIX (projects/hba/src/codec.cpp); Windows uses CNG (bcrypt).
	find_package(OpenSSL 3.0 REQUIRED COMPONENTS Crypto)
endif()

add_subdirectory(external/zstd)
add_subdirectory(external/xxhash)
add_subdirectory(external/nlohmann_json)
add_subdirectory(projects/hba)
add_subdirectory(projects/hba/cli)
