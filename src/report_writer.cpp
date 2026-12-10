#include "pulsebench/report_writer.hpp"
#include "report_json.hpp"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <limits>
#include <system_error>
#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace pulsebench {
namespace {
namespace fs = std::filesystem;
using report_json::Value;
using report_json::Kind;

void check_mode(std::string_view mode) {
    if (mode != "run" && mode != "qps" && mode != "suite") throw std::invalid_argument("Invalid report mode");
}
void field(Value& object, std::string name, std::string_view value) { object.add(std::move(name), Value::string(value)); }
void field(Value& object, std::string name, std::uint64_t value) { object.add(std::move(name), Value::number(value)); }
void field(Value& object, std::string name, double value) { object.add(std::move(name), Value::number(value)); }
void field(Value& object, std::string name, bool value) { object.add(std::move(name), Value::boolean(value)); }

Value meta_json(const BenchResult& r, std::string_view mode) {
    auto out = Value::object();
    const auto& m = r.meta;
    field(out, "run_id", m.run_id);
    field(out, "mode", mode);
    field(out, "method", m.method);
    field(out, "engine", m.engine);
    field(out, "platform", m.platform);
    field(out, "target_url", m.target_url);
    field(out, "started_at", m.started_at);
    field(out, "duration_sec", m.duration_sec);
    field(out, "threads", static_cast<std::uint64_t>(m.threads));
    field(out, "connections", static_cast<std::uint64_t>(m.connections));
    field(out, "total_connects", r.total_connects);
    return out;
}

Value history_entry(const BenchResult& r, std::string_view mode) {
    auto out = meta_json(r, mode);
    const auto& s = r.summary;
    field(out, "total_requests", s.total_requests);
    field(out, "qps", s.qps);
    field(out, "throughput_mb_s", s.throughput_mb_s);
    field(out, "p50_ms", s.p50_ms);
    field(out, "p95_ms", s.p95_ms);
    field(out, "p99_ms", s.p99_ms);
    field(out, "p999_ms", s.p999_ms);
    field(out, "error_rate", s.error_rate);
    field(out, "gate_passed", r.gate.passed);
    return out;
}

Value report_json_value(const BenchResult& r, std::string_view mode) {
    auto out = Value::object();
    field(out, "schema_version", std::uint64_t{1});
    out.add("meta", meta_json(r, mode));
    auto summary = Value::object();
    const auto& s = r.summary;
    field(summary, "total_requests", s.total_requests);
    field(summary, "success_requests", s.success_requests);
    field(summary, "failed_requests", s.failed_requests);
    field(summary, "error_rate", s.error_rate);
    field(summary, "qps", s.qps);
    field(summary, "throughput_mb_s", s.throughput_mb_s);
    field(summary, "avg_ms", s.avg_ms);
    field(summary, "min_ms", s.min_ms);
    field(summary, "max_ms", s.max_ms);
    field(summary, "p50_ms", s.p50_ms);
    field(summary, "p90_ms", s.p90_ms);
    field(summary, "p95_ms", s.p95_ms);
    field(summary, "p99_ms", s.p99_ms);
    field(summary, "p999_ms", s.p999_ms);
    out.add("summary", std::move(summary));
    auto errors = Value::object();
    field(errors, "connect_errors", s.errors.connect_errors);
    field(errors, "timeouts", s.errors.timeouts);
    field(errors, "http_4xx", s.errors.http_4xx);
    field(errors, "http_5xx", s.errors.http_5xx);
    field(errors, "protocol_errors", s.errors.protocol_errors);
    out.add("errors", std::move(errors));
    auto buckets = Value::array();
    for (const auto& bucket : s.latency_buckets) {
        auto item = Value::object();
        field(item, "label", bucket.label);
        field(item, "count", bucket.count);
        buckets.items.push_back(std::move(item));
    }
    out.add("latency_buckets", std::move(buckets));
    auto curve = Value::array();
    for (const auto& point : r.scaling_curve) {
        auto item = Value::object();
        field(item, "connections", static_cast<std::uint64_t>(point.connections));
        field(item, "qps", point.qps);
        field(item, "p95_ms", point.p95_ms);
        field(item, "p99_ms", point.p99_ms);
        field(item, "error_rate", point.error_rate);
        curve.items.push_back(std::move(item));
    }
    out.add("scaling_curve", std::move(curve));
    auto gate = Value::object();
    field(gate, "threshold_p99_ms", r.gate.threshold_p99_ms);
    field(gate, "threshold_error_rate_max", r.gate.threshold_error_rate_max);
    field(gate, "threshold_min_qps", r.gate.threshold_min_qps);
    field(gate, "passed", r.gate.passed);
    auto reasons = Value::array();
    for (const auto& reason : r.gate.failure_reasons) reasons.items.push_back(Value::string(reason));
    gate.add("failure_reasons", std::move(reasons));
    out.add("gate", std::move(gate));
    return out;
}

bool valid_history_entry(const Value& entry) {
    if (entry.kind != Kind::Object) return false;
    const auto expected = history_entry(BenchResult{}, "run");
    for (const auto& [name, model] : expected.fields) {
        const auto* item = entry.find(name);
        if (!item || item->kind != model.kind) return false;
        if (item->kind == Kind::Number) {
            double number = 0;
            const auto parsed = std::from_chars(item->text.data(), item->text.data() + item->text.size(), number);
            if (parsed.ec != std::errc{} || !std::isfinite(number) || number < 0) return false;
            if (name == "error_rate" && number > 1) return false;
            if (name == "threads" || name == "connections" || name == "total_requests" || name == "total_connects") {
                std::uint64_t integer = 0;
                const auto parsed_integer = std::from_chars(item->text.data(), item->text.data() + item->text.size(), integer);
                if (parsed_integer.ec != std::errc{} || parsed_integer.ptr != item->text.data() + item->text.size()) return false;
            }
        }
    }
    const auto& mode = entry.find("mode")->text;
    const auto& method = entry.find("method")->text;
    return (mode == "run" || mode == "qps" || mode == "suite") && (method == "GET" || method == "POST");
}

Value read_history(const fs::path& path) {
    auto runs = Value::array();
    std::error_code error;
    if (!fs::exists(path, error)) {
        if (error) throw fs::filesystem_error("Cannot inspect history", path, error);
        return runs;
    }
    if (!fs::is_regular_file(path)) throw std::runtime_error("History path is not a regular file");
    constexpr std::uintmax_t max_history_bytes = 16 * 1024 * 1024;
    if (fs::file_size(path) > max_history_bytes) return runs;
    std::ifstream stream(path, std::ios::binary);
    if (!stream) throw std::runtime_error("Cannot read history");
    std::string text((std::istreambuf_iterator<char>(stream)), {});
    if (stream.bad()) throw std::runtime_error("History read failed");
    try {
        const auto document = report_json::Parser(text).parse();
        const auto* version = document.find("schema_version");
        const auto* old_runs = document.find("runs");
        if (!version || version->kind != Kind::Number || version->text != "1" ||
            !old_runs || old_runs->kind != Kind::Array) return runs;
        const auto expected = history_entry(BenchResult{}, "run");
        for (auto entry : old_runs->items) {
            if (entry.kind == Kind::Object && !entry.find("method")) field(entry, "method", std::string_view("GET"));
            if (!valid_history_entry(entry)) continue;
            auto normalized = Value::object();
            for (const auto& member : expected.fields) normalized.add(member.first, *entry.find(member.first));
            runs.items.push_back(std::move(normalized));
        }
    } catch (const std::invalid_argument&) {
        // A truncated, malformed or unsupported history can be rebuilt safely.
    }
    return runs;
}

[[noreturn]] void io_error(const char* operation) {
#ifdef _WIN32
    throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), operation);
