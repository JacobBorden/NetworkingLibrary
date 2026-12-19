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
    std::puts("FetchContent loopback binary exchange passed");
}
