#include "pulsebench/http_client.hpp"
#include "net/http_wire.hpp"
#include "net/socket_utils.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>
#ifndef _WIN32
#include <netdb.h>
#endif

namespace pulsebench {
namespace {
bool no_body_status(int code) {
    return code < 200 || code == 204 || code == 304;
}
}

HttpResponseParser::HttpResponseParser(std::size_t max_header_bytes, std::uint64_t max_body_bytes)
    : max_header_bytes_(max_header_bytes), max_body_bytes_(max_body_bytes) {
    line_.reserve(max_header_bytes_);
}

void HttpResponseParser::reset() noexcept {
    line_.clear();
    error_ = {};
    meta_ = {};
    stage_ = Stage::Status;
    metadata_bytes_ = 0;
    remaining_ = 0;
    saw_cr_ = http11_ = saw_length_ = connection_close_ = connection_keep_alive_ = false;
}

void HttpResponseParser::fail(std::string_view message) noexcept {
    error_ = message;
    stage_ = Stage::Error;
}

void HttpResponseParser::finish_headers() {
    if (meta_.chunked && saw_length_) {
        fail("Conflicting response framing headers");
        return;
    }
    meta_.keep_alive = !connection_close_ && (http11_ || connection_keep_alive_);
    if (no_body_status(meta_.status_code)) {
        stage_ = Stage::Complete;
    } else if (meta_.chunked) {
        stage_ = Stage::ChunkSize;
        metadata_bytes_ = 0;
    } else if (saw_length_) {
        remaining_ = meta_.content_length;
        stage_ = remaining_ ? Stage::FixedBody : Stage::Complete;
    } else {
        // Close-delimited bodies cannot be framed by feed() without an EOF input.
        fail("Response requires Content-Length or chunked framing");
    }
}

void HttpResponseParser::finish_line(std::string_view line) {
    using namespace http_wire;
    if (stage_ == Stage::Status) {
        http11_ = line.starts_with("HTTP/1.1 ");
        if ((!http11_ && !line.starts_with("HTTP/1.0 ")) || line.size() < 12 ||
            !parse_number(line.substr(9, 3), meta_.status_code) ||
            meta_.status_code < 100 || meta_.status_code > 599 ||
            (line.size() > 12 && (line[12] != ' ' || !field_text(line.substr(13))))) {
            fail("Invalid HTTP status line");
        } else {
            stage_ = Stage::Headers;
        }
        return;
    }
    if (stage_ == Stage::ChunkSize) {
        const auto extension = line.find(';');
        const auto digits = line.substr(0, extension);
        const auto result = std::from_chars(digits.data(), digits.data() + digits.size(), remaining_, 16);
        if (result.ec != std::errc{} || result.ptr != digits.data() + digits.size() ||
            (extension != std::string_view::npos && !field_text(line.substr(extension + 1))) ||
            remaining_ > max_body_bytes_ - meta_.body_bytes) {
            fail("Invalid or oversized chunk");
            return;
        }
        metadata_bytes_ = 0;
        stage_ = remaining_ ? Stage::ChunkBody : Stage::Trailers;
        return;
    }
    if (line.empty()) {
        if (stage_ == Stage::Headers) finish_headers();
        else {
            meta_.content_length = meta_.body_bytes;
            stage_ = Stage::Complete;
        }
        return;
    }
    std::string_view name;
    std::string_view value;
    if (!split_field(line, name, value)) {
        fail("Malformed HTTP header");
        return;
    }
    if (stage_ == Stage::Trailers) {
        if (equals_ci(name, "content-length") || equals_ci(name, "transfer-encoding") ||
            equals_ci(name, "connection")) fail("Framing fields are forbidden in trailers");
        return;
    }
    if (equals_ci(name, "content-length")) {
        std::uint64_t length = 0;
        if (!parse_number(value, length) || length > max_body_bytes_ ||
            (saw_length_ && length != meta_.content_length)) {
            fail("Invalid or conflicting Content-Length");
            return;
        }
        saw_length_ = true;
        meta_.content_length = length;
    } else if (equals_ci(name, "transfer-encoding")) {
        if (meta_.chunked || !equals_ci(value, "chunked")) fail("Unsupported Transfer-Encoding");
        else meta_.chunked = true;
    } else if (equals_ci(name, "connection")) {
        connection_close_ |= contains_token(value, "close");
        connection_keep_alive_ |= contains_token(value, "keep-alive");
    }
}

ParseStatus HttpResponseParser::feed(std::string_view chunk, std::size_t& out_consumed) {
    out_consumed = 0;
    while (out_consumed < chunk.size() && stage_ != Stage::Complete && stage_ != Stage::Error) {
        if (stage_ == Stage::ChunkBody || stage_ == Stage::FixedBody) {
            const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(remaining_, chunk.size() - out_consumed));
            out_consumed += count;
            meta_.body_bytes += count;
            remaining_ -= count;
            if (remaining_ == 0) stage_ = stage_ == Stage::FixedBody ? Stage::Complete : Stage::ChunkEnd;
            continue;
        }
        const char c = chunk[out_consumed++];
        if (stage_ == Stage::ChunkEnd) {
            if (c != (saw_cr_ ? '\n' : '\r')) {
                fail("Malformed chunk terminator");
            } else if (saw_cr_) {
                saw_cr_ = false;
                stage_ = Stage::ChunkSize;
            } else {
                saw_cr_ = true;
            }
            continue;
        }
        if (metadata_bytes_ == max_header_bytes_) {
            fail("HTTP metadata exceeds configured limit");
            break;
        }
        ++metadata_bytes_;
        if (saw_cr_ && c == '\n') {
            saw_cr_ = false;
            finish_line(line_);
            line_.clear();
        } else if (saw_cr_ || c == '\n') {
            fail("HTTP lines must end with CRLF");
        } else if (c == '\r') {
            saw_cr_ = true;
        } else {
            line_.push_back(c);
        }
    }
    if (stage_ == Stage::Error) return ParseStatus::Error;
    if (stage_ == Stage::Complete) return ParseStatus::Complete;
    return ParseStatus::NeedMoreData;
}