#else
    throw std::system_error(errno, std::generic_category(), operation);
#endif
}

class NativeFile {
public:
    NativeFile(const fs::path& path, bool exclusive) {
#ifdef _WIN32
        handle_ = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                              exclusive ? CREATE_NEW : OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) io_error("Open report file or directory writer lock");
#else
        handle_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC | (exclusive ? O_EXCL : 0), exclusive ? 0644 : 0600);
        if (handle_ < 0) io_error("Open report file");
        if (!exclusive && flock(handle_, LOCK_EX | LOCK_NB) != 0) {
            const int saved = errno;
            ::close(handle_);
            errno = saved;
            io_error("Acquire directory writer lock");
        }
#endif
    }
    ~NativeFile() { close(); }
    NativeFile(const NativeFile&) = delete;
    NativeFile& operator=(const NativeFile&) = delete;
    void write(std::string_view data) {
        while (!data.empty()) {
#ifdef _WIN32
            DWORD count = 0;
            const auto size = static_cast<DWORD>(std::min<std::size_t>(data.size(), 1024 * 1024));
            if (!WriteFile(handle_, data.data(), size, &count, nullptr) || count == 0) io_error("Write report");
#else
            const auto count = ::write(handle_, data.data(), std::min<std::size_t>(data.size(), 1024 * 1024));
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) io_error("Write report");
#endif
            data.remove_prefix(static_cast<std::size_t>(count));
        }
