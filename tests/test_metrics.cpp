#include "pulsebench/metrics.hpp"
#include <gtest/gtest.h>
#include <limits>
#include <numeric>
#include <thread>
using namespace pulsebench;
static_assert(alignof(WorkerMetrics) >= 64);
static_assert(sizeof(WorkerMetrics) % 64 == 0);
namespace {
std::uint64_t bucket_total(const MetricsSummary& s) {
    std::uint64_t total = 0;
    for (const auto& bucket : s.latency_buckets) total += bucket.count;
    return total;
}
}
TEST(Metrics, EmptyAndInvalidDurations) {
    for (double duration : {0.0, -1.0, std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity()}) {
        const auto s = aggregate_metrics({}, duration);
        EXPECT_EQ(s.total_requests, 0U); EXPECT_EQ(s.duration_sec, 0);
        for (double value : {s.qps, s.throughput_mb_s, s.error_rate, s.min_ms, s.max_ms, s.avg_ms, s.p50_ms, s.p90_ms, s.p95_ms, s.p99_ms, s.p999_ms}) EXPECT_EQ(value, 0);
        const std::array<std::string, 5> labels = {"<1ms", "1-5ms", "5-10ms", "10-50ms", ">50ms"};
        for (std::size_t i = 0; i < 5; ++i) { EXPECT_EQ(s.latency_buckets[i].label, labels[i]); EXPECT_EQ(s.latency_buckets[i].count, 0U); }
        std::vector<WorkerMetrics> workers(1); workers[0].record_success(1000, 100);
        const auto populated = aggregate_metrics(workers, duration);
        EXPECT_EQ(populated.qps, 0); EXPECT_EQ(populated.throughput_mb_s, 0); EXPECT_EQ(populated.avg_ms, 1);
    }
}
TEST(Metrics, SingleSample) {
    std::vector<WorkerMetrics> workers(1); workers[0].record_success(1234);
    const auto s = aggregate_metrics(workers, 1);
    for (double value : {s.min_ms, s.max_ms, s.avg_ms, s.p50_ms, s.p90_ms, s.p95_ms, s.p99_ms, s.p999_ms}) EXPECT_DOUBLE_EQ(value, 1.234);
}
TEST(Metrics, KnownDistribution) {
    std::vector<WorkerMetrics> workers(1); workers[0].reserve(1000);
    for (std::uint64_t i = 1000; i > 0; --i) workers[0].record_success(i);
    const auto s = aggregate_metrics(workers, 2);
    EXPECT_DOUBLE_EQ(s.min_ms, 0.001); EXPECT_DOUBLE_EQ(s.max_ms, 1);
    EXPECT_DOUBLE_EQ(s.avg_ms, 0.5005); EXPECT_DOUBLE_EQ(s.p50_ms, 0.5005);
    EXPECT_DOUBLE_EQ(s.p90_ms, 0.9001); EXPECT_DOUBLE_EQ(s.p95_ms, 0.95005);
    EXPECT_DOUBLE_EQ(s.p99_ms, 0.99001); EXPECT_DOUBLE_EQ(s.p999_ms, 0.999001);
    EXPECT_LE(s.min_ms, s.p50_ms); EXPECT_LE(s.p50_ms, s.p90_ms); EXPECT_LE(s.p90_ms, s.p95_ms);
    EXPECT_LE(s.p95_ms, s.p99_ms); EXPECT_LE(s.p99_ms, s.p999_ms); EXPECT_LE(s.p999_ms, s.max_ms);
}
TEST(Metrics, PercentileInterpolationAndClamping) {
    const std::vector<std::uint64_t> samples = {0, 10, 100, 1000};
    EXPECT_DOUBLE_EQ(compute_percentile_us(samples, 50), 55);
    EXPECT_NEAR(compute_percentile_us(samples, 90), 730, 1e-10);
    EXPECT_DOUBLE_EQ(compute_percentile_us(samples, -1), 0);
    EXPECT_DOUBLE_EQ(compute_percentile_us(samples, 101), 1000);
    EXPECT_EQ(compute_percentile_us({}, 50), 0);
    EXPECT_EQ(compute_percentile_us(samples, std::numeric_limits<double>::quiet_NaN()), 0);
    EXPECT_EQ(compute_percentile_us(samples, std::numeric_limits<double>::infinity()), 0);
    EXPECT_EQ(compute_percentile_us({42}, 99), 42);
}
TEST(Metrics, BucketsAndErrorsConserveCounts) {
    std::vector<WorkerMetrics> workers(1);
    for (std::uint64_t sample : {0, 999, 1000, 4999, 5000, 9999, 10000, 49999, 50000, 120000}) workers[0].record_success(sample, 10);
    for (auto kind : {ErrorKind::ConnectError, ErrorKind::Timeout, ErrorKind::Http4xx, ErrorKind::Http5xx, ErrorKind::ProtocolError}) workers[0].record_error(kind, 20);
    const auto s = aggregate_metrics(workers, 1);
    for (const auto& bucket : s.latency_buckets) EXPECT_EQ(bucket.count, 2U);
    EXPECT_EQ(bucket_total(s), s.success_requests); EXPECT_EQ(s.success_requests, 10U);
    EXPECT_EQ(s.failed_requests, s.errors.total()); EXPECT_EQ(s.failed_requests, 5U);
    EXPECT_EQ(s.total_requests, 15U); EXPECT_DOUBLE_EQ(s.error_rate, 1.0 / 3.0); EXPECT_EQ(s.total_bytes_received, 200U);
    for (auto count : {s.errors.connect_errors, s.errors.timeouts, s.errors.http_4xx, s.errors.http_5xx, s.errors.protocol_errors}) EXPECT_EQ(count, 1U);
    workers[0].reset(); EXPECT_EQ(aggregate_metrics(workers, 1).total_requests, 0U);
    workers[0].record_success(50); EXPECT_EQ(aggregate_metrics(workers, 1).success_requests, 1U);
}
TEST(Metrics, LargeSamplesDoNotOverflowAverage) {
    std::vector<WorkerMetrics> workers(1);
    const auto value = std::numeric_limits<std::uint64_t>::max();
    workers[0].record_success(value); workers[0].record_success(value);
    EXPECT_DOUBLE_EQ(aggregate_metrics(workers, 1).avg_ms, static_cast<double>(value) / 1000.0);
}
TEST(Metrics, IndependentConcurrentWorkers) {
    std::vector<WorkerMetrics> workers(4);
    std::vector<std::thread> threads;
    for (std::size_t i = 0; i < workers.size(); ++i) threads.emplace_back([&, i] {
        workers[i].reserve(1000);
        for (int j = 0; j < 1000; ++j) { workers[i].record_success(1000, 1024); workers[i].record_error(ErrorKind::Timeout, 1024); }
    });
    for (auto& thread : threads) thread.join();
    const auto s = aggregate_metrics(workers, 2);
    EXPECT_EQ(s.total_requests, 8000U); EXPECT_EQ(s.success_requests, 4000U); EXPECT_EQ(s.failed_requests, 4000U);
    EXPECT_EQ(bucket_total(s), 4000U); EXPECT_EQ(s.total_bytes_received, 8192000U);
    EXPECT_DOUBLE_EQ(s.qps, 4000); EXPECT_DOUBLE_EQ(s.throughput_mb_s, 3.90625); EXPECT_DOUBLE_EQ(s.error_rate, 0.5);
}
TEST(Gate, BoundariesAndFailureReasons) {
    MetricsSummary s; s.total_requests = s.success_requests = 100; s.p99_ms = 20; s.error_rate = 0.001; s.qps = 10;
    ThresholdConfig t; t.min_qps = 10;
    EXPECT_TRUE(evaluate_gate(s, t).passed);
    s.p99_ms = 21; EXPECT_EQ(evaluate_gate(s, t).failure_reasons.size(), 1U);
    s.error_rate = 0.01; EXPECT_EQ(evaluate_gate(s, t).failure_reasons.size(), 2U);
    s.qps = 9; const auto result = evaluate_gate(s, t);
    EXPECT_FALSE(result.passed); EXPECT_EQ(result.failure_reasons.size(), 3U);
    EXPECT_EQ(result.threshold_p99_ms, 20); EXPECT_EQ(result.threshold_error_rate_max, 0.001); EXPECT_EQ(result.threshold_min_qps, 10);
    const auto empty = evaluate_gate({}, {}); EXPECT_FALSE(empty.passed); EXPECT_EQ(empty.failure_reasons.front(), "no requests completed");
    s = {}; s.total_requests = s.failed_requests = 1; s.error_rate = 1; t.max_error_rate = 1; t.min_qps = 0;
    EXPECT_FALSE(evaluate_gate(s, t).passed);
    s.success_requests = 1; s.p99_ms = std::numeric_limits<double>::quiet_NaN(); EXPECT_FALSE(evaluate_gate(s, t).passed);
}
