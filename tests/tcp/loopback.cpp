#include "tcp/loopback.h"
#include "server/server.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <netinet/in.h>
#include <poll.h>
#include <semaphore>
#include <set>
#include <stdexcept>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <utility>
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
int socket_calls = 0;
bool fail_next_socket = false;
extern "C" int __real_socket(int, int, int);
extern "C" int __real_accept4(int, sockaddr*, socklen_t*, int);
extern "C" int __real_close(int);

extern "C" int __wrap_socket(int domain, int type, int protocol) {
    ++socket_calls;
    if (std::exchange(fail_next_socket, false)) {
        errno = EMFILE;
        return -1;
    }
    const int fd = __real_socket(domain, type, protocol);
    if (fd >= 0)
        check(live.insert(fd).second, "unique socket");
    return client_fd = fd;
}

// Force a single accept error or route a queued connection through ppoll.
struct AcceptFault {
    int listener;
    int accept_error;
    int poll_error;
};
thread_local AcceptFault* accept_fault = nullptr;

extern "C" int __wrap_accept4(int listener, sockaddr* addr, socklen_t* size, int flags) {
    if (accept_fault && accept_fault->accept_error) {
        check(listener == accept_fault->listener, "accept on original listener");
        errno = std::exchange(accept_fault->accept_error, 0);
        return -1;
    }
    const int fd = __real_accept4(listener, addr, size, flags);
    if (fd >= 0)
        check(live.insert(fd).second, "unique accepted socket");
    return accepted_fd = fd;
}

// Inject one failure on the test thread, leaving earlier setup calls real.
enum class SetupStep { reuse, bind, listen, name, connect, poll, query, pending_error };
struct SetupFailure {
    SetupStep step;
    int error;
    const char* name;
    int fd = -1;
};
thread_local SetupFailure* setup_failure = nullptr;

bool fail_setup(SetupStep step, int fd) {
    if (!setup_failure)
        return false;
    check(setup_failure->fd == -1, "setup stopped at first error");
    if (step != setup_failure->step)
        return false;
    check(live.contains(fd), "setup on live socket");
    setup_failure->fd = fd;
    errno = setup_failure->error;
    return true;
}

extern "C" int __real_setsockopt(int, int, int, const void*, socklen_t);
extern "C" int __real_bind(int, const sockaddr*, socklen_t);
extern "C" int __real_listen(int, int);
extern "C" int __real_getsockname(int, sockaddr*, socklen_t*);

extern "C" int __wrap_setsockopt(int fd, int level, int option, const void* value, socklen_t size) {
    if (level == SOL_SOCKET && option == SO_REUSEADDR && fail_setup(SetupStep::reuse, fd))
        return -1;
    return __real_setsockopt(fd, level, option, value, size);
}

extern "C" int __wrap_bind(int fd, const sockaddr* address, socklen_t size) {
    return fail_setup(SetupStep::bind, fd) ? -1 : __real_bind(fd, address, size);
}

extern "C" int __wrap_listen(int fd, int backlog) {
    return fail_setup(SetupStep::listen, fd) ? -1 : __real_listen(fd, backlog);
}

extern "C" int __wrap_getsockname(int fd, sockaddr* address, socklen_t* size) {
    return fail_setup(SetupStep::name, fd) ? -1 : __real_getsockname(fd, address, size);
}

extern "C" int __real_connect(int, const sockaddr*, socklen_t);
extern "C" int __real_getsockopt(int, int, int, void*, socklen_t*);

extern "C" int __wrap_connect(int fd, const sockaddr* address, socklen_t size) {
    if (fail_setup(SetupStep::connect, fd))
        return -1;
    const int result = __real_connect(fd, address, size);
    if (setup_failure && result == 0) {
        // Exercise the pending path even on immediate loopback success.
        errno = EINPROGRESS;
        return -1;
    }
    return result;
}

extern "C" int __wrap_getsockopt(int fd, int level, int option, void* value, socklen_t* size) {
    if (setup_failure) {
        check(level == SOL_SOCKET && option == SO_ERROR && *size == sizeof(int), "connect status query");
        if (fail_setup(SetupStep::query, fd))
            return -1;
        if (fail_setup(SetupStep::pending_error, fd)) {
            *static_cast<int*>(value) = setup_failure->error;
            errno = EINVAL; // A successful query reports the connection error through its output.
            return 0;
        }
    }
    return __real_getsockopt(fd, level, option, value, size);
}

extern "C" int __wrap_close(int fd) {
    check(live.erase(fd) == 1, "exactly one close");
    const int result = __real_close(fd);
    check(result == 0, "close succeeded");
    if (setup_failure && setup_failure->fd == fd)
        errno = EIO; // Cleanup must not replace the original setup error.
    return result;
}

