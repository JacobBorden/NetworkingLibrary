#include <tcp/loopback.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>

namespace {
using namespace Networking::tcp;

bool check_direction(Socket& sender, Socket& receiver, std::byte mask, Deadline deadline) {
    std::array<std::byte, 256> payload, received;
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<std::byte>(i) ^ mask;
        received[i] = ~payload[i]; // Every byte must be overwritten, including NUL.
    }

    const auto sent = sender.send_all(payload, deadline);
    if (sent.status != Status::complete || sent.error || sent.bytes != payload.size()) {
        std::puts("send_all did not complete with the exact byte count");
        return false;
    }
    const auto read = receiver.receive_exact(received, deadline);
    if (read.status != Status::complete || read.error || read.bytes != payload.size()) {
        std::puts("receive_exact did not complete with the exact byte count");
        return false;
    }
    if (received != payload) {
        std::puts("received bytes differ from the payload");
        return false;
    }
    return true;
}
} // namespace

int main() {
    using namespace Networking::tcp;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    auto listener = Listener::listen();
    if (listener.status != Status::complete || listener.error) {
        std::puts("listen failed");
        return 1;
    }
    auto client = Socket::connect(listener.owner.port(), deadline);
    if (client.status != Status::complete || client.error) {
        std::puts("connect failed");
        return 1;
    }
    auto peer = listener.owner.accept(deadline);
    if (peer.status != Status::complete || peer.error) {
        std::puts("accept failed");
        return 1;
    }

    // Use different byte orders so a replay cannot pass as a reply.
    if (!check_direction(client.owner, peer.owner, std::byte{0x41}, deadline)) {
        std::puts("client to server failed");
        return 1;
    }
    if (!check_direction(peer.owner, client.owner, std::byte{0xa5}, deadline)) {
        std::puts("server to client failed");
        return 1;
    }
    std::puts("All 256 byte values matched in both directions");
}
