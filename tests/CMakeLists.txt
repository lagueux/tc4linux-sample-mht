include(FetchContent)

find_package(Catch2 3 QUIET)
if(NOT Catch2_FOUND)
  set(_mht_fc_extra)
  if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.24)
    list(APPEND _mht_fc_extra DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  endif()
  FetchContent_Declare(Catch2
    URL      https://github.com/catchorg/Catch2/archive/refs/tags/v3.16.0.tar.gz
    URL_HASH SHA256=0957cae5821b17ce07f0833aaa52b5137643a8382203221f363a8303c109af34
    ${_mht_fc_extra}
  )
  FetchContent_MakeAvailable(Catch2)
endif()

add_executable(mht_tests
  mht_archive_tests.cpp
  mht_packer_plugin_tests.cpp
  plugin_server_integration_tests.cpp
  mht_adversarial_tests.cpp
  plugin_server_adversarial_tests.cpp
)
set_target_properties(mht_tests PROPERTIES
  CXX_STANDARD 23
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
)
target_link_libraries(mht_tests
  PRIVATE
    mht_core
    Catch2::Catch2WithMain
    mht_warnings
)
add_dependencies(mht_tests Mht)
target_compile_definitions(mht_tests
  PRIVATE
    TC4_SAMPLE_MHT_BUNDLE_DIR="$<TARGET_FILE_DIR:Mht>/Mht.tc4lplugin"
    TC4_SAMPLE_MHT_SOURCE_DIR="${PROJECT_SOURCE_DIR}"
)

include(Catch)
catch_discover_tests(mht_tests)
