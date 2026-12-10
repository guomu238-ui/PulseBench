#include "pulsebench/metrics.hpp"
#include <algorithm>
#include <cmath>

namespace pulsebench {
void WorkerMetrics::reserve(std::size_t expected_samples) { latencies_us_.reserve(expected_samples); }
void WorkerMetrics::record_success(std::uint64_t latency_us, std::uint64_t bytes_received) {
    // Allocate first: a failed allocation must not break sample/count conservation.
    latencies_us_.push_back(latency_us);
    ++success_requests_;
    total_bytes_received_ += bytes_received;
    const std::size_t bucket = latency_us < 1000 ? 0 : latency_us < 5000 ? 1 : latency_us < 10000 ? 2 : latency_us < 50000 ? 3 : 4;
    ++buckets_[bucket];
}
void WorkerMetrics::record_error(ErrorKind kind, std::uint64_t bytes_received) {
    switch (kind) {
    case ErrorKind::ConnectError: ++errors_.connect_errors; break;
    case ErrorKind::Timeout: ++errors_.timeouts; break;
    case ErrorKind::Http4xx: ++errors_.http_4xx; break;
    case ErrorKind::Http5xx: ++errors_.http_5xx; break;
    case ErrorKind::ProtocolError: ++errors_.protocol_errors; break;
    }
    total_bytes_received_ += bytes_received;
}
void WorkerMetrics::reset() noexcept {
    success_requests_ = total_bytes_received_ = 0;
    errors_ = {};
    buckets_.fill(0);
    latencies_us_.clear();
}
double compute_percentile_us(const std::vector<std::uint64_t>& samples, double percentile) noexcept {
    if (samples.empty() || !std::isfinite(percentile)) return 0;
    const double rank = (std::clamp(percentile, 0.0, 100.0) / 100.0) * static_cast<double>(samples.size() - 1);
    const auto lo = static_cast<std::size_t>(std::floor(rank));
    const auto hi = static_cast<std::size_t>(std::ceil(rank));
    return static_cast<double>(samples[lo]) + (rank - static_cast<double>(lo)) * static_cast<double>(samples[hi] - samples[lo]);
}
MetricsSummary aggregate_metrics(const std::vector<WorkerMetrics>& workers, double duration_sec) {
    MetricsSummary s;
    s.latency_buckets = {{{"<1ms", 0}, {"1-5ms", 0}, {"5-10ms", 0}, {"10-50ms", 0}, {">50ms", 0}}};
    std::vector<std::uint64_t> samples;
    std::size_t total_samples = 0;
    for (const auto& worker : workers) total_samples += worker.latencies_us_.size();
    samples.reserve(total_samples);
    for (const auto& worker : workers) {
        s.success_requests += worker.success_requests_;
        s.total_bytes_received += worker.total_bytes_received_;
        s.errors.connect_errors += worker.errors_.connect_errors;
        s.errors.timeouts += worker.errors_.timeouts;
        s.errors.http_4xx += worker.errors_.http_4xx;
        s.errors.http_5xx += worker.errors_.http_5xx;
        s.errors.protocol_errors += worker.errors_.protocol_errors;
        for (std::size_t i = 0; i < 5; ++i) s.latency_buckets[i].count += worker.buckets_[i];
        samples.insert(samples.end(), worker.latencies_us_.begin(), worker.latencies_us_.end());
    }
    s.failed_requests = s.errors.total();
    s.total_requests = s.success_requests + s.failed_requests;
    if (std::isfinite(duration_sec) && duration_sec > 0) {
        s.duration_sec = duration_sec;
        s.qps = static_cast<double>(s.total_requests) / duration_sec;
        s.throughput_mb_s = static_cast<double>(s.total_bytes_received) / (1024.0 * 1024.0) / duration_sec;
    }
    if (s.total_requests != 0) s.error_rate = static_cast<double>(s.failed_requests) / static_cast<double>(s.total_requests);
    if (!samples.empty()) {
        std::sort(samples.begin(), samples.end());
        long double sum = 0;
        for (auto sample : samples) sum += static_cast<long double>(sample);
        s.avg_ms = static_cast<double>(sum / static_cast<long double>(samples.size()) / 1000.0L);
        s.min_ms = static_cast<double>(samples.front()) / 1000.0;
        s.max_ms = static_cast<double>(samples.back()) / 1000.0;
        s.p50_ms = compute_percentile_us(samples, 50) / 1000.0;
        s.p90_ms = compute_percentile_us(samples, 90) / 1000.0;
        s.p95_ms = compute_percentile_us(samples, 95) / 1000.0;
        s.p99_ms = compute_percentile_us(samples, 99) / 1000.0;
        s.p999_ms = compute_percentile_us(samples, 99.9) / 1000.0;
    }
    return s;
}
GateResult evaluate_gate(const MetricsSummary& s, const ThresholdConfig& t) {
    GateResult result;
    result.threshold_p99_ms = t.max_p99_ms;
    result.threshold_error_rate_max = t.max_error_rate;
    result.threshold_min_qps = t.min_qps;
    auto& reasons = result.failure_reasons;
    if (s.total_requests == 0) reasons.emplace_back("no requests completed");
    else if (s.success_requests == 0) reasons.emplace_back("no successful requests completed");
    if (!std::isfinite(t.max_p99_ms) || t.max_p99_ms <= 0 || !std::isfinite(t.max_error_rate) || t.max_error_rate < 0 || t.max_error_rate > 1 || !std::isfinite(t.min_qps) || t.min_qps < 0) reasons.emplace_back("invalid thresholds");
    if (!std::isfinite(s.p99_ms) || !std::isfinite(s.error_rate) || !std::isfinite(s.qps)) reasons.emplace_back("non-finite summary metrics");
    if (s.p99_ms > t.max_p99_ms) reasons.emplace_back("P99 latency exceeds threshold");
    if (s.error_rate > t.max_error_rate) reasons.emplace_back("error rate exceeds threshold");
    if (t.min_qps > 0 && s.qps < t.min_qps) reasons.emplace_back("QPS below minimum");
    result.passed = reasons.empty();
    return result;
}
} // namespace pulsebench
