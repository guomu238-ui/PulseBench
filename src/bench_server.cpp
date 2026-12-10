#include "pulsebench/bench_server.hpp"
#include "net/http_wire.hpp"
#include "net/socket_utils.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <map>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>

namespace pulsebench {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using net::NativeSocket;
constexpr std::size_t kMaxPayload = 1048576;
constexpr std::uint32_t kMaxSlowMs = 5000;
constexpr std::string_view kFastResponse = "HTTP/1.1 200 OK\r\nContent-Length: 3\r\nConnection: keep-alive\r\n\r\nok\n";
constexpr auto kPayload = [] {
    std::array<char, 16384> data{};
    data.fill('a');
    return data;
}();

struct Request {
    std::string_view method;
    std::string_view path;
    std::string_view query;
    std::string_view body;
    std::uint64_t content_length = 0;
    bool has_query = false;
    bool keep_alive = false;
    std::string_view error;
};

Request parse_request(std::string_view header) {
    using namespace http_wire;
    constexpr std::string_view bad_request = "400 Bad Request";
    Request request{};
    const auto end = header.find("\r\n");
    if (end == std::string_view::npos) {
        request.error = bad_request;
        return request;
    }
    const auto line = header.substr(0, end);
    const auto method_end = line.find(' ');
    const auto target_end = line.rfind(' ');
    if (method_end == target_end || !token(line.substr(0, method_end))) {
        request.error = bad_request;
        return request;
    }
    const auto method = line.substr(0, method_end);
    request.method = method;
    auto target = line.substr(method_end + 1, target_end - method_end - 1);
    const auto version = line.substr(target_end + 1);
    if ((version != "HTTP/1.1" && version != "HTTP/1.0") || !target.starts_with('/')) {
        request.error = bad_request;
        return request;
    }
    for (const unsigned char c : target) {
        if (c <= 0x20 || c >= 0x7f || c == '\\' || c == '#') {
            request.error = bad_request;
            return request;
        }
    }
    const auto query_pos = target.find('?');
    request.path = target.substr(0, query_pos);
    request.has_query = query_pos != std::string_view::npos;
    if (request.has_query) request.query = target.substr(query_pos + 1);
    bool keep_alive = version == "HTTP/1.1";
    bool close = false;
    bool host = false;
    bool saw_length = false;
    header.remove_prefix(end + 2);
    while (!header.empty()) {
        const auto next = header.find("\r\n");
        if (next == 0) break;
        std::string_view name;
        std::string_view value;
        if (next == std::string_view::npos || !split_field(header.substr(0, next), name, value)) {
            request.error = bad_request;
            return request;
        }
        header.remove_prefix(next + 2);
        if (equals_ci(name, "connection")) {
            keep_alive |= contains_token(value, "keep-alive");
            close |= contains_token(value, "close");
        } else if (equals_ci(name, "host")) {
            if (host || value.empty()) {
                request.error = bad_request;
                return request;
            }
            host = true;
        } else if (equals_ci(name, "content-length")) {
            std::uint64_t length = 0;
            if (!parse_number(value, length) || (saw_length && length != request.content_length)) {
                request.error = bad_request;
                return request;
            }
            if (length > kMaxPayload) {
                request.error = "413 Payload Too Large";
                return request;
            }
            request.content_length = length;
            saw_length = true;
        } else if (equals_ci(name, "transfer-encoding")) {
            request.error = bad_request;
            return request;
        }
    }
    if (version == "HTTP/1.1" && !host) {
        request.error = bad_request;
        return request;
    }
    if (method != "GET" && method != "POST") {
        request.error = "405 Method Not Allowed";
        return request;
    }
    if (method == "GET" && request.content_length != 0) {
        request.error = bad_request;
        return request;
    }
    request.keep_alive = keep_alive && !close;
    return request;
}

template<class Value>
bool read_query(const Request& request, std::string_view key, Value& value) {
    if (!request.has_query) return true;
    return request.query.starts_with(key) && http_wire::parse_number(request.query.substr(key.size()), value);
}

struct Client {
    explicit Client(net::SocketHandle accepted) : socket(std::move(accepted)) {}
    net::SocketHandle socket;
    std::string input;
    std::string output;
    std::string_view prebuilt;
    std::size_t sent = 0;
    std::size_t payload_left = 0;
    std::size_t header_scan = 0;
    bool closing = false;
    bool writing = false;
};
}

