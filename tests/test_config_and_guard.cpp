#include "pulsebench/config.hpp"
#include <gtest/gtest.h>
#include <functional>
#include <limits>
using namespace pulsebench;

TEST(RequestConfig, NormalizesMethodAndRejectsInvalidBodies) {
    BenchConfig config;
    config.target_url = "http://localhost/echo";
    config.method = "pOsT";
    config.body = "{}";
    ASSERT_TRUE(validate_config(config).ok);
    EXPECT_EQ(config.method, "POST");
    for (auto method : {"GET", "get", "PUT", "DELETE", ""}) {
        config.method = method;
        EXPECT_FALSE(validate_config(config).ok);
    }
    config.method = "POST";
    config.body.assign(1048576, 'x');
    EXPECT_TRUE(validate_config(config).ok);
    config.body.push_back('x');
    EXPECT_FALSE(validate_config(config).ok);
    config.body.clear();
    config.method = "gEt";
    EXPECT_TRUE(validate_config(config).ok);
    EXPECT_EQ(config.method, "GET");
}

TEST(RequestConfig, HeaderGrammarSecurityAndAtomicity) {
    HttpHeader header{"old", "old-value"};
    ASSERT_TRUE(parse_header_line("X-API-Key: \tabc123 \t", header).ok);
    EXPECT_EQ(header.name, "X-API-Key");
    EXPECT_EQ(header.value, "abc123");
    EXPECT_TRUE(parse_header_line("Content-Type: application/json; charset=utf-8", header).ok);
    EXPECT_TRUE(parse_header_line("X-Test: a:b", header).ok);
    const auto saved = header;
    for (const auto line : {"Bad Name: x", ": x", "X", "X : v", "Host: x", "cOnTeNt-LeNgTh: 2",
                            "Transfer-Encoding: chunked", "Connection: close", "Proxy-Connection: x",
                            "TE: trailers", "UpGrAdE: x", "X: a\r\nInjected: x", "X: a\nb",
                            "X: \x80", "X: \x7f", "\x80: x"}) {
        EXPECT_FALSE(parse_header_line(line, header).ok) << line;
        EXPECT_EQ(header.name, saved.name);
        EXPECT_EQ(header.value, saved.value);
    }
    EXPECT_FALSE(parse_header_line(std::string("X: a\0b", 6), header).ok);
    BenchConfig config;
    config.target_url = "http://localhost/echo";
    config.parsed_url.path = "/sentinel";
    config.method = "pOsT";
    config.headers = {{"X: injected", "v"}};
    EXPECT_FALSE(validate_config(config).ok);
    EXPECT_EQ(config.parsed_url.path, "/sentinel");
    EXPECT_EQ(config.method, "pOsT");
    config.headers.assign(33, {"X", "v"});
    EXPECT_FALSE(validate_config(config).ok);
    config.headers.assign(32, {"X", "v"});
    EXPECT_TRUE(validate_config(config).ok);
    config.headers.assign(4, {"X", std::string(4095, 'a')});
    EXPECT_TRUE(validate_config(config).ok);
    config.headers.push_back({"X", ""});
    EXPECT_FALSE(validate_config(config).ok);
    config.headers.assign(1, {"X", std::string(4096, 'a')});
    EXPECT_FALSE(validate_config(config).ok);
    for (auto forbidden : {"Host", "Content-Length", "Transfer-Encoding", "Connection", "Proxy-Connection", "TE", "Upgrade"}) {
        config.headers = {{forbidden, "x"}};
        EXPECT_FALSE(validate_config(config).ok);
    }
}

