set(TEST_SOURCE_FILES
        ci/teamcity_messages.cpp
        ci/teamcity_gtest.cpp

        main_gtest.cpp

        test_address.cpp
        test_model.cpp
        test_broadcastModel.cpp
        test_gossip_messages.cpp
        test_protocol.cpp
        test_simulator.cpp
        test_noAllocation.cpp
    )

find_package(GTest REQUIRED)

add_executable(test_${PROJECT_NAME} EXCLUDE_FROM_ALL ${TEST_SOURCE_FILES})

target_link_libraries(test_${PROJECT_NAME}
    ${PROJECT_NAME}
    GTest::gtest
    $<$<PLATFORM_ID:Linux>:rt>
    )

get_target_property(LIBRARY_TYPE ${PROJECT_NAME} TYPE)
if (WIN32 AND LIBRARY_TYPE STREQUAL "SHARED_LIBRARY")
  add_custom_command(TARGET test_${PROJECT_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      $<TARGET_FILE:${PROJECT_NAME}> $<TARGET_FILE_DIR:test_${PROJECT_NAME}>)
endif()

add_test(
    NAME test_${PROJECT_NAME}
    COMMAND test_${PROJECT_NAME}
    )
