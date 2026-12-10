#include "pulsebench/runner.hpp"
#include "pulsebench/bench_server.hpp"
#include <gtest/gtest.h>
#include <algorithm>
#include <chrono>
#include <thread>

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
