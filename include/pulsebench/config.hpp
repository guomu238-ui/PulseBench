#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace pulsebench {
struct ParsedUrl {
    std::string scheme;
    std::string host;
    std::uint16_t port = 80;
    std::string path = "/";
};
struct ThresholdConfig {
    double max_p99_ms = 20.0;
    double max_error_rate = 0.001;
    double min_qps = 0.0;
};
enum class RunMode { Duration, ConstantQps, ScalingSuite };
struct HttpHeader {
    std::string name;
    std::string value;
};
struct BenchConfig {
    std::string target_url;
    ParsedUrl parsed_url;
    RunMode mode = RunMode::Duration;
    std::size_t threads = 1;
    std::size_t connections = 10;
    double duration_sec = 10.0;
    double target_qps = 0.0;
    std::uint32_t timeout_ms = 5000;
    std::vector<std::size_t> scaling_connections = {10, 50, 100, 200};
    std::string output_dir = "dashboard/data";
    ThresholdConfig thresholds;
    std::string method = "GET";
    std::vector<HttpHeader> headers;
    std::string body;
};
struct ValidationResult { bool ok = false; std::string error; };
bool is_loopback_host(std::string_view host) noexcept;
ValidationResult parse_and_validate_url(std::string_view raw_url, ParsedUrl& out_url);
ValidationResult validate_config(BenchConfig& config);
ValidationResult parse_header_line(std::string_view raw_header, HttpHeader& out_header);
} // namespace pulsebench
