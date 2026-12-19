cmake_minimum_required (VERSION 3.8)
project(NETWORKING LANGUAGES CXX)
include_directories(${CMAKE_CURRENT_SOURCE_DIR}/src)

add_library(CLIENT STATIC "src/client/client.cpp" "src/client/client.h")
add_library(SERVER STATIC "src/server/server.cpp" "src/server/server.h" "src/server/networkexception.h" "src/server/errorcodes.cpp" "src/server/errorcodes.h" "src/server/logger.h" "src/server/logger.cpp")
target_include_directories(SERVER PRIVATE src/server)

# Respect a parent project's normal variable as well as a cache option.
if(POLICY CMP0077)
    cmake_policy(SET CMP0077 NEW)
endif()
option(NETWORKINGLIBRARY_ENABLE_LOOPBACK "Expose the Linux C++20 loopback target in embedded builds" OFF)
if(NOT CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR
   AND NOT NETWORKINGLIBRARY_ENABLE_LOOPBACK)
    return()
endif()

# The loopback fixtures use Linux socket APIs and GNU-style linker wrapping.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux"
   AND CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang)$"
   AND NOT CMAKE_VERSION VERSION_LESS 3.20)
    add_library(networking_loopback STATIC EXCLUDE_FROM_ALL src/tcp/loopback.cpp)
    target_compile_features(networking_loopback PUBLIC cxx_std_20)
    target_include_directories(networking_loopback PUBLIC src)

    if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
        include(CTest)
        if(BUILD_TESTING)
            add_subdirectory(characterization/contract-baseline-v1)
            add_subdirectory(tests/tcp)
        endif()
    endif()
elseif(NETWORKINGLIBRARY_ENABLE_LOOPBACK)
    message(FATAL_ERROR "networking_loopback requires Linux, GCC or Clang and CMake 3.20 or newer")
endif()
