#include "net/socket_utils.hpp"
#include <utility>
#ifdef _WIN32
#include <mutex>
#else
#include <cerrno>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <unistd.h>
#endif

namespace pulsebench::net {
namespace {
#ifdef _WIN32
std::mutex runtime_mutex;
std::size_t runtime_users = 0;
#endif
bool set_option(NativeSocket fd, int level, int option, bool enable) {
    const int value = enable ? 1 : 0;
#ifdef _WIN32
    return setsockopt(fd, level, option, reinterpret_cast<const char*>(&value), sizeof(value)) == 0;
#else
    return setsockopt(fd, level, option, &value, sizeof(value)) == 0;
#endif
}
}
NetworkRuntime::NetworkRuntime() {
#ifdef _WIN32
    const std::lock_guard lock(runtime_mutex);
    if (runtime_users == 0) {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return;
    }
    ++runtime_users;
#endif
    ok_ = true;
}
NetworkRuntime::~NetworkRuntime() {
#ifdef _WIN32
    const std::lock_guard lock(runtime_mutex);
    if (ok_ && --runtime_users == 0) WSACleanup();
#endif
}
SocketHandle::~SocketHandle() { close(); }
SocketHandle::SocketHandle(SocketHandle&& other) noexcept : fd_(other.release()) {}
SocketHandle& SocketHandle::operator=(SocketHandle&& other) noexcept {
    if (this != &other) reset(other.release());
    return *this;
}
NativeSocket SocketHandle::release() noexcept { return std::exchange(fd_, kInvalidSocket); }
void SocketHandle::close() noexcept {
    if (!valid()) return;
#ifdef _WIN32
    closesocket(release());
#else
    // Do not retry close on EINTR: the descriptor may already have been reused.
    ::close(release());
#endif
}
void SocketHandle::reset(NativeSocket fd) noexcept {
    if (fd_ == fd) return;
    close();
    fd_ = fd;
}
SocketHandle create_tcp_socket(int address_family) {
    if (address_family != AF_INET && address_family != AF_INET6) return SocketHandle{};
#ifdef _WIN32
    return SocketHandle(socket(address_family, SOCK_STREAM, IPPROTO_TCP));
#else
#ifdef SOCK_CLOEXEC
    SocketHandle result(socket(address_family, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP));
    if (result || errno != EINVAL) return result;
#else
    SocketHandle result;
#endif
    result.reset(socket(address_family, SOCK_STREAM, IPPROTO_TCP));
    if (result) {
        const int flags = fcntl(result.native_handle(), F_GETFD);
        if (flags == -1 || fcntl(result.native_handle(), F_SETFD, flags | FD_CLOEXEC) == -1) result.close();
    }
    return result;
#endif
}
bool set_non_blocking(NativeSocket fd, bool enable) {
#ifdef _WIN32
    u_long mode = enable ? 1UL : 0UL;
    return ioctlsocket(fd, FIONBIO, &mode) == 0;
#else
    const int flags = fcntl(fd, F_GETFL);
    return flags != -1 && fcntl(fd, F_SETFL, enable ? flags | O_NONBLOCK : flags & ~O_NONBLOCK) != -1;
#endif
}
bool set_tcp_nodelay(NativeSocket fd, bool enable) { return set_option(fd, IPPROTO_TCP, TCP_NODELAY, enable); }
bool set_reuse_addr(NativeSocket fd, bool enable) { return set_option(fd, SOL_SOCKET, SO_REUSEADDR, enable); }
bool bind_and_listen_loopback_ipv4(SocketHandle& out_sock, std::uint16_t& out_port, int backlog) {
    return bind_and_listen_loopback_ipv4_at(0, out_sock, out_port, backlog);
}
bool bind_and_listen_loopback_ipv4_at(std::uint16_t port, SocketHandle& out_sock, std::uint16_t& out_port, int backlog) {
    if (backlog <= 0) return false;
    auto sock = create_tcp_socket(AF_INET);
    if (!sock) return false;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
#ifdef _WIN32
    if (port != 0 && !set_option(sock.native_handle(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE, true)) return false;
#else
    if (!set_reuse_addr(sock.native_handle(), true)) return false;
#endif
    if (bind(sock.native_handle(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
        listen(sock.native_handle(), backlog) != 0) return false;
#ifdef _WIN32
    int length = sizeof(address);
#else
    socklen_t length = sizeof(address);
#endif
    if (getsockname(sock.native_handle(), reinterpret_cast<sockaddr*>(&address), &length) != 0) return false;
    out_port = ntohs(address.sin_port);
    out_sock = std::move(sock);
    return true;
}
bool is_loopback_sockaddr(const sockaddr* addr) noexcept {
    if (!addr) return false;
    if (addr->sa_family == AF_INET) return reinterpret_cast<const sockaddr_in*>(addr)->sin_addr.s_addr == htonl(INADDR_LOOPBACK);
    if (addr->sa_family == AF_INET6) return IN6_IS_ADDR_LOOPBACK(&reinterpret_cast<const sockaddr_in6*>(addr)->sin6_addr) != 0;
    return false;
}
bool is_loopback_sockaddr(const sockaddr* addr, std::size_t addr_len) noexcept {
    if (!addr || addr_len < sizeof(sockaddr)) return false;
    if (addr->sa_family == AF_INET && addr_len < sizeof(sockaddr_in)) return false;
    if (addr->sa_family == AF_INET6 && addr_len < sizeof(sockaddr_in6)) return false;
    return is_loopback_sockaddr(addr);
}
int send_bytes(NativeSocket fd, const char* buffer, int size) noexcept {
#ifdef _WIN32
    return send(fd, buffer, size, 0);
#else
    return static_cast<int>(send(fd, buffer, static_cast<std::size_t>(size), MSG_NOSIGNAL));
#endif
}
int receive_bytes(NativeSocket fd, char* buffer, int size) noexcept {
#ifdef _WIN32
    return recv(fd, buffer, size, 0);
#else
    return static_cast<int>(recv(fd, buffer, static_cast<std::size_t>(size), 0));
#endif
}
bool is_interrupted_error(int err) noexcept {
#ifdef _WIN32
    return err == WSAEINTR;
#else
    return err == EINTR;
#endif
}
int last_socket_error() noexcept {
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}
bool is_would_block_error(int err) noexcept {
#ifdef _WIN32
    return err == WSAEWOULDBLOCK;
#else
    return err == EWOULDBLOCK || err == EAGAIN;
#endif
}
bool is_in_progress_error(int err) noexcept {
#ifdef _WIN32
    return err == WSAEINPROGRESS || err == WSAEALREADY || err == WSAEWOULDBLOCK;
#else
    return err == EINPROGRESS || err == EALREADY;
#endif
}
} // namespace pulsebench::net
