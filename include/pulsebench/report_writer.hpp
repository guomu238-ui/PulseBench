#pragma once
#include "pulsebench/runner.hpp"

namespace pulsebench {
struct ReportWriteOptions {
    std::string output_dir = "dashboard/data";
    std::string mode_label = "run";
    std::size_t max_history_runs = 30;
    bool write_bundle_js = true;
};

struct ReportWriteResult {
    bool ok = false;
    std::string error;
    std::string report_json_path;
    std::string history_json_path;
    std::string bundle_js_path;
    std::size_t history_count = 0;
};

// Input strings are UTF-8. Invalid UTF-8 bytes are replaced with U+FFFD.
// Invalid mode labels throw std::invalid_argument.
std::string serialize_report_json(const BenchResult& result, std::string_view mode_label = "run",
                                  bool escape_html = false);

// Each file is atomically replaced. bundle.js is published last and contains a
// coherent report/history pair. Errors may leave a subset of the files updated.
// Concurrent writers to one directory fail with a busy error and may be retried.
ReportWriteResult write_reports(const BenchResult& result, const ReportWriteOptions& options = {});
} // namespace pulsebench
