#include "pulsebench/config.hpp"
#include "pulsebench/bench_server.hpp"
#include "pulsebench/runner.hpp"
#include "pulsebench/report_writer.hpp"
#include "net/http_wire.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <csignal>
#include <iostream>
#include <fstream>
#include <filesystem>
#include <optional>
#include <string_view>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

namespace {
std::vector<std::string> load_utf8_args(int argc, char* argv[]) {
#ifdef _WIN32
    int wide_argc = 0;
    LPWSTR* wide_argv = CommandLineToArgvW(GetCommandLineW(), &wide_argc);
    if (wide_argv) {
        const std::unique_ptr<LPWSTR, decltype(&LocalFree)> guard(wide_argv, LocalFree);
        std::vector<std::string> out;
        out.reserve(static_cast<std::size_t>(wide_argc));
        for (int i = 0; i < wide_argc; ++i) {
            const int needed = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide_argv[i], -1, nullptr, 0, nullptr, nullptr);
            if (needed <= 0) throw std::runtime_error("Could not decode Windows command-line arguments as UTF-8");
            std::string utf8(static_cast<std::size_t>(needed - 1), '\0');
            if (needed > 1 &&
                WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide_argv[i], -1, utf8.data(), needed, nullptr, nullptr) <= 0) {
                throw std::runtime_error("Could not decode Windows command-line arguments as UTF-8");
            }
            out.push_back(std::move(utf8));
        }
        return out;
    }
#endif
    std::vector<std::string> out;
    out.reserve(static_cast<std::size_t>(argc));
    for (int i = 0; i < argc; ++i) out.emplace_back(argv[i]);
    return out;
}

// Only lock-free atomic operations are used from the signal handler.
static_assert(std::atomic<bool>::is_always_lock_free);
std::atomic<bool> interrupted{false};
void on_interrupt(int) { interrupted.store(true, std::memory_order_relaxed); }

int invalid_server_option(std::string_view option) {
    std::cerr << "Invalid server option or value: " << option << ". Use --help.\n";
    return 2;
}

int serve(int argc, char* argv[]) {
    pulsebench::BenchServerConfig config;
    double duration = 0;
    for (int i = 2; i < argc; i += 2) {
        const std::string_view name(argv[i]);
        if (i + 1 == argc) return invalid_server_option(name);
        const std::string_view value(argv[i + 1]);
        using pulsebench::http_wire::parse_number;
        if (name == "--port") {
            if (!parse_number(value, config.port)) return invalid_server_option(name);
        } else if (name == "--payload-bytes") {
            if (!parse_number(value, config.default_payload_bytes) || config.default_payload_bytes > 1048576) return invalid_server_option(name);
        } else if (name == "--slow-ms") {
            if (!parse_number(value, config.default_slow_ms) || config.default_slow_ms > 5000) return invalid_server_option(name);
        } else if (name == "--flaky-rate") {
            if (!parse_number(value, config.default_flaky_rate) || !std::isfinite(config.default_flaky_rate) ||
                config.default_flaky_rate < 0 || config.default_flaky_rate > 1) return invalid_server_option(name);
        } else if (name == "--duration-sec") {
            if (!parse_number(value, duration) || !std::isfinite(duration) || duration <= 0) {
                return invalid_server_option(name);
            }
        } else {
            return invalid_server_option(name);
        }
    }
    const auto signal = std::signal(SIGINT, on_interrupt);
    if (signal == SIG_ERR) {
        std::cerr << "Could not install the interrupt handler.\n";
        return 1;
    }
    pulsebench::BenchServer server(config);
    if (!server.start()) {
        std::cerr << "Could not start the loopback server.\n";
        return 1;
    }
    using Clock = std::chrono::steady_clock;
    using Seconds = std::chrono::duration<double>;
    const auto start = Clock::now();
    std::cout << "Listening on http://127.0.0.1:" << server.port() << '\n' << std::flush;
    while (!interrupted.load(std::memory_order_relaxed) && server.running()) {
        const double remaining = duration > 0 ? duration - Seconds(Clock::now() - start).count() : 0.01;
        if (remaining <= 0) break;
        std::this_thread::sleep_for(Seconds(std::min(remaining, 0.01)));
    }
    const bool healthy = server.running();
    server.stop();
    return healthy ? 0 : 1;
}

void print_summary(const pulsebench::MetricsSummary& summary) {
    std::cout << "requests=" << summary.total_requests
              << " qps=" << summary.qps << " p95_ms=" << summary.p95_ms
              << " p99_ms=" << summary.p99_ms << " error_rate=" << summary.error_rate
              << " throughput_mb_s=" << summary.throughput_mb_s << '\n';
}

