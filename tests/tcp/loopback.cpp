#include "tcp/loopback.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <netinet/in.h>
#include <set>
#include <stdexcept>
#include <sys/socket.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <vector>

using namespace Networking::tcp;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Bytes = std::vector<std::byte>;
static_assert(!std::is_copy_constructible_v<Socket> && !std::is_copy_assignable_v<Listener>);
static_assert(std::is_nothrow_move_assignable_v<Socket> && std::is_nothrow_move_constructible_v<Listener>);

void check(bool ok, const char* name) {
    if (!ok) {
        std::cerr << "FAIL " << name << '\n';
        std::exit(1);
    }
}

// Creation and close are serialized on the test thread. Observe every acquire
// and release, including temporary sockets that fail during setup.
std::set<int> live;
int accepted_fd = -1;
int client_fd = -1;
extern "C" int __real_socket(int, int, int);
extern "C" int __real_accept4(int, sockaddr*, socklen_t*, int);
extern "C" int __real_close(int);

extern "C" int __wrap_socket(int domain, int type, int protocol) {
    const int fd = __real_socket(domain, type, protocol);
    if (fd >= 0)
        check(live.insert(fd).second, "unique socket");
    return client_fd = fd;
}

extern "C" int __wrap_accept4(int listener, sockaddr* addr, socklen_t* size, int flags) {
    const int fd = __real_accept4(listener, addr, size, flags);
    if (fd >= 0)
        check(live.insert(fd).second, "unique accepted socket");
    return accepted_fd = fd;
}

extern "C" int __wrap_close(int fd) {
    check(live.erase(fd) == 1, "exactly one close");
    const int result = __real_close(fd);
    check(result == 0, "close succeeded");
    return result;
}

// Keep the real TCP stream and force individual syscall outcomes.
struct Script {
    bool fragment = false;
    bool zero_send = false;
    bool fail_after_write = false;
    int read_error = 0;
    int writes = 0;
    int reads = 0;
    std::stop_source* stop_after_read = nullptr;
};
thread_local Script script;
extern "C" ssize_t __real_send(int, const void*, size_t, int);
extern "C" ssize_t __real_recv(int, void*, size_t, int);

extern "C" ssize_t __wrap_send(int fd, const void* data, size_t n, int flags) {
    check(n > 0 && n <= 65536 && (flags & MSG_NOSIGNAL), "bounded send without SIGPIPE");
    ++script.writes;
    if (script.zero_send)
        return 0;
    if (script.fail_after_write) {
        if (script.writes == 1)
            return __real_send(fd, data, 1, flags);
        errno = EPIPE;
        return -1;
    }
    if (script.fragment) {
        if (script.writes == 1) {
            errno = EINTR;
            return -1;
        }
        n = std::min<size_t>(2, n);
    }
    return __real_send(fd, data, n, flags);
}

extern "C" ssize_t __wrap_recv(int fd, void* data, size_t n, int flags) {
    check(n > 0 && n <= 65536, "bounded receive");
    ++script.reads;
    if (script.read_error) {
        errno = script.read_error;
        return -1;
    }
    if (script.fragment) {
        if (script.reads == 1) {
            errno = EINTR;
            return -1;
        }
        n = std::min<size_t>(3, n);
    }
    const auto count = __real_recv(fd, data, n, flags);
    if (count > 0 && script.stop_after_read)
        script.stop_after_read->request_stop();
    return count;
}

Deadline limit() { return Clock::now() + 3s; }

bool matches(Transfer result, size_t bytes, Status status = Status::complete, int error = 0) {
    return result.bytes == bytes && result.status == status && result.error.value() == error;
}

template<class T>
T acquire(Acquisition<T> result) {
    check(result.status == Status::complete && !result.error && result.owner.is_open(), "acquire");
    return std::move(result.owner);
}

struct Pair {
    Listener listener = acquire(Listener::listen());
    Socket client = acquire(Socket::connect(listener.port(), limit()));
    Socket server = acquire(listener.accept(limit()));
};

void exchange_bytes(Socket& from, Socket& to, const Bytes& data, const char* name) {
    Bytes received(data.size(), std::byte{0xff});
    check(matches(from.send_all(data, limit()), data.size()), name);
    check(matches(to.receive_exact(received, limit()), data.size()) && received == data, name);
}

