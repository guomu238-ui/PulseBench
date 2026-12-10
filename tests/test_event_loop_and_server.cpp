#include "pulsebench/bench_server.hpp"
#include "pulsebench/http_client.hpp"
#include "net/socket_utils.hpp"

#include <gtest/gtest.h>

#include <array>
#include <span>
#include <thread>

using namespace pulsebench;
using namespace pulsebench::net;
using namespace std::chrono_literals;
using namespace std::string_view_literals;

namespace {
using Clock = HttpConnection::Clock;

SocketHandle connect_local(std::uint16_t port) {
    auto sock = create_tcp_socket(AF_INET);
    if (!sock) return SocketHandle{};
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    if (::connect(sock.native_handle(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) sock.close();
    return sock;
}

ParsedUrl target(std::uint16_t port, std::string_view path, std::string host = "127.0.0.1") {
    return {"http", std::move(host), port, std::string(path)};
}

void dispatch(EventLoop& loop, std::vector<Event>& events) {
    ASSERT_GE(loop.poll(events, 5), 0);
    const auto now = Clock::now();
    for (const auto& event : events) {
        static_cast<HttpConnection*>(event.user_data)->on_event(loop, event.events, now);
    }
}

std::optional<RequestOutcome> request(EventLoop& loop, HttpConnection& conn) {
    if (!conn.start_request(loop, Clock::now())) return {};
    std::vector<Event> events;
    const auto deadline = Clock::now() + 3s;
    while (Clock::now() < deadline) {
        if (auto result = conn.take_outcome()) return result;
        dispatch(loop, events);
        conn.check_timeout(loop, Clock::now());
    }
    return conn.take_outcome();
}

bool send_all(NativeSocket fd, std::string_view wire) {
    while (!wire.empty()) {
        const int n = send_bytes(fd, wire.data(), static_cast<int>(wire.size()));
        if (n <= 0) return false;
        wire.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
}

std::string read_until_close(EventLoop& loop, NativeSocket fd) {
    if (!set_non_blocking(fd, true) || !loop.add(fd, kEventRead)) return {};
    std::string received;
    std::vector<Event> events;
    for (const auto deadline = Clock::now() + 2s; Clock::now() < deadline;) {
        if (loop.poll(events, 20) < 0) break;
        if (events.empty()) continue;
        std::array<char, 4096> storage{};
        const int n = receive_bytes(fd, storage.data(), static_cast<int>(storage.size()));
        if (n == 0) {
            loop.remove(fd);
            return received;
        }
        if (n < 0) {
            if (is_would_block_error(last_socket_error())) continue;
            break;
        }
        received.append(storage.data(), static_cast<std::size_t>(n));
    }
    loop.remove(fd);
    ADD_FAILURE() << "Expected a graceful connection close";
    return received;
}
}

TEST(EventLoop, EmptyAndRegistrationBoundaries) {
    auto loop = create_event_loop();
    ASSERT_TRUE(loop);
#ifdef _WIN32
    EXPECT_STREQ(loop->backend_name(), "WSAPoll");
#else
    EXPECT_STREQ(loop->backend_name(), "epoll");
#endif
    std::vector<Event> events(1);
    EXPECT_EQ(loop->poll(events, 5), 0);
    EXPECT_TRUE(events.empty());
    EXPECT_FALSE(loop->add(kInvalidSocket, kEventRead));
    EXPECT_FALSE(loop->modify(kInvalidSocket, kEventRead));
    EXPECT_FALSE(loop->remove(kInvalidSocket));
    auto socket = create_tcp_socket(AF_INET);
    ASSERT_TRUE(socket);
    EXPECT_FALSE(loop->modify(socket.native_handle(), kEventRead));
    EXPECT_FALSE(loop->remove(socket.native_handle()));
    EXPECT_TRUE(loop->add(socket.native_handle(), kEventRead));
    EXPECT_FALSE(loop->add(socket.native_handle(), kEventRead));
    EXPECT_TRUE(loop->remove(socket.native_handle()));
    EXPECT_FALSE(loop->remove(socket.native_handle()));
}

TEST(EventLoop, RealReadWriteAndSnapshotAfterRemoval) {
    auto loop = create_event_loop();
    ASSERT_TRUE(loop);
    SocketHandle listener;
    std::uint16_t port = 0;
    ASSERT_TRUE(bind_and_listen_loopback_ipv4(listener, port));
    auto client = connect_local(port);
    ASSERT_TRUE(client);
    SocketHandle peer(::accept(listener.native_handle(), nullptr, nullptr));
    ASSERT_TRUE(peer);
    int tag = 0;
    const auto fd = client.native_handle();
    ASSERT_TRUE(loop->add(fd, kEventWrite, &tag));
    std::vector<Event> events;
    ASSERT_EQ(loop->poll(events, 1000), 1);
    EXPECT_EQ(events[0].fd, fd);
    EXPECT_EQ(events[0].user_data, &tag);
    EXPECT_NE(events[0].events & kEventWrite, 0U);
    ASSERT_TRUE(loop->modify(fd, kEventRead, &client));
    ASSERT_TRUE(send_all(peer.native_handle(), "x"));
    ASSERT_EQ(loop->poll(events, 1000), 1);
    EXPECT_NE(events[0].events & kEventRead, 0U);
    ASSERT_TRUE(loop->remove(fd));
    EXPECT_EQ(events[0].user_data, &client);
    EXPECT_EQ(loop->poll(events, 5), 0);
    EXPECT_TRUE(events.empty());
}

TEST(BenchServer, RestartAndClosePorts) {
    BenchServer server;
    NetworkRuntime runtime;
    ASSERT_TRUE(runtime.ok());
    for (int round = 0; round < 3; ++round) {
        ASSERT_TRUE(server.start());
        EXPECT_TRUE(server.running());
        EXPECT_FALSE(server.start());
        const auto port = server.port();
        ASSERT_NE(port, 0);
        auto client = connect_local(port);
        ASSERT_TRUE(client);
        ASSERT_TRUE(send_all(client.native_handle(), "GET /slow?ms=5000 HTTP/1.1\r\nHost: localhost\r\n\r\n"));
        for (const auto deadline = Clock::now() + 1s;
             server.total_requests() == 0 && Clock::now() < deadline;) std::this_thread::sleep_for(1ms);
        ASSERT_EQ(server.total_requests(), 1U);
        const auto before = Clock::now();
        server.stop();
        EXPECT_LT(Clock::now() - before, 200ms);
        EXPECT_FALSE(server.running());
        EXPECT_EQ(server.port(), 0);
        EXPECT_FALSE(connect_local(port));
    }
}

TEST(BenchServer, FixedPortAndConflictingBind) {
    BenchServer owner;
    ASSERT_TRUE(owner.start());
    const auto port = owner.port();
    BenchServer other(BenchServerConfig{.port = port});
    EXPECT_FALSE(other.start());
    owner.stop();
    ASSERT_TRUE(other.start());
    EXPECT_EQ(other.port(), port);
}

TEST(BenchServer, FastPayloadSlowAndNotFound) {
    BenchServer server;
    ASSERT_TRUE(server.start());
    auto loop = create_event_loop();
    ASSERT_TRUE(loop);
    HttpConnection fast(target(server.port(), "/fast", "localhost"));
    auto result = request(*loop, fast);
    ASSERT_TRUE(result);
    EXPECT_TRUE(result->ok);
    EXPECT_EQ(result->status_code, 200);
    EXPECT_EQ(result->body_bytes, 3U);
    EXPECT_GT(result->bytes_received, result->body_bytes);
    EXPECT_LT(result->latency_us, 2000000U);

    HttpConnection payload(target(server.port(), "/payload?bytes=2048"));
    result = request(*loop, payload);
    ASSERT_TRUE(result);
    EXPECT_TRUE(result->ok);
    EXPECT_EQ(result->body_bytes, 2048U);
    HttpConnection limited(target(server.port(), "/payload?bytes=2000000"));
    result = request(*loop, limited);
    ASSERT_TRUE(result);
    EXPECT_TRUE(result->ok);
    EXPECT_EQ(result->body_bytes, 1048576U);

    HttpConnection slow(target(server.port(), "/slow?ms=80"));
    result = request(*loop, slow);
    ASSERT_TRUE(result);
    EXPECT_TRUE(result->ok);
    EXPECT_GE(result->latency_us, 60000U);

    HttpConnection missing(target(server.port(), "/not-found"));
    result = request(*loop, missing);
    ASSERT_TRUE(result);
    EXPECT_FALSE(result->ok);
    EXPECT_EQ(result->status_code, 404);
    EXPECT_EQ(result->error_kind, ErrorKind::Http4xx);
}

TEST(BenchServer, FiveDelayedRequestsProgressConcurrently) {
    BenchServer server;
    ASSERT_TRUE(server.start());
    auto loop = create_event_loop();
    ASSERT_TRUE(loop);
    std::vector<std::unique_ptr<HttpConnection>> connections;
    for (int i = 0; i < 5; ++i) {
        connections.push_back(std::make_unique<HttpConnection>(target(server.port(), "/slow?ms=80")));
    }
    const auto start = Clock::now();
    for (const auto& conn : connections) ASSERT_TRUE(conn->start_request(*loop, start));
    std::vector<Event> events;
    std::size_t completed = 0;
    while (completed < connections.size() && Clock::now() - start < 1s) {
        dispatch(*loop, events);
        for (const auto& conn : connections) {
            if (const auto result = conn->take_outcome()) {
                EXPECT_TRUE(result->ok);
                EXPECT_GE(result->latency_us, 60000U);
                ++completed;
            }
        }
    }
    EXPECT_EQ(completed, 5U);
    EXPECT_LT(Clock::now() - start, 300ms);
}

TEST(BenchServer, DeterministicFlakyRates) {
    BenchServer server;
    ASSERT_TRUE(server.start());
    auto loop = create_event_loop();
    ASSERT_TRUE(loop);
    for (const auto& [path, errors] : std::array{
             std::pair{"/flaky?rate=0.5", 10}, std::pair{"/flaky?rate=0.3", 6}, std::pair{"/flaky", 4}}) {
        HttpConnection conn(target(server.port(), path));
        int failures = 0;
        for (int i = 0; i < 20; ++i) {
            const auto result = request(*loop, conn);
            ASSERT_TRUE(result);
            if (result->ok) {
                EXPECT_EQ(result->status_code, 200);
            } else {
                EXPECT_EQ(result->status_code, 503);
                EXPECT_EQ(result->error_kind, ErrorKind::Http5xx);
                ++failures;
            }
        }
        EXPECT_EQ(failures, errors);
        EXPECT_EQ(conn.connects_established(), 1U);
    }
}

TEST(BenchServer, TwoHundredRequestsUseOneConnection) {
    BenchServer server;
    ASSERT_TRUE(server.start());
    auto loop = create_event_loop();
    ASSERT_TRUE(loop);
    HttpConnection conn(target(server.port(), "/fast"));
    for (int i = 0; i < 200; ++i) {
        const auto result = request(*loop, conn);
        ASSERT_TRUE(result);
        ASSERT_TRUE(result->ok) << i;
    }
    EXPECT_EQ(conn.connects_established(), 1U);
    EXPECT_EQ(conn.requests_completed(), 200U);
    EXPECT_EQ(server.total_requests(), 200U);
}

TEST(BenchServer, HandlesFragmentedAndPipelinedRequestsInOrder) {
    BenchServer server;
    ASSERT_TRUE(server.start());
    auto loop = create_event_loop();
    ASSERT_TRUE(loop);
    auto client = connect_local(server.port());
    ASSERT_TRUE(client);
    ASSERT_TRUE(send_all(client.native_handle(), "GET /slow?ms=20 HTTP/1.1\r\nHost: local"));
    std::this_thread::sleep_for(10ms);
    EXPECT_EQ(server.total_requests(), 0U);
    ASSERT_TRUE(send_all(client.native_handle(), "host\r\n\r\nGET /payload?bytes=25 HTTP/1.1\r\nHost: localhost\r\n"
                                               "Connection: close\r\n\r\n"));
    const auto wire = read_until_close(*loop, client.native_handle());
    std::string_view remaining = wire;
    HttpResponseParser parser;
    for (const std::uint64_t size : {3U, 25U}) {
        std::size_t consumed = 0;
        ASSERT_EQ(parser.feed(remaining, consumed), ParseStatus::Complete);
        EXPECT_EQ(parser.response().status_code, 200);
        EXPECT_EQ(parser.response().body_bytes, size);
        EXPECT_EQ(parser.response().keep_alive, size == 3);
        remaining.remove_prefix(consumed);
        parser.reset();
    }
    EXPECT_TRUE(remaining.empty());
}

TEST(BenchServer, RejectsInvalidParametersMethodAndOversizedHeaders) {
    BenchServer server(BenchServerConfig{.max_request_header_bytes = 128});
    ASSERT_TRUE(server.start());
    auto loop = create_event_loop();
    ASSERT_TRUE(loop);
    for (auto path : {"/payload?bytes=-1", "/slow?ms=x", "/flaky?rate=1.1", "/flaky?rate=nan"}) {
        HttpConnection conn(target(server.port(), path));
        const auto result = request(*loop, conn);
        ASSERT_TRUE(result);
        EXPECT_EQ(result->status_code, 400);
    }
    for (const auto& [wire, code] : std::array{
         std::pair{std::string("POST /fast HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"), 405},
         std::pair{"GET /fast HTTP/1.1\r\nHost: localhost\r\nX: " + std::string(128, 'a'), 431}}) {
        auto client = connect_local(server.port());
        ASSERT_TRUE(client);
        ASSERT_TRUE(send_all(client.native_handle(), wire));
        const auto received = read_until_close(*loop, client.native_handle());
        HttpResponseParser parser;
        std::size_t consumed = 0;
        ASSERT_EQ(parser.feed(received, consumed), ParseStatus::Complete);
        EXPECT_EQ(parser.response().status_code, code);
    }
}

TEST(HttpConnection, TimeoutAndInvalidTargets) {
    BenchServer server;
    ASSERT_TRUE(server.start());
    auto loop = create_event_loop();
    ASSERT_TRUE(loop);
    HttpConnection slow(target(server.port(), "/slow?ms=100"), 20);
    const auto timed_out = request(*loop, slow);
    ASSERT_TRUE(timed_out);
    EXPECT_EQ(timed_out->error_kind, ErrorKind::Timeout);
    EXPECT_EQ(slow.requests_completed(), 1U);
    for (auto url : {target(server.port(), "/fast", "192.0.2.1"), target(server.port(), "/fast\r\n")}) {
        HttpConnection invalid(url);
        const auto result = request(*loop, invalid);
        ASSERT_TRUE(result);
        EXPECT_EQ(result->error_kind, ErrorKind::ConnectError);
        EXPECT_EQ(invalid.connects_established(), 0U);
    }
}

TEST(HttpConnection, PostEchoReusesOneConnectionForOneHundredRequests) {
    BenchServer server;
    ASSERT_TRUE(server.start());
    auto loop = create_event_loop();
    ASSERT_TRUE(loop);
    const std::string body = R"({"order_id":1001,"qty":2})";
    HttpRequestSpec spec{target(server.port(), "/echo"), "post", {{"X-Test", "value"}}, body};
    HttpConnection conn(spec);
    for (int i = 0; i < 100; ++i) {
        const auto outcome = request(*loop, conn);
        ASSERT_TRUE(outcome);
        ASSERT_TRUE(outcome->ok) << i;
        EXPECT_EQ(outcome->status_code, 200);
        EXPECT_EQ(outcome->body_bytes, body.size());
    }
    EXPECT_EQ(conn.connects_established(), 1U);
    EXPECT_EQ(conn.requests_completed(), 100U);
    spec.body.clear();
    HttpConnection empty(spec);
    const auto outcome = request(*loop, empty);
    ASSERT_TRUE(outcome);
    EXPECT_TRUE(outcome->ok);
    EXPECT_EQ(outcome->body_bytes, 0U);
    spec.body.assign(1048576, 'a');
    HttpConnection large(spec);
    const auto large_outcome = request(*loop, large);
    ASSERT_TRUE(large_outcome);
    EXPECT_TRUE(large_outcome->ok);
    EXPECT_EQ(large_outcome->body_bytes, spec.body.size());
}

TEST(BenchServer, PostBodyFragmentsAndPipelineEchoExactBytes) {
    BenchServer server;
    ASSERT_TRUE(server.start());
    auto loop = create_event_loop();
    ASSERT_TRUE(loop);
    auto socket = connect_local(server.port());
    ASSERT_TRUE(socket);
    const std::string body("a\0b\r\nc", 6);
    ASSERT_TRUE(send_all(socket.native_handle(), "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 6\r\n\r\na"));
    std::this_thread::sleep_for(20ms);
    EXPECT_EQ(server.total_requests(), 0U);
    ASSERT_TRUE(send_all(socket.native_handle(), std::string_view(body).substr(1)));
    ASSERT_TRUE(send_all(socket.native_handle(), "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}"));
    const auto wire = read_until_close(*loop, socket.native_handle());
    std::string_view remaining = wire;
    HttpResponseParser parser;
    for (const auto& expected : {body, std::string("{}")}) {
        const auto header_end = remaining.find("\r\n\r\n");
        ASSERT_NE(header_end, std::string_view::npos);
        EXPECT_EQ(remaining.substr(header_end + 4, expected.size()), expected);
        std::size_t consumed = 0;
        ASSERT_EQ(parser.feed(remaining, consumed), ParseStatus::Complete);
        EXPECT_EQ(parser.response().body_bytes, expected.size());
        EXPECT_EQ(parser.response().status_code, 200);
        remaining.remove_prefix(consumed);
        parser.reset();
    }
    EXPECT_TRUE(remaining.empty());
}

TEST(BenchServer, PostFramingAndMethodGuards) {
    BenchServer server;
    ASSERT_TRUE(server.start());
    auto loop = create_event_loop();
    ASSERT_TRUE(loop);
    const std::pair<std::string_view, int> cases[] = {
        {"POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1048577\r\n\r\n", 413},
        {"POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 2\r\nContent-Length: 3\r\n\r\n", 400},
        {"POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: -1\r\n\r\n", 400},
        {"POST /echo HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n", 400},
        {"GET /fast HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1\r\n\r\n", 400},
        {"GET /echo HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", 405},
        {"POST /fast HTTP/1.1\r\nHost: localhost\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}", 405},
        {"POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 2\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}", 200},
    };
    for (const auto& [message, status] : cases) {
        SCOPED_TRACE(message);
        auto socket = connect_local(server.port());
        ASSERT_TRUE(socket);
        ASSERT_TRUE(send_all(socket.native_handle(), message));
        const auto response = read_until_close(*loop, socket.native_handle());
        HttpResponseParser parser;
        std::size_t consumed = 0;
        ASSERT_EQ(parser.feed(response, consumed), ParseStatus::Complete);
        EXPECT_EQ(parser.response().status_code, status);
        if (message.starts_with("GET /echo")) {
            EXPECT_NE(response.find("Allow: POST"), std::string::npos);
        }
        if (message.starts_with("POST /fast")) {
            EXPECT_NE(response.find("Allow: GET"), std::string::npos);
        }
    }
}

TEST(HttpConnection, RequestSpecDefendsAgainstUnsafeDirectConstruction) {
    auto loop = create_event_loop();
    ASSERT_TRUE(loop);
    const HttpRequestSpec specs[] = {
        {target(80, "/echo"), "POST", {{"Host", "evil"}}, "{}"},
        {target(80, "/echo"), "POST", {{"X", "a\r\nInjected: x"}}, "{}"},
        {target(80, "/echo"), "GET", {}, "{}"},
        {target(80, "/echo"), "PUT", {}, ""},
        {target(80, "/echo"), "POST", {}, std::string(1048577, 'x')},
        {target(80, "/echo", "example.com"), "POST", {}, "{}"}
    };
    for (const auto& spec : specs) {
        HttpConnection conn(spec);
        const auto outcome = request(*loop, conn);
        ASSERT_TRUE(outcome);
        EXPECT_EQ(outcome->error_kind, ErrorKind::ConnectError);
        EXPECT_FALSE(outcome->ok);
        EXPECT_EQ(conn.connects_established(), 0U);
    }
}
