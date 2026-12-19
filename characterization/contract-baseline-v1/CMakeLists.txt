cmake_minimum_required(VERSION 3.20)

if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    project(NetworkingContractBaseline LANGUAGES CXX)
    include(CTest)
    add_subdirectory(../.. legacy)
endif()

find_package(Threads REQUIRED)
add_executable(legacy_baseline baseline.cpp)
target_compile_features(legacy_baseline PRIVATE cxx_std_20)
target_include_directories(legacy_baseline PRIVATE ../../src)
target_link_libraries(legacy_baseline PRIVATE SERVER Threads::Threads)
target_link_options(legacy_baseline PRIVATE -Wl,--wrap=recv -Wl,--wrap=send -Wl,--wrap=listen)
add_test(NAME legacy_characterization COMMAND legacy_baseline)
set_tests_properties(legacy_characterization PROPERTIES TIMEOUT 10 LABELS legacy-characterization)

# The standalone runner checks this failure and its exact gap labels.
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    add_test(NAME proposed_binary_contract COMMAND legacy_baseline --contract)
    set_tests_properties(proposed_binary_contract PROPERTIES TIMEOUT 10 LABELS contract-gap)
endif()

add_executable(legacy_bind_retry bind_retry.cpp)
target_include_directories(legacy_bind_retry PRIVATE ../../src)
target_link_libraries(legacy_bind_retry PRIVATE SERVER Threads::Threads)
target_link_options(legacy_bind_retry PRIVATE -Wl,--wrap=bind)
add_test(NAME legacy_bind_retry COMMAND legacy_bind_retry)
set_tests_properties(legacy_bind_retry PROPERTIES TIMEOUT 20 LABELS legacy-characterization)
