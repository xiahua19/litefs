add_executable(litefs_tests
  test_main.cc
  kv_store_test.cc
  metadata_test.cc
  chunk_store_test.cc
  vfs_test.cc
  ufuse_protocol_test.cc
)
target_link_libraries(litefs_tests PRIVATE litefs_core)

add_test(NAME litefs_tests COMMAND litefs_tests)
