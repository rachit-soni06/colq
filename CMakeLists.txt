cmake_minimum_required(VERSION 3.20)
project(colq VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(COLQ_SANITIZE "Build with AddressSanitizer + UndefinedBehaviorSanitizer" OFF)

add_library(colq_lib
  src/format.cpp
  src/writer.cpp
  src/reader.cpp
  src/csv.cpp
  src/plan.cpp
  src/sql.cpp
  src/row_engine.cpp
  src/vector_engine.cpp)
target_include_directories(colq_lib PUBLIC include)
find_package(Threads REQUIRED)
target_link_libraries(colq_lib PUBLIC Threads::Threads)
target_compile_options(colq_lib PUBLIC -Wall -Wextra -Wpedantic)
if(COLQ_SANITIZE)
  target_compile_options(colq_lib PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
  target_link_options(colq_lib PUBLIC -fsanitize=address,undefined)
endif()

add_executable(colq src/main.cpp)
target_link_libraries(colq PRIVATE colq_lib)

enable_testing()
add_executable(colq_tests tests/test_main.cpp tests/test_engine.cpp tests/test_runner.cpp)
target_link_libraries(colq_tests PRIVATE colq_lib)
add_test(NAME colq_tests COMMAND colq_tests)

# Differential test against SQLite, built when the SQLite development files are installed.
find_package(SQLite3)
if(SQLite3_FOUND)
  add_executable(colq_diff tests/test_differential.cpp tests/test_runner.cpp)
  target_link_libraries(colq_diff PRIVATE colq_lib SQLite::SQLite3)
  add_test(NAME colq_differential COMMAND colq_diff)
else()
  message(WARNING "SQLite3 not found: the differential test will not be built")
endif()
