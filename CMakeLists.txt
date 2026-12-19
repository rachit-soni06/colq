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
  src/row_engine.cpp)
target_include_directories(colq_lib PUBLIC include)
target_compile_options(colq_lib PUBLIC -Wall -Wextra -Wpedantic)
if(COLQ_SANITIZE)
  target_compile_options(colq_lib PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
  target_link_options(colq_lib PUBLIC -fsanitize=address,undefined)
endif()

add_executable(colq src/main.cpp)
target_link_libraries(colq PRIVATE colq_lib)

enable_testing()
add_executable(colq_tests tests/test_main.cpp tests/test_engine.cpp)
target_link_libraries(colq_tests PRIVATE colq_lib)
add_test(NAME colq_tests COMMAND colq_tests)