struct HttpConnection::Impl {
    enum class State { Disconnected, Connecting, Sending, Receiving, Idle, Closed };
#ifdef _WIN32
    using AddressLength = int;
#else
    using AddressLength = socklen_t;
#endif
    struct Endpoint {
        sockaddr_storage address{};
        AddressLength length = 0;
    };

    explicit Impl(HttpConnection* owner, HttpRequestSpec spec, std::uint32_t timeout_ms)
        : owner_(owner), timeout_(timeout_ms) {
        const auto& target = spec.target;
        if (!runtime_.ok() || target.scheme != "http" || !is_loopback_host(target.host) ||
            target.port == 0 || !target.path.starts_with('/')) return;
        const auto host = target.host == "::1" ? "[::1]" : target.host;
        const auto authority = host + ":" + std::to_string(target.port);
        // Revalidate paths supplied through manually constructed ParsedUrl values.
        BenchConfig checked_config;
        checked_config.target_url = "http://" + authority + target.path;
        checked_config.method = std::move(spec.method);
        checked_config.headers = std::move(spec.headers);
        checked_config.body = std::move(spec.body);
        if (!validate_config(checked_config).ok) return;
        const auto& checked = checked_config.parsed_url;
        request_ = checked_config.method + " " + checked.path + " HTTP/1.1\r\nHost: " + authority +
                   "\r\nConnection: keep-alive\r\n";
        if (checked_config.method == "POST") {
            request_ += "Content-Length: " + std::to_string(checked_config.body.size()) + "\r\n";
            const bool content_type = std::any_of(checked_config.headers.begin(), checked_config.headers.end(),
                [](const auto& header) { return http_wire::equals_ci(header.name, "content-type"); });
            if (!checked_config.body.empty() && !content_type) request_ += "Content-Type: application/json\r\n";
        }
        for (const auto& header : checked_config.headers) request_ += header.name + ": " + header.value + "\r\n";
        request_ += "\r\n";
        request_ += checked_config.body;
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;
        hints.ai_flags = AI_NUMERICSERV;
        if (checked.host != "localhost") hints.ai_flags |= AI_NUMERICHOST;
        addrinfo* raw = nullptr;
        const auto service = std::to_string(target.port);
        if (getaddrinfo(checked.host.c_str(), service.c_str(), &hints, &raw) != 0) return;
        const std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> results(raw, freeaddrinfo);
        for (const auto* entry = results.get(); entry; entry = entry->ai_next) {
            if (entry->ai_addrlen > sizeof(sockaddr_storage) ||
                !net::is_loopback_sockaddr(entry->ai_addr, entry->ai_addrlen)) {
                endpoints_.clear();
                return;
            }
            Endpoint endpoint;
            endpoint.length = static_cast<AddressLength>(entry->ai_addrlen);
            std::memcpy(&endpoint.address, entry->ai_addr, entry->ai_addrlen);
            endpoints_.push_back(endpoint);
        }
    }

