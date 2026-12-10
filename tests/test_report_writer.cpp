#include "pulsebench/report_writer.hpp"
#include "pulsebench/bench_server.hpp"
#include "report_json.hpp"
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <limits>
#include <locale>
#include <random>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#endif

namespace {
using namespace pulsebench;
using report_json::Value;
namespace fs = std::filesystem;

std::string read(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return {(std::istreambuf_iterator<char>(stream)), {}};
}
void write(const fs::path& path, std::string_view text) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream << text;
}
const Value& member(const Value& value, std::string_view name) {
    const auto* found = value.find(name);
    if (!found) throw std::runtime_error("Missing JSON member");
    return *found;
}
Value parse(std::string_view text) { return report_json::Parser(text).parse(); }
class ReportTest : public testing::Test {
protected:
    void SetUp() override {
        std::random_device random;
        for (;;) {
            directory = fs::temp_directory_path() / ("pulsebench-report-test-" + std::to_string(random()) + "-" + std::to_string(random()));
            if (fs::create_directory(directory)) break;
        }
        const auto path = directory.generic_u8string();
        options.output_dir.assign(path.begin(), path.end());
        result.ok = true;
        result.meta.run_id = "test-run";
        result.meta.engine = "PulseBench C++20";
        result.meta.platform = "test-platform";
        result.meta.started_at = "2026-12-10T00:00:00Z";
        result.meta.target_url = "http://127.0.0.1/fast";
        result.summary = aggregate_metrics({}, 0);
    }
    void TearDown() override {
        std::error_code ignored;
        fs::remove_all(directory, ignored); // Unique directory created by this fixture.
    }
    void no_temporaries() {
        for (const auto& entry : fs::directory_iterator(directory)) {
            EXPECT_EQ(entry.path().filename().string().find(".tmp."), std::string::npos);
        }
    }
    fs::path directory;
    ReportWriteOptions options;
    BenchResult result;
};

TEST_F(ReportTest, EscapesControlUnicodeAndScriptCharacters) {
    const std::string attack = std::string("\"\\\n\t\b\f\r\x01", 8) + std::string(1, '\0') +
        "</script><img onerror=alert(1)>&\xe2\x80\xa8\xe2\x80\xa9\xe4\xb8\xad\xf0\x9f\x98\x80";
    result.meta.target_url = attack;
    result.gate.failure_reasons = {attack};
    const auto encoded = serialize_report_json(result, "qps", true);
    EXPECT_EQ(encoded.find("</script>"), std::string::npos);
    EXPECT_EQ(encoded.find('<'), std::string::npos);
    EXPECT_EQ(encoded.find('>'), std::string::npos);
    EXPECT_EQ(encoded.find('&'), std::string::npos);
    EXPECT_EQ(encoded.find("\xe2\x80\xa8"), std::string::npos);
    EXPECT_NE(encoded.find("\\u2028"), std::string::npos);
    const auto parsed = parse(encoded);
    EXPECT_EQ(member(member(parsed, "meta"), "target_url").text, attack);
    EXPECT_EQ(member(member(parsed, "meta"), "mode").text, "qps");
    EXPECT_EQ(member(member(parsed, "gate"), "failure_reasons").items[0].text, attack);
    ASSERT_TRUE(write_reports(result, options).ok);
    result.meta.target_url = "/next";
    ASSERT_TRUE(write_reports(result, options).ok); // Re-escape persisted history too.
    const auto bundle = read(directory / "bundle.js");
    EXPECT_EQ(bundle.find("</script>"), std::string::npos);
    const auto value = parse(std::string_view(bundle).substr(27, bundle.size() - 29));
    EXPECT_EQ(member(member(value, "history"), "runs").items.size(), 2U);
    result.meta.target_url = "\xff\xc0\xaf";
    EXPECT_EQ(member(member(parse(serialize_report_json(result)), "meta"), "target_url").text,
              "\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd");
}

TEST_F(ReportTest, NonFiniteNumbersAndLocaleRemainValid) {
    result.summary.qps = std::numeric_limits<double>::infinity();
    result.summary.p99_ms = std::numeric_limits<double>::quiet_NaN();
    result.meta.duration_sec = -std::numeric_limits<double>::infinity();
    result.gate.threshold_min_qps = std::numeric_limits<double>::quiet_NaN();
    result.summary.error_rate = 0.123456789;
    struct Comma : std::numpunct<char> { char do_decimal_point() const override { return ','; } };
    struct LocaleGuard {
        std::locale old = std::locale();
        ~LocaleGuard() { std::locale::global(old); }
    } guard;
    std::locale::global(std::locale(std::locale::classic(), new Comma));
    const auto text = serialize_report_json(result);
    EXPECT_EQ(text.find("nan"), std::string::npos);
    EXPECT_EQ(text.find("inf"), std::string::npos);
    EXPECT_NE(text.find("0.123456789"), std::string::npos);
    const auto parsed = parse(text);
    EXPECT_EQ(member(member(parsed, "summary"), "qps").text, "0");
    EXPECT_EQ(member(member(parsed, "meta"), "duration_sec").text, "0");
}