TEST(Url, AcceptedAndNormalized) {
    struct Case { const char* raw; const char* host; unsigned port; const char* path; };
    const Case cases[] = {
        {"http://127.0.0.1:8080/fast", "127.0.0.1", 8080, "/fast"},
        {"http://localhost/payload?size=64", "localhost", 80, "/payload?size=64"},
        {"http://LOCALHOST:18090", "localhost", 18090, "/"},
        {"http://[::1]:8080/slow", "::1", 8080, "/slow"},
        {"http://[::1]/", "::1", 80, "/"},
        {"http://127.0.0.1", "127.0.0.1", 80, "/"},
        {"HTTP://127.0.0.1:8080?a=1", "127.0.0.1", 8080, "/?a=1"},
        {"http://localhost:1/", "localhost", 1, "/"},
        {"http://localhost:65535/", "localhost", 65535, "/"}};
    for (const auto& c : cases) {
        SCOPED_TRACE(c.raw);
        ParsedUrl url;
        ASSERT_TRUE(parse_and_validate_url(c.raw, url).ok);
        EXPECT_EQ(url.scheme, "http"); EXPECT_EQ(url.host, c.host);
        EXPECT_EQ(url.port, c.port); EXPECT_EQ(url.path, c.path);
    }
}
class RejectedUrl : public testing::TestWithParam<const char*> {};
TEST_P(RejectedUrl, DeniedWithoutPartialOutput) {
    ParsedUrl url{"sentinel", "unchanged", 123, "/old"};
    const auto result = parse_and_validate_url(GetParam(), url);
    EXPECT_FALSE(result.ok); EXPECT_FALSE(result.error.empty());
    EXPECT_EQ(url.scheme, "sentinel"); EXPECT_EQ(url.host, "unchanged");
    EXPECT_EQ(url.port, 123); EXPECT_EQ(url.path, "/old");
}
INSTANTIATE_TEST_SUITE_P(Guard, RejectedUrl, testing::Values(
    "http://8.8.8.8/", "http://1.1.1.1:80/", "http://192.168.1.1/",
    "http://10.0.0.1/", "http://172.16.0.1/", "http://0.0.0.0:8080/",
    "http://[::]:8080/", "http://169.254.169.254/latest/meta-data/",
    "http://example.com/", "http://localhost.evil.com/", "http://sub.localhost/",
    "http://127.0.0.1.nip.io/", "http://2130706433/", "http://0x7f000001/",
    "http://0177.0.0.1/", "http://127.1/", "http://[::ffff:127.0.0.1]/",
    "http://127.0.0.2/", "http://127.0.0.1@evil.com/", "http://localhost:80@8.8.8.8/",
    "http://127.0.0.1\\@evil.com/", "http://127.0.0.1:8080/fast\r\nHost: evil.com",
    "https://127.0.0.1/", "file:///etc/passwd", "ftp://localhost/", "gopher://localhost/",
    "localhost/", "http://::1:8080/", "http://[::1/", "http://[::1]evil/",
    "http://127.0.0.1:0/", "http://127.0.0.1:65536/", "http://127.0.0.1:abc/",
    "http://127.0.0.1:/", "http://localhost:-1/", "http://localhost:+1/",
    "http://localhost:000080/", "http://localhost: 80/", "http://localhost/#fragment",
    "http://localhost/?a=1#fragment", "http://[localhost]/", "http://localhost./",
    "http://%6cocalhost/", "http:///", "http://", ""));
