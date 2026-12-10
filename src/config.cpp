#include "pulsebench/config.hpp"
#include "net/http_wire.hpp"
#include <cmath>
#include <utility>

namespace pulsebench {
namespace {
char ascii_lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c; }
bool ascii_equal(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) if (ascii_lower(a[i]) != b[i]) return false;
    return true;
}
ValidationResult fail(const char* message) { return {false, message}; }
ValidationResult validate_header(std::string_view name, std::string_view value) {
    if (!http_wire::token(name)) return fail("Invalid header name");
    for (const unsigned char c : value) {
        if ((c < 0x20 && c != '\t') || c >= 0x7f) return fail("Invalid header value");
    }
    if (name.size() > 4096 || value.size() > 4096 - name.size()) return fail("Header exceeds 4096 bytes");
    for (auto forbidden : {"host", "content-length", "transfer-encoding", "connection", "proxy-connection", "te", "upgrade"}) {
        if (ascii_equal(name, forbidden)) return fail("Framing and connection headers cannot be overridden");
    }
    return {true, {}};
}
}
ValidationResult parse_header_line(std::string_view raw_header, HttpHeader& out_header) {
    const auto colon = raw_header.find(':');
    if (colon == std::string_view::npos) return fail("Header requires Name: Value");
    const auto name = raw_header.substr(0, colon);
    const auto value = http_wire::trim(raw_header.substr(colon + 1));
    const auto result = validate_header(name, value);
    if (!result.ok) return result;
    out_header = {std::string(name), std::string(value)};
    return {true, {}};
}
bool is_loopback_host(std::string_view host) noexcept {
    return host == "127.0.0.1" || host == "::1" || ascii_equal(host, "localhost");
}
ValidationResult parse_and_validate_url(std::string_view raw_url, ParsedUrl& out_url) {
    for (const unsigned char c : raw_url) {
        if (c <= 0x20 || c >= 0x7f || c == '\\') return fail("URL contains a forbidden character");
    }
    // Fragments are rejected consistently, including fragments after a query.
    if (raw_url.find('#') != std::string_view::npos) return fail("URL fragments are not supported");
    if (raw_url.size() < 7 || !ascii_equal(raw_url.substr(0, 7), "http://")) return fail("Only http:// URLs are supported");
    const auto rest = raw_url.substr(7);
    const auto boundary = rest.find_first_of("/?");
    const auto authority = rest.substr(0, boundary);
    if (authority.empty() || authority.find('@') != std::string_view::npos) return fail("Invalid authority or userinfo");
    std::string_view host;
    std::string_view port;
    bool explicit_port = false;
    if (authority.front() == '[') {
        const auto end = authority.find(']');
        if (end == std::string_view::npos) return fail("Unclosed IPv6 bracket");
        host = authority.substr(1, end - 1);
        if (host != "::1") return fail("Only IPv6 loopback ::1 is allowed");
        if (end + 1 < authority.size()) {
            if (authority[end + 1] != ':') return fail("Invalid text after IPv6 bracket");
            explicit_port = true;
            port = authority.substr(end + 2);
        }
    } else {
        const auto colon = authority.find(':');
        host = authority.substr(0, colon);
        if (colon != std::string_view::npos) {
            explicit_port = true;
            port = authority.substr(colon + 1);
        }
    }
    if (!is_loopback_host(host)) return fail("Target must be 127.0.0.1, localhost or [::1]");
    ParsedUrl parsed;
    parsed.scheme = "http";
    for (char c : host) parsed.host.push_back(ascii_lower(c));
    if (explicit_port) {
        if (port.empty() || port.size() > 5) return fail("Port must contain 1 to 5 digits");
        unsigned value = 0;
        for (char c : port) {
            if (c < '0' || c > '9') return fail("Port must contain ASCII digits only");
            value = value * 10 + static_cast<unsigned>(c - '0');
        }
        if (value == 0 || value > 65535) return fail("Port must be in [1, 65535]");
        parsed.port = static_cast<std::uint16_t>(value);
    }
    if (boundary != std::string_view::npos) {
        const auto suffix = rest.substr(boundary);
        parsed.path = suffix.front() == '?' ? "/" + std::string(suffix) : std::string(suffix);
    }
    // Commit only after validation so a failed parse cannot expose partial output.
    out_url = std::move(parsed);
    return {true, {}};
}
ValidationResult validate_config(BenchConfig& config) {
    ParsedUrl parsed;
    auto result = parse_and_validate_url(config.target_url, parsed);
    if (!result.ok) return result;
    std::string method;
    if (ascii_equal(config.method, "get")) method = "GET";
    else if (ascii_equal(config.method, "post")) method = "POST";
    else return fail("method must be GET or POST");
    if (config.body.size() > 1048576) return fail("Request body exceeds 1 MiB");
    if (method == "GET" && !config.body.empty()) return fail("GET requests cannot have a body");
    if (config.headers.size() > 32) return fail("At most 32 custom headers are allowed");
    std::vector<HttpHeader> headers;
    headers.reserve(config.headers.size());
    std::size_t header_bytes = 0;
    for (const auto& header : config.headers) {
        const auto value = http_wire::trim(header.value);
        const auto validation = validate_header(header.name, value);
        if (!validation.ok) return validation;
        header_bytes += header.name.size() + value.size();
        if (header_bytes > 16384) return fail("Custom headers exceed 16384 bytes");
        headers.push_back({header.name, std::string(value)});
    }
    if (config.threads < 1 || config.threads > 256) return fail("threads must be in [1, 256]");
    if (config.connections < 1 || config.connections > 10000) return fail("connections must be in [1, 10000]");
    if (config.mode != RunMode::Duration && config.mode != RunMode::ConstantQps && config.mode != RunMode::ScalingSuite) return fail("Invalid run mode");
    if (config.mode != RunMode::ScalingSuite && config.threads > config.connections) return fail("threads must not exceed connections");
    if (!std::isfinite(config.duration_sec) || config.duration_sec <= 0 || config.duration_sec > 3600) return fail("duration_sec must be finite and in (0, 3600]");
    if (!std::isfinite(config.target_qps) || config.target_qps < 0 || (config.mode == RunMode::ConstantQps && config.target_qps == 0)) return fail("Invalid target_qps");
    if (config.timeout_ms < 100 || config.timeout_ms > 60000) return fail("timeout_ms must be in [100, 60000]");
    if (config.mode == RunMode::ScalingSuite) {
        if (config.scaling_connections.empty()) return fail("scaling_connections must not be empty");
        for (auto count : config.scaling_connections) {
            if (count < 1 || count > 10000 || count < config.threads) return fail("Invalid scaling connection count");
        }
    }
    const auto& t = config.thresholds;
    if (!std::isfinite(t.max_p99_ms) || t.max_p99_ms <= 0) return fail("max_p99_ms must be finite and positive");
    if (!std::isfinite(t.max_error_rate) || t.max_error_rate < 0 || t.max_error_rate > 1) return fail("max_error_rate must be finite and in [0, 1]");
    if (!std::isfinite(t.min_qps) || t.min_qps < 0) return fail("min_qps must be finite and nonnegative");
    if (config.output_dir.empty()) return fail("output_dir must not be empty");
    config.parsed_url = std::move(parsed);
    config.method = std::move(method);
    config.headers = std::move(headers);
    return {true, {}};
}
} // namespace pulsebench
