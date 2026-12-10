#include "pulsebench/runner.hpp"
#include "pulsebench/http_client.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <exception>
#include <latch>
#include <stdexcept>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace pulsebench {
namespace {
using Clock = std::chrono::steady_clock;
using Seconds = std::chrono::duration<double>;
using namespace std::chrono_literals;

bool stopped(const std::atomic<bool>* flag) noexcept {
    return flag && flag->load(std::memory_order_relaxed);
}

std::string platform() {
#if defined(_WIN32)
    std::string name = "Windows";
#elif defined(__linux__)
    std::string name = "Linux";
#else
    std::string name = "Unknown";
#endif
#if defined(_M_ARM64) || defined(__aarch64__)
    return name + " aarch64";
#elif defined(_M_X64) || defined(__x86_64__)
    return name + " x86_64";
#elif defined(_M_IX86) || defined(__i386__)
    return name + " x86";
#else
    return name + " unknown-architecture";
#endif
}

RunMeta metadata(const BenchConfig& config) {
    RunMeta meta;
    const auto sys_now = std::chrono::system_clock::now();
    const auto time = std::chrono::system_clock::to_time_t(sys_now);
    const auto raw_ms = std::chrono::duration_cast<std::chrono::milliseconds>(sys_now.time_since_epoch()).count() % 1000;
    const unsigned ms = static_cast<unsigned>(raw_ms < 0 ? raw_ms + 1000 : raw_ms);
    static std::atomic<std::uint64_t> run_seq{0};
    const auto seq = run_seq.fetch_add(1, std::memory_order_relaxed) + 1;
#ifdef _WIN32
    const auto pid = static_cast<unsigned long long>(GetCurrentProcessId());
#else
    const auto pid = static_cast<unsigned long long>(getpid());
#endif
    std::tm utc{};
#ifdef _WIN32
    if (gmtime_s(&utc, &time) != 0) throw std::runtime_error("Could not format UTC time");
#else
    if (!gmtime_r(&time, &utc)) throw std::runtime_error("Could not format UTC time");
#endif
    char buffer[40]{};
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &utc);
    meta.started_at = buffer;
    std::strftime(buffer, sizeof(buffer), "%Y%m%d-%H%M%S", &utc);
    char suffix[64]{};
    std::snprintf(suffix, sizeof(suffix), "-%03u-p%llu-%llu", ms, pid, static_cast<unsigned long long>(seq));
    meta.run_id = std::string(buffer) + suffix + (config.mode == RunMode::ScalingSuite ? "-suite" : "-run");
    meta.target_url = config.target_url;
    meta.method = config.method;
    meta.threads = config.threads;
    meta.connections = config.connections;
    meta.platform = platform();
    return meta;
}

struct WorkerState {
    std::unique_ptr<net::EventLoop> loop;
    std::vector<std::unique_ptr<HttpConnection>> connections;
    std::vector<unsigned char> idle;
    std::vector<net::Event> events;
    std::exception_ptr error;
    std::uint64_t connects = 0;
    Clock::time_point ended{};
};

