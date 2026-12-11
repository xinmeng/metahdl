add_executable(mhdlc_tests options_test.cpp input_resolver_test.cpp ib_parser_test.cpp
                             module_db_test.cpp mhdl_pp_test.cpp mhdl_parser_test.cpp
                             infer_ir_test.cpp infer_direction_test.cpp infer_width_test.cpp
                             infer_oracle_test.cpp infer_params_test.cpp infer_fsm_test.cpp
                             infer_control_test.cpp
                             lower_skeleton_test.cpp lower_ff_test.cpp lower_fsm_test.cpp
                             lower_inst_test.cpp lower_fidelity_test.cpp
                             lower_verilog_test.cpp metahdl_vars_test.cpp
                             e2e_compile_test.cpp)
target_link_libraries(mhdlc_tests PRIVATE mhdlc_core Catch2::Catch2WithMain)
target_compile_definitions(mhdlc_tests PRIVATE MHDLC_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
add_test(NAME options COMMAND mhdlc_tests "[options]")
add_test(NAME input-resolver COMMAND mhdlc_tests "[input-resolver]")
add_test(NAME ib-parser COMMAND mhdlc_tests "[ib-parser]")
add_test(NAME module-db COMMAND mhdlc_tests "[module-db]")
add_test(NAME mhdl-pp COMMAND mhdlc_tests "[mhdl-pp]")
add_test(NAME mhdl-parser COMMAND mhdlc_tests "[mhdl-parser]")
add_test(NAME infer-ir COMMAND mhdlc_tests "[infer][ir]")
add_test(NAME infer-direction COMMAND mhdlc_tests "[infer][direction]")
add_test(NAME infer-width COMMAND mhdlc_tests "[infer][width]")
add_test(NAME infer-oracle COMMAND mhdlc_tests "[infer][oracle]")
add_test(NAME infer-params COMMAND mhdlc_tests "[infer][params]")
add_test(NAME infer-fsm COMMAND mhdlc_tests "[infer][fsm]")
add_test(NAME infer-control COMMAND mhdlc_tests "[infer][control]")
add_test(NAME lower-skeleton COMMAND mhdlc_tests "[lower][skeleton]")
add_test(NAME lower-ff COMMAND mhdlc_tests "[lower][ff]")
add_test(NAME lower-fsm COMMAND mhdlc_tests "[lower][fsm]")
add_test(NAME lower-inst COMMAND mhdlc_tests "[lower][inst]")
add_test(NAME lower-fidelity COMMAND mhdlc_tests "[lower][fidelity]")
add_test(NAME lower-verilog COMMAND mhdlc_tests "[lower][verilog]")
add_test(NAME metahdl-vars COMMAND mhdlc_tests "[metahdl-vars]")
add_test(NAME e2e-compile COMMAND mhdlc_tests "[e2e][compile]")

add_executable(golden_elaborate golden_elaborate.cpp)
target_link_libraries(golden_elaborate PRIVATE mhdlc_core)

add_executable(dwc_ib_summary dwc/dwc_ib_summary.cpp)
target_link_libraries(dwc_ib_summary PRIVATE mhdlc_core)

add_executable(dwc_slang_elaborate dwc/dwc_slang_elaborate.cpp)
target_link_libraries(dwc_slang_elaborate PRIVATE mhdlc_core)

add_test(
  NAME golden
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/golden/run_golden.sh
          $<TARGET_FILE:slang-mhdlc> $<TARGET_FILE:golden_elaborate>
          ${CMAKE_CURRENT_SOURCE_DIR}/golden)
set_tests_properties(golden PROPERTIES TIMEOUT 120)

# Skipped (exit 0) when neither DWC_SRC nor the documented default source root
# exists; run in full when the external DWC PCIe controller is available.
add_test(
  NAME dwc
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/dwc/run_dwc_test.sh
          $<TARGET_FILE:slang-mhdlc> $<TARGET_FILE:dwc_ib_summary>
          $<TARGET_FILE:golden_elaborate> $<TARGET_FILE:dwc_slang_elaborate>
          ${CMAKE_CURRENT_SOURCE_DIR}/dwc)
set_tests_properties(dwc PROPERTIES TIMEOUT 420)

add_test(
  NAME analysis-dispatch
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/analysis_dispatch_test.sh
          $<TARGET_FILE:slang-mhdlc>)

add_test(
  NAME driver
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/driver_test.sh
          $<TARGET_FILE:slang-mhdlc>)

add_test(
  NAME e2e-basic
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/e2e_basic_test.sh
          $<TARGET_FILE:slang-mhdlc>)
set_tests_properties(e2e-basic PROPERTIES TIMEOUT 60)
