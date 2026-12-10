#pragma once

#include "pulsebench/metrics.hpp"
#include <atomic>

namespace pulsebench {
struct RunMeta {
    std::string method = "GET";
    std::string run_id;
    std::string engine;
    std::string platform;
    std::string target_url;
    std::string started_at;
    double duration_sec = 0.0;
    std::size_t threads = 0;
    std::size_t connections = 0;
};

struct ScalingPoint {
    std::size_t connections = 0;
    double qps = 0.0;
    double p95_ms = 0.0;
    double p99_ms = 0.0;
    double error_rate = 0.0;
    MetricsSummary summary;
};

struct BenchResult {
    bool ok = false;
    std::string error;
    RunMeta meta;
    MetricsSummary summary;
    std::vector<ScalingPoint> scaling_curve;
    GateResult gate;
    std::uint64_t total_connects = 0;
};

// Synchronous. The stop flag must outlive this call. A normal early stop is ok,
// while a run with no completed requests still fails the gate.
BenchResult run_benchmark(BenchConfig config, const std::atomic<bool>* stop_flag = nullptr);
} // namespace pulsebench
