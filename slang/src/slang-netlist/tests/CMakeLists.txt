add_subdirectory(bindings)
add_subdirectory(driver)
add_subdirectory(report)
add_subdirectory(unit)

if(ENABLE_EXTERNAL_TESTS)
  add_subdirectory(external)
endif()

if(ENABLE_PY_BINDINGS)
  add_subdirectory(python)
endif()