// Keep the real TCP stream and force individual syscall outcomes.
struct Script {
    bool fragment = false;
    bool zero_send = false;
    bool fail_after_write = false;
    int read_error = 0;
    int writes = 0;
    size_t bytes_sent = 0;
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
    const auto count = __real_send(fd, data, n, flags);
    if (count > 0)
        script.bytes_sent += static_cast<size_t>(count);
    return count;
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
T acquire(Acquisition<T> result, const char* name = "acquire") {
    check(result.status == Status::complete && !result.error && result.owner.is_open(), name);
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

const Bytes& large_payload() {
    static const Bytes large = [] {
        Bytes bytes(4 * 1024 * 1024 + 1);
        for (size_t i = 0; i < bytes.size(); ++i)
            bytes[i] = static_cast<std::byte>((i * 37 + (i >> 16)) & 255);
        return bytes;
    }();
    return large;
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

    const auto& large = large_payload();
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

// Observe a real idle poll before requesting stop. No other thread touches the
// owner, and no readiness result or clock value is injected.
struct WaitProbe {
    short events;
    bool idle = false;
    std::stop_source* stop_on_ready = nullptr;
    Deadline requested{};
    int writes_at_stop = 0;
    std::binary_semaphore blocked{0};
};
thread_local WaitProbe* probe = nullptr;

extern "C" int __real_ppoll(pollfd*, nfds_t, const timespec*, const sigset_t*);
extern "C" int __wrap_ppoll(pollfd* fds, nfds_t count, const timespec* timeout, const sigset_t* mask) {
    if (probe) {
        if (probe->events == 0)
            check(count == 0 && live.empty(), "no descriptor held between bind attempts");
        else
            check(count == 1 && fds[0].events == probe->events, "wait direction");
        check(timeout && timeout->tv_sec == 0 && timeout->tv_nsec > 0
              && timeout->tv_nsec <= 10'000'000, "bounded poll interval");
    }
    const int result = __real_ppoll(fds, count, timeout, mask);
    if (accept_fault && accept_fault->poll_error && result > 0) {
        check(count == 1 && fds[0].fd == accept_fault->listener &&
              fds[0].events == POLLIN && (fds[0].revents & POLLIN), "queued client ready");
        errno = std::exchange(accept_fault->poll_error, 0);
        return -1;
    }
    if (setup_failure && result > 0) {
        check(count == 1 && fds[0].events == POLLOUT, "connect wait direction");
        if (fail_setup(SetupStep::poll, fds[0].fd))
            return -1;
    }
    // Observe the first real readiness wake after an idle poll, before any retry.
    if (probe && probe->stop_on_ready && probe->idle && result > 0
        && (fds[0].revents & probe->events) && !probe->stop_on_ready->stop_requested()) {
        probe->writes_at_stop = script.writes;
        probe->requested = Clock::now();
        probe->stop_on_ready->request_stop();
    }
    if (probe && !probe->idle && result == 0) {
        probe->idle = true;
        probe->blocked.release();
    }
    return result;
}

template<class Operation>
auto blocked_operation(short events, Status expected, const char* name, Operation operation) {
    WaitProbe wait{events};
    std::stop_source source;
    Deadline requested{};
    std::jthread canceller;
    if (expected == Status::cancelled) {
        canceller = std::jthread([&] {
            if (wait.blocked.try_acquire_for(3s)) {
                requested = Clock::now();
                source.request_stop();
            }
        });
    }
    // Give the listener time to retry more than once under the same deadline.
    const auto budget = events == 0 ? 235ms : 35ms;
    const auto deadline = expected == Status::timeout ? Clock::now() + budget : limit();
    probe = &wait;
    auto result = operation(deadline, source.get_token());
    const auto finished = Clock::now();
    probe = nullptr;
    if (canceller.joinable())
        canceller.join();
    const auto boundary = expected == Status::timeout ? deadline : requested;
    if (!wait.idle || result.status != expected || result.error
        || finished < boundary || finished > boundary + 100ms) {
        std::cerr << name << " expected " << (expected == Status::timeout ? "timeout" : "cancellation")
                  << ", idle poll=" << wait.idle << ", status=" << static_cast<int>(result.status)
                  << ", errno=" << result.error.value() << ", delay (ms)="
                  << std::chrono::duration_cast<std::chrono::milliseconds>(finished - boundary).count()
                  << '\n';
        check(false, name);
    }
    return result;
}

void cancel_on_readable(bool client_sends) {
    Pair p;
    auto& sender = client_sends ? p.client : p.server;
    auto& receiver = client_sends ? p.server : p.client;
    const int receiver_fd = client_sends ? accepted_fd : client_fd;
    const auto deadline = limit();
    const Bytes payload{std::byte{}, std::byte{0xff}, std::byte{'A'},
                        std::byte{'B'}, std::byte{}, std::byte{0xfe}};
    const auto prefix = std::span(payload).first(3);
    const auto suffix = std::span(payload).subspan(prefix.size());
    check(matches(sender.send_all(prefix, deadline), prefix.size()), "send prefix before cancellation");

    std::stop_source stop;
    WaitProbe wait{.events = POLLIN, .stop_on_ready = &stop};
    Bytes buffer(payload.size(), std::byte{42});
    Transfer read;
    std::jthread reader([&] {
        probe = &wait;
        read = receiver.receive_exact(buffer, deadline, stop.get_token());
        probe = nullptr;
    });
    check(wait.blocked.try_acquire_until(deadline), "reader waited for missing suffix");
    check(matches(sender.send_all(suffix, deadline), suffix.size()), "make suffix readable");
    reader.join();

    check(stop.stop_requested() && matches(read, prefix.size(), Status::cancelled),
          "stop on readability preserves partial count before retry");
    check(std::equal(prefix.begin(), prefix.end(), buffer.begin()) &&
          std::all_of(buffer.begin() + read.bytes, buffer.end(), [](auto b) { return b == std::byte{42}; }),
          "cancelled read leaves suffix untouched");
    check(receiver.is_open() && live.contains(receiver_fd), "cancelled read retains socket");
    sender.close();
    check(matches(receiver.receive_exact(std::span(buffer).subspan(read.bytes), deadline), suffix.size())
          && buffer == payload, "resume queued binary suffix exactly once");
    check(matches(receiver.receive_some(buffer, deadline), 0, Status::eof), "EOF after resumed suffix");
}

// Only the fixture uses the observed descriptor to emulate a peer sending FIN.
// Both directions transfer data through the public socket API.
void peer_half_close(bool client_sends) {
    Pair p;
    auto& sender = client_sends ? p.client : p.server;
    auto& receiver = client_sends ? p.server : p.client;
    const int sender_fd = client_sends ? client_fd : accepted_fd;
    const auto deadline = limit();
    Bytes request(1024);
    for (size_t i = 0; i < request.size(); ++i)
        request[i] = static_cast<std::byte>(i % 256);

    check(matches(sender.send_all(request, deadline), request.size()), "binary request before FIN");
    check(::shutdown(sender_fd, SHUT_WR) == 0, "half-close sending side");
    Bytes buffer(request.size() + 1, std::byte{42});
    check(matches(receiver.receive_exact(buffer, deadline), request.size(), Status::eof),
          "FIN reports partial count and EOF");
    check(std::equal(request.begin(), request.end(), buffer.begin()) && buffer.back() == std::byte{42},
          "FIN preserves binary prefix and untouched suffix");

    std::array guard{std::byte{42}};
    check(matches(receiver.receive_some(guard, deadline), 0, Status::eof) && guard.front() == std::byte{42},
          "persistent EOF leaves storage untouched");
    check(sender.is_open() && receiver.is_open() && live.contains(client_fd) && live.contains(accepted_fd),
          "half-close retains both owners");
    check(matches(sender.send_all(request, deadline), 0, Status::error, EPIPE),
          "write after local SHUT_WR returns broken pipe");

    const Bytes reply(request.rbegin(), request.rend());
    check(matches(receiver.send_all(reply, deadline), reply.size()), "send reply after EOF");
    receiver.close();
    Bytes received(reply.size());
    check(matches(sender.receive_exact(received, deadline), reply.size()) && received == reply,
          "complete binary reply before reverse EOF");
    check(matches(sender.receive_some(guard, deadline), 0, Status::eof) && sender.is_open(),
          "orderly reverse EOF retains sender");
}

// Reset only after the reader has drained the prefix and waited for more.
// The test thread owns all closes, and each socket has just one caller.
void reset_after_progress(bool client_sends) {
    Pair p;
    auto& sender = client_sends ? p.client : p.server;
    auto& receiver = client_sends ? p.server : p.client;
    const int sender_fd = client_sends ? client_fd : accepted_fd;
    const int receiver_fd = client_sends ? accepted_fd : client_fd;
    const linger reset{1, 0};
    check(::setsockopt(sender_fd, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)) == 0,
          "configure abortive close");

    const Bytes prefix{std::byte{}, std::byte{0xff}, std::byte{'A'}};
    const auto deadline = limit();
    check(matches(sender.send_all(prefix, deadline), prefix.size()), "send prefix before reset");
    Bytes buffer(prefix.size() + 1, std::byte{42});
    Transfer read;
    WaitProbe wait{POLLIN};
    std::jthread reader([&] {
        probe = &wait;
        read = receiver.receive_exact(buffer, deadline);
        probe = nullptr;
    });
    const bool blocked = wait.blocked.try_acquire_until(deadline);
    sender.close();
    reader.join();

    check(blocked, "receive waited for suffix before reset");
    check(read.status == Status::error && read.error == std::error_code(ECONNRESET, std::generic_category()),
          "partial receive reports peer reset");
    check(read.bytes == prefix.size() && std::equal(prefix.begin(), prefix.end(), buffer.begin())
          && buffer.back() == std::byte{42}, "reset preserves count, binary prefix and untouched suffix");
    check(receiver.is_open() && live.contains(receiver_fd), "reset retains receiving owner");
    check(matches(receiver.send_all(prefix, deadline), 0, Status::error, EPIPE),
          "send after partial receive reset returns broken pipe");
}

void blocked_setup(Status expected) {
    auto listener = acquire(Listener::listen());
    const int fd = client_fd; // Last socket created by Listener::listen.
    const auto accepted = blocked_operation(POLLIN, expected, "blocked accept",
        [&](Deadline deadline, std::stop_token stop) { return listener.accept(deadline, stop); });
    check(!accepted.owner.is_open() && listener.is_open(), "accept retained listener");

    // Linux admits one queued connection at backlog zero. Keep it unaccepted
    // so the next nonblocking connect really waits for write readiness.
    check(::listen(fd, 0) == 0, "limit accept queue");
    auto queued = acquire(Socket::connect(listener.port(), limit()));
    const auto before = live;
    const auto pending = blocked_operation(POLLOUT, expected, "pending connect",
        [&](Deadline deadline, std::stop_token stop) {
            return Socket::connect(listener.port(), deadline, stop);
        });
    check(!pending.owner.is_open() && live == before, "pending connect released temporary socket");
    auto peer = acquire(listener.accept(limit()));
    exchange_bytes(queued, peer, {std::byte{42}}, "queued connection survives");
}

void limit_buffers(int cap, int sender = client_fd, int receiver = accepted_fd) {
    check(::setsockopt(sender, SOL_SOCKET, SO_SNDBUF, &cap, sizeof(cap)) == 0
          && ::setsockopt(receiver, SOL_SOCKET, SO_RCVBUF, &cap, sizeof(cap)) == 0,
          "limit buffers for backpressure");
}

void cancel_on_writable(bool client_sends) {
    Pair p;
    auto& sender = client_sends ? p.client : p.server;
    auto& receiver = client_sends ? p.server : p.client;
    const int sender_fd = client_sends ? client_fd : accepted_fd;
    limit_buffers(128 * 1024, sender_fd, client_sends ? accepted_fd : client_fd);

    const auto data = std::span(large_payload());
    Bytes received(data.size() + 1);
    std::stop_source stop;
    WaitProbe wait{.events = POLLOUT, .stop_on_ready = &stop};
    const auto deadline = limit();
    std::jthread reader([&] {
        check(wait.blocked.try_acquire_until(deadline), "writer waited for buffer space");
        check(matches(receiver.receive_exact(received, deadline), data.size(), Status::eof),
              "EOF exactly after resumed send");
    });

    script = {};
    probe = &wait;
    const auto sent = sender.send_all(data, deadline, stop.get_token());
    const auto finished = Clock::now();
    probe = nullptr;
    check(stop.stop_requested() && finished - wait.requested <= 100ms,
          "bounded cancellation on write readiness");
    check(script.writes == wait.writes_at_stop, "no send attempt after writable stop");
    check(script.bytes_sent > 0 && script.bytes_sent < data.size()
          && matches(sent, script.bytes_sent, Status::cancelled),
          "writable stop preserves exact count accepted by send");
    check(sender.is_open() && live.contains(sender_fd), "cancelled send retains socket");

    const auto rest = data.subspan(sent.bytes);
    check(matches(sender.send_all(rest, deadline), rest.size()), "resume at cancelled send offset");
    sender.close();
    reader.join();
    check(std::equal(data.begin(), data.end(), received.begin()), "resumed writable bytes match");
}

// After a reset the peer may never see bytes queued locally. Sum positive
// send results independently of the prefix the peer actually reads.
void reset_during_send(bool client_sends) {
    Pair p;
    auto& sender = client_sends ? p.client : p.server;
    auto& receiver = client_sends ? p.server : p.client;
    const int sender_fd = client_sends ? client_fd : accepted_fd;
    const int receiver_fd = client_sends ? accepted_fd : client_fd;
    limit_buffers(32 * 1024, sender_fd, receiver_fd);
    const linger reset{1, 0};
    check(::setsockopt(receiver_fd, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)) == 0,
          "configure receiver reset");

    const auto& data = large_payload();
    const auto deadline = limit();
    Transfer sent;
    size_t committed = 0;
    WaitProbe wait{POLLOUT};
    std::jthread writer([&] {
        probe = &wait;
        sent = sender.send_all(data, deadline);
        committed = script.bytes_sent;
        probe = nullptr;
    });
    Bytes prefix(257);
    check(matches(receiver.receive_exact(prefix, deadline), prefix.size())
          && std::equal(prefix.begin(), prefix.end(), data.begin()), "binary prefix before send reset");
    const bool blocked = wait.blocked.try_acquire_until(deadline);
    receiver.close();
    writer.join();

    check(blocked, "send waited for write readiness before reset");
    check(sent.status == Status::error && sent.error == std::error_code(ECONNRESET, std::generic_category()),
          "partial send reports peer reset");
    check(committed >= prefix.size() && committed < data.size() && sent.bytes == committed,
          "reset preserves exact count of bytes accepted by send");
    check(sender.is_open() && live.contains(sender_fd), "reset retains sending owner");
    check(matches(sender.send_all(prefix, deadline), 0, Status::error, EPIPE),
          "send after partial send reset returns broken pipe");
}

void blocked_transfers(Status expected) {
    Pair p;
    const Bytes prefix{std::byte{42}, std::byte{}};
    check(matches(p.client.send_all(prefix, limit()), prefix.size()), "queue prefix");
    Bytes buffer(3, std::byte{99});
    const auto read = blocked_operation(POLLIN, expected, "blocked receive",
        [&](Deadline deadline, std::stop_token stop) {
            return p.server.receive_exact(buffer, deadline, stop);
        });
    check(read.bytes == prefix.size() && std::equal(prefix.begin(), prefix.end(), buffer.begin())
          && buffer.back() == std::byte{99} && p.server.is_open(), "receive preserves prefix and owner");

    // Withhold reads and cap both ends so a real send stalls after progress.
    limit_buffers(32 * 1024);
    const auto& data = large_payload();
    const auto sent = blocked_operation(POLLOUT, expected, "backpressured send",
        [&](Deadline deadline, std::stop_token stop) {
            return p.client.send_all(data, deadline, stop);
        });
    check(sent.bytes > 0 && sent.bytes < data.size() && p.client.is_open(), "partial send and owner");
    p.client.close();
    // Read one byte past the reported count. EOF must land exactly there.
    Bytes received(sent.bytes + 1);
    check(matches(p.server.receive_exact(received, limit()), sent.bytes, Status::eof)
          && std::equal(data.begin(), data.begin() + sent.bytes, received.begin()),
          "delivered bytes match committed send prefix");
}

// Interrupt both sides of one message. The receive offset counts from the
// start, while the interrupted send counts only bytes after the first chunk.
void resume_transfers(Status expected) {
    Pair p;
    limit_buffers(128 * 1024);
    const auto data = std::span(large_payload());
    constexpr size_t first = 513;
    Bytes received(data.size(), std::byte{0xff});
    check(matches(p.client.send_all(data.first(first), limit()), first), "send initial chunk");
    const auto read = blocked_operation(POLLIN, expected, "interrupt receive",
        [&](Deadline deadline, std::stop_token stop) {
            return p.server.receive_exact(received, deadline, stop);
        });
    check(read.bytes == first && p.server.is_open()
          && std::equal(data.begin(), data.begin() + first, received.begin()),
          "receive offset and prefix before resume");

    const auto rest = data.subspan(first);
    const auto sent = blocked_operation(POLLOUT, expected, "interrupt send",
        [&](Deadline deadline, std::stop_token stop) {
            return p.client.send_all(rest, deadline, stop);
        });
    check(sent.bytes > 0 && sent.bytes < rest.size() && p.client.is_open(),
          "send offset before resume");

    // Resume each owner with a fresh budget and no outstanding stop request.
    const auto deadline = limit();
    const auto unread = std::span(received).subspan(read.bytes);
    const auto unsent = rest.subspan(sent.bytes);
    std::jthread reader([&] {
        check(matches(p.server.receive_exact(unread, deadline), unread.size()), "resume receive");
    });
    check(matches(p.client.send_all(unsent, deadline), unsent.size()), "resume send");
    reader.join();
    check(std::equal(data.begin(), data.end(), received.begin()), "resumed message matches");
    p.client.close();
    std::array<std::byte, 1> extra{};
    check(matches(p.server.receive_some(extra, deadline), 0, Status::eof), "no trailing bytes after resume");
}

void close_from_server(Socket& server, Socket& client) {
    server.close();
    std::array<std::byte, 1> buffer{};
    check(matches(client.receive_some(buffer, limit()), 0, Status::eof), "server close delivers EOF");
    client.close();
}

void failed_listener_setup(SetupFailure failure) {
    const auto before = socket_calls;
    setup_failure = &failure;
    auto result = Listener::listen();
    setup_failure = nullptr;
    const std::error_code expected(failure.error, std::generic_category());
    check(failure.fd >= 0 && result.status == Status::error && result.error == expected, failure.name);
    check(socket_calls == before + 1 && live.empty(),
          "failed setup released its only socket before returning");
    check(!result.owner.is_open() && result.owner.port() == 0, "failed setup returned closed listener");

    auto listener = acquire(Listener::listen(), "listen after setup failure");
    check(client_fd == failure.fd, "next listener reused failed descriptor");
    result.owner.close();
    auto client = acquire(Socket::connect(listener.port(), limit()));
    auto server = acquire(listener.accept(limit()));
    const Bytes data{std::byte{}, std::byte{0xff}, std::byte{'A'}};
    exchange_bytes(client, server, data, "request after setup failure");
    exchange_bytes(server, client, data, "reply after setup failure");
    close_from_server(server, client);
}

void failed_client_setup(SetupFailure failure) {
    auto listener = acquire(Listener::listen());
    const auto before = socket_calls;
    setup_failure = &failure;
    auto result = Socket::connect(listener.port(), limit());
    setup_failure = nullptr;
    const std::error_code expected(failure.error, std::generic_category());
    check(failure.fd == client_fd && failure.fd >= 0 && result.status == Status::error &&
          result.error == expected && !result.owner.is_open(), failure.name);
    check(socket_calls == before + 1 && !live.contains(failure.fd) && live.size() == 1,
          "failed connect released only the client before returning");

    // Later faults occur after a real handshake. Drain that peer before retrying.
    if (failure.step != SetupStep::connect) {
        auto peer = acquire(listener.accept(limit()), "accept abandoned connection");
        std::array<std::byte, 1> byte{};
        check(matches(peer.receive_some(byte, limit()), 0, Status::eof), "failed client delivered EOF");
    }
    auto client = acquire(Socket::connect(listener.port(), limit()), "retry on same listener");
    check(client_fd == failure.fd, "new client reused failed descriptor");
    result.owner.close();
    auto server = acquire(listener.accept(limit()));
    const Bytes data{std::byte{}, std::byte{0xff}, std::byte{'A'}};
    exchange_bytes(client, server, data, "request after failed connect");
    exchange_bytes(server, client, data, "reply after failed connect");
    close_from_server(server, client);
}

void accept_recovery(int accept_error, int poll_error = 0) {
    auto listener = acquire(Listener::listen());
    const auto port = listener.port();
    AcceptFault fault{client_fd, accept_error, poll_error}; // Last socket created by listen.
    const auto deadline = limit();
    auto client = acquire(Socket::connect(port, deadline));
    const Bytes request{std::byte{}, std::byte{0xff}, std::byte{'A'}};
    check(matches(client.send_all(request, deadline), request.size()), "queue request before accept");
    const auto before = live;

    accept_fault = &fault;
    auto result = listener.accept(deadline);
    accept_fault = nullptr;
    check(!fault.accept_error && !fault.poll_error, "accept fault exercised");
    check(listener.port() == port && live.contains(fault.listener), "accept retained original listener");

    const int error = poll_error ? poll_error : accept_error;
    if (error != EINTR) {
        check(result.status == Status::error && result.error == std::error_code(error, std::generic_category())
              && !result.owner.is_open() && live == before, "accept error preserved both owners");
        result = listener.accept(deadline);
    }
    auto server = acquire(std::move(result), "accept queued client after fault");
    check(live.size() == before.size() + 1, "one new accepted socket");
    Bytes received(request.size());
    check(matches(server.receive_exact(received, deadline), request.size()) && received == request,
          "queued binary request survived accept fault");
    exchange_bytes(server, client, request, "reply after accept fault");
    close_from_server(server, client);
}

void restart_listener() {
    auto original = acquire(Listener::listen());
    const int port = original.port();
    const int original_fd = client_fd; // Last socket created by Listener::listen.
    auto first = acquire(Socket::connect(port, limit()));
    auto retained = acquire(original.accept(limit()));
    const auto before_stop = live;
    auto stopped = blocked_operation(POLLIN, Status::cancelled, "stop with active client",
        [&](Deadline deadline, std::stop_token stop) { return original.accept(deadline, stop); });
    check(!stopped.owner.is_open() && original.port() == port && live == before_stop,
          "stop released no active owner");
    original.close();
    check(!original.is_open() && !original.port() && !live.contains(original_fd) && live.size() == 2,
          "close only the listener");

    // No other opens intervene. Exercise stale operations on the old owner
    // while the replacement occupies the same Linux descriptor slot.
    auto replacement = acquire(Listener::listen(port), "rebind with live client");
    check(replacement.port() == port && client_fd == original_fd, "live restart reuses port and fd");
    auto second = acquire(Socket::connect(port, limit()));
    original.close();
    auto stale = original.accept(limit());
    check(stale.status == Status::error && stale.error.value() == EBADF && !stale.owner.is_open(),
          "old listener cannot consume queued connection");
    auto fresh = acquire(replacement.accept(limit()));

    const Bytes a{std::byte{'A'}, std::byte{}, std::byte{0xff}};
    const Bytes b{std::byte{}, std::byte{'B'}, std::byte{1}};
    exchange_bytes(first, retained, a, "retained request");
    exchange_bytes(second, fresh, b, "replacement request");
    exchange_bytes(retained, first, b, "retained response");
    close_from_server(retained, first);
    exchange_bytes(fresh, second, a, "replacement response after old peer EOF");
    close_from_server(fresh, second);
    replacement.close();
    check(live.empty(), "both generations released");

    auto restarted = acquire(Listener::listen(port), "rebind after server close");
    check(restarted.port() == port, "same port after server close");
    auto third = acquire(Socket::connect(port, limit()));
    auto peer = acquire(restarted.accept(limit()));
    exchange_bytes(third, peer, a, "reconnect request");
    exchange_bytes(peer, third, b, "reconnect response");
    close_from_server(peer, third);
}

void expect_busy_port(int port, const char* name) {
    const auto before = live;
    auto attempt = Listener::listen(port);
    check(attempt.status == Status::error && attempt.error.value() == EADDRINUSE
          && !attempt.owner.is_open() && attempt.owner.port() == 0 && live == before, name);
}

int legacy_handoff(bool server_closes_first) {
    Networking::Server legacy(0, Networking::IPv4, "/dev/null");
    // GetPort() retains the requested port (zero). Read the kernel's choice
    // from the listener observed by the socket wrapper before opening a client.
    const int listener = client_fd;
    sockaddr_in address{};
    socklen_t size = sizeof(address);
    check(::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size) == 0
          && address.sin_family == AF_INET && address.sin_addr.s_addr == htonl(INADDR_LOOPBACK)
          && address.sin_port != 0, "legacy ephemeral loopback listener");
    const int port = ntohs(address.sin_port);
    auto client = acquire(Socket::connect(port, limit()));
    auto peer = legacy.Accept();
    // Legacy Accept uses accept, not the candidate's wrapped accept4.
    check(peer.clientSocket >= 0 && live.insert(peer.clientSocket).second, "legacy accepted owner");
    legacy.Shutdown();
    check(!legacy.ServerIsRunning() && !live.contains(listener) && live.size() == 2,
          "legacy shutdown retains accepted connection");
    expect_busy_port(port, "legacy connection prevents immediate handoff");

