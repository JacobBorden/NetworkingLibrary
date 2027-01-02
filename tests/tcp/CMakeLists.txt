find_package(Threads REQUIRED)
add_executable(loopback_contract loopback.cpp)
target_link_libraries(loopback_contract PRIVATE networking_loopback SERVER Threads::Threads)
target_link_options(loopback_contract PRIVATE
    -Wl,--wrap=send -Wl,--wrap=recv -Wl,--wrap=socket -Wl,--wrap=accept4 -Wl,--wrap=close
    -Wl,--wrap=connect -Wl,--wrap=getsockopt
    -Wl,--wrap=ppoll -Wl,--wrap=setsockopt -Wl,--wrap=bind -Wl,--wrap=listen -Wl,--wrap=getsockname)
add_test(NAME native_loopback_contract COMMAND loopback_contract)
set_tests_properties(native_loopback_contract PROPERTIES TIMEOUT 90 LABELS native-loopback)

add_test(NAME native_loopback_setup COMMAND loopback_contract --setup)
set_tests_properties(native_loopback_setup PROPERTIES TIMEOUT 30 LABELS native-loopback)

add_test(NAME native_loopback_connect COMMAND loopback_contract --connect)
set_tests_properties(native_loopback_connect PROPERTIES TIMEOUT 30 LABELS native-loopback)

add_test(NAME native_loopback_accept COMMAND loopback_contract --accept)
set_tests_properties(native_loopback_accept PROPERTIES TIMEOUT 30 LABELS native-loopback)

add_test(NAME native_loopback_readable_stop COMMAND loopback_contract --readable-stop)
set_tests_properties(native_loopback_readable_stop PROPERTIES TIMEOUT 30 LABELS native-loopback)

add_test(NAME native_loopback_writable_stop COMMAND loopback_contract --writable-stop)
set_tests_properties(native_loopback_writable_stop PROPERTIES TIMEOUT 90 LABELS native-loopback)

add_test(NAME native_loopback_half_close COMMAND loopback_contract --half-close)
set_tests_properties(native_loopback_half_close PROPERTIES TIMEOUT 30 LABELS native-loopback)

add_test(NAME native_loopback_reset COMMAND loopback_contract --reset)
set_tests_properties(native_loopback_reset PROPERTIES TIMEOUT 30 LABELS native-loopback)

add_test(NAME native_loopback_send_reset COMMAND loopback_contract --send-reset)
set_tests_properties(native_loopback_send_reset PROPERTIES TIMEOUT 30 LABELS native-loopback)

add_test(NAME native_loopback_waits COMMAND loopback_contract --waits)
set_tests_properties(native_loopback_waits PROPERTIES TIMEOUT 30 LABELS native-loopback)

add_test(NAME native_loopback_resume COMMAND loopback_contract --resume)
set_tests_properties(native_loopback_resume PROPERTIES TIMEOUT 90 LABELS native-loopback)

add_test(NAME native_loopback_restart COMMAND loopback_contract --restart)
set_tests_properties(native_loopback_restart PROPERTIES TIMEOUT 30 LABELS native-loopback)

add_test(NAME legacy_to_native_handoff COMMAND loopback_contract --legacy-handoff)
set_tests_properties(legacy_to_native_handoff PROPERTIES TIMEOUT 30 LABELS "legacy-characterization;native-loopback")

add_test(NAME legacy_to_native_recovery COMMAND loopback_contract --legacy-recovery)
set_tests_properties(legacy_to_native_recovery PROPERTIES TIMEOUT 105 LABELS "legacy-characterization;native-loopback")

# Configure independent parents so a cached opt-in cannot mask the default.
foreach(mode IN ITEMS default enabled)
    set(consumer_args --build-target SERVER)
    if(mode STREQUAL "enabled")
        set(consumer_args --build-target consumer_checks
            --test-command "${CMAKE_CTEST_COMMAND}" -C "$<CONFIG>" --no-tests=error -V)
    endif()
    add_test(NAME fetchcontent_${mode} COMMAND ${CMAKE_CTEST_COMMAND}
        --build-and-test "${CMAKE_CURRENT_SOURCE_DIR}/consumer"
                         "${CMAKE_CURRENT_BINARY_DIR}/consumer-${mode}"
        --build-generator "${CMAKE_GENERATOR}"
        --build-options "-DNETWORKING_SOURCE=${CMAKE_SOURCE_DIR}"
            "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
            "-DCMAKE_BUILD_TYPE=$<CONFIG>" "-DOPT_IN=$<STREQUAL:${mode},enabled>"
        ${consumer_args})
    set_tests_properties(fetchcontent_${mode} PROPERTIES TIMEOUT 90 LABELS consumer)
endforeach()

add_test(NAME installed_loopback COMMAND "${CMAKE_COMMAND}"
    "-DSOURCE=${CMAKE_SOURCE_DIR}" "-DGENERATOR=${CMAKE_GENERATOR}"
    "-DCOMPILER=${CMAKE_CXX_COMPILER}" "-DCONFIG=$<CONFIG>"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/installed/run.cmake")
set_tests_properties(installed_loopback PROPERTIES TIMEOUT 90 LABELS consumer)
