#pragma once

#include "pulsebench/event_loop.hpp"
#include "pulsebench/metrics.hpp"

#include <chrono>
#include <memory>
#include <optional>

namespace pulsebench {
enum class ParseStatus { NeedMoreData, Complete, Error };

struct HttpResponseMeta {
    int status_code = 0;
    bool keep_alive = false;
    bool chunked = false;
    std::uint64_t content_length = 0;
    std::uint64_t body_bytes = 0;
};

class HttpResponseParser {
public:
    explicit HttpResponseParser(std::size_t max_header_bytes = 65536,
                                std::uint64_t max_body_bytes = 64ULL * 1024 * 1024);
    ParseStatus feed(std::string_view chunk, std::size_t& out_consumed);
    void reset() noexcept;
    [[nodiscard]] const HttpResponseMeta& response() const noexcept { return meta_; }
    [[nodiscard]] std::string_view error_message() const noexcept { return error_; }

private:
    enum class Stage { Status, Headers, FixedBody, ChunkSize, ChunkBody, ChunkEnd, Trailers, Complete, Error };
    void finish_line(std::string_view line);
    void finish_headers();
    void fail(std::string_view message) noexcept;

    std::size_t max_header_bytes_;
    std::uint64_t max_body_bytes_;
    std::string line_;
    std::string_view error_;
    HttpResponseMeta meta_;
    Stage stage_ = Stage::Status;
    std::size_t metadata_bytes_ = 0;
    std::uint64_t remaining_ = 0;
    bool saw_cr_ = false;
    bool http11_ = false;
    bool saw_length_ = false;
    bool connection_close_ = false;
    bool connection_keep_alive_ = false;
};

struct RequestOutcome {
    bool ok = false;
    int status_code = 0;
    ErrorKind error_kind = ErrorKind::ProtocolError;
    std::uint64_t latency_us = 0;
    std::uint64_t bytes_received = 0; // Wire bytes consumed by this request, including HTTP headers.
    std::uint64_t body_bytes = 0;
};
struct HttpRequestSpec {
    ParsedUrl target;
    std::string method = "GET";
    std::vector<HttpHeader> headers;
    std::string body;
};

// One request at a time. Use the same worker thread and EventLoop for the lifetime
// of a live connection. Event::user_data points to this HttpConnection.
class HttpConnection {
public:
    using Clock = std::chrono::steady_clock;
    explicit HttpConnection(ParsedUrl target, std::uint32_t timeout_ms = 5000);
    explicit HttpConnection(HttpRequestSpec spec, std::uint32_t timeout_ms = 5000);
    ~HttpConnection();
    HttpConnection(const HttpConnection&) = delete;
    HttpConnection& operator=(const HttpConnection&) = delete;

    // Returns false only if it could not start a new request (busy, closed, or an
    // outcome is pending). Immediate network failures produce a normal outcome.
    bool start_request(net::EventLoop& loop, Clock::time_point now);
    void on_event(net::EventLoop& loop, std::uint32_t events, Clock::time_point now);
    void check_timeout(net::EventLoop& loop, Clock::time_point now);
    void close(net::EventLoop& loop);
    [[nodiscard]] std::optional<RequestOutcome> take_outcome() noexcept;
    [[nodiscard]] std::uint64_t connects_established() const noexcept;
    [[nodiscard]] std::uint64_t requests_completed() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace pulsebench
