cmake_minimum_required (VERSION 3.8)
project(NETWORKING LANGUAGES CXX)
include_directories(${CMAKE_CURRENT_SOURCE_DIR}/src)

add_library(CLIENT STATIC "src/client/client.cpp" "src/client/client.h")
add_library(SERVER STATIC "src/server/server.cpp" "src/server/server.h" "src/server/networkexception.h" "src/server/errorcodes.cpp" "src/server/errorcodes.h" "src/server/logger.h" "src/server/logger.cpp")
target_include_directories(SERVER PRIVATE src/server)

# The loopback fixtures use Linux socket APIs and GNU-style linker wrapping.
# Keep library-only builds and consumers using add_subdirectory unaffected.
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR
   AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
   AND CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang)$"
   AND NOT CMAKE_VERSION VERSION_LESS 3.20)
    # Opt in by linking this target or enabling the root tests.
    add_library(networking_loopback STATIC EXCLUDE_FROM_ALL src/tcp/loopback.cpp)
    target_compile_features(networking_loopback PUBLIC cxx_std_20)
    target_include_directories(networking_loopback PUBLIC src)
    include(CTest)
    if(BUILD_TESTING)
        add_subdirectory(characterization/contract-baseline-v1)
        add_subdirectory(tests/tcp)
    endif()
endif()
