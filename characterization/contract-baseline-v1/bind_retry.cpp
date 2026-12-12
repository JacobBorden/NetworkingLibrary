#include "server/server.h"

#include <array>
#include <cerrno>
#include <cstdlib>
#include <iostream>
#include <sys/wait.h>
#include <unistd.h>

namespace {
struct BindResult {
    int socket;
    int result;
    int error;
};

int occupied_port_socket = -1;
int report_pipe = -1;
}

extern "C" int __real_bind(int, const sockaddr*, socklen_t);
extern "C" int __wrap_bind(int socket, const sockaddr* address, socklen_t size) {
    const int result = __real_bind(socket, address, size);
    const int error = result < 0 ? errno : 0;
    const BindResult observation{socket, result, error};
    if (::write(report_pipe, &observation, sizeof observation) != sizeof observation)
        ::_exit(90);

    // Release the competitor only after the kernel reports the collision.
    if (error == EADDRINUSE && occupied_port_socket >= 0) {
        if (::close(occupied_port_socket) != 0) ::_exit(91);
        occupied_port_socket = -1;
    }
    errno = error;
    return result;
}

int main() {
    int observations[2];
    if (::pipe(observations) != 0) return 1;
    const pid_t child = ::fork();
    if (child < 0) return 1;
    if (child == 0) {
        ::close(observations[0]);
        report_pipe = observations[1];
        occupied_port_socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        auto* endpoint = reinterpret_cast<sockaddr*>(&address);
        socklen_t size = sizeof address;
        if (occupied_port_socket < 0
            || __real_bind(occupied_port_socket, endpoint, size) != 0
            || ::listen(occupied_port_socket, 1) != 0
            || ::getsockname(occupied_port_socket, endpoint, &size) != 0
            || address.sin_port == 0)
            ::_exit(92);

        Networking::Server server(ntohs(address.sin_port), Networking::IPv4, "/dev/null");
        ::_exit(93);  // Distinguish a returning constructor from legacy std::exit.
    }

    ::close(observations[1]);
    int status = 0;
    if (::waitpid(child, &status, 0) != child) return 1;
    std::array<BindResult, 3> results{};
    const auto bytes = ::read(observations[0], results.data(), sizeof results);
    char extra{};
    const auto trailing = ::read(observations[0], &extra, 1);
    ::close(observations[0]);

    if (bytes != sizeof results || trailing != 0
        || results[0].result != -1 || results[0].error != EADDRINUSE
        || results[0].socket != results[1].socket || results[1].result != 0
        || results[0].socket != results[2].socket
        || results[2].result != -1 || results[2].error != EINVAL
        || !WIFEXITED(status) || WEXITSTATUS(status) != EXIT_FAILURE) {
        std::cerr << "Unexpected retry: bytes=" << bytes << " trailing=" << trailing
                  << " first=" << results[0].result << '/' << results[0].error
                  << " second=" << results[1].result << '/' << results[1].error
                  << " third=" << results[2].result << '/' << results[2].error
                  << " sockets=" << results[0].socket << '/' << results[1].socket
                  << '/' << results[2].socket
                  << " wait status=" << status << '\n';
        return 1;
    }
    std::cout << "PASS native EADDRINUSE, successful retry, redundant bind EINVAL,"
                 " then EXIT_FAILURE (all binds on the same socket)\n";
}
