cmake_minimum_required(VERSION 3.20)
project(InstalledLoopback LANGUAGES CXX)

# Never fall back to a system package or the user's package registry.
find_package(NetworkingLibrary CONFIG REQUIRED PATHS "${LOOPBACK_PREFIX}" NO_DEFAULT_PATH)
get_target_property(includes NetworkingLibrary::loopback INTERFACE_INCLUDE_DIRECTORIES)
foreach(dir IN LISTS includes)
    cmake_path(IS_PREFIX LOOPBACK_PREFIX "${dir}" NORMALIZE in_install)
    if(NOT in_install)
        message(FATAL_ERROR "Unexpected include outside the relocated install: ${dir}")
    endif()
endforeach()

set(CMAKE_CXX_STANDARD 17)
include(../readme.cmake)
add_readme_consumer(installed_consumer)
target_link_libraries(installed_consumer PRIVATE NetworkingLibrary::loopback)
enable_testing()
add_test(NAME binary_exchange COMMAND installed_consumer)
