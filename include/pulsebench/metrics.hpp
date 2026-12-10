#pragma once
#include "pulsebench/config.hpp"
#include <array>

namespace pulsebench {
enum class ErrorKind { ConnectError, Timeout, Http4xx, Http5xx, ProtocolError };
struct ErrorStats {
    std::uint64_t connect_errors = 0, timeouts = 0, http_4xx = 0, http_5xx = 0, protocol_errors = 0;
    [[nodiscard]] std::uint64_t total() const noexcept { return connect_errors + timeouts + http_4xx + http_5xx + protocol_errors; }
};
struct LatencyBucket { std::string label; std::uint64_t count = 0; };
struct MetricsSummary {
    std::uint64_t total_requests = 0, success_requests = 0, failed_requests = 0, total_bytes_received = 0;
    double duration_sec = 0, error_rate = 0, qps = 0, throughput_mb_s = 0;
    double avg_ms = 0, min_ms = 0, max_ms = 0, p50_ms = 0, p90_ms = 0, p95_ms = 0, p99_ms = 0, p999_ms = 0;
    ErrorStats errors;
    std::array<LatencyBucket, 5> latency_buckets;
};
struct GateResult {
    double threshold_p99_ms = 0, threshold_error_rate_max = 0, threshold_min_qps = 0;
    bool passed = false;
    std::vector<std::string> failure_reasons;
};
// Each instance has one writer. Aggregate only after all writers have joined.
// Padding is intentional: adjacent workers must never share a cache line.
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
class alignas(64) WorkerMetrics {
public:
    void reserve(std::size_t expected_samples);
    void record_success(std::uint64_t latency_us, std::uint64_t bytes_received = 0);
    void record_error(ErrorKind kind, std::uint64_t bytes_received = 0);
    void reset() noexcept;
private:
    std::uint64_t success_requests_ = 0, total_bytes_received_ = 0;
    ErrorStats errors_;
    std::array<std::uint64_t, 5> buckets_{};
    std::vector<std::uint64_t> latencies_us_;
    friend MetricsSummary aggregate_metrics(const std::vector<WorkerMetrics>& workers, double duration_sec);
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif
// Samples must be sorted in ascending order. Percentiles use R-7 interpolation.
double compute_percentile_us(const std::vector<std::uint64_t>& sorted_samples_us, double percentile) noexcept;
MetricsSummary aggregate_metrics(const std::vector<WorkerMetrics>& workers, double duration_sec);
GateResult evaluate_gate(const MetricsSummary& summary, const ThresholdConfig& thresholds);
} // namespace pulsebench
