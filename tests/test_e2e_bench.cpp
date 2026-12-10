#include "pulsebench/runner.hpp"
#include "pulsebench/bench_server.hpp"
#include "net/socket_utils.hpp"
#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <set>
#include <thread>
#include <unordered_map>

using namespace pulsebench;
using namespace std::chrono_literals;

namespace {
class BenchmarkTest : public testing::Test {
protected:
    void SetUp() override { ASSERT_TRUE(server.start()); }
    BenchConfig config(std::string_view path) const {
        BenchConfig value;
        value.target_url = "http://127.0.0.1:" + std::to_string(server.port()) + std::string(path);
        value.threads = 2;
        value.connections = 6;
        value.duration_sec = 0.5;
        return value;
    }
    BenchServer server;
};
bool has_reason(const GateResult& gate, std::string_view needle) {
    return std::any_of(gate.failure_reasons.begin(), gate.failure_reasons.end(),
                      [needle](const auto& text) { return text.find(needle) != std::string::npos; });
}
}

TEST_F(BenchmarkTest, FastEndpointPassesGateAndReusesConnections) {
    auto value = config("/fast");
    value.connections = 8;
    value.thresholds.max_p99_ms = 50;
    const auto result = run_benchmark(value);
    ASSERT_TRUE(result.ok) << result.error;
    EXPECT_TRUE(result.gate.passed);
    EXPECT_GT(result.summary.total_requests, 100U);
    EXPECT_EQ(result.summary.error_rate, 0);
    EXPECT_GT(result.summary.qps, 0);
    EXPECT_GE(result.total_connects, 1U);
    EXPECT_LE(result.total_connects, 8U);
    EXPECT_GE(result.meta.duration_sec, 0.5);
}

TEST_F(BenchmarkTest, SlowEndpointTriggersP99GateFailure) {
    auto value = config("/slow?ms=60");
    value.duration_sec = 0.6;
    value.thresholds.max_p99_ms = 25;
    const auto result = run_benchmark(value);
    ASSERT_TRUE(result.ok) << result.error;
    EXPECT_FALSE(result.gate.passed);
    EXPECT_GT(result.summary.success_requests, 0U);
    EXPECT_GE(result.summary.p99_ms, 50);
    EXPECT_TRUE(has_reason(result.gate, "P99"));
    EXPECT_EQ(result.summary.failed_requests, 0U);
}

TEST_F(BenchmarkTest, FlakyEndpointTriggersErrorRateGateFailure) {
    auto value = config("/flaky?rate=0.25");
    value.thresholds.max_error_rate = 0.05;
    value.thresholds.max_p99_ms = 100;
    const auto result = run_benchmark(value);
    ASSERT_TRUE(result.ok) << result.error;
    EXPECT_FALSE(result.gate.passed);
    EXPECT_GT(result.summary.errors.http_5xx, 0U);
    EXPECT_GE(result.summary.error_rate, 0.15);
    EXPECT_TRUE(has_reason(result.gate, "error rate"));
}

TEST_F(BenchmarkTest, ConstantQpsThrottlesThroughput) {
    auto value = config("/fast");
    value.mode = RunMode::ConstantQps;
    value.target_qps = 200;
    value.duration_sec = 0.8;
    const auto result = run_benchmark(value);
    ASSERT_TRUE(result.ok) << result.error;
    EXPECT_EQ(result.summary.error_rate, 0);
    EXPECT_GE(result.summary.qps, 120);
    EXPECT_LE(result.summary.qps, 280);
}

TEST_F(BenchmarkTest, ScalingSuiteProducesAllStepsAndMetadata) {
    auto value = config("/fast");
    value.mode = RunMode::ScalingSuite;
    value.scaling_connections = {2, 6, 12};
    value.duration_sec = 0.25;
    const auto result = run_benchmark(value);
    ASSERT_TRUE(result.ok) << result.error;
    ASSERT_EQ(result.scaling_curve.size(), 3U);
    for (std::size_t i = 0; i < 3; ++i) {
        const auto& step = result.scaling_curve[i];
        EXPECT_EQ(step.connections, value.scaling_connections[i]);
        EXPECT_GT(step.qps, 0);
        EXPECT_EQ(step.error_rate, 0);
        EXPECT_DOUBLE_EQ(step.qps, step.summary.qps);
        EXPECT_DOUBLE_EQ(step.p95_ms, step.summary.p95_ms);
        EXPECT_DOUBLE_EQ(step.p99_ms, step.summary.p99_ms);
        EXPECT_GE(step.summary.duration_sec, value.duration_sec);
    }
    const auto best = std::max_element(result.scaling_curve.begin(), result.scaling_curve.end(),
        [](const auto& a, const auto& b) { return a.qps < b.qps; });
    EXPECT_EQ(result.meta.connections, best->connections);
    EXPECT_EQ(result.summary.qps, best->qps);
    EXPECT_LE(result.total_connects, 20U);
    EXPECT_GE(result.meta.duration_sec, 0.75);
    EXPECT_FALSE(result.meta.run_id.empty());
    EXPECT_TRUE(result.meta.run_id.ends_with("-suite"));
    EXPECT_TRUE(result.meta.started_at.ends_with('Z'));
    EXPECT_FALSE(result.meta.platform.empty());
#ifdef _WIN32
    EXPECT_EQ(result.meta.engine, "PulseBench C++20 (WSAPoll)");
#else
    EXPECT_EQ(result.meta.engine, "PulseBench C++20 (epoll)");
#endif
}

