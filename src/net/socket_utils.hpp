#pragma once
#include <cstdint>
#include <pulsebench/event_loop.hpp>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#include <netinet/in.h>
#endif

namespace pulsebench::net {
// Keep a runtime alive until all sockets and worker threads have finished.
class NetworkRuntime {
public:
    NetworkRuntime();
    ~NetworkRuntime();
    NetworkRuntime(const NetworkRuntime&) = delete;
    NetworkRuntime& operator=(const NetworkRuntime&) = delete;
    bool ok() const noexcept { return ok_; }
private:
    bool ok_ = false;
};
class SocketHandle {
public:
    explicit SocketHandle(NativeSocket fd = kInvalidSocket) noexcept : fd_(fd) {}
    ~SocketHandle();
    SocketHandle(const SocketHandle&) = delete;
    SocketHandle& operator=(const SocketHandle&) = delete;
    SocketHandle(SocketHandle&& other) noexcept;
    SocketHandle& operator=(SocketHandle&& other) noexcept;
    bool valid() const noexcept { return fd_ != kInvalidSocket; }
    explicit operator bool() const noexcept { return valid(); }
    NativeSocket native_handle() const noexcept { return fd_; }
    NativeSocket release() noexcept;
    void reset(NativeSocket fd = kInvalidSocket) noexcept;
    void close() noexcept;
private:
    NativeSocket fd_;
};
SocketHandle create_tcp_socket(int address_family);
bool set_non_blocking(NativeSocket fd, bool enable);
bool set_tcp_nodelay(NativeSocket fd, bool enable);
bool set_reuse_addr(NativeSocket fd, bool enable);
bool bind_and_listen_loopback_ipv4(SocketHandle& out_sock, std::uint16_t& out_port, int backlog = 128);
bool bind_and_listen_loopback_ipv4_at(std::uint16_t port, SocketHandle& out_sock, std::uint16_t& out_port, int backlog = 128);
bool is_loopback_sockaddr(const sockaddr* addr) noexcept;
bool is_loopback_sockaddr(const sockaddr* addr, std::size_t addr_len) noexcept;
// Callers pass bounded buffers whose sizes fit in int on both platforms.
int send_bytes(NativeSocket fd, const char* buffer, int size) noexcept;
int receive_bytes(NativeSocket fd, char* buffer, int size) noexcept;
bool is_interrupted_error(int err) noexcept;
int last_socket_error() noexcept;
bool is_would_block_error(int err) noexcept;
bool is_in_progress_error(int err) noexcept;
} // namespace pulsebench::net
