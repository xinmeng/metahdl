add_executable(mhdlc_tests options_test.cpp)
target_link_libraries(mhdlc_tests PRIVATE mhdlc_core Catch2::Catch2WithMain)
add_test(NAME options COMMAND mhdlc_tests "[options]")