    const std::array request{std::byte{0}};
    check(matches(client.send_all(request, limit()), 1)
          && legacy.Receive(peer) == std::vector<char>{0}, "legacy connection survives failed bind");
    if (server_closes_first) {
        legacy.DisconnectClient(peer);
        std::array<std::byte, 1> buffer{};
        check(matches(client.receive_some(buffer, limit()), 0, Status::eof), "legacy server EOF");
        client.close();
        check(live.empty(), "legacy active close released owners");
        expect_busy_port(port, "legacy server active close still blocks immediate reuse");
        return port;
    }

    client.close();
    check(legacy.Receive(peer).empty(), "legacy server observed client EOF");
    legacy.DisconnectClient(peer);
    check(live.empty(), "legacy passive close released owners");
    return port;
}

void verify_handoff(Listener replacement, int port) {
    check(replacement.port() == port, "handoff preserved port");
    auto next = acquire(Socket::connect(port, limit()));
    auto accepted = acquire(replacement.accept(limit()));
    exchange_bytes(next, accepted, {std::byte{'A'}, std::byte{}, std::byte{0xff}}, "handoff request");
    exchange_bytes(accepted, next, {std::byte{}, std::byte{'B'}, std::byte{1}}, "handoff response");
    close_from_server(accepted, next);
}

