cmake_minimum_required(VERSION 3.15)
# A Conan build passes the version on the command line. Standalone builds can do the same.
set(TRIBE_CORE_VERSION "0.1.0")
if(TRIBE_VERSION)
  string(REGEX MATCH "^[0-9]+[.][0-9]+[.][0-9]+" TRIBE_CORE_VERSION "${TRIBE_VERSION}")
endif()
project(tribe VERSION "${TRIBE_CORE_VERSION}"
  DESCRIPTION "Sans-IO C++23 library for partial-view SWIM group membership and failure detection"
  LANGUAGES CXX
)

# With a plain cmake invocation the toolchain first loads during project().
if(NOT TRIBE_VERSION)
  set(TRIBE_VERSION "${PROJECT_VERSION}")
endif()

option(COVERAGE "Generate coverage data" OFF)
option(SANITIZE "Enable 'sanitize' compiler flag" OFF)
option(PROFILE "Enable profile information" OFF)
option(PKG_CONFIG "Enable installation of pkgconfig file" OFF)
option(TRIBE_BUILD_TESTS "Build unit tests (requires GTest)" ON)
option(TRIBE_BUILD_EXAMPLES "Build examples (requires libclime)" ON)
option(TRIBE_BUILD_FUZZERS "Build libFuzzer fuzz targets (requires Clang)" OFF)

# A shared library on Windows exports every symbol: the sources carry no export annotations.
set(CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS ON)

# Include common compile flags
include(cmake/compile_flags.cmake)
include(GNUInstallDirs)

# Fuzzing instruments the library too so libFuzzer gets full coverage feedback from parsers and engine.
if(TRIBE_BUILD_FUZZERS)
  add_compile_options(-fsanitize=fuzzer-no-link,address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

find_package(libsolace CONFIG REQUIRED)
find_package(libtextparse CONFIG REQUIRED)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

# Configure the project:
if(PKG_CONFIG)
  file(RELATIVE_PATH TRIBE_PREFIX_RELATIVE "${CMAKE_INSTALL_FULL_LIBDIR}/pkgconfig" "${CMAKE_INSTALL_PREFIX}")
  configure_file(lib${PROJECT_NAME}.pc.in lib${PROJECT_NAME}.pc @ONLY)
endif()

# ---------------------------------
# Build project targets
# ---------------------------------
add_subdirectory(src)

# Test and example targets are EXCLUDE_FROM_ALL themselves. Their directories must not be so
# multi-config generators include them in the top-level solution.
if(TRIBE_BUILD_TESTS)
  enable_testing()
  add_subdirectory(test)
endif()

if(TRIBE_BUILD_EXAMPLES)
  add_subdirectory(examples)
endif()

if(TRIBE_BUILD_FUZZERS)
  add_subdirectory(fuzz)
endif()

# Install include headers
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

# Install pkgconfig descriptor
if(PKG_CONFIG)
  install(FILES ${CMAKE_CURRENT_BINARY_DIR}/lib${PROJECT_NAME}.pc
      DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)
endif()

# ---------------------------------
# Show build configuration status:
# ---------------------------------
message(STATUS "BUILD_TYPE: ${CMAKE_BUILD_TYPE}")
message(STATUS "CXXFLAGS: ${CMAKE_CXX_FLAGS}")
message(STATUS "SANITIZE: ${SANITIZE}")
message(STATUS "COVERAGE: ${COVERAGE}")
