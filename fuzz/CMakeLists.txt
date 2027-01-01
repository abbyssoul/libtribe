# libFuzzer targets for untrusted network inputs (address parser, wire codec, signatures, SWIM engine).
# Configure with -DTRIBE_BUILD_FUZZERS=ON using Clang (see ci/fuzz.sh).

if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  message(FATAL_ERROR "TRIBE_BUILD_FUZZERS requires Clang (libFuzzer)")
endif()

add_executable(tribe-fuzz-corpus EXCLUDE_FROM_ALL fuzz_corpus_gen.cpp)
target_link_libraries(tribe-fuzz-corpus PRIVATE ${PROJECT_NAME})

set(TRIBE_FUZZ_TARGETS
  address
  protocol
  seal
  engine
)

foreach(target ${TRIBE_FUZZ_TARGETS})
  add_executable(fuzz_${target} EXCLUDE_FROM_ALL fuzz_${target}.cpp)
  target_link_libraries(fuzz_${target} PRIVATE ${PROJECT_NAME})
  target_link_options(fuzz_${target} PRIVATE -fsanitize=fuzzer)
endforeach()

add_custom_target(fuzzers DEPENDS tribe-fuzz-corpus fuzz_address fuzz_protocol fuzz_seal fuzz_engine)
