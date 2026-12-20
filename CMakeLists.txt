cmake_minimum_required(VERSION 3.22)

project(tc4linux_sample_mht
  VERSION 1.0.0
  DESCRIPTION "MHTML packer plugin sample for tc4linux (Wire SDK 2)"
  LANGUAGES CXX
)

option(TC4_SAMPLE_MHT_BUILD_TESTS "Build Catch2 unit and wire integration tests" ON)
option(TC4_SAMPLE_MHT_WERROR "Treat compiler warnings as errors" OFF)

find_package(Qt6 REQUIRED COMPONENTS Core)

if(NOT FETCHCONTENT_SOURCE_DIR_TC4PLUGINSDK)
  find_package(tc4pluginsdk 1.0 CONFIG QUIET)
endif()

if(NOT tc4pluginsdk_FOUND)
  include(FetchContent)
  # Pinned to tc4linux-plugin-sdk 1.0.0 release commit.
  FetchContent_Declare(
    tc4pluginsdk
    GIT_REPOSITORY https://github.com/lagueux/tc4linux-plugin-sdk.git
    GIT_TAG        c49251b81e75b3c96a28e90a631e1682cd1edbe6
  )
  FetchContent_MakeAvailable(tc4pluginsdk)
endif()

add_library(mht_warnings INTERFACE)
target_compile_options(mht_warnings INTERFACE
  -Wall
  -Wextra
  -Wpedantic
  -Wshadow
  -Wnon-virtual-dtor
  -Wold-style-cast
  -Wcast-align
  -Woverloaded-virtual
  -Wconversion
  -Wsign-conversion
  -Wnull-dereference
  -Wdouble-promotion
  -Wformat=2
  -Wimplicit-fallthrough
)

if(TC4_SAMPLE_MHT_WERROR)
  target_compile_options(mht_warnings INTERFACE -Werror)
endif()

if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 13)
  target_compile_options(mht_warnings INTERFACE -Wno-restrict)
endif()

add_library(mht_core STATIC
  src/mht_archive.cpp
  src/mht_packer_plugin.cpp
)
set_target_properties(mht_core PROPERTIES
  CXX_STANDARD 23
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
)
target_include_directories(mht_core
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_link_libraries(mht_core
  PUBLIC
    tc4::pluginsdk
    Qt6::Core
  PRIVATE
    mht_warnings
)

add_executable(Mht
  src/main.cpp
)
set_target_properties(Mht PROPERTIES
  CXX_STANDARD 23
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
)
target_link_libraries(Mht
  PRIVATE
    mht_core
    mht_warnings
)

tc4_pluginsdk_add_tc4lplugin_bundle(
  TARGET Mht
  BUNDLE_NAME Mht
  MANIFEST "${CMAKE_CURRENT_SOURCE_DIR}/manifest.json"
  EXECUTABLE_NAME Mht
)

if(TC4_SAMPLE_MHT_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
