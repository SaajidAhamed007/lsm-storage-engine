add_library(lsmdb
  status.cpp
  storage_engine.cpp
  storage/wal/wal.cpp
  storage/memtable/memtable.cpp
  storage/sstable/sstable_writer.cpp
  storage/sstable/sstable_reader.cpp
  storage/sstable/flush_manager.cpp
  storage/bloom/bloom_filter.cpp
  storage/compaction/compaction_manager.cpp
  storage/iterator/merging_iterator.cpp
  storage/recovery/recovery.cpp
  utils/crc32.cpp
  utils/file_util.cpp
  utils/logger.cpp
  utils/version.cpp
)

add_library(lsmdb::lsmdb ALIAS lsmdb)

target_include_directories(lsmdb
  PUBLIC
    ${CMAKE_SOURCE_DIR}/include
)

target_link_libraries(lsmdb
  PUBLIC
    fmt::fmt
)

target_compile_features(lsmdb PUBLIC cxx_std_20)

if(LSMDB_BUILD_CLI)
  add_executable(lsmdb_cli cli/main.cpp)
  target_link_libraries(lsmdb_cli PRIVATE lsmdb CLI11::CLI11)
  set_target_properties(lsmdb_cli PROPERTIES OUTPUT_NAME lsmdb)
endif()
