cmake_minimum_required(VERSION 3.20)

# A new prefix and caches prevent a previous successful install masking omissions.
string(RANDOM LENGTH 12 suffix)
set(root "${CMAKE_CURRENT_BINARY_DIR}/package-${suffix}")
if(EXISTS "${root}")
    message(FATAL_ERROR "Package test directory already exists: ${root}")
endif()
set(build "${root}/library")
set(prefix "${root}/relocated install")
set(consumer "${root}/consumer")
set(options -G "${GENERATOR}" "-DCMAKE_CXX_COMPILER=${COMPILER}" "-DCMAKE_BUILD_TYPE=${CONFIG}")

execute_process(COMMAND "${CMAKE_COMMAND}" -S "${SOURCE}" -B "${build}" ${options}
    -DBUILD_TESTING=OFF -DNETWORKINGLIBRARY_INSTALL_LOOPBACK=ON
    COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${build}" --config "${CONFIG}"
    COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_COMMAND}" --install "${build}" --config "${CONFIG}"
    --prefix "${root}/stage" COMMAND_ERROR_IS_FATAL ANY)
if(NOT IS_DIRECTORY "${root}/stage")
    message(FATAL_ERROR "Loopback installation produced no files")
endif()
file(RENAME "${root}/stage" "${prefix}")

execute_process(COMMAND "${CMAKE_COMMAND}" -S "${CMAKE_CURRENT_LIST_DIR}" -B "${consumer}"
    ${options} "-DLOOPBACK_PREFIX=${prefix}" COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${consumer}" --verbose --config "${CONFIG}"
    COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${consumer}" -C "${CONFIG}"
    --no-tests=error -V COMMAND_ERROR_IS_FATAL ANY)
file(REMOVE_RECURSE "${root}")