TEST_F(ReportTest, ReplacesFilesAtomicallyAndAppendsHistory) {
    ASSERT_TRUE(write_reports(result, options).ok);
    result.meta.run_id = "second";
    const auto written = write_reports(result, options);
    ASSERT_TRUE(written.ok) << written.error;
    EXPECT_EQ(written.history_count, 2U);
    EXPECT_TRUE(fs::is_regular_file(directory / "report.json"));
    EXPECT_TRUE(fs::is_regular_file(directory / "history.json"));
    EXPECT_TRUE(fs::is_regular_file(directory / "bundle.js"));
    const auto doc = parse(read(directory / "report.json"));
    EXPECT_EQ(member(member(doc, "meta"), "run_id").text, "second");
    const auto history = parse(read(directory / "history.json"));
    EXPECT_EQ(member(member(history, "runs").items[0], "run_id").text, "test-run");
    no_temporaries();
}

TEST_F(ReportTest, KeepsLatestRecordsAtConfiguredAndDefaultLimits) {
    options.max_history_runs = 3;
    for (int i = 0; i < 5; ++i) {
        result.meta.run_id = std::to_string(i);
        const auto written = write_reports(result, options);
        ASSERT_TRUE(written.ok) << written.error;
    }
    auto history = parse(read(directory / "history.json"));
    auto runs = member(history, "runs").items;
    ASSERT_EQ(runs.size(), 3U);
    for (int i = 0; i < 3; ++i) EXPECT_EQ(member(runs[static_cast<std::size_t>(i)], "run_id").text, std::to_string(i + 2));
    options.max_history_runs = 30;
    for (int i = 5; i < 35; ++i) {
        result.meta.run_id = std::to_string(i);
        ASSERT_TRUE(write_reports(result, options).ok);
    }
    history = parse(read(directory / "history.json"));
    runs = member(history, "runs").items;
    ASSERT_EQ(runs.size(), 30U);
    EXPECT_EQ(member(runs.front(), "run_id").text, "5");
    EXPECT_EQ(member(runs.back(), "run_id").text, "34");
    no_temporaries();
}

TEST_F(ReportTest, RebuildsBrokenHistoryAndSkipsInvalidEntries) {
    for (const auto text : {"{broken json", "{\"schema_version\":1,\"runs\":[", "{\"schema_version\":2,\"runs\":[]}",
                            "{\"schema_version\":1,\"runs\":[]}trailing"}) {
        write(directory / "history.json", text);
        const auto written = write_reports(result, options);
        ASSERT_TRUE(written.ok) << written.error;
        EXPECT_EQ(written.history_count, 1U);
        EXPECT_NO_THROW(parse(read(directory / "history.json")));
    }
    auto history = parse(read(directory / "history.json"));
    auto runs = member(history, "runs");
    runs.items.push_back(Value::object());
    history.fields[1].second = runs;
    write(directory / "history.json", report_json::stringify(history));
    EXPECT_EQ(write_reports(result, options).history_count, 2U);
}

