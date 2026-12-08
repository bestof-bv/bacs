cmake_minimum_required(VERSION 3.14)
project(bacs CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_executable(bacs src/main.cpp)
if(MSVC)
  target_compile_options(bacs PRIVATE /W4 /utf-8)
  target_compile_definitions(bacs PRIVATE _USE_MATH_DEFINES NOMINMAX)
else()
  target_compile_options(bacs PRIVATE -Wall -Wextra -Wpedantic)
endif()

# Тесты: ctest --test-dir build
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND AND NOT WIN32)
  enable_testing()
  add_test(NAME fdd COMMAND Python3::Interpreter ${CMAKE_SOURCE_DIR}/tests/test_fdd.py $<TARGET_FILE:bacs>)
  add_test(NAME protocols COMMAND Python3::Interpreter ${CMAKE_SOURCE_DIR}/tests/test_protocols.py
           $<TARGET_FILE:bacs> ${CMAKE_SOURCE_DIR}/web)
endif()