struct BenchServer::Impl {
    explicit Impl(BenchServerConfig config) : config_(config) {}

    bool start() {
        if (running_.load()) return false;
        stop();
        if (!runtime_.ok() || !std::isfinite(config_.default_flaky_rate) ||
            config_.default_flaky_rate < 0 || config_.default_flaky_rate > 1 ||
            config_.max_request_header_bytes < 4) return false;
        auto loop = net::create_event_loop();
        net::SocketHandle listener;
        std::uint16_t port = 0;
        if (!loop || !net::bind_and_listen_loopback_ipv4_at(config_.port, listener, port) ||
            !net::set_non_blocking(listener.native_handle(), true) ||
            !loop->add(listener.native_handle(), net::kEventRead)) return false;
        listener_ = std::move(listener);
        loop_ = std::move(loop);
        port_.store(port);
        total_requests_.store(0);
        flaky_accumulator_ = 0;
        stop_requested_.store(false);
        running_.store(true);
        try {
            thread_ = std::thread([this] { run(); });
        } catch (const std::system_error&) {
            cleanup();
            return false;
        }
        return true;
    }

    void stop() {
        stop_requested_.store(true);
        if (thread_.joinable()) thread_.join();
    }

    void cleanup() noexcept {
        // Drop registrations before their associated sockets are closed.
        timers_.clear();
        loop_.reset();
        clients_.clear();
        listener_.close();
        port_.store(0);
        running_.store(false);
    }

    void run() noexcept {
        try {
            std::vector<net::Event> events;
            while (!stop_requested_.load()) {
                const auto now = Clock::now();
                wake_due(now);
                int timeout = 10;
                if (!timers_.empty()) {
                    const auto wait = std::chrono::ceil<std::chrono::milliseconds>(timers_.begin()->first - now);
                    timeout = static_cast<int>(std::clamp(wait, 0ms, 10ms).count());
                }
                if (loop_->poll(events, timeout) < 0) break;
                bool accept_ready = false;
                bool listener_failed = false;
                for (const auto& event : events) {
                    if (stop_requested_.load()) break;
                    if (event.fd == listener_.native_handle()) {
                        accept_ready |= (event.events & net::kEventRead) != 0;
                        listener_failed |= (event.events & (net::kEventError | net::kEventHup)) != 0;
                    } else {
                        process(event);
                    }
                }
                if (listener_failed) break;
                // Accept after dispatch to avoid matching old events to a reused descriptor.
                if (accept_ready && !stop_requested_.load()) accept_ready_clients();
            }
        } catch (...) {
            // Resource failures stop the server and release registrations and sockets.
        }
        cleanup();
    }

    void accept_ready_clients() {
        for (int attempt = 0; attempt < 64; ++attempt) {
            net::SocketHandle client(::accept(listener_.native_handle(), nullptr, nullptr));
            if (!client) {
                if (net::is_interrupted_error(net::last_socket_error())) continue;
                return;
            }
            const auto fd = client.native_handle();
            if (!net::set_non_blocking(fd, true) || !net::set_tcp_nodelay(fd, true)) continue;
            auto [entry, inserted] = clients_.try_emplace(fd, std::move(client));
            if (inserted && !loop_->add(fd, net::kEventRead)) clients_.erase(entry);
        }
    }

    void drop(NativeSocket fd) {
        loop_->remove(fd);
        clients_.erase(fd);
    }

    void wake_due(Clock::time_point now) {
        while (!timers_.empty() && timers_.begin()->first <= now && !stop_requested_.load()) {
            const auto fd = timers_.begin()->second;
            timers_.erase(timers_.begin());
            if (!loop_->add(fd, net::kEventWrite)) drop(fd);
        }
    }

