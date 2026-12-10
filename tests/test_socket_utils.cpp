#include "net/socket_utils.hpp"
#include <gtest/gtest.h>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
#ifndef _WIN32
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#endif
using namespace pulsebench::net;
static_assert(!std::is_copy_constructible_v<SocketHandle>);
static_assert(!std::is_copy_assignable_v<SocketHandle>);
static_assert(std::is_nothrow_move_constructible_v<SocketHandle>);
static_assert(std::is_nothrow_move_assignable_v<SocketHandle>);
namespace {
bool open_socket(NativeSocket fd) {
    int value = 0;
#ifdef _WIN32
    int size = sizeof(value);
    return getsockopt(fd, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&value), &size) == 0;
#else
    socklen_t size = sizeof(value);
    return getsockopt(fd, SOL_SOCKET, SO_TYPE, &value, &size) == 0;
#endif
}
}
TEST(Socket, RuntimeNestingAndConcurrency) {
    NetworkRuntime outer; ASSERT_TRUE(outer.ok());
    { NetworkRuntime inner; ASSERT_TRUE(inner.ok()); EXPECT_TRUE(create_tcp_socket(AF_INET)); }
    EXPECT_TRUE(create_tcp_socket(AF_INET));
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) threads.emplace_back([] {
        for (int j = 0; j < 20; ++j) { NetworkRuntime runtime; EXPECT_TRUE(runtime.ok()); EXPECT_TRUE(create_tcp_socket(AF_INET)); }
    });
    for (auto& thread : threads) thread.join();
}
TEST(Socket, OwnershipAndClosing) {
    NetworkRuntime runtime; ASSERT_TRUE(runtime.ok());
    SocketHandle empty; EXPECT_FALSE(empty); empty.close();
    auto a = create_tcp_socket(AF_INET); ASSERT_TRUE(a);
    const auto fd = a.native_handle();
    SocketHandle b(std::move(a)); EXPECT_FALSE(a); EXPECT_EQ(b.native_handle(), fd);
    auto c = create_tcp_socket(AF_INET); ASSERT_TRUE(c); const auto old = c.native_handle();
    c = std::move(b); EXPECT_FALSE(b); EXPECT_EQ(c.native_handle(), fd); EXPECT_FALSE(open_socket(old));
    auto* alias = &c; c = std::move(*alias); EXPECT_TRUE(c); EXPECT_TRUE(open_socket(fd));
    c.reset(fd); EXPECT_TRUE(open_socket(fd));
    const auto released = c.release(); EXPECT_FALSE(c); EXPECT_TRUE(open_socket(released));
    c.reset(released); c.close(); c.close(); EXPECT_FALSE(open_socket(released));
    NativeSocket scoped = kInvalidSocket;
    { auto owned = create_tcp_socket(AF_INET); scoped = owned.native_handle(); ASSERT_TRUE(owned); }
    EXPECT_FALSE(open_socket(scoped));
    EXPECT_FALSE(create_tcp_socket(AF_UNSPEC));
}
TEST(Socket, LoopbackListenerAndOptions) {
    NetworkRuntime runtime; ASSERT_TRUE(runtime.ok());
    SocketHandle listener; std::uint16_t port = 0;
    ASSERT_TRUE(bind_and_listen_loopback_ipv4(listener, port)); ASSERT_NE(port, 0);
    EXPECT_TRUE(set_non_blocking(listener.native_handle(), true));
    EXPECT_TRUE(set_non_blocking(listener.native_handle(), false));
    EXPECT_TRUE(set_tcp_nodelay(listener.native_handle(), true));
    EXPECT_TRUE(set_tcp_nodelay(listener.native_handle(), false));
    EXPECT_TRUE(set_reuse_addr(listener.native_handle(), true));
    sockaddr_in address{};
#ifdef _WIN32
    int size = sizeof(address);
#else
    socklen_t size = sizeof(address);
    EXPECT_NE(fcntl(listener.native_handle(), F_GETFD) & FD_CLOEXEC, 0);
#endif
    ASSERT_EQ(getsockname(listener.native_handle(), reinterpret_cast<sockaddr*>(&address), &size), 0);
    EXPECT_EQ(ntohs(address.sin_port), port); EXPECT_TRUE(is_loopback_sockaddr(reinterpret_cast<sockaddr*>(&address)));
    EXPECT_FALSE(bind_and_listen_loopback_ipv4(listener, port, 0)); EXPECT_TRUE(listener);
    EXPECT_FALSE(set_non_blocking(kInvalidSocket, true)); EXPECT_FALSE(set_tcp_nodelay(kInvalidSocket, true));
    EXPECT_NE(last_socket_error(), 0);
}
TEST(Socket, ExactAddressGuard) {
    NetworkRuntime runtime; ASSERT_TRUE(runtime.ok());
    for (auto ip : {"127.0.0.1", "127.0.0.2", "8.8.8.8", "192.168.1.1", "0.0.0.0"}) {
        sockaddr_in address{}; address.sin_family = AF_INET;
        ASSERT_EQ(inet_pton(AF_INET, ip, &address.sin_addr), 1);
        EXPECT_EQ(is_loopback_sockaddr(reinterpret_cast<sockaddr*>(&address)), std::string(ip) == "127.0.0.1");
    }
    for (auto ip : {"::1", "::", "::ffff:127.0.0.1", "2001:db8::1"}) {
        sockaddr_in6 address{}; address.sin6_family = AF_INET6;
        ASSERT_EQ(inet_pton(AF_INET6, ip, &address.sin6_addr), 1);
        EXPECT_EQ(is_loopback_sockaddr(reinterpret_cast<sockaddr*>(&address)), std::string(ip) == "::1");
    }
    EXPECT_FALSE(is_loopback_sockaddr(nullptr)); sockaddr unknown{}; unknown.sa_family = AF_UNSPEC;
    EXPECT_FALSE(is_loopback_sockaddr(&unknown));
}
TEST(Socket, ErrorClassification) {
#ifdef _WIN32
    EXPECT_TRUE(is_would_block_error(WSAEWOULDBLOCK)); EXPECT_TRUE(is_in_progress_error(WSAEWOULDBLOCK));
    EXPECT_TRUE(is_in_progress_error(WSAEINPROGRESS)); EXPECT_TRUE(is_in_progress_error(WSAEALREADY));
#else
    EXPECT_TRUE(is_would_block_error(EAGAIN)); EXPECT_TRUE(is_would_block_error(EWOULDBLOCK));
    EXPECT_TRUE(is_in_progress_error(EINPROGRESS)); EXPECT_TRUE(is_in_progress_error(EALREADY));
#endif
    EXPECT_FALSE(is_would_block_error(0)); EXPECT_FALSE(is_in_progress_error(0));
}
TEST(Socket, AddressGuardVerifiesBufferLength) {
    sockaddr_in ipv4{};
    ipv4.sin_family = AF_INET;
    ipv4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const auto* a = reinterpret_cast<const sockaddr*>(&ipv4);
    EXPECT_TRUE(is_loopback_sockaddr(a, sizeof(ipv4)));
    EXPECT_FALSE(is_loopback_sockaddr(a, sizeof(ipv4) - 1));
    EXPECT_FALSE(is_loopback_sockaddr(a, 0));

    sockaddr_in6 ipv6{};
    ipv6.sin6_family = AF_INET6;
    ipv6.sin6_addr = in6addr_loopback;
    const auto* b = reinterpret_cast<const sockaddr*>(&ipv6);
    EXPECT_TRUE(is_loopback_sockaddr(b, sizeof(ipv6)));
    EXPECT_FALSE(is_loopback_sockaddr(b, sizeof(ipv6) - 1));
    EXPECT_FALSE(is_loopback_sockaddr(nullptr, sizeof(ipv6)));
}
