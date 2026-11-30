find_package(GTest QUIET)

if(NOT GTest_FOUND)
  include(FetchContent)
  FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG v1.17.0
  )
  # For Windows: Prevent overriding the parent project's compiler/linker settings
  set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)
endif()

include(GoogleTest)

# Every behaviour of the stacker, driven through `harness`.
set(SLICK_STACKER_BEHAVIOUR_TESTS
    test_stacker_shape.cpp
    test_stacker_tracking.cpp
    test_stacker_rejects.cpp
    test_stacker_inflight.cpp
    test_stacker_reprice.cpp
    test_stacker_slicing.cpp
    test_stacker_slack.cpp
    test_stacker_pair.cpp
    test_stacker_order_type.cpp
    test_stacker_ranges.cpp
)

# Invariant checks are on for every test binary.
function(slick_stacker_add_tests target prefix)
  add_executable(${target} ${ARGN})
  target_link_libraries(${target} PRIVATE slick::stacker GTest::gtest_main)
  target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_compile_definitions(${target} PRIVATE SLICK_STACKER_VALIDATE=1)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W4)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
  endif()
  gtest_discover_tests(${target} TEST_PREFIX "${prefix}")
endfunction()

slick_stacker_add_tests(slick-stacker-tests ""
    test_id_index.cpp
    test_slot_pool.cpp
    test_level_ring.cpp
    test_stacker_hosted.cpp
    ${SLICK_STACKER_BEHAVIOUR_TESTS}
)

# The behavioural suite again, with the executor hosting the order state.
slick_stacker_add_tests(slick-stacker-tests-hosted "hosted."
    ${SLICK_STACKER_BEHAVIOUR_TESTS}
)
target_compile_definitions(slick-stacker-tests-hosted PRIVATE
    SLICK_STACKER_TEST_EXECUTOR=mock_executor_hosted)

# A source the stacker must refuse. The test builds it and looks for the
# stacker's own message, so failing for any other reason is not a pass. The
# control is the same source with the mistake corrected, and builds with the
# rest.
function(slick_stacker_add_compile_fail name source message)
  add_library(${name} OBJECT EXCLUDE_FROM_ALL ${source})
  add_library(${name}-control OBJECT ${source})
  target_compile_definitions(${name}-control PRIVATE SLICK_STACKER_COMPILE_CONTROL)
  foreach(target ${name} ${name}-control)
    target_link_libraries(${target} PRIVATE slick::stacker)
    target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  endforeach()
  add_test(NAME compile_fail.${name}
           COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --target ${name} --config $<CONFIG>)
  set_tests_properties(compile_fail.${name} PROPERTIES
      PASS_REGULAR_EXPRESSION "${message}"
      RESOURCE_LOCK slick_stacker_build_tree)
endfunction()

slick_stacker_add_compile_fail(hosted_mutable_id compile_fail_hosted.cpp
    "does not satisfy HasHostedOrders")
