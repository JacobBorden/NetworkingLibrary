#include "loopback.h"

#include <algorithm>
#include <cerrno>
#include <netinet/in.h>
#include <poll.h>
#include <type_traits>
#include <sys/socket.h>
#include <unistd.h>

namespace Networking::tcp {

void detail::Descriptor::close() noexcept {
    if (fd_ >= 0)
        ::close(std::exchange(fd_, -1)); // Never retry close on Linux.
}

detail::Descriptor& detail::Descriptor::operator=(Descriptor&& other) noexcept {
    if (this != &other) {
        close();
        fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
}

namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr int flags = SOCK_NONBLOCK | SOCK_CLOEXEC;

sockaddr_in loopback(int port) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(static_cast<unsigned short>(port));
    return address;
}

std::error_code native_error(int code) {
    return {code, std::generic_category()};
}

template<class Owner>
Acquisition<Owner> failure(int code) {
    return {{}, Status::error, native_error(code)};
}

struct Gate {
    Status status;
    std::error_code error{};
};

timespec poll_interval(Clock::duration remaining) {
    const auto interval = std::min<Clock::duration>(remaining, 10ms);
    return {0, std::chrono::duration_cast<std::chrono::nanoseconds>(interval).count()};
}

// A readiness wake only permits another attempt after a fresh stop/time check.
Gate before_attempt(int fd, Deadline deadline, std::stop_token stop, short wait_for = 0) {
    if (fd < 0)
        return {Status::error, native_error(EBADF)};
    for (;;) {
        if (stop.stop_requested())
            return {Status::cancelled};
        const auto now = Clock::now();
        if (now >= deadline)
            return {Status::timeout};
        if (!wait_for)
            return {Status::complete};

        const auto timeout = poll_interval(deadline - now);
        pollfd item{fd, wait_for, 0};
        const int result = ::ppoll(&item, 1, &timeout, nullptr);
        if (result < 0) {
            const int code = errno;
            if (code != EINTR)
                return {Status::error, native_error(code)};
        } else if (result > 0) {
            if (item.revents & POLLNVAL)
                return {Status::error, native_error(EBADF)};
            wait_for = 0; // Includes HUP/ERR. Let recv/send/SO_ERROR report the outcome.
        }
    }
}

template<class Byte>
Transfer transfer(int fd, std::span<Byte> buffer, bool some, Deadline deadline, std::stop_token stop) {
    constexpr bool sending = std::is_const_v<Byte>;
    std::size_t total = 0;
    short wait_for = 0;
    while (!buffer.empty()) {
        const auto gate = before_attempt(fd, deadline, stop, wait_for);
        if (gate.status != Status::complete)
            return {total, gate.status, gate.error};

        const auto length = std::min<std::size_t>(buffer.size(), 64 * 1024);
        ssize_t count;
        if constexpr (sending)
            count = ::send(fd, buffer.data(), length, MSG_NOSIGNAL);
        else
            count = ::recv(fd, buffer.data(), length, 0);

        wait_for = 0;
        if (count < 0) {
            const int code = errno;
            if (code == EAGAIN || code == EWOULDBLOCK)
                wait_for = sending ? POLLOUT : POLLIN;
            else if (code != EINTR)
                return {total, Status::error, native_error(code)};
            continue;
        }
        if (count == 0) {
            if constexpr (sending)
                return {total, Status::error, native_error(EIO)};
            return {total, Status::eof};
        }
        total += static_cast<std::size_t>(count);
        if (some)
            return {total, Status::progress};
        buffer = buffer.subspan(static_cast<std::size_t>(count));
    }
    return {total, Status::complete};
}
} // namespace

