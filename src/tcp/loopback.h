#pragma once

#include <chrono>
#include <cstddef>
#include <span>
#include <stop_token>
#include <system_error>
#include <utility>

namespace Networking::tcp {

using Deadline = std::chrono::steady_clock::time_point;
enum class Status { complete, progress, eof, timeout, cancelled, error };

struct Transfer {
    std::size_t bytes;
    Status status;
    std::error_code error{};
};

template<class Owner>
struct Acquisition {
    Owner owner;
    Status status;
    std::error_code error{};
};

namespace detail {
class Descriptor {
public:
    explicit Descriptor(int fd = -1) noexcept : fd_(fd) {}
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    Descriptor(Descriptor&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Descriptor& operator=(Descriptor&& other) noexcept;
    ~Descriptor() { close(); }
    void close() noexcept;
    int get() const noexcept { return fd_; }

private:
    int fd_;
};
} // namespace detail

// Linux IPv4 loopback only. Serialize all operations on each owner.
class Socket {
public:
    Socket() = default;
    static Acquisition<Socket> connect(int port, Deadline, std::stop_token = {});

    bool is_open() const noexcept { return fd_.get() >= 0; }
    void close() noexcept { fd_.close(); }

    Transfer send_some(std::span<const std::byte>, Deadline, std::stop_token = {});
    Transfer send_all(std::span<const std::byte>, Deadline, std::stop_token = {});
    Transfer receive_some(std::span<std::byte>, Deadline, std::stop_token = {});
    Transfer receive_exact(std::span<std::byte>, Deadline, std::stop_token = {});

private:
    friend class Listener;
    explicit Socket(int fd) : fd_(fd) {}
    detail::Descriptor fd_;
};

class Listener {
public:
    Listener() = default;
    static Acquisition<Listener> listen(int port = 0);
    // Retry a busy fixed port under a single deadline. listen() remains one-shot.
    static Acquisition<Listener> listen_until(int port, Deadline, std::stop_token = {});
    Acquisition<Socket> accept(Deadline, std::stop_token = {});

    bool is_open() const noexcept { return fd_.get() >= 0; }
    int port() const noexcept { return is_open() ? port_ : 0; }
    void close() noexcept { fd_.close(); }

private:
    detail::Descriptor fd_;
    int port_ = 0;
};

} // namespace Networking::tcp
