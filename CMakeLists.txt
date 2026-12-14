cmake_minimum_required(VERSION 3.16)
project(cacheforge CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(Threads REQUIRED)

add_library(cacheforge_core
  src/cache.cpp
  src/snapshot.cpp
  src/protocol.cpp
  src/server.cpp
)
target_include_directories(cacheforge_core PUBLIC include)
target_compile_options(cacheforge_core PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(cacheforge_core PUBLIC Threads::Threads)

add_executable(cacheforge src/main.cpp)
target_link_libraries(cacheforge PRIVATE cacheforge_core)

add_executable(cacheforge-bench src/bench.cpp)
target_link_libraries(cacheforge-bench PRIVATE cacheforge_core)

add_executable(cacheforge-tests tests/test_cache.cpp)
target_link_libraries(cacheforge-tests PRIVATE cacheforge_core)

enable_testing()
add_test(NAME cacheforge-tests COMMAND cacheforge-tests)
