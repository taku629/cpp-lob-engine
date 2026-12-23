cmake_minimum_required(VERSION 3.20)
project(cpp_lob_engine VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(LOB_ENABLE_SANITIZERS "Enable ASan + UBSan for tests" OFF)
option(LOB_ENABLE_TSAN "Enable ThreadSanitizer for concurrency tests" OFF)
option(LOB_MARCH_NATIVE "Enable -march=native for Release builds" ON)

add_library(lob_engine INTERFACE)
target_include_directories(lob_engine INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(lob_engine INTERFACE cxx_std_20)

function(lob_apply_warnings target_name)
  target_compile_options(${target_name} PRIVATE
    -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Werror
  )
  if(CMAKE_BUILD_TYPE STREQUAL "Release")
    target_compile_options(${target_name} PRIVATE -O3)
    if(LOB_MARCH_NATIVE)
      target_compile_options(${target_name} PRIVATE -march=native)
    endif()
  endif()
  if(LOB_ENABLE_SANITIZERS)
    target_compile_options(${target_name} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
    target_link_options(${target_name} PRIVATE -fsanitize=address,undefined)
  elseif(LOB_ENABLE_TSAN)
    target_compile_options(${target_name} PRIVATE -fsanitize=thread -fno-omit-frame-pointer -g)
    target_link_options(${target_name} PRIVATE -fsanitize=thread)
  endif()
endfunction()

find_package(Threads REQUIRED)

# Replay CLI tool
add_executable(lob_replay src/replay_cli.cpp)
target_link_libraries(lob_replay PRIVATE lob_engine Threads::Threads)
lob_apply_warnings(lob_replay)

# Benchmarks
add_executable(lob_bench benchmarks/bench_main.cpp)
target_link_libraries(lob_bench PRIVATE lob_engine Threads::Threads)
lob_apply_warnings(lob_bench)

# Tests
enable_testing()

add_executable(test_orderbook tests/test_orderbook.cpp)
target_link_libraries(test_orderbook PRIVATE lob_engine Threads::Threads)
lob_apply_warnings(test_orderbook)
add_test(NAME test_orderbook COMMAND test_orderbook)

add_executable(test_diff_fuzz tests/test_diff_fuzz.cpp)
target_link_libraries(test_diff_fuzz PRIVATE lob_engine Threads::Threads)
lob_apply_warnings(test_diff_fuzz)
add_test(NAME test_diff_fuzz COMMAND test_diff_fuzz)

add_executable(test_spsc tests/test_spsc.cpp)
target_link_libraries(test_spsc PRIVATE lob_engine Threads::Threads)
lob_apply_warnings(test_spsc)
add_test(NAME test_spsc COMMAND test_spsc)

add_executable(test_zero_alloc tests/test_zero_alloc.cpp)
target_link_libraries(test_zero_alloc PRIVATE lob_engine Threads::Threads)
lob_apply_warnings(test_zero_alloc)
add_test(NAME test_zero_alloc COMMAND test_zero_alloc)

add_executable(test_itch_stp_signals tests/test_itch_stp_signals.cpp)
target_link_libraries(test_itch_stp_signals PRIVATE lob_engine Threads::Threads)
lob_apply_warnings(test_itch_stp_signals)
add_test(NAME test_itch_stp_signals COMMAND test_itch_stp_signals)