int benchmark(int argc, char* argv[]) {
    using namespace pulsebench;
    using http_wire::parse_number;
    BenchConfig config;
    config.duration_sec = 5.0;
    const bool suite = std::string_view(argv[1]) == "suite";
    config.mode = suite ? RunMode::ScalingSuite : RunMode::Duration;
    BenchServerConfig server_config;
    bool self_server = false;
    bool server_options = false;
    std::string path = "/fast";
    std::optional<std::string> output_dir;
    bool body_seen = false;
    bool body_file_seen = false;
    auto invalid = [](std::string_view option) {
        std::cerr << "Invalid benchmark option or value: " << option << ". Use --help.\n";
        return 2;
    };
    for (int i = 2; i < argc; ++i) {
        const std::string_view name(argv[i]);
        if (name == "--self-server") {
            self_server = true;
            continue;
        }
        if (++i == argc) return invalid(name);
        const std::string_view value(argv[i]);
        if (name == "--url") config.target_url = value;
        else if (name == "--method") config.method = value;
        else if (name == "--header") {
            HttpHeader header;
            const auto parsed = parse_header_line(value, header);
            if (!parsed.ok) return invalid(parsed.error);
            config.headers.push_back(std::move(header));
            if (config.headers.size() > 32) return invalid("At most 32 custom headers are allowed");
        } else if (name == "--body") {
            if (body_file_seen) return invalid("--body and --body-file are mutually exclusive");
            body_seen = true;
            config.body = value;
        } else if (name == "--body-file") {
            if (body_seen) return invalid("--body and --body-file are mutually exclusive");
            body_file_seen = true;
            const std::u8string encoded(value.begin(), value.end());
            const std::filesystem::path filename(encoded);
            std::error_code error;
            if (!std::filesystem::is_regular_file(filename, error) || error) return invalid("Body file is not readable");
            std::ifstream input(filename, std::ios::binary);
            if (!input) return invalid("Body file is not readable");
            std::string body(1048577, '\0');
            input.read(body.data(), static_cast<std::streamsize>(body.size()));
            const auto count = input.gcount();
            if (input.bad() || count > 1048576) return invalid("Body file is unreadable or exceeds 1 MiB");
            body.resize(static_cast<std::size_t>(count));
            config.body = std::move(body);
        }
        else if (name == "--out-dir") {
            if (value.empty() || value.find('\0') != std::string_view::npos) return invalid(name);
            output_dir = value;
        }
        else if (name == "--path") {
            path = value;
            server_options = true;
        } else if (name == "--threads") {
            if (!parse_number(value, config.threads)) return invalid(name);
        } else if (name == "--connections") {
            if (!parse_number(value, config.connections)) return invalid(name);
        } else if (name == "--duration-sec") {
            if (!parse_number(value, config.duration_sec)) return invalid(name);
        } else if (name == "--timeout-ms") {
            if (!parse_number(value, config.timeout_ms)) return invalid(name);
        } else if (name == "--qps") {
            if (suite || !parse_number(value, config.target_qps) || config.target_qps <= 0) return invalid(name);
            config.mode = RunMode::ConstantQps;
        } else if (name == "--max-p99-ms") {
            if (!parse_number(value, config.thresholds.max_p99_ms)) return invalid(name);
        } else if (name == "--max-error-rate") {
            if (!parse_number(value, config.thresholds.max_error_rate)) return invalid(name);
        } else if (name == "--min-qps") {
            if (!parse_number(value, config.thresholds.min_qps)) return invalid(name);
        } else if (name == "--scaling") {
            if (!suite) return invalid(name);
            config.scaling_connections.clear();
            auto remaining = value;
            for (;;) {
                const auto comma = remaining.find(',');
                std::size_t count = 0;
                if (!parse_number(remaining.substr(0, comma), count) || count == 0) return invalid(name);
                config.scaling_connections.push_back(count);
                if (comma == std::string_view::npos) break;
                remaining.remove_prefix(comma + 1);
            }
        } else if (name == "--server-payload-bytes") {
            server_options = true;
            if (!parse_number(value, server_config.default_payload_bytes) || server_config.default_payload_bytes > 1048576) return invalid(name);
        } else if (name == "--server-slow-ms") {
            server_options = true;
            if (!parse_number(value, server_config.default_slow_ms) || server_config.default_slow_ms > 5000) return invalid(name);
        } else if (name == "--server-flaky-rate") {
            server_options = true;
            if (!parse_number(value, server_config.default_flaky_rate) || !std::isfinite(server_config.default_flaky_rate) ||
                server_config.default_flaky_rate < 0 || server_config.default_flaky_rate > 1) return invalid(name);
        } else return invalid(name);
    }
    if (server_options && !self_server) return invalid("server options require --self-server");
    if (self_server) {
        if (!config.target_url.empty()) return invalid("--url conflicts with --self-server");
        if (!path.starts_with('/')) return invalid("--path must start with /");
        config.target_url = "http://127.0.0.1:1" + path;
    }
    const auto validation = validate_config(config);
    if (!validation.ok) return invalid(validation.error);
    if (std::signal(SIGINT, on_interrupt) == SIG_ERR) {
        std::cerr << "Could not install interrupt handler.\n";
        return 1;
    }
    std::unique_ptr<BenchServer> server;
    if (self_server) {
        server = std::make_unique<BenchServer>(server_config);
        if (!server->start()) {
            std::cerr << "Could not start the loopback server.\n";
            return 1;
        }
        config.target_url = "http://127.0.0.1:" + std::to_string(server->port()) + path;
    }
    std::cout << "Benchmark target=" << config.target_url << " method=" << config.method << '\n' << std::flush;
    const auto result = run_benchmark(config, &interrupted);
    if (server) server->stop();
    if (!result.ok) {
        std::cerr << "Benchmark failed: " << result.error << '\n';
        return 1;
    }
    std::cout << result.meta.engine << " platform=" << result.meta.platform
              << " run_id=" << result.meta.run_id << '\n';
    for (const auto& point : result.scaling_curve) {
        std::cout << "connections=" << point.connections << ' ';
        print_summary(point.summary);
    }
    std::cout << "Summary connections=" << result.meta.connections
              << " duration_sec=" << result.meta.duration_sec
              << " total_connects=" << result.total_connects << ' ';
    print_summary(result.summary);
    std::cout << "Gate " << (result.gate.passed ? "PASS" : "FAIL")
              << " p99_ms=" << result.summary.p99_ms << " <= " << result.gate.threshold_p99_ms
              << " error_rate=" << result.summary.error_rate << " <= " << result.gate.threshold_error_rate_max
              << " qps=" << result.summary.qps << " >= " << result.gate.threshold_min_qps << '\n';
    for (const auto& reason : result.gate.failure_reasons) std::cout << "  " << reason << '\n';
    if (output_dir) {
        ReportWriteOptions options;
        options.output_dir = *output_dir;
        options.mode_label = suite ? "suite" : config.mode == RunMode::ConstantQps ? "qps" : "run";
        const auto written = write_reports(result, options);
        if (!written.ok) {
            std::cerr << "Report write failed: " << written.error << '\n';
            return 1;
        }
        std::cout << "Report: " << written.report_json_path << '\n'
                  << "History: " << written.history_json_path << '\n'
                  << "Bundle: " << written.bundle_js_path << '\n';
    }
    return result.gate.passed ? 0 : 1;
}
}

