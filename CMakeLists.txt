project(darling-libsystem_malloc)

include_directories(${CMAKE_CURRENT_SOURCE_DIR}/include/malloc)
include_directories(${CMAKE_CURRENT_SOURCE_DIR}/private)
include_directories(${CMAKE_CURRENT_SOURCE_DIR}/include)
include_directories(${CMAKE_CURRENT_SOURCE_DIR}/resolver)

add_compile_options(
	-nostdinc
)

add_definitions(
	-DPRIVATE
	-DOS_ATOMIC_CONFIG_MEMORY_ORDER_DEPENDENCY=1
	-DOS_UNFAIR_LOCK_INLINE=1
	-D__DARWIN_UNIX03
)

set(libmalloc_sources
	src/bitarray.c
	src/early_malloc.c
	src/frozen_malloc.c
	src/has_section.c
	src/instrumentation.c
	src/legacy_malloc.c
	src/magazine_large.c
	src/magazine_malloc.c
	src/magazine_small.c
	src/magazine_tiny.c
	src/malloc.c
	src/malloc_config.c
	src/malloc_type.c
	src/pgm_malloc.c
	src/sanitizer_malloc.c
	src/stack_trace.c
	src/wrapper_zones.c
	src/purgeable_malloc.c
	src/magazine_medium.c
	src/magazine_rack.c
	src/malloc_common.c
	src/malloc_printf.c
	src/msl_lite_support.c
	src/nano_malloc_common.c
	src/nanov2_malloc.c
	src/vm.c
)

set_source_files_properties(src/nanov2_malloc.c PROPERTIES
	COMPILE_FLAGS " -DOS_VARIANT_NOTRESOLVED=1 -DOS_VARIANT_RESOLVED=1"
)

# Optimize the system allocator even in Debug/default builds so MALLOC_ALWAYS_INLINE
# hot-path helpers (bitarray, magazine metadata, freelist, unfair lock, CPU lookup)
# inline instead of spilling to the stack on every malloc/free.
set_source_files_properties(${libmalloc_sources} PROPERTIES
	COMPILE_OPTIONS "$<$<OR:$<CONFIG:>,$<CONFIG:Debug>>:-O2>"
)

set(DYLIB_INSTALL_NAME "/usr/lib/system/libsystem_malloc.dylib")
add_circular(system_malloc FAT PPC PPC_STRICT
	PPC_SIBLINGS system_kernel system_c system_pthread platform system_dyld compiler_rt
	SOURCES
		${libmalloc_sources}
	SIBLINGS
		system_kernel
		platform
		system_dyld
		compiler_rt
	UPWARD
		system_c
)

install(TARGETS system_malloc DESTINATION libexec/darling/usr/lib/system)