void work(WorkerState& state, WorkerMetrics& metrics, const BenchConfig& config,
          Clock::time_point start, const std::atomic<bool>* stop_flag, const std::atomic<bool>& abort) {
    const auto deadline = start + std::chrono::duration_cast<Clock::duration>(Seconds(config.duration_sec));
    const bool paced = config.mode == RunMode::ConstantQps;
    const double rate = config.target_qps *
        (static_cast<double>(state.connections.size()) / static_cast<double>(config.connections));
    // A floating duration keeps sub-clock intervals and extremely small rates
    // representable without overflowing an integral time_point.
    const double interval = paced ? 1.0 / rate : 0.0;
    const double backlog = std::min(1.0, static_cast<double>(state.connections.size()) * interval);
    double next_dispatch = 0.0;
    std::size_t cursor = 0;
    auto active = [&](Clock::time_point now) {
        return now < deadline && !stopped(stop_flag) && !abort.load(std::memory_order_relaxed);
    };
    auto collect = [&] {
        for (std::size_t i = 0; i < state.connections.size(); ++i) {
            if (auto outcome = state.connections[i]->take_outcome()) {
                if (outcome->ok) metrics.record_success(outcome->latency_us, outcome->bytes_received);
                else metrics.record_error(outcome->error_kind, outcome->bytes_received);
                state.idle[i] = 1;
            }
        }
    };

    while (active(Clock::now())) {
        auto now = Clock::now();
        const double elapsed = Seconds(now - start).count();
        if (paced) next_dispatch = std::max(next_dispatch, elapsed - backlog);
        for (std::size_t inspected = 0; inspected < state.connections.size(); ++inspected) {
            now = Clock::now();
            if (!active(now) || (paced && Seconds(now - start).count() < next_dispatch)) break;
            const auto index = cursor;
            cursor = (cursor + 1) % state.connections.size();
            if (!state.idle[index]) continue;
            if (!state.connections[index]->start_request(*state.loop, now)) {
                throw std::runtime_error("Idle connection refused a request");
            }
            state.idle[index] = 0;
            if (paced) next_dispatch += interval;
        }
        collect(); // Includes immediate connect failures.
        now = Clock::now();
        if (!active(now)) break;
        const bool any_idle = std::find(state.idle.begin(), state.idle.end(), 1) != state.idle.end();
        double wait = std::min(0.010, Seconds(deadline - now).count());
        if (paced && any_idle) wait = std::min(wait, std::max(0.0, next_dispatch - Seconds(now - start).count()));
        // Retry immediate failures at most once per millisecond, and avoid
        // busy-waiting for fractional-millisecond pacing deadlines.
        if (!paced && any_idle) wait = std::min(wait, 0.001);
        const int timeout_ms = std::clamp(static_cast<int>(std::ceil(wait * 1000.0)), 1, 10);
        if (state.loop->poll(state.events, timeout_ms) < 0) throw std::runtime_error("EventLoop poll failed");
        for (const auto& event : state.events) {
            now = Clock::now();
            if (!active(now)) break;
            static_cast<HttpConnection*>(event.user_data)->on_event(*state.loop, event.events, now);
        }
        now = Clock::now();
        if (active(now)) {
            for (auto& connection : state.connections) {
                now = Clock::now();
                if (!active(now)) break;
                connection->check_timeout(*state.loop, now);
            }
        }
        collect();
    }
    state.ended = Clock::now();
    for (auto& connection : state.connections) {
        state.connects += connection->connects_established();
        connection->close(*state.loop);
    }
}

