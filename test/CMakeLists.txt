set(TEST_SOURCE_FILES
        ci/teamcity_messages.cpp
        ci/teamcity_gtest.cpp

        main_gtest.cpp

        test_address.cpp
        test_model.cpp
        test_broadcastModel.cpp
        test_gossip_messages.cpp
        test_seal.cpp
        test_protocol.cpp
        test_replay.cpp
        test_simulator.cpp
        test_scale.cpp
        test_noAllocation.cpp
    )

find_package(GTest REQUIRED)
find_package(Threads REQUIRED)

# Large simulated clusters: small ones run with the unit tests, and tribe_sim runs the others.
add_library(tribe_scale STATIC EXCLUDE_FROM_ALL scale/scaleSimulation.cpp)
target_link_libraries(tribe_scale PUBLIC ${PROJECT_NAME} Threads::Threads)
# GCC warns about the index arithmetic inside its own std::sort.
target_compile_options(tribe_scale PRIVATE $<$<CXX_COMPILER_ID:GNU>:-Wno-strict-overflow>)

add_executable(test_${PROJECT_NAME} EXCLUDE_FROM_ALL ${TEST_SOURCE_FILES})

target_link_libraries(test_${PROJECT_NAME}
    ${PROJECT_NAME}
    tribe_scale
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

if(TRIBE_BUILD_EXAMPLES)
  find_package(libclime CONFIG REQUIRED)

  add_executable(tribe_sim EXCLUDE_FROM_ALL scale/tribe_sim.cpp)
  target_link_libraries(tribe_sim PRIVATE tribe_scale libclime::libclime)

  # Sends load to a real tribe_peer, through the same socket.
  add_executable(tribe_flood EXCLUDE_FROM_ALL scale/tribe_flood.cpp)
  target_link_libraries(tribe_flood PRIVATE tribe_driver libclime::libclime Threads::Threads)

  # Many real peers in one process, for clusters on several computers. Uses epoll and /proc.
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(tribe_swarm EXCLUDE_FROM_ALL scale/tribe_swarm.cpp)
    target_link_libraries(tribe_swarm PRIVATE ${PROJECT_NAME} libclime::libclime Threads::Threads)
    target_compile_options(tribe_swarm PRIVATE $<$<CXX_COMPILER_ID:GNU>:-Wno-strict-overflow>)
    add_dependencies(test_${PROJECT_NAME} tribe_swarm)
    add_test(NAME swarm_small_cluster
      COMMAND tribe_swarm --bind 127.0.0.1:21000 --bootstraps 127.0.0.1:21000 --first-id 999 --peers 50 --threads 2
              --join-seconds 1 --seconds 4 --every 2 --min-free-mib 100)
  endif()

  target_sources(test_${PROJECT_NAME} PRIVATE test_datagramSocket.cpp)
  target_link_libraries(test_${PROJECT_NAME} tribe_driver)

  add_dependencies(test_${PROJECT_NAME} tribe_sim tribe_flood)
  add_test(NAME simulator_small_cluster COMMAND tribe_sim --nodes 200 --seconds 5 --join-seconds 1 --threads 2)
endif()