void recover_after_active_close() {
    const int port = legacy_handoff(true);
    const int before = socket_calls;
    std::stop_source stopped;
    stopped.request_stop();
    for (const int invalid : {-1, 0, 65536}) {
        auto bad = Listener::listen_until(invalid, Clock::now(), stopped.get_token());
        check(bad.status == Status::error && bad.error.value() == EINVAL && !bad.owner.is_open(),
              "fixed port required before stop or timeout");
    }
    const auto cancelled = Listener::listen_until(port, Clock::now(), stopped.get_token());
    const auto expired = Listener::listen_until(port, Clock::now());
    check(cancelled.status == Status::cancelled && !cancelled.error && !cancelled.owner.is_open()
          && expired.status == Status::timeout && !expired.error && !expired.owner.is_open()
          && socket_calls == before, "stop and expiry precede socket creation");

    fail_next_socket = true;
    const auto failed = Listener::listen_until(port, limit());
    check(failed.status == Status::error && failed.error.value() == EMFILE
          && !failed.owner.is_open() && socket_calls == before + 1, "propagate non-busy setup failure");

    for (auto status : {Status::timeout, Status::cancelled}) {
        const int started = socket_calls;
        const auto result = blocked_operation(0, status, "busy listener retry",
            [port](Deadline deadline, std::stop_token stop) {
                return Listener::listen_until(port, deadline, stop);
            });
        if (status == Status::timeout)
            check(socket_calls - started >= 2, "timeout spans multiple bind attempts");
        check(!result.owner.is_open() && result.owner.port() == 0 && live.empty(),
              "abandoned retry releases all descriptors");
    }

    // Let Linux release the actual legacy port. Do not assume a TIME_WAIT duration.
    const int initial = socket_calls;
    const auto start = Clock::now();
    const auto deadline = start + 90s;
    WaitProbe wait{0};
    probe = &wait;
    auto replacement = acquire(Listener::listen_until(port, deadline), "recover after server EOF");
    probe = nullptr;
    const auto end = Clock::now();
    const int attempts = socket_calls - initial;
    check(wait.idle && attempts >= 2 && end <= deadline + 100ms
          && (attempts - 1) * 100ms <= end - start, "bounded and paced retries");
    verify_handoff(std::move(replacement), port);
    std::cout << "Recovered in " << std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count()
              << " ms across " << attempts << " attempts\n";
}