void large_transfer(Socket& from, Socket& to, const Bytes& data) {
    Bytes received(data.size());
    const auto deadline = limit();
    std::jthread reader([&] {
        check(matches(to.receive_exact(received, deadline), data.size()), "large receive");
    });
    check(matches(from.send_all(data, deadline), data.size()), "large send");
    reader.join();
    check(received == data, "large bytes");
}

void byte_contract() {
    Pair p;
    Listener moved(std::move(p.listener));
    check(!p.listener.is_open() && !p.listener.port() && moved.port() > 0, "listener move");
    moved.close();
    moved.close();
    Socket client;
    client = std::move(p.client);
    check(!p.client.is_open() && live.size() == 2, "accepted socket outlives listener");

    Bytes all(256);
    for (size_t i = 0; i < all.size(); ++i)
        all[i] = static_cast<std::byte>(i);
    for (bool reverse : {false, true}) {
        auto& from = reverse ? client : p.server;
        auto& to = reverse ? p.server : client;
        script = {};
        exchange_bytes(from, to, {}, "empty");
        check(!script.writes && !script.reads, "empty skips syscalls");
        exchange_bytes(from, to, {std::byte{'A'}, std::byte{}, std::byte{'B'}}, "embedded NUL");
        exchange_bytes(from, to, all, "every-byte payload starts with NUL");
        for (size_t n : {511, 512, 513})
            exchange_bytes(from, to, Bytes(n, std::byte{'x'}), "ASCII boundary");

        script = {.fragment = true};
        exchange_bytes(from, to, {std::byte{'a'}, std::byte{'b'}, std::byte{'c'},
                                  std::byte{'d'}, std::byte{'e'}, std::byte{'f'}}, "fragmented abcdef");
        check(script.writes >= 4 && script.reads >= 3, "EINTR and short writes/reads");
        script = {.zero_send = true};
        check(matches(from.send_all(all, limit()), 0, Status::error, EIO) && script.writes == 1,
              "zero send terminates");
        script = {.read_error = ECONNRESET};
        Bytes untouched(3, std::byte{42});
        try {
            check(matches(to.receive_exact(untouched, limit()), 0, Status::error, ECONNRESET)
                  && untouched == Bytes(3, std::byte{42}), "negative recv before resize");
        } catch (const std::length_error&) {
            check(false, "negative recv before resize");
        }
        script = {};
    }

    static const Bytes large = [] {
        Bytes bytes(4 * 1024 * 1024 + 1);
        for (size_t i = 0; i < bytes.size(); ++i)
            bytes[i] = static_cast<std::byte>((i * 37 + (i >> 16)) & 255);
        return bytes;
    }();
    for (int fd : {client_fd, accepted_fd}) {
        for (int option : {SO_SNDBUF, SO_RCVBUF}) {
            const int cap = 256 * 1024;
            check(::setsockopt(fd, SOL_SOCKET, option, &cap, sizeof(cap)) == 0, "cap socket buffer");
            int size = 0;
            socklen_t length = sizeof(size);
            check(::getsockopt(fd, SOL_SOCKET, option, &size, &length) == 0
                  && static_cast<size_t>(size) < large.size(), "payload exceeds socket buffer");
        }
    }
    large_transfer(client, p.server, large);
    large_transfer(p.server, client, large);
    client.close();
    client.close();
    check(live.size() == 1, "socket close idempotent");
}

