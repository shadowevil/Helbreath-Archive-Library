# Vendored zstd 1.5.6 (BSD, see LICENSE), built as a static library. Same sources, defines and
# flags as zstd.vcxproj: ZSTD_DISABLE_ASM, ZSTD_MULTITHREAD=0 (zstd tests the name with #ifdef, so
# this compiles its worker-thread code in, as the MSBuild project does; the library never asks for
# workers), relaxed warnings, and optimised in Debug too: unoptimised zstd decodes ~12x slower.
# zstd's own asserts key off DEBUGLEVEL, not _DEBUG or NDEBUG. Added for HBA-0071 (CMake build).

add_library(zstd STATIC
	common/debug.c
	common/entropy_common.c
	common/error_private.c
	common/fse_decompress.c
	common/pool.c
	common/threading.c
	common/xxhash.c
	common/zstd_common.c
	compress/fse_compress.c
	compress/hist.c
	compress/huf_compress.c
	compress/zstd_compress.c
	compress/zstd_compress_literals.c
	compress/zstd_compress_sequences.c
	compress/zstd_compress_superblock.c
	compress/zstd_double_fast.c
	compress/zstd_fast.c
	compress/zstd_lazy.c
	compress/zstd_ldm.c
	compress/zstd_opt.c
	compress/zstdmt_compress.c
	decompress/huf_decompress.c
	decompress/zstd_ddict.c
	decompress/zstd_decompress.c
	decompress/zstd_decompress_block.c
	dictBuilder/cover.c
	dictBuilder/divsufsort.c
	dictBuilder/fastcover.c
	dictBuilder/zdict.c
)

target_include_directories(zstd
	PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
	PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/common
		${CMAKE_CURRENT_SOURCE_DIR}/compress
		${CMAKE_CURRENT_SOURCE_DIR}/decompress
		${CMAKE_CURRENT_SOURCE_DIR}/dictBuilder)
target_compile_definitions(zstd PRIVATE ZSTD_DISABLE_ASM ZSTD_MULTITHREAD=0 $<$<C_COMPILER_ID:MSVC>:_CRT_SECURE_NO_WARNINGS>)
target_link_libraries(zstd PRIVATE Threads::Threads)

# Debug optimised: the Debug flags of this folder are replaced, so they reach zstd and nothing else
# (MSVC: /O2 cannot sit beside the default /Od /RTC1; /Zi, not /ZI). The Release flags are the
# toolchain defaults (/O2 or -O3).
if(MSVC)
	target_compile_options(zstd PRIVATE /W1)
	set(CMAKE_C_FLAGS_DEBUG "/Zi /O2 /Ob2 /Oi")
else()
	set(CMAKE_C_FLAGS_DEBUG "-g -O2") # the compiler's default warnings only, no -Wall -Wextra
endif()