#ifdef _WIN32
        if (!FlushFileBuffers(handle_)) io_error("Flush report");
#else
        if (fsync(handle_) != 0) io_error("Flush report");
#endif
    }
    void finish() {
#ifdef _WIN32
        const auto handle = std::exchange(handle_, INVALID_HANDLE_VALUE);
        if (!CloseHandle(handle)) io_error("Close report");
#else
        const auto handle = std::exchange(handle_, -1);
        if (::close(handle) != 0) io_error("Close report");
#endif
    }
private:
    void close() noexcept {
#ifdef _WIN32
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
#else
        if (handle_ >= 0) ::close(handle_);
#endif
    }
#ifdef _WIN32
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
    int handle_ = -1;
#endif
};

void atomic_write(const fs::path& target, std::string_view text) {
    static std::atomic<std::uint64_t> serial{0};
#ifdef _WIN32
    const auto pid = GetCurrentProcessId();
#else
    const auto pid = getpid();
#endif
    auto temporary = target;
    temporary += ".tmp." + std::to_string(pid) + "." + std::to_string(serial.fetch_add(1));
    // Exclusive creation prevents accidentally clobbering someone else's file.
    bool created = false;
    try {
        NativeFile file(temporary, true);
        created = true;
        file.write(text);
        file.finish();
#ifdef _WIN32
        if (!MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) io_error("Replace report");
#else
        fs::rename(temporary, target);
#endif
    } catch (...) {
        std::error_code ignored;
        if (created) fs::remove(temporary, ignored);
        throw;
    }
}
} // namespace

std::string serialize_report_json(const BenchResult& result, std::string_view mode_label, bool escape_html) {
    check_mode(mode_label);
    return report_json::stringify(report_json_value(result, mode_label), escape_html);
}

ReportWriteResult write_reports(const BenchResult& result, const ReportWriteOptions& options) {
    ReportWriteResult written;
    try {
        if (options.output_dir.empty() || options.output_dir.find('\0') != std::string::npos) {
            throw std::invalid_argument("Output directory must be nonempty and contain no NUL");
        }
        check_mode(options.mode_label);
        if (options.max_history_runs == 0) throw std::invalid_argument("History limit must be positive");
        const std::u8string encoded_directory(options.output_dir.begin(), options.output_dir.end());
        const auto directory = fs::absolute(fs::path(encoded_directory));
        fs::create_directories(directory);
        NativeFile directory_lock(directory / ".pulsebench.lock", false);
        const auto report_path = directory / "report.json";
        const auto history_path = directory / "history.json";
        const auto bundle_path = directory / "bundle.js";
        auto runs = read_history(history_path);
        runs.items.push_back(history_entry(result, options.mode_label));
        if (runs.items.size() > options.max_history_runs) {
            runs.items.erase(runs.items.begin(), runs.items.end() - static_cast<std::ptrdiff_t>(options.max_history_runs));
        }
        written.history_count = runs.items.size();
        auto history = Value::object();
        field(history, "schema_version", std::uint64_t{1});
        history.add("runs", std::move(runs));
        const auto report = report_json_value(result, options.mode_label);
        const auto report_text = report_json::stringify(report);
        const auto history_text = report_json::stringify(history);
        auto bundle = Value::object();
        bundle.add("report", report);
        bundle.add("history", history);
        const auto bundle_text = "window.PULSEBENCH_BUNDLE = " + report_json::stringify(bundle, true) + ";\n";
        atomic_write(report_path, report_text);
        atomic_write(history_path, history_text);
        if (options.write_bundle_js) atomic_write(bundle_path, bundle_text);
        auto utf8_path = [](const fs::path& path) {
            const auto encoded = path.generic_u8string();
            return std::string(encoded.begin(), encoded.end());
        };
        written.report_json_path = utf8_path(report_path);
        written.history_json_path = utf8_path(history_path);
        if (options.write_bundle_js) written.bundle_js_path = utf8_path(bundle_path);
        written.ok = true;
    } catch (const std::exception& error) {
        written.error = error.what();
    }
    return written;
}
} // namespace pulsebench