auto fd_count() {
    return std::distance(std::filesystem::directory_iterator("/proc/self/fd"),
                         std::filesystem::directory_iterator{});
}

int main(int argc, char** argv) {
    const auto before = fd_count();
    if (argc == 2 && std::string_view(argv[1]) == "--setup") {
        constexpr SetupFailure failures[] = {
            {SetupStep::reuse, ENOPROTOOPT, "SO_REUSEADDR failure"},
            {SetupStep::bind, EACCES, "bind failure"},
            {SetupStep::listen, EOPNOTSUPP, "listen failure"},
            {SetupStep::name, ENOBUFS, "getsockname failure"}
        };
        for (int iteration = 0; iteration < 100; ++iteration) {
            for (auto failure : failures) {
                failed_listener_setup(failure);
                check(live.empty() && fd_count() == before, "no descriptor growth after failed setup");
            }
        }
        std::cout << "PASS 100 rounds of listener failure and recovery at all four setup stages\n";
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--connect") {
        constexpr SetupFailure failures[] = {
            {SetupStep::connect, ENETUNREACH, "immediate connect failure"},
            {SetupStep::poll, ENOMEM, "connect readiness failure"},
            {SetupStep::query, ENOPROTOOPT, "getsockopt failure"},
            {SetupStep::pending_error, ECONNREFUSED, "pending SO_ERROR"}
        };
        for (int iteration = 0; iteration < 100; ++iteration) {
            for (auto failure : failures) {
                failed_client_setup(failure);
                check(live.empty() && fd_count() == before, "no descriptor growth after failed connect");
            }
        }
        std::cout << "PASS 100 rounds of client recovery after connect, poll, query and SO_ERROR failures\n";
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--accept") {
        for (int iteration = 0; iteration < 100; ++iteration) {
            accept_recovery(EMFILE);
            accept_recovery(EINTR);
            accept_recovery(EAGAIN, ENOMEM);
            accept_recovery(EAGAIN, EINTR);
            check(live.empty() && fd_count() == before, "no descriptor growth after accept recovery");
        }
        std::cout << "PASS 100 rounds of queued client recovery after accept and poll errors and interrupts\n";
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--readable-stop") {
        for (int iteration = 0; iteration < 100; ++iteration) {
            for (bool client_sends : {false, true}) {
                cancel_on_readable(client_sends);
                check(live.empty() && fd_count() == before, "no descriptor growth after readable stop");
            }
        }
        std::cout << "PASS 100 rounds of cancellation on read readiness in both directions\n";
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--writable-stop") {
        for (int iteration = 0; iteration < 100; ++iteration) {
            for (bool client_sends : {false, true}) {
                cancel_on_writable(client_sends);
                check(live.empty() && fd_count() == before, "no descriptor growth after writable stop");
            }
        }
        std::cout << "PASS 100 rounds of cancellation on write readiness in both directions\n";
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--half-close") {
        for (int iteration = 0; iteration < 100; ++iteration) {
            for (bool client_sends : {false, true}) {
                peer_half_close(client_sends);
                check(live.empty() && fd_count() == before, "no descriptor growth after half-close");
            }
        }
        std::cout << "PASS 100 rounds of binary replies after peer half-close in both directions\n";
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--reset") {
        for (int iteration = 0; iteration < 100; ++iteration) {
            for (bool client_sends : {false, true}) {
                reset_after_progress(client_sends);
                check(live.empty() && fd_count() == before, "no descriptor growth after reset");
            }
        }
        std::cout << "PASS 100 rounds of real resets after partial receives in both directions\n";
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--send-reset") {
        for (int iteration = 0; iteration < 100; ++iteration) {
            for (bool client_sends : {false, true}) {
                reset_during_send(client_sends);
                check(live.empty() && fd_count() == before, "no descriptor growth after send reset");
            }
        }
        std::cout << "PASS 100 rounds of real resets after partial sends in both directions\n";
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--waits") {
        for (int iteration = 0; iteration < 10; ++iteration) {
            for (auto status : {Status::cancelled, Status::timeout}) {
                blocked_setup(status);
                blocked_transfers(status);
                check(live.empty() && fd_count() == before, "no descriptor growth after waits");
            }
        }
        std::cout << "PASS 10 rounds of blocked accept, connect, receive and send cancellation and timeout\n";
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--resume") {
        for (int iteration = 0; iteration < 10; ++iteration) {
            for (auto status : {Status::cancelled, Status::timeout}) {
                resume_transfers(status);
                check(live.empty() && fd_count() == before, "no descriptor growth after resume");
            }
        }
        std::cout << "PASS 10 rounds of partial receive and send resumption after cancellation and timeout\n";
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--restart") {
        for (int iteration = 0; iteration < 100; ++iteration) {
            restart_listener();
            check(live.empty() && fd_count() == before, "no descriptor growth after restart");
        }
        std::cout << "PASS 100 same-port restarts with live clients, descriptor reuse and orderly EOF\n";
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--legacy-handoff") {
        for (int iteration = 0; iteration < 100; ++iteration) {
            for (bool server_first : {false, true}) {
                const int port = legacy_handoff(server_first);
                if (!server_first)
                    verify_handoff(acquire(Listener::listen(port), "handoff after client EOF"), port);
                check(live.empty() && fd_count() == before, "no descriptor growth after legacy handoff");
            }
        }
        std::cout << "PASS 100 legacy handoff pairs: live conflict, client-first reuse, server-first conflict\n";
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--legacy-recovery") {
        recover_after_active_close();
        check(live.empty() && fd_count() == before, "no descriptor growth after recovery");
        std::cout << "PASS legacy server-first recovery, timeout, cancellation and binary exchange\n";
        return 0;
    }
    check(argc == 1, "unexpected argument");
    for (int iteration = 0; iteration < 100; ++iteration) {
        byte_contract();
        outcomes();
        connection_contract();
        check(live.empty() && fd_count() == before, "no descriptor growth");
    }
    std::cout << "PASS 100 Linux loopback iterations including all five legacy gaps and descriptor checks\n";
}