int main(int argc, char* argv[]) try {
    auto utf8_storage = load_utf8_args(argc, argv);
    std::vector<char*> utf8_argv;
    utf8_argv.reserve(utf8_storage.size());
    for (auto& item : utf8_storage) utf8_argv.push_back(item.data());
    const int utf8_argc = static_cast<int>(utf8_argv.size());
    if (utf8_argc == 2) {
        const std::string_view arg(utf8_argv[1]);
        if (arg == "--version") { std::cout << "PulseBench 0.1.0\n"; return 0; }
        if (arg == "--help" || arg == "-h") {
            std::cout << "PulseBench: local HTTP benchmark foundations\n"
                         "  --help, -h       Show help\n"
                         "  --version        Show version\n"
                         "  --check-url URL  Validate an HTTP loopback URL\n"
                         "  server [--port N] [--payload-bytes N] [--slow-ms N]\n"
                         "         [--flaky-rate N] [--duration-sec N]  Start the loopback server\n"
                         "  run|gate|suite --url URL | --self-server [options]\n"
                         "    --threads N --connections N --duration-sec D --timeout-ms M\n"
                         "    --qps R  Constant rate for run/gate; --scaling c1,c2,... for suite\n"
                         "    --max-p99-ms P --max-error-rate E --min-qps Q\n"
                         "    --out-dir DIR  Write report.json, history.json and bundle.js\n"
                         "    --method GET|POST --header \"Name: Value\" (repeatable)\n"
                         "    --body PAYLOAD | --body-file PATH  POST body, at most 1 MiB\n"
                         "    --path PATH --server-payload-bytes N --server-slow-ms N\n"
                         "    --server-flaky-rate R  Configure --self-server\n"
                         "  Exit codes: 0 gate passed, 1 run/gate failed, 2 invalid arguments\n";
            return 0;
        }
    }
    if (utf8_argc >= 2 && std::string_view(utf8_argv[1]) == "server") return serve(utf8_argc, utf8_argv.data());
    if (utf8_argc >= 2) {
        const std::string_view command(utf8_argv[1]);
        if (command == "run" || command == "suite" || command == "gate") return benchmark(utf8_argc, utf8_argv.data());
    }
    if (utf8_argc == 3 && std::string_view(utf8_argv[1]) == "--check-url") {
        pulsebench::ParsedUrl url;
        const auto result = pulsebench::parse_and_validate_url(utf8_argv[2], url);
        if (!result.ok) { std::cerr << result.error << '\n'; return 2; }
        std::cout << "scheme=" << url.scheme << " host=" << url.host << " port=" << url.port << " path=" << url.path << '\n';
        return 0;
    }
    std::cerr << "Invalid arguments. Use --help.\n";
    return 2;
} catch (const std::exception& error) {
    std::cerr << "Execution failed: " << error.what() << '\n';
    return 1;
}
