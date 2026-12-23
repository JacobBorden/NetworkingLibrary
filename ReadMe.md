# Networking Library for C++

The experimental `Networking::tcp` API transfers byte spans over IPv4 on
127.0.0.1. It requires Linux, GCC or Clang with C++20 support, and CMake 3.20
or newer. The legacy `CLIENT` and `SERVER` targets remain available. Their
string-based calls cannot safely round-trip arbitrary binary payloads.

## Send and receive binary data on loopback

Save the example as `main.cpp`. It opens an ephemeral loopback port, connects
a client and sends `00 ff 41` in each direction. Both peers check the byte
count and contents. Connect, accept and both transfers share one three-second
deadline.

<!-- loopback-example -->
```cpp
#include <tcp/loopback.h>

#include <array>
#include <chrono>
#include <cstdio>

using namespace Networking::tcp;

namespace {
bool exchange_bytes(Socket& sender, Socket& receiver, Deadline deadline) {
    constexpr std::array payload{std::byte{0}, std::byte{0xff}, std::byte{0x41}};
    std::array<std::byte, payload.size()> buffer{};
    const auto sent = sender.send_all(payload, deadline);
    if (sent.status != Status::complete || sent.bytes != payload.size() || sent.error)
        return false;
    const auto received = receiver.receive_exact(buffer, deadline);
    return received.status == Status::complete && received.bytes == payload.size()
        && !received.error && buffer == payload;
}
} // namespace

int main() {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    auto listener = Listener::listen();
    if (listener.status != Status::complete) {
        std::puts("listen failed");
        return 1;
    }
    auto client = Socket::connect(listener.owner.port(), deadline);
    if (client.status != Status::complete) {
        std::puts("connect failed");
        return 1;
    }
    auto peer = listener.owner.accept(deadline);
    if (peer.status != Status::complete) {
        std::puts("accept failed");
        return 1;
    }
    if (!exchange_bytes(client.owner, peer.owner, deadline)
        || !exchange_bytes(peer.owner, client.owner, deadline)) {
        std::puts("binary exchange failed");
        return 1;
    }
    std::puts("Loopback binary exchange passed");
}
```

Success prints `Loopback binary exchange passed`. Each socket has one owner
and closes when that owner leaves scope. This example stops on any incomplete
transfer. To resume after a timeout or cancellation, use the returned byte
count to skip the transferred prefix and supply a new deadline. Serialize
operations on each owner, including close.

## Build the example

Put this `CMakeLists.txt` beside `main.cpp` in a separate directory. Set
`NETWORKING_SOURCE` to the absolute path of a local checkout of this revision.
The opt-in must come before the library is added. The target supplies the
public include path and the C++20 requirement.

```cmake
cmake_minimum_required(VERSION 3.20)
project(LoopbackExample LANGUAGES CXX)
set(NETWORKINGLIBRARY_ENABLE_LOOPBACK ON)
add_subdirectory("${NETWORKING_SOURCE}" networking)
add_executable(example main.cpp)
target_link_libraries(example PRIVATE NetworkingLibrary::loopback)
```

From the example directory, run

```sh
cmake -S . -B build -DNETWORKING_SOURCE=/absolute/path/to/NetworkingLibrary
cmake --build build --target example
./build/example
```

The library's `fetchcontent_enabled` and `installed_loopback` tests compile
the C++ block above and run it against the source and relocated package.
Both also run a separate test that checks all 256 byte values in each direction.
See the [loopback contract](src/tcp/README.md) for FetchContent and install
instructions, status codes, cancellation and restart behavior. This candidate
does not provide remote listeners, IPv6, UDP, file helpers or Windows support.
