cmake_minimum_required(VERSION 3.28)
project(mhdlc LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(SLANG_INCLUDE_TOOLS OFF CACHE BOOL "" FORCE)
set(SLANG_INCLUDE_TESTS OFF CACHE BOOL "" FORCE)
set(SLANG_INCLUDE_PYLIB OFF CACHE BOOL "" FORCE)
set(SLANG_INCLUDE_INSTALL OFF CACHE BOOL "" FORCE)
set(SLANG_USE_MIMALLOC OFF CACHE BOOL "" FORCE)
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../slang/src/slang" slang-build)

option(MHDLC_BUILD_TESTS "Build mhdlc tests" ON)

add_library(mhdlc_core STATIC src/options.cpp src/analysis_dispatch.cpp
                               src/output.cpp src/input_resolver.cpp
                               src/ib_parser.cpp src/module_db.cpp
                               src/driver.cpp src/driver/metahdl_vars.cpp
                               src/frontend/frontend.cpp
                               src/infer/diagnostics.cpp src/infer/ir.cpp
                               src/infer/net_graph.cpp src/infer/infer.cpp
                               src/infer/width.cpp src/infer/type_oracle.cpp
                               src/infer/params.cpp src/infer/fsm_check.cpp
                               src/infer/generate.cpp
                               src/lower/lower.cpp src/lower/decl_emit.cpp
                               src/lower/lower_ff.cpp src/lower/lower_fsm.cpp
                               src/lower/lower_inst.cpp src/lower/lower_verilog.cpp
                               src/lower/lower_generate.cpp)
target_include_directories(mhdlc_core PUBLIC include)
target_link_libraries(mhdlc_core PUBLIC slang::slang)

add_executable(mhdlc src/main.cpp)
target_link_libraries(mhdlc PRIVATE mhdlc_core)

if(MHDLC_BUILD_TESTS)
  # Tests are local-only (not checked in); they live under <worktree>/tests
  # with one directory per mode. A checkout without them still builds.
  enable_testing()
  set(MHDLC_LOCAL_TESTS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../tests")
  if(EXISTS "${MHDLC_LOCAL_TESTS_DIR}/slang-mhdlc/CMakeLists.txt")
    set(CATCH_INSTALL_DOCS OFF CACHE BOOL "" FORCE)
    set(CATCH_INSTALL_EXTRAS OFF CACHE BOOL "" FORCE)
    add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../slang/src/catch2" catch2-build)
    add_subdirectory("${MHDLC_LOCAL_TESTS_DIR}/slang-mhdlc"
                     "${CMAKE_CURRENT_BINARY_DIR}/tests/slang-mhdlc")
  endif()
  if(EXISTS "${MHDLC_LOCAL_TESTS_DIR}/slang-analysis/CMakeLists.txt")
    add_subdirectory("${MHDLC_LOCAL_TESTS_DIR}/slang-analysis"
                     "${CMAKE_CURRENT_BINARY_DIR}/tests/slang-analysis")
  endif()
endif()
