cmake_minimum_required(VERSION 3.20)
project(RoboTraceOpt VERSION 3.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT MSVC)
  add_compile_options(-O2 -Wall -Wextra -Werror)
endif()

include_directories(include)
find_package(Threads REQUIRED)

add_executable(rtopt_cli src/rtopt_cli.cpp)
add_executable(chaos_bench src/chaos_bench.cpp)
target_link_libraries(chaos_bench PRIVATE Threads::Threads)
add_executable(test_all tests/test_all.cpp)

enable_testing()
add_test(NAME test_all COMMAND test_all)