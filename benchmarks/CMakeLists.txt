add_executable(lsmdb_bench bench_main.cpp)
target_link_libraries(lsmdb_bench PRIVATE lsmdb CLI11::CLI11)
