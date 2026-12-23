# Only included for llvm-mingw. Use static.c as a single C object. Its PE TLS
# callbacks are part of the image and disappear with it. Never enable
# MI_WIN_USE_FLS, MI_MALLOC_OVERRIDE or MI_SHARED_LIB here.
option(SCENEWIRE_CAPTURE_MIMALLOC "Use a private C++ allocator in the Windows capture DLL" ON)
if(NOT SCENEWIRE_CAPTURE_MIMALLOC)
  return()
endif()

set_source_files_properties(src/alloc_heap.cpp PROPERTIES LANGUAGE C)
function(grc_add_heap target)
  add_library(${target} OBJECT src/alloc_heap.cpp)
  target_compile_options(${target} PRIVATE -fno-ms-extensions)
  target_include_directories(${target} PUBLIC vendor/mimalloc/include)
  # FreeLibrary drains quiescent heaps from the unloading thread. Mimalloc's
  # debug checks require each heap to be collected on its original thread.
  target_compile_definitions(${target} PRIVATE
    MI_DEBUG=0 MI_WIN_NOREDIRECT=1 MI_NO_GETENV=1
    MI_DEFAULT_EAGER_COMMIT=0 MI_DEFAULT_ARENA_EAGER_COMMIT=0
    MI_DEFAULT_ALLOW_LARGE_OS_PAGES=0 MI_DEFAULT_RESERVE_HUGE_OS_PAGES=0
    MI_DEFAULT_RESERVE_OS_MEMORY=0)
endfunction()

grc_add_heap(grc_mimalloc)
target_compile_definitions(grc_mimalloc INTERFACE GRC_PRIVATE_HEAP=1)
if(SCENEWIRE_DEV_PATHS)
  target_compile_definitions(grc_mimalloc PUBLIC GRC_HEAP_ACCOUNTING=1)
endif()

function(grc_use_mimalloc target heap)
  target_sources(${target} PRIVATE src/alloc_windows.cpp)
  target_link_libraries(${target} PRIVATE ${heap} advapi32)
  get_target_property(kind ${target} TYPE)
  if(NOT kind STREQUAL "EXECUTABLE")
    target_sources(${target} PRIVATE src/alloc_dll.cpp)
    target_link_options(${target} PRIVATE -Wl,--entry,grc_dll_startup)
  endif()
endfunction()

grc_use_mimalloc(render_stream_capture grc_mimalloc)

# alloc: manual Windows lifecycle test. Keep the shipped DLL's exports intact.
option(SCENEWIRE_CAPTURE_ALLOC_TOOLS "Build Windows allocator lifecycle and benchmark targets" OFF)
if(NOT SCENEWIRE_CAPTURE_ALLOC_TOOLS)
  return()
endif()
add_library(rs_alloc_probe SHARED EXCLUDE_FROM_ALL test/alloc_probe.cpp)
set_target_properties(rs_alloc_probe PROPERTIES PREFIX "")
target_link_libraries(rs_alloc_probe PRIVATE grc_static_runtime grc_warnings)
grc_use_mimalloc(rs_alloc_probe grc_mimalloc)
add_executable(rs_alloc_unload EXCLUDE_FROM_ALL test/alloc_unload.cpp)
target_compile_definitions(rs_alloc_unload PRIVATE SCENEWIRE_DEV_PATHS=$<BOOL:${SCENEWIRE_DEV_PATHS}>)
target_include_directories(rs_alloc_unload PRIVATE src)
target_link_libraries(rs_alloc_unload PRIVATE grc_static_runtime grc_warnings)
add_dependencies(rs_alloc_unload render_stream_capture rs_alloc_probe)

foreach(mode on off)
  add_executable(rs_alloc_bench_${mode} EXCLUDE_FROM_ALL test/alloc_bench.cpp)
  target_link_libraries(rs_alloc_bench_${mode} PRIVATE grc_static_runtime grc_warnings)
endforeach()
# Measure the allocator without the cost of development evidence.
grc_add_heap(grc_mimalloc_bench)
grc_use_mimalloc(rs_alloc_bench_on grc_mimalloc_bench)
target_compile_definitions(rs_alloc_bench_on PRIVATE ALLOCATOR_NAME="mimalloc")
target_compile_definitions(rs_alloc_bench_off PRIVATE ALLOCATOR_NAME="default")