    void process(const net::Event& event) {
        const auto it = clients_.find(event.fd);
        if (it == clients_.end()) return;
        auto& client = it->second;
        if (event.events & net::kEventError) {
            drop(event.fd);
        } else if (client.writing && (event.events & net::kEventWrite)) {
            if (!write_response(event.fd, client)) drop(event.fd);
        } else if (client.writing && (event.events & net::kEventHup)) {
            drop(event.fd);
        } else if (!client.writing && (event.events & (net::kEventRead | net::kEventHup))) {
            if (!read_request(event.fd, client, (event.events & net::kEventHup) != 0)) drop(event.fd);
        }
    }

    bool read_request(NativeSocket fd, Client& client, bool hangup) {
        std::array<char, 8192> buffer{};
        const int count = net::receive_bytes(fd, buffer.data(), static_cast<int>(buffer.size()));
        if (count > 0) {
            client.input.append(buffer.data(), static_cast<std::size_t>(count));
            return prepare(fd, client);
        }
        if (count == 0) return false;
        const int err = net::last_socket_error();
        return net::is_interrupted_error(err) || (!hangup && net::is_would_block_error(err));
    }

    bool prepare(NativeSocket fd, Client& client) {
        const auto boundary = client.input.find("\r\n\r\n", client.header_scan);
        const auto size = boundary == std::string::npos ? client.input.size() : boundary + 4;
        if (size > config_.max_request_header_bytes) {
            ++total_requests_;
            make_response(client, "431 Request Header Fields Too Large", "headers too large\n", false);
            return loop_->modify(fd, net::kEventWrite);
        }
        if (boundary == std::string::npos) {
            client.header_scan = size > 3 ? size - 3 : 0;
            return true;
        }

        auto request = parse_request(std::string_view(client.input).substr(0, size));
        std::size_t consumed = size;
        if (request.error.empty()) {
            const auto body_size = static_cast<std::size_t>(request.content_length);
            if (client.input.size() - size < body_size) return true;
            request.body = std::string_view(client.input).substr(size, body_size);
            consumed += body_size;
        }
        ++total_requests_;
        const auto delay = route(client, request);
        client.input.erase(0, consumed);
        client.header_scan = 0;
        if (!delay) return loop_->modify(fd, net::kEventWrite);
        if (!loop_->remove(fd)) return false;
        timers_.emplace(Clock::now() + std::chrono::milliseconds(delay), fd);
        return true;
    }

    static void make_response(Client& client, std::string_view status, std::string_view body, bool keep_alive,
                              std::size_t payload = 0, std::string_view allow = "GET", bool json_body = false) {
        client.writing = true;
        client.closing = !keep_alive;
        client.sent = 0;
        client.payload_left = payload;
        client.prebuilt = {};
        client.output = "HTTP/1.1 ";
        client.output += status;
        client.output += "\r\nContent-Length: ";
        client.output += std::to_string(body.size() + payload);
        if (status.starts_with("405")) {
            client.output += "\r\nAllow: ";
            client.output += allow;
        }
        if (json_body) client.output += "\r\nContent-Type: application/json";
        client.output += keep_alive ? "\r\nConnection: keep-alive\r\n\r\n" : "\r\nConnection: close\r\n\r\n";
        client.output += body;
    }

    bool flaky_failure(double rate) {
        // Decimal fixed-point prevents round-off drift for rates such as 0.1 and 0.3.
        constexpr std::uint64_t scale = 10000000000000000ULL;
        flaky_accumulator_ += static_cast<std::uint64_t>(std::round(rate * static_cast<double>(scale)));
        if (flaky_accumulator_ < scale) return false;
        flaky_accumulator_ -= scale;
        return true;
    }

