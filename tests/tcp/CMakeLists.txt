find_package(Threads REQUIRED)
add_executable(loopback_contract loopback.cpp)
target_link_libraries(loopback_contract PRIVATE networking_loopback Threads::Threads)
target_link_options(loopback_contract PRIVATE
    -Wl,--wrap=send -Wl,--wrap=recv -Wl,--wrap=socket -Wl,--wrap=accept4 -Wl,--wrap=close)
add_test(NAME native_loopback_contract COMMAND loopback_contract)
set_tests_properties(native_loopback_contract PROPERTIES TIMEOUT 90 LABELS native-loopback)