TEST_F(BenchmarkTest, PayloadEndpointMeasuresThroughput) {
    const auto result = run_benchmark(config("/payload?bytes=4096"));
    ASSERT_TRUE(result.ok) << result.error;
    EXPECT_GT(result.summary.throughput_mb_s, 0);
    EXPECT_GE(result.summary.total_bytes_received, result.summary.success_requests * 4096);
}

TEST_F(BenchmarkTest, RunnerRejectsNonLoopbackAndSupportsEarlyStop) {
    auto value = config("/fast");
    value.target_url = "http://example.com/";
    const auto invalid = run_benchmark(value);
    EXPECT_FALSE(invalid.ok);
    EXPECT_FALSE(invalid.error.empty());
    EXPECT_EQ(invalid.summary.total_requests, 0U);
    EXPECT_FALSE(invalid.gate.passed);

    value = config("/slow?ms=5000");
    value.duration_sec = 5;
    std::atomic<bool> stop{true};
    auto begin = std::chrono::steady_clock::now();
    auto result = run_benchmark(value, &stop);
    EXPECT_TRUE(result.ok);
    EXPECT_LT(std::chrono::steady_clock::now() - begin, 500ms);
    EXPECT_EQ(result.summary.total_requests, 0U);
    stop.store(false);
    std::jthread stopper([&] { std::this_thread::sleep_for(150ms); stop.store(true); });
    begin = std::chrono::steady_clock::now();
    result = run_benchmark(value, &stop);
    EXPECT_TRUE(result.ok);
    EXPECT_LT(std::chrono::steady_clock::now() - begin, 500ms);
    EXPECT_EQ(result.summary.failed_requests, 0U);
    EXPECT_EQ(result.summary.success_requests, 0U);
    EXPECT_FALSE(result.gate.passed);
}

TEST_F(BenchmarkTest, UnevenShardsAndLowRateDoNotBurst) {
    auto value = config("/fast");
    value.connections = 7;
    value.mode = RunMode::ConstantQps;
    value.target_qps = 10;
    value.duration_sec = 0.8;
    const auto result = run_benchmark(value);
    ASSERT_TRUE(result.ok) << result.error;
    EXPECT_GE(result.summary.total_requests, 6U);
    EXPECT_LE(result.summary.total_requests, 10U);
    EXPECT_EQ(result.summary.failed_requests, 0U);
    EXPECT_LE(result.total_connects, 7U);
}

TEST_F(BenchmarkTest, DeadlineDoesNotInventTimeoutsAndZeroSuiteUsesLastStep) {
    auto value = config("/slow?ms=5000");
    value.mode = RunMode::ScalingSuite;
    value.scaling_connections = {2, 4};
    value.duration_sec = 0.05;
    const auto result = run_benchmark(value);
    ASSERT_TRUE(result.ok) << result.error;
    ASSERT_EQ(result.scaling_curve.size(), 2U);
    EXPECT_EQ(result.meta.connections, 4U);
    EXPECT_EQ(result.summary.total_requests, 0U);
    EXPECT_FALSE(result.gate.passed);
    for (const auto& point : result.scaling_curve) EXPECT_EQ(point.summary.failed_requests, 0U);
}
TEST_F(BenchmarkTest, CancelledSuiteHasCompleteDefaultMetadata) {
    auto value = config("/fast");
    value.mode = RunMode::ScalingSuite;
    std::atomic<bool> stop{true};
    const auto result = run_benchmark(value, &stop);
    ASSERT_TRUE(result.ok);
    EXPECT_FALSE(result.meta.engine.empty());
    EXPECT_TRUE(result.scaling_curve.empty());
    const std::array<std::string_view, 5> labels = {"<1ms", "1-5ms", "5-10ms", "10-50ms", ">50ms"};
    for (std::size_t i = 0; i < labels.size(); ++i) {
        EXPECT_EQ(result.summary.latency_buckets[i].label, labels[i]);
        EXPECT_EQ(result.summary.latency_buckets[i].count, 0U);
    }
    EXPECT_FALSE(result.gate.passed);
}
TEST_F(BenchmarkTest, PostEchoMeasuresThroughputAndPreservesMethod) {
    auto value = config("/echo");
    value.method = "post";
    value.body = R"({"order_id":1001,"qty":2})";
    value.headers = {{"X-Bench-Client", "PulseBench"}};
    const auto result = run_benchmark(value);
    ASSERT_TRUE(result.ok) << result.error;
    EXPECT_EQ(result.meta.method, "POST");
    EXPECT_GT(result.summary.total_requests, 100U);
    EXPECT_EQ(result.summary.error_rate, 0);
    EXPECT_GT(result.summary.throughput_mb_s, 0);
    EXPECT_GE(result.total_connects, 1U);
    EXPECT_LE(result.total_connects, value.connections);
}

