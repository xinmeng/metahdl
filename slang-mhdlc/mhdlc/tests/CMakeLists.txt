add_executable(mhdlc_tests options_test.cpp input_resolver_test.cpp)
target_link_libraries(mhdlc_tests PRIVATE mhdlc_core Catch2::Catch2WithMain)
add_test(NAME options COMMAND mhdlc_tests "[options]")
add_test(NAME input-resolver COMMAND mhdlc_tests "[input-resolver]")

add_test(
  NAME analysis-dispatch
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/analysis_dispatch_test.sh
          $<TARGET_FILE:slang-mhdlc>)