    ~Impl() { disconnect(); }

    void disconnect() {
        if (socket_ && loop_ && !loop_lifetime_.expired()) loop_->remove(socket_.native_handle());
        loop_ = nullptr;
        loop_lifetime_.reset();
        socket_.close();
        state_ = State::Disconnected;
    }

    bool begin(net::EventLoop& loop, Clock::time_point now) {
        if (loop_ && loop_lifetime_.expired()) disconnect();
        if ((state_ != State::Disconnected && state_ != State::Idle) || outcome_ ||
            (loop_ && loop_ != &loop)) return false;
        started_ = now;
        sent_ = 0;
        received_ = 0;
        parser_.reset();
        next_attempt_ = 0;
        if (state_ == State::Idle) {
            state_ = State::Sending;
            send_request(now);
        } else {
            connect_next(loop, now);
        }
        return true;
    }

    void connect_next(net::EventLoop& loop, Clock::time_point now) {
        while (next_attempt_ < endpoints_.size()) {
            const auto index = (preferred_ + next_attempt_++) % endpoints_.size();
            const auto& endpoint = endpoints_[index];
            const auto* address = reinterpret_cast<const sockaddr*>(&endpoint.address);
            if (!net::is_loopback_sockaddr(address, static_cast<std::size_t>(endpoint.length))) break;
            auto candidate = net::create_tcp_socket(address->sa_family);
            if (!candidate || !net::set_non_blocking(candidate.native_handle(), true) ||
                !net::set_tcp_nodelay(candidate.native_handle(), true)) continue;
            const auto fd = candidate.native_handle();
            const int result = ::connect(fd, address, endpoint.length);
            if (result != 0 && !net::is_in_progress_error(net::last_socket_error())) continue;
            if (!loop.add(fd, net::kEventWrite, owner_)) continue;
            socket_ = std::move(candidate);
            loop_ = &loop;
            loop_lifetime_ = loop.lifetime();
            connecting_index_ = index;
            state_ = State::Connecting;
            if (result == 0) connected(now);
            return;
        }
        finish(now, ErrorKind::ConnectError);
    }

    void connected(Clock::time_point now) {
        preferred_ = connecting_index_;
        ++connects_;
        state_ = State::Sending;
        send_request(now);
    }

    void send_request(Clock::time_point now) {
        const auto fd = socket_.native_handle();
        while (sent_ < request_.size()) {
            const int size = static_cast<int>(std::min<std::size_t>(16384, request_.size() - sent_));
            const int count = net::send_bytes(fd, request_.data() + sent_, size);
            if (count > 0) {
                sent_ += static_cast<std::size_t>(count);
                continue;
            }
            const int err = net::last_socket_error();
            if (count < 0 && net::is_interrupted_error(err)) continue;
            if (count < 0 && net::is_would_block_error(err) && loop_->modify(fd, net::kEventWrite, owner_)) return;
            finish(now, ErrorKind::ConnectError);
            return;
        }
        state_ = State::Receiving;
        if (!loop_->modify(fd, net::kEventRead, owner_)) finish(now, ErrorKind::ConnectError);
    }

    void read_response(Clock::time_point now, bool hangup) {
        for (;;) {
            const int count = net::receive_bytes(socket_.native_handle(), buffer_.data(), static_cast<int>(buffer_.size()));
            if (count <= 0) {
                const int err = net::last_socket_error();
                if (count < 0 && net::is_interrupted_error(err)) continue;
                if (count < 0 && net::is_would_block_error(err) && !hangup) return;
                finish(now, ErrorKind::ProtocolError);
                return;
            }
            std::string_view chunk(buffer_.data(), static_cast<std::size_t>(count));
            while (!chunk.empty()) {
                std::size_t consumed = 0;
                const auto result = parser_.feed(chunk, consumed);
                received_ += consumed;
                chunk.remove_prefix(consumed);
                if (result == ParseStatus::Error) {
                    finish(now, ErrorKind::ProtocolError);
                    return;
                }
                if (result == ParseStatus::NeedMoreData) break;
                const auto& meta = parser_.response();
                if (meta.status_code < 200 && meta.status_code != 101) {
                    parser_.reset();
                    continue;
                }
                if (meta.status_code == 101) {
                    finish(now, ErrorKind::ProtocolError);
                    return;
                }
                std::optional<ErrorKind> error;
                if (meta.status_code >= 500) error = ErrorKind::Http5xx;
                else if (meta.status_code >= 400) error = ErrorKind::Http4xx;
                // Extra bytes are unsolicited because this client never pipelines.
                finish(now, error, meta.status_code, meta.body_bytes,
                       meta.keep_alive && chunk.empty() && !hangup);
                return;
            }
        }
    }