Acquisition<Listener> Listener::listen(int port) {
    if (port < 0 || port > 65535)
        return failure<Listener>(EINVAL);
    Listener listener;
    const int fd = ::socket(AF_INET, SOCK_STREAM | flags, 0);
    if (fd < 0)
        return failure<Listener>(errno);
    listener.fd_ = detail::Descriptor(fd);
    const int reuse = 1;
    auto address = loopback(port);
    auto* addr = reinterpret_cast<sockaddr*>(&address);
    socklen_t size = sizeof(address);
    if (::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0 ||
        ::bind(fd, addr, size) < 0 || ::listen(fd, SOMAXCONN) < 0 ||
        ::getsockname(fd, addr, &size) < 0)
        return failure<Listener>(errno);
    listener.port_ = ntohs(address.sin_port);
    return {std::move(listener), Status::complete};
}

Acquisition<Listener> Listener::listen_until(int port, Deadline deadline, std::stop_token stop) {
    if (port < 1 || port > 65535)
        return failure<Listener>(EINVAL);

    auto retry_at = Clock::now();
    for (;;) {
        if (stop.stop_requested())
            return {{}, Status::cancelled};
        const auto now = Clock::now();
        if (now >= deadline)
            return {{}, Status::timeout};
        if (now < retry_at) {
            // No descriptor survives a failed listen. Wait only for time or stop.
            const auto timeout = poll_interval(std::min(retry_at, deadline) - now);
            if (::ppoll(nullptr, 0, &timeout, nullptr) < 0 && errno != EINTR)
                return failure<Listener>(errno);
            continue;
        }

        auto result = listen(port);
        if (result.error.value() != EADDRINUSE)
            return result;
        retry_at = Clock::now() + 100ms;
    }
}

Acquisition<Socket> Listener::accept(Deadline deadline, std::stop_token stop) {
    short wait_for = 0;
    for (;;) {
        const auto gate = before_attempt(fd_.get(), deadline, stop, wait_for);
        if (gate.status != Status::complete)
            return {{}, gate.status, gate.error};
        const int fd = ::accept4(fd_.get(), nullptr, nullptr, flags);
        if (fd >= 0)
            return {Socket(fd), Status::complete};
        const int code = errno;
        if (code == EAGAIN || code == EWOULDBLOCK)
            wait_for = POLLIN;
        else if (code == EINTR)
            wait_for = 0;
        else
            return failure<Socket>(code);
    }
}

Acquisition<Socket> Socket::connect(int port, Deadline deadline, std::stop_token stop) {
    if (port < 1 || port > 65535)
        return failure<Socket>(EINVAL);
    if (stop.stop_requested())
        return {{}, Status::cancelled};
    if (Clock::now() >= deadline)
        return {{}, Status::timeout};
    const int fd = ::socket(AF_INET, SOCK_STREAM | flags, 0);
    if (fd < 0)
        return failure<Socket>(errno);
    Socket socket(fd);
    const auto gate = before_attempt(fd, deadline, stop);
    if (gate.status != Status::complete)
        return {{}, gate.status, gate.error};
    auto address = loopback(port);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0) {
        const int code = errno;
        if (code != EINPROGRESS && code != EINTR)
            return failure<Socket>(code);
        const auto ready = before_attempt(fd, deadline, stop, POLLOUT);
        if (ready.status != Status::complete)
            return {{}, ready.status, ready.error};
        int error = 0;
        socklen_t size = sizeof(error);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) < 0)
            return failure<Socket>(errno);
        if (error)
            return failure<Socket>(error);
    }
    return {std::move(socket), Status::complete};
}

Transfer Socket::send_some(std::span<const std::byte> data, Deadline deadline, std::stop_token stop) {
    return transfer(fd_.get(), data, true, deadline, stop);
}

Transfer Socket::send_all(std::span<const std::byte> data, Deadline deadline, std::stop_token stop) {
    return transfer(fd_.get(), data, false, deadline, stop);
}

Transfer Socket::receive_some(std::span<std::byte> data, Deadline deadline, std::stop_token stop) {
    return transfer(fd_.get(), data, true, deadline, stop);
}

Transfer Socket::receive_exact(std::span<std::byte> data, Deadline deadline, std::stop_token stop) {
    return transfer(fd_.get(), data, false, deadline, stop);
}

} // namespace Networking::tcp