TEST_F(ReportTest, ErrorsPreserveOldReportAndCleanTemporaryFiles) {
    ASSERT_TRUE(write_reports(result, options).ok);
    const auto previous = read(directory / "report.json");
#ifdef _WIN32
    HANDLE locked = CreateFileW((directory / "report.json").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(locked, INVALID_HANDLE_VALUE);
    const auto failed = write_reports(result, options);
    CloseHandle(locked);
    EXPECT_FALSE(failed.ok);
    EXPECT_FALSE(failed.error.empty());
    EXPECT_EQ(read(directory / "report.json"), previous);
#else
    fs::create_directory(directory / "blocked");
    options.output_dir = (directory / "blocked").string();
    fs::create_directory(directory / "blocked" / "report.json");
    EXPECT_FALSE(write_reports(result, options).ok);
    EXPECT_EQ(read(directory / "report.json"), previous);
#endif
    no_temporaries();
}

TEST_F(ReportTest, ValidatesOptionsAndCanDisableBundle) {
    auto bad = options;
    bad.output_dir.clear();
    EXPECT_FALSE(write_reports(result, bad).ok);
    bad.output_dir = options.output_dir + std::string(1, '\0') + "x";
    EXPECT_FALSE(write_reports(result, bad).ok);
    bad = options;
    bad.mode_label = "unknown";
    EXPECT_FALSE(write_reports(result, bad).ok);
    EXPECT_THROW(serialize_report_json(result, "unknown"), std::invalid_argument);
    bad = options;
    bad.max_history_runs = 0;
    EXPECT_FALSE(write_reports(result, bad).ok);
    options.write_bundle_js = false;
    const auto written = write_reports(result, options);
    EXPECT_TRUE(written.ok);
    EXPECT_TRUE(written.bundle_js_path.empty());
    EXPECT_FALSE(fs::exists(directory / "bundle.js"));
}

TEST_F(ReportTest, RealScalingSuiteHasExactReportContract) {
    BenchServer server;
    ASSERT_TRUE(server.start());
    BenchConfig config;
    config.target_url = "http://127.0.0.1:" + std::to_string(server.port()) + "/fast";
    config.threads = 2;
    config.mode = RunMode::ScalingSuite;
    config.scaling_connections = {2, 6};
    config.duration_sec = 0.15;
    result = run_benchmark(config);
    ASSERT_TRUE(result.ok) << result.error;
    options.mode_label = "suite";
    const auto written = write_reports(result, options);
    ASSERT_TRUE(written.ok) << written.error;
    const auto report = parse(read(directory / "report.json"));
    EXPECT_EQ(report.fields.size(), 7U);
    for (const auto key : {"schema_version", "meta", "summary", "errors", "latency_buckets", "scaling_curve", "gate"}) {
        EXPECT_NE(report.find(key), nullptr);
    }
    EXPECT_EQ(member(report, "meta").fields.size(), 11U);
    EXPECT_EQ(member(report, "summary").fields.size(), 14U);
    EXPECT_EQ(member(report, "errors").fields.size(), 5U);
    EXPECT_EQ(member(report, "gate").fields.size(), 5U);
    EXPECT_EQ(member(report, "scaling_curve").items.size(), 2U);
    EXPECT_EQ(member(report, "latency_buckets").items.size(), 5U);
    for (std::size_t i = 0; i < 5; ++i) {
        EXPECT_EQ(member(member(report, "latency_buckets").items[i], "label").text, result.summary.latency_buckets[i].label);
    }
    EXPECT_TRUE(read(directory / "bundle.js").starts_with("window.PULSEBENCH_BUNDLE = "));
}

TEST(ReportJsonParser, RejectsInvalidGrammarAndDecodesSurrogates) {
    for (const auto text : {"[01]", "[1.]", "[+1]", "[1e]", "[true,]", "{\"a\":1,\"a\":2}", "\"\\ud800\"",
                            "\"\\udc00\"", "\"\\x41\"", "\"\xc0\x80\"", "{\"a\":1,}"}) {
        EXPECT_THROW(parse(text), std::invalid_argument) << text;
    }
    EXPECT_EQ(parse("\"\\ud83d\\ude00\"").text, "\xf0\x9f\x98\x80");
    EXPECT_EQ(parse(" \r\n [true,false,null,-1.25e+2] \t").items.size(), 4U);
}
TEST_F(ReportTest, UpgradesLegacyHistoryAndWritesPostMethod) {
    ASSERT_TRUE(write_reports(result, options).ok);
    auto history = parse(read(directory / "history.json"));
    auto legacy = member(history, "runs").items[0];
    std::erase_if(legacy.fields, [](const auto& pair) { return pair.first == "method"; });
    history.fields[1].second.items = {legacy};
    write(directory / "history.json", report_json::stringify(history));
    result.meta.run_id = "post-run";
    result.meta.method = "POST";
    const auto written = write_reports(result, options);
    ASSERT_TRUE(written.ok) << written.error;
    EXPECT_EQ(written.history_count, 2U);
    history = parse(read(directory / "history.json"));
    const auto& runs = member(history, "runs").items;
    ASSERT_EQ(runs.size(), 2U);
    EXPECT_EQ(member(runs[0], "method").text, "GET");
    for (const auto& [name, value] : legacy.fields) {
        EXPECT_EQ(report_json::stringify(member(runs[0], name)), report_json::stringify(value));
    }
    EXPECT_EQ(member(runs[1], "method").text, "POST");
    EXPECT_EQ(member(member(parse(read(directory / "report.json")), "meta"), "method").text, "POST");
    auto invalid = runs[1];
    for (auto& [name, value] : invalid.fields) if (name == "method") value = Value::string("PUT");
    history.fields[1].second.items.push_back(invalid);
    write(directory / "history.json", report_json::stringify(history));
    EXPECT_EQ(write_reports(result, options).history_count, 3U);
}
} // namespace
