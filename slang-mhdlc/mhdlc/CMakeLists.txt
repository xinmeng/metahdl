cmake_minimum_required(VERSION 3.28)
project(slang-mhdlc LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(SLANG_INCLUDE_TOOLS OFF CACHE BOOL "" FORCE)
set(SLANG_INCLUDE_TESTS OFF CACHE BOOL "" FORCE)
set(SLANG_INCLUDE_PYLIB OFF CACHE BOOL "" FORCE)
set(SLANG_INCLUDE_INSTALL OFF CACHE BOOL "" FORCE)
set(SLANG_USE_MIMALLOC OFF CACHE BOOL "" FORCE)
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../src/slang" slang-build)

option(MHDLC_BUILD_TESTS "Build mhdlc tests" ON)

# Task 2 起 mhdlc_core 转为 STATIC 并加入 src/options.cpp。
add_library(mhdlc_core INTERFACE)
target_include_directories(mhdlc_core INTERFACE include)
target_link_libraries(mhdlc_core INTERFACE slang::slang)

add_executable(slang-mhdlc src/main.cpp)
target_link_libraries(slang-mhdlc PRIVATE mhdlc_core)
