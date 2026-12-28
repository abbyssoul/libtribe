# Build examples
find_package(libclime CONFIG REQUIRED)
find_package(libkvic CONFIG REQUIRED)
find_package(asio CONFIG REQUIRED)

add_executable(message_decoder EXCLUDE_FROM_ALL message_decoder.cpp)
target_link_libraries(message_decoder PRIVATE ${PROJECT_NAME} libclime::libclime)

add_executable(tribe_peer EXCLUDE_FROM_ALL tribe_peer.cpp)
target_link_libraries(tribe_peer PRIVATE ${PROJECT_NAME} libclime::libclime libkvic::libkvic asio::asio)
if(WIN32)
    target_link_libraries(tribe_peer PRIVATE ws2_32)
endif()

add_custom_target(examples
    DEPENDS message_decoder tribe_peer)

if(TRIBE_BUILD_TESTS)
    add_dependencies(test_tribe examples)
    add_test(NAME example_decoder_help COMMAND message_decoder --help)
    add_test(NAME example_peer_help COMMAND tribe_peer --help)

    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME example_asio_cluster
                 COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/verify_cluster.py"
                         "$<TARGET_FILE:tribe_peer>")
        set_tests_properties(example_asio_cluster PROPERTIES TIMEOUT 30)
    endif()
endif()