TEST_F(BenchmarkTest, ConsecutiveRunsGenerateUniqueRunIds) {
    std::set<std::string> ids;
    auto value = config("/fast");
    value.threads = 1;
    value.connections = 2;
    value.duration_sec = 0.05;
    for (int i = 0; i < 5; ++i) {
        const auto result = run_benchmark(value);
        ASSERT_TRUE(result.ok) << result.error;
        ids.insert(result.meta.run_id);
    }
    EXPECT_EQ(ids.size(), 5U);
}

TEST(BenchmarkGateRegression, ScalingSuiteFailsGateWhenAnyStepFails) {
    net::NetworkRuntime runtime;
    ASSERT_TRUE(runtime.ok());
    net::SocketHandle listener;
    std::uint16_t listen_port = 0;
    ASSERT_TRUE(net::bind_and_listen_loopback_ipv4(listener, listen_port));
    ASSERT_TRUE(net::set_non_blocking(listener.native_handle(), true));
    std::atomic<bool> stop_server{false};
    std::jthread mock_server([&] {
        auto loop = net::create_event_loop();
        if (!loop || !loop->add(listener.native_handle(), net::kEventRead)) return;
        struct Peer {
            net::SocketHandle sock;
            bool fail_step = false;
            std::string input;
        };
        std::unordered_map<net::NativeSocket, Peer> peers;
        std::size_t accepted_total = 0;
        std::vector<net::Event> events;
        constexpr std::string_view kOk = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: keep-alive\r\n\r\nok";
        constexpr std::string_view kFail = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 4\r\nConnection: keep-alive\r\n\r\nfail";
        while (!stop_server.load(std::memory_order_relaxed)) {
            if (loop->poll(events, 5) < 0) break;
            for (const auto& ev : events) {
                if (ev.fd == listener.native_handle()) {
                    for (;;) {
                        net::SocketHandle accepted(::accept(listener.native_handle(), nullptr, nullptr));
                        if (!accepted) break;
                        const auto fd = accepted.native_handle();
                        if (!net::set_non_blocking(fd, true)) continue;
                        ++accepted_total;
                        // Step 1 uses 1 connection (200 OK); Step 2 connects additional sockets (503).
                        const bool should_fail = accepted_total >= 2;
                        if (loop->add(fd, net::kEventRead)) {
                            peers.emplace(fd, Peer{std::move(accepted), should_fail, {}});
                        }
                    }
                    continue;
                }
                const auto it = peers.find(ev.fd);
                if (it == peers.end()) continue;
                std::array<char, 4096> buf{};
                const int n = net::receive_bytes(ev.fd, buf.data(), static_cast<int>(buf.size()));
                if (n <= 0) {
                    if (n < 0 && net::is_would_block_error(net::last_socket_error())) continue;
                    loop->remove(ev.fd);
                    peers.erase(it);
                    continue;
                }
                it->second.input.append(buf.data(), static_cast<std::size_t>(n));
                for (;;) {
                    const auto end = it->second.input.find("\r\n\r\n");
                    if (end == std::string::npos) break;
                    it->second.input.erase(0, end + 4);
                    const auto resp = it->second.fail_step ? kFail : kOk;
                    net::send_bytes(ev.fd, resp.data(), static_cast<int>(resp.size()));
                }
            }
        }
        loop.reset();
        peers.clear();
    });

    BenchConfig cfg;
    cfg.target_url = "http://127.0.0.1:" + std::to_string(listen_port) + "/fast";
    cfg.mode = RunMode::ScalingSuite;
    cfg.threads = 1;
    cfg.scaling_connections = {1, 2};
    cfg.duration_sec = 0.2;
    cfg.thresholds.max_p99_ms = 50.0;
    cfg.thresholds.max_error_rate = 0.01;
    const auto result = run_benchmark(cfg);
    stop_server.store(true, std::memory_order_relaxed);
    mock_server.join();

    ASSERT_TRUE(result.ok) << result.error;
    ASSERT_EQ(result.scaling_curve.size(), 2U);
    EXPECT_EQ(result.scaling_curve[0].error_rate, 0.0);
    EXPECT_GT(result.scaling_curve[0].qps, 0.0);
    EXPECT_DOUBLE_EQ(result.scaling_curve[1].error_rate, 1.0);
    EXPECT_FALSE(result.gate.passed);
    EXPECT_TRUE(has_reason(result.gate, "connections=2"));
}