TEST(Url, RejectsAllControlCharactersAnywhere) {
    for (int c = 0; c <= 127; ++c) {
        if (c > 32 && c != 127) continue;
        for (const std::string prefix : {"http", "http://local", "http://localhost/"}) {
            ParsedUrl url;
            EXPECT_FALSE(parse_and_validate_url(prefix + static_cast<char>(c) + "host", url).ok);
        }
    }
}
TEST(Url, ExactHostWhitelist) {
    for (auto host : {"127.0.0.1", "localhost", "LOCALHOST", "::1"}) EXPECT_TRUE(is_loopback_host(host));
    for (auto host : {"127.0.0.2", "localhost.", "[::1]", " localhost", "::ffff:127.0.0.1"}) EXPECT_FALSE(is_loopback_host(host));
}
TEST(Url, RejectsNonAsciiBytes) {
    ParsedUrl out;
    EXPECT_FALSE(parse_and_validate_url("http://127.0.0.1/\x80", out).ok);
    EXPECT_FALSE(parse_and_validate_url("http://localhost/?x=\xC3\xA9", out).ok);
    EXPECT_TRUE(parse_and_validate_url("http://localhost/%C3%A9", out).ok);
}
TEST(Config, FailurePreservesPreviouslyParsedUrl) {
    BenchConfig config;
    config.parsed_url = {"http", "127.0.0.1", 1234, "/old"};
    config.target_url = "http://localhost:5678/new";
    config.output_dir.clear();
    EXPECT_FALSE(validate_config(config).ok);
    EXPECT_EQ(config.parsed_url.scheme, "http");
    EXPECT_EQ(config.parsed_url.host, "127.0.0.1");
    EXPECT_EQ(config.parsed_url.port, 1234);
    EXPECT_EQ(config.parsed_url.path, "/old");
    config.output_dir = "dashboard/data";
    ASSERT_TRUE(validate_config(config).ok);
    EXPECT_EQ(config.parsed_url.host, "localhost");
    EXPECT_EQ(config.parsed_url.path, "/new");
}
TEST(Config, InvalidBoundaries) {
    using Edit = std::function<void(BenchConfig&)>;
    const std::vector<Edit> edits = {
        [](auto& c){ c.target_url = "http://example.com"; },
        [](auto& c){ c.threads = 0; }, [](auto& c){ c.threads = 257; },
        [](auto& c){ c.connections = 0; }, [](auto& c){ c.connections = 10001; },
        [](auto& c){ c.threads = 11; }, [](auto& c){ c.duration_sec = 0; },
        [](auto& c){ c.duration_sec = -1; }, [](auto& c){ c.duration_sec = 3601; },
        [](auto& c){ c.mode = RunMode::ConstantQps; },
        [](auto& c){ c.timeout_ms = 99; }, [](auto& c){ c.timeout_ms = 60001; },
        [](auto& c){ c.thresholds.max_p99_ms = 0; },
        [](auto& c){ c.thresholds.max_error_rate = -0.1; },
        [](auto& c){ c.thresholds.max_error_rate = 1.1; },
        [](auto& c){ c.thresholds.min_qps = -1; }, [](auto& c){ c.output_dir.clear(); },
        [](auto& c){ c.mode = RunMode::ScalingSuite; c.scaling_connections.clear(); },
        [](auto& c){ c.mode = RunMode::ScalingSuite; c.scaling_connections = {0}; },
        [](auto& c){ c.mode = RunMode::ScalingSuite; c.scaling_connections = {10001}; },
        [](auto& c){ c.mode = RunMode::ScalingSuite; c.threads = 2; c.scaling_connections = {1}; }};
    for (std::size_t i = 0; i < edits.size(); ++i) {
        SCOPED_TRACE(i);
        BenchConfig c; c.target_url = "http://localhost"; edits[i](c);
        const auto result = validate_config(c);
        EXPECT_FALSE(result.ok); EXPECT_FALSE(result.error.empty());
    }
}
TEST(Config, NonFiniteNumbers) {
    for (double value : {std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()}) {
        for (int field = 0; field < 5; ++field) {
            BenchConfig c; c.target_url = "http://localhost"; c.mode = RunMode::ConstantQps; c.target_qps = 100;
            double* fields[] = {&c.duration_sec, &c.target_qps, &c.thresholds.max_p99_ms, &c.thresholds.max_error_rate, &c.thresholds.min_qps};
            *fields[field] = value;
            EXPECT_FALSE(validate_config(c).ok);
        }
    }
}
TEST(Config, ValidBoundariesAndModes) {
    BenchConfig c; c.target_url = "http://localhost";
    EXPECT_TRUE(validate_config(c).ok);
    c.threads = 256; c.connections = 10000; c.duration_sec = 3600; c.timeout_ms = 60000;
    c.thresholds.max_error_rate = 1; EXPECT_TRUE(validate_config(c).ok);
    c.mode = RunMode::ConstantQps; c.target_qps = 1; EXPECT_TRUE(validate_config(c).ok);
    c.mode = RunMode::ScalingSuite; c.connections = 1; c.scaling_connections = {256, 10000}; EXPECT_TRUE(validate_config(c).ok);
    c.mode = RunMode::Duration; c.threads = c.connections = 1; c.timeout_ms = 100; c.thresholds.max_error_rate = 0;
    EXPECT_TRUE(validate_config(c).ok);
}