void outcomes() {
    Pair p;
    std::array<std::byte, 2> buffer{};
    const std::array prefix{std::byte{'A'}};
    script = {.fail_after_write = true};
    check(matches(p.client.send_all(buffer, limit()), 1, Status::error, EPIPE)
          && p.client.is_open(), "partial send retains count and owner");
    script = {};
    check(matches(p.server.receive_some(buffer, limit()), 1, Status::progress), "partial send delivered");

    auto put = [&] {
        check(matches(p.client.send_some(prefix, limit()), 1, Status::progress), "send some");
    };
    put();
    check(matches(p.server.receive_some(buffer, limit()), 1, Status::progress)
          && buffer[0] == prefix[0], "receive some");

    put();
    const auto deadline = Clock::now() + 20ms;
    const auto partial = p.server.receive_exact(buffer, deadline);
    const auto now = Clock::now();
    check(matches(partial, 1, Status::timeout) && buffer[0] == prefix[0]
          && now >= deadline && now <= deadline + 100ms, "timeout retains partial progress");

    for (bool final : {false, true}) {
        std::stop_source source;
        put();
        script = {.stop_after_read = &source};
        const auto result = p.server.receive_exact(std::span(buffer).first(final ? 1 : 2),
                                                   limit(), source.get_token());
        script = {};
        check(source.stop_requested() && matches(result, 1, final ? Status::complete : Status::cancelled),
              "stop during successful read");
    }

    put();
    std::stop_source source;
    source.request_stop();
    check(matches(p.server.receive_exact(buffer, Clock::now(), source.get_token()), 0, Status::cancelled),
          "stop before expiry");
    check(matches(p.server.receive_some(buffer, Clock::now()), 0, Status::timeout), "expiry before ready data");
    p.client.close();
    check(matches(p.server.receive_exact(buffer, limit()), 1, Status::eof)
          && buffer[0] == prefix[0] && p.server.is_open(), "EOF retains partial progress and owner");
    check(matches(p.server.receive_some(buffer, limit()), 0, Status::eof), "orderly EOF");
    check(matches(p.client.send_all({}, Clock::now(), source.get_token()), 0), "empty before invalid");
    check(matches(p.client.receive_exact(buffer, Clock::now(), source.get_token()), 0, Status::error, EBADF),
          "invalid before stop");
}

void connection_contract() {
    auto listener = acquire(Listener::listen());
    const auto port = listener.port();
    auto conflict = Listener::listen(port);
    check(!conflict.owner.is_open() && conflict.error.value() == EADDRINUSE, "failed bind cleanup");
    auto timeout = listener.accept(Clock::now() + 2ms);
    check(timeout.status == Status::timeout && !timeout.owner.is_open(), "accept timeout");
    std::stop_source stop;
    stop.request_stop();
    check(listener.accept(limit(), stop.get_token()).status == Status::cancelled, "cancel accept");
    check(Socket::connect(port, limit(), stop.get_token()).status == Status::cancelled, "cancel connect");
    check(Socket::connect(port, Clock::now()).status == Status::timeout, "expired connect");
    check(Socket::connect(0, limit()).error.value() == EINVAL && Listener::listen(65536).error.value() == EINVAL,
          "invalid ports");
    listener.close();
    auto rebound = acquire(Listener::listen(port));
    check(rebound.port() == port, "same port restart");

    // Reserve a non-listening endpoint so no other process can race the refusal.
    const int reserved = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof(address);
    auto* addr = reinterpret_cast<sockaddr*>(&address);
    check(::bind(reserved, addr, size) == 0 && ::getsockname(reserved, addr, &size) == 0, "reserve port");
    auto refused = Socket::connect(ntohs(address.sin_port), limit());
    check(refused.status == Status::error && refused.error.value() == ECONNREFUSED && !refused.owner.is_open(),
          "connection refusal");
    ::close(reserved);

    Pair p;
    Socket replacement = acquire(Socket::connect(port, limit()));
    const auto count = live.size();
    replacement = std::move(p.client);
    check(!p.client.is_open() && live.size() == count - 1, "move assignment released old socket");
    const linger reset{1, 0};
    check(::setsockopt(accepted_fd, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)) == 0, "reset setup");
    p.server.close();
    std::array<std::byte, 1> data{};
    check(matches(replacement.receive_exact(data, limit()), 0, Status::error, ECONNRESET), "peer reset");
    check(matches(replacement.send_all(data, limit()), 0, Status::error, EPIPE), "broken pipe without SIGPIPE");
}

auto fd_count() {
    return std::distance(std::filesystem::directory_iterator("/proc/self/fd"),
                         std::filesystem::directory_iterator{});
}

int main() {
    const auto before = fd_count();
    for (int iteration = 0; iteration < 100; ++iteration) {
        byte_contract();
        outcomes();
        connection_contract();
        check(live.empty() && fd_count() == before, "no descriptor growth");
    }
    std::cout << "PASS 100 Linux loopback iterations including all five legacy gaps and descriptor checks\n";
}
