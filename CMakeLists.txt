cmake_minimum_required(VERSION 3.20)
project(lsmdb VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(LSMDB_BUILD_TESTS "Build unit tests" ON)
option(LSMDB_BUILD_BENCHMARKS "Build benchmarks" ON)
option(LSMDB_BUILD_CLI "Build CLI tool" ON)

include(FetchContent)

FetchContent_Declare(
  fmt
  GIT_REPOSITORY https://github.com/fmtlib/fmt.git
  GIT_TAG 11.1.4
  GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(fmt)

if(LSMDB_BUILD_CLI)
  FetchContent_Declare(
    CLI11
    GIT_REPOSITORY https://github.com/CLIUtils/CLI11.git
    GIT_TAG v2.4.2
    GIT_SHALLOW TRUE
  )
  FetchContent_MakeAvailable(CLI11)
endif()

if(LSMDB_BUILD_TESTS)
  FetchContent_Declare(
    Catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG v3.8.0
    GIT_SHALLOW TRUE
  )
  FetchContent_MakeAvailable(Catch2)
  list(APPEND CMAKE_MODULE_PATH ${catch2_SOURCE_DIR}/extras)
endif()

add_subdirectory(src)

if(LSMDB_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

if(LSMDB_BUILD_BENCHMARKS)
  add_subdirectory(benchmarks)
endif()