BenchResult run_step(const BenchConfig& config, const std::atomic<bool>* stop_flag) {
    BenchResult result;
    result.meta = metadata(config);
    std::vector<WorkerMetrics> metrics(config.threads);
    std::vector<WorkerState> states(config.threads);
    std::latch ready(static_cast<std::ptrdiff_t>(config.threads));
    std::latch launch(1);
    std::atomic<bool> abort{false};
    Clock::time_point start{};
    std::vector<std::jthread> threads;
    threads.reserve(config.threads);
    try {
        for (std::size_t index = 0; index < config.threads; ++index) {
            threads.emplace_back([&, index] {
                auto& state = states[index];
                try {
                    state.loop = net::create_event_loop();
                    if (!state.loop) throw std::runtime_error("Could not create EventLoop");
                    const auto count = config.connections / config.threads + (index < config.connections % config.threads ? 1 : 0);
                    state.connections.reserve(count);
                    state.idle.assign(count, 1);
                    state.events.reserve(count);
                    metrics[index].reserve(16384);
                    for (std::size_t i = 0; i < count && !stopped(stop_flag) && !abort.load(); ++i) {
                        state.connections.push_back(std::make_unique<HttpConnection>(
                            HttpRequestSpec{config.parsed_url, config.method, config.headers, config.body}, config.timeout_ms));
                    }
                } catch (...) {
                    state.error = std::current_exception();
                    abort.store(true, std::memory_order_relaxed);
                }
                ready.count_down();
                launch.wait();
                try {
                    if (!abort.load(std::memory_order_relaxed) && !stopped(stop_flag)) {
                        work(state, metrics[index], config, start, stop_flag, abort);
                    }
                } catch (...) {
                    state.error = std::current_exception();
                    abort.store(true, std::memory_order_relaxed);
                }
                // Destroy sockets on their owning worker, before the loop.
                state.connections.clear();
            });
        }
    } catch (...) {
        abort.store(true, std::memory_order_relaxed);
        launch.count_down(); // Already started workers must never wait forever.
        for (auto& thread : threads) thread.join();
        throw;
    }
    ready.wait();
    start = Clock::now();
    launch.count_down();
    for (auto& thread : threads) thread.join();
    auto ended = start;
    for (const auto& state : states) {
        if (state.error) std::rethrow_exception(state.error);
        ended = std::max(ended, state.ended);
        result.total_connects += state.connects;
    }
    result.meta.engine = "PulseBench C++20 (" + std::string(states.front().loop->backend_name()) + ")";
    result.meta.duration_sec = Seconds(ended - start).count();
    result.summary = aggregate_metrics(metrics, result.meta.duration_sec);
    result.gate = evaluate_gate(result.summary, config.thresholds);
    result.ok = true;
    return result;
}
}

BenchResult run_benchmark(BenchConfig config, const std::atomic<bool>* stop_flag) {
    BenchResult result;
    try {
        const auto validation = validate_config(config);
        if (!validation.ok) {
            result.error = validation.error;
            return result;
        }
        if (config.mode != RunMode::ScalingSuite) return run_step(config, stop_flag);
        result.meta = metadata(config);
        result.summary = aggregate_metrics({}, 0.0);
#ifdef _WIN32
        result.meta.engine = "PulseBench C++20 (WSAPoll)";
#else
        result.meta.engine = "PulseBench C++20 (epoll)";
#endif
        const auto started = Clock::now();
        for (const auto count : config.scaling_connections) {
            if (stopped(stop_flag)) break;
            auto step_config = config;
            step_config.mode = RunMode::Duration;
            step_config.connections = count;
            const auto step = run_step(step_config, stop_flag);
            const auto& summary = step.summary;
            result.scaling_curve.push_back({count, summary.qps, summary.p95_ms, summary.p99_ms, summary.error_rate, summary});
            result.total_connects += step.total_connects;
            result.meta.engine = step.meta.engine;
            if (result.scaling_curve.size() == 1 || summary.qps > result.summary.qps || result.summary.qps == 0) {
                result.summary = summary;
                result.meta.connections = count;
            }
        }
        result.meta.duration_sec = Seconds(Clock::now() - started).count();
        result.gate = evaluate_gate(result.summary, config.thresholds);
        if (!result.scaling_curve.empty()) {
            std::vector<std::string> step_failures;
            for (const auto& point : result.scaling_curve) {
                const auto step_gate = evaluate_gate(point.summary, config.thresholds);
                if (!step_gate.passed) {
                    std::string reason = "scaling step connections=" + std::to_string(point.connections) + " failed: ";
                    for (std::size_t i = 0; i < step_gate.failure_reasons.size(); ++i) {
                        if (i != 0) reason += "; ";
                        reason += step_gate.failure_reasons[i];
                    }
                    step_failures.push_back(std::move(reason));
                }
            }
            if (!step_failures.empty()) {
                result.gate.failure_reasons = std::move(step_failures);
                result.gate.passed = false;
            }
        }
        result.ok = true;
    } catch (const std::exception& error) {
        result.ok = false;
        result.error = error.what();
        result.gate.passed = false;
    } catch (...) {
        result.ok = false;
        result.error = "Unknown benchmark execution failure";
        result.gate.passed = false;
    }
    return result;
}
} // namespace pulsebench
