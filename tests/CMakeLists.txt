# One CTest entry per suite. No test carries a timeout: a hang is a defect and
# is diagnosed rather than converted into a pass.
set(LQF_TEST_SUITES
  units_metric
  identity_capability
  counter_semantics
  counter_property
  gauge_freshness
  policy_generation
  classification_extremes
  conflicts
  window_history
  explain_derivation
  persistence
  persistence_kill
  concurrency
  shutdown
  wire_codec
  transport
  multiprocess
  lock_audit)

set(LQF_TEST_SOURCES main.cpp harness.cpp)
foreach(suite IN LISTS LQF_TEST_SUITES)
  list(APPEND LQF_TEST_SOURCES "test_${suite}.cpp")
endforeach()

add_executable(lqf_tests ${LQF_TEST_SOURCES})
target_link_libraries(lqf_tests PRIVATE lqf::lqf)
target_include_directories(lqf_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
lqf_apply_warnings(lqf_tests)

foreach(suite IN LISTS LQF_TEST_SUITES)
  add_test(NAME ${suite} COMMAND lqf_tests --suite ${suite})
endforeach()

set_tests_properties(${LQF_TEST_SUITES} PROPERTIES
  WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")

# One program per subject of the contract.
foreach(subject IN ITEMS codec journal transport cli fabric store quality policy)
  set(name test_contract_${subject})
  if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/contract/${name}.cpp")
    continue()
  endif()
  if(subject STREQUAL "cli" AND NOT LQF_BUILD_APPS)
    continue()
  endif()
  add_executable(${name} main.cpp harness.cpp contract/end_children.cpp contract/${name}.cpp)
  target_link_libraries(${name} PRIVATE lqf::lqf)
  target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  lqf_apply_warnings(${name})
  if(subject STREQUAL "cli")
    target_compile_definitions(${name} PRIVATE LQF_CLI_EXE="$<TARGET_FILE:lqf_cli>")
    add_dependencies(${name} lqf_cli)
  endif()
  add_test(NAME ${name} COMMAND ${name})
  set_tests_properties(${name} PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
endforeach()