    std::uint32_t route(Client& client, const Request& request) {
        const bool keep = request.keep_alive;
        if (!request.error.empty()) {
            make_response(client, request.error, "request rejected\n", keep);
        } else if (request.path == "/echo") {
            if (request.method == "POST") make_response(client, "200 OK", request.body, keep, 0, "POST", true);
            else make_response(client, "405 Method Not Allowed", "POST required\n", keep, 0, "POST");
        } else if (request.method == "POST") {
            if (request.path == "/fast" || request.path == "/payload" || request.path == "/slow" || request.path == "/flaky") {
                make_response(client, "405 Method Not Allowed", "GET required\n", keep);
            } else make_response(client, "404 Not Found", "not found\n", keep);
        } else if (request.path == "/fast") {
            if (keep) {
                client.prebuilt = kFastResponse;
                client.sent = 0;
                client.writing = true;
            } else {
                make_response(client, "200 OK", "ok\n", false);
            }
        } else if (request.path == "/payload") {
            std::uint64_t bytes = config_.default_payload_bytes;
            if (read_query(request, "bytes=", bytes)) {
                make_response(client, "200 OK", {}, keep, static_cast<std::size_t>(std::min<std::uint64_t>(bytes, kMaxPayload)));
            } else {
                make_response(client, "400 Bad Request", "invalid bytes\n", keep);
            }
        } else if (request.path == "/slow") {
            std::uint64_t delay = config_.default_slow_ms;
            if (read_query(request, "ms=", delay)) {
                make_response(client, "200 OK", "ok\n", keep);
                return static_cast<std::uint32_t>(std::min<std::uint64_t>(delay, kMaxSlowMs));
            }
            make_response(client, "400 Bad Request", "invalid delay\n", keep);
        } else if (request.path == "/flaky") {
            double rate = config_.default_flaky_rate;
            if (!read_query(request, "rate=", rate) || !std::isfinite(rate) || rate < 0 || rate > 1) {
                make_response(client, "400 Bad Request", "invalid rate\n", keep);
            } else if (flaky_failure(rate)) {
                make_response(client, "503 Service Unavailable", "unavailable\n", keep);
            } else {
                make_response(client, "200 OK", "ok\n", keep);
            }
        } else {
            make_response(client, "404 Not Found", "not found\n", keep);
        }
        return 0;
    }

    bool write_response(NativeSocket fd, Client& client) {
        const std::string_view response = client.prebuilt.empty() ? std::string_view(client.output) : client.prebuilt;
        // Limit work per ready socket so a large payload does not dominate the loop.
        for (int attempt = 0; attempt < 8; ++attempt) {
            const bool sending_header = client.sent < response.size();
            if (!sending_header && client.payload_left == 0) {
                if (client.closing) return false;
                client.writing = false;
                client.output.clear();
                client.prebuilt = {};
                return loop_->modify(fd, net::kEventRead) && prepare(fd, client);
            }
            const auto* data = sending_header ? response.data() + client.sent : kPayload.data();
            const auto remaining = sending_header ? response.size() - client.sent : client.payload_left;
            const int size = static_cast<int>(std::min(remaining, kPayload.size()));
            const int count = net::send_bytes(fd, data, size);
            if (count <= 0) {
                if (count == 0) return false;
                const int err = net::last_socket_error();
                if (net::is_interrupted_error(err)) continue;
                return net::is_would_block_error(err);
            }
            if (sending_header) client.sent += static_cast<std::size_t>(count);
            else client.payload_left -= static_cast<std::size_t>(count);
        }
        return true;
    }

    BenchServerConfig config_;
    net::NetworkRuntime runtime_;
    net::SocketHandle listener_;
    std::unique_ptr<net::EventLoop> loop_;
    std::unordered_map<NativeSocket, Client> clients_;
    std::multimap<Clock::time_point, NativeSocket> timers_;
    std::thread thread_;
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> running_{false};
    std::atomic<std::uint16_t> port_{0};
    std::atomic<std::uint64_t> total_requests_{0};
    std::uint64_t flaky_accumulator_ = 0;
};

BenchServer::BenchServer(BenchServerConfig config) : impl_(std::make_unique<Impl>(config)) {}
BenchServer::~BenchServer() { stop(); }
bool BenchServer::start() { return impl_->start(); }
void BenchServer::stop() { impl_->stop(); }
bool BenchServer::running() const noexcept { return impl_->running_.load(); }
std::uint16_t BenchServer::port() const noexcept { return impl_->port_.load(); }
std::uint64_t BenchServer::total_requests() const noexcept { return impl_->total_requests_.load(); }
} // namespace pulsebench
