add_executable(lsmdb_tests
  smoke_test.cpp
  status_engine_test.cpp
  wal_test.cpp
  memtable_test.cpp
  write_path_test.cpp
  sstable_writer_test.cpp
  sstable_reader_test.cpp
  flush_test.cpp
  bloom_test.cpp
  compaction_test.cpp
  iterator_test.cpp
  recovery_test.cpp
  robustness_test.cpp
  integration_test.cpp
)

target_link_libraries(lsmdb_tests
  PRIVATE
    lsmdb
    Catch2::Catch2WithMain
)

include(CTest)
include(Catch)
catch_discover_tests(lsmdb_tests)
