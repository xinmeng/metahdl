add_test(
  NAME python-shell-tests
  COMMAND ${Python_EXECUTABLE} -m unittest discover -s
          ${CMAKE_CURRENT_LIST_DIR}/shell -p "test_*.py")

set_tests_properties(
  python-shell-tests
  PROPERTIES
    ENVIRONMENT
    "PYTHONPATH=${CMAKE_SOURCE_DIR}/python:${CMAKE_SOURCE_DIR}/tests/python/shell:${PY_BINDINGS_PATH};SLANG_NETLIST_BIN=$<TARGET_FILE:slang-netlist>"
)