    bool timeout(Clock::time_point now) {
        if ((state_ == State::Connecting || state_ == State::Sending || state_ == State::Receiving) &&
            now - started_ >= timeout_) {
            finish(now, ErrorKind::Timeout);
            return true;
        }
        return false;
    }

    void event(net::EventLoop& loop, std::uint32_t events, Clock::time_point now) {
        if (loop_ != &loop || timeout(now)) return;
        const bool hangup = (events & (net::kEventError | net::kEventHup)) != 0;
        if (state_ == State::Connecting && (hangup || (events & net::kEventWrite))) {
            int error = 0;
            AddressLength size = sizeof(error);
#ifdef _WIN32
            auto* value = reinterpret_cast<char*>(&error);
#else
            auto* value = &error;
#endif
            if (getsockopt(socket_.native_handle(), SOL_SOCKET, SO_ERROR, value, &size) == 0 && error == 0 && !hangup) {
                connected(now);
            } else {
                disconnect();
                connect_next(loop, now);
            }
        } else if (state_ == State::Sending && (events & net::kEventWrite)) {
            send_request(now);
        } else if (state_ == State::Sending && hangup) {
            finish(now, ErrorKind::ConnectError);
        } else if (state_ == State::Receiving && (hangup || (events & net::kEventRead))) {
            read_response(now, hangup);
        } else if (state_ == State::Idle && (hangup || (events & net::kEventRead))) {
            disconnect();
        }
    }

    void finish(Clock::time_point now, std::optional<ErrorKind> error, int status = 0,
                std::uint64_t body_bytes = 0, bool reuse = false) {
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(now - started_).count();
        outcome_ = RequestOutcome{!error, status, error.value_or(ErrorKind::ProtocolError),
                                  us > 0 ? static_cast<std::uint64_t>(us) : 0, received_, body_bytes};
        ++completed_;
        if (reuse) state_ = State::Idle;
        else disconnect();
    }

    HttpConnection* owner_;
    net::NetworkRuntime runtime_;
    net::SocketHandle socket_;
    net::EventLoop* loop_ = nullptr;
    std::weak_ptr<const void> loop_lifetime_;
    std::vector<Endpoint> endpoints_;
    std::size_t preferred_ = 0;
    std::size_t next_attempt_ = 0;
    std::size_t connecting_index_ = 0;
    std::string request_;
    std::array<char, 16384> buffer_{};
    HttpResponseParser parser_;
    std::chrono::milliseconds timeout_;
    Clock::time_point started_{};
    std::optional<RequestOutcome> outcome_;
    std::size_t sent_ = 0;
    std::uint64_t received_ = 0;
    std::uint64_t connects_ = 0;
    std::uint64_t completed_ = 0;
    State state_ = State::Disconnected;
};

HttpConnection::HttpConnection(ParsedUrl target, std::uint32_t timeout_ms)
    : HttpConnection(HttpRequestSpec{std::move(target), "GET", {}, {}}, timeout_ms) {}
HttpConnection::HttpConnection(HttpRequestSpec spec, std::uint32_t timeout_ms)
    : impl_(std::make_unique<Impl>(this, std::move(spec), timeout_ms)) {}
HttpConnection::~HttpConnection() = default;
bool HttpConnection::start_request(net::EventLoop& loop, Clock::time_point now) { return impl_->begin(loop, now); }
void HttpConnection::on_event(net::EventLoop& loop, std::uint32_t events, Clock::time_point now) { impl_->event(loop, events, now); }
void HttpConnection::check_timeout(net::EventLoop& loop, Clock::time_point now) {
    if (!impl_->loop_ || impl_->loop_ == &loop) impl_->timeout(now);
}
void HttpConnection::close(net::EventLoop&) {
    impl_->disconnect();
    impl_->state_ = Impl::State::Closed;
}
std::optional<RequestOutcome> HttpConnection::take_outcome() noexcept { return std::exchange(impl_->outcome_, std::nullopt); }
std::uint64_t HttpConnection::connects_established() const noexcept { return impl_->connects_; }
std::uint64_t HttpConnection::requests_completed() const noexcept { return impl_->completed_; }
} // namespace pulsebench
