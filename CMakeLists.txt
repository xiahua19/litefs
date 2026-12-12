cmake_minimum_required(VERSION 3.16)
project(litefs VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Keep build/compile_commands.json available for clangd and clang-tidy.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(LITEFS_BUILD_TESTS "Build unit tests" ON)
option(LITEFS_BUILD_BENCHMARKS "Build benchmarks" ON)
option(LITEFS_WITH_LIBFUSE "Build the libfuse3 front-end" ON)
option(LITEFS_WARNINGS_AS_ERRORS "Treat warnings as errors" ON)
option(LITEFS_CLANG_TIDY "Run clang-tidy as part of the build" OFF)

include(cmake/LiteFSOptions.cmake)
find_package(Threads REQUIRED)

add_library(litefs_options INTERFACE)
target_compile_options(litefs_options INTERFACE ${LITEFS_WARNING_FLAGS})
target_link_libraries(litefs_options INTERFACE Threads::Threads)

add_library(litefs_core STATIC
  src/common/status.cc
  src/common/log.cc
  src/common/thread_pool.cc
  src/common/file_util.cc
  src/kv/wal.cc
  src/kv/mvcc_store.cc
  src/meta/inode.cc
  src/meta/keys.cc
  src/meta/inode_id_allocator.cc
  src/meta/local_metadata_service.cc
  src/storage/chunk_id.cc
  src/storage/local_chunk_store.cc
  src/storage/rendezvous_placement.cc
  src/storage/local_storage_client.cc
  src/storage/chain_storage_client.cc
  src/vfs/file_system.cc
  src/fuse/ufuse_server.cc
  src/fuse/fuse_mount.cc
  src/usr/client.cc
)
target_include_directories(litefs_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(litefs_core PUBLIC litefs_options)
if(LITEFS_CLANG_TIDY)
  set_target_properties(litefs_core PROPERTIES CXX_CLANG_TIDY "${LITEFS_CLANG_TIDY_COMMAND}")
endif()

# ---------------------------------------------------------------------------
# libfuse3 front-end (standard FUSE)
# ---------------------------------------------------------------------------
if(LITEFS_WITH_LIBFUSE)
  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(FUSE3 QUIET IMPORTED_TARGET fuse3>=3.2)
  endif()
  if(FUSE3_FOUND)
    add_library(litefs_libfuse STATIC src/fuse/libfuse_adapter.cc)
    target_link_libraries(litefs_libfuse PUBLIC litefs_core PkgConfig::FUSE3)
    target_compile_definitions(litefs_libfuse PUBLIC LITEFS_HAVE_LIBFUSE=1)
    if(LITEFS_CLANG_TIDY)
      set_target_properties(litefs_libfuse PROPERTIES CXX_CLANG_TIDY "${LITEFS_CLANG_TIDY_COMMAND}")
    endif()

    add_executable(litefs_fuse apps/litefs_fuse.cc)
    target_link_libraries(litefs_fuse PRIVATE litefs_libfuse)
  else()
    message(STATUS "libfuse3 not found: skipping the libfuse front-end")
  endif()
endif()

add_executable(litefs_ufuse apps/litefs_ufuse.cc)
target_link_libraries(litefs_ufuse PRIVATE litefs_core)

add_executable(litefs_cli apps/litefs_cli.cc)
target_link_libraries(litefs_cli PRIVATE litefs_core)

add_executable(litefs_dashboard apps/litefs_dashboard.cc)
target_link_libraries(litefs_dashboard PRIVATE litefs_core)

if(LITEFS_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

if(LITEFS_BUILD_BENCHMARKS)
  add_subdirectory(bench)
endif()
