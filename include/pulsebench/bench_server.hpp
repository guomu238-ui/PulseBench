#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace pulsebench {
struct BenchServerConfig {
    std::uint16_t port = 0;
    std::size_t default_payload_bytes = 4096;
    std::uint32_t default_slow_ms = 50;
    double default_flaky_rate = 0.2;
    std::size_t max_request_header_bytes = 16384;
};

class BenchServer {
public:
    explicit BenchServer(BenchServerConfig config = {});
    ~BenchServer();
    BenchServer(const BenchServer&) = delete;
    BenchServer& operator=(const BenchServer&) = delete;

    // Call start/stop from the controlling thread. Counters can be read concurrently.
    bool start();
    void stop();
    [[nodiscard]] bool running() const noexcept;
    [[nodiscard]] std::uint16_t port() const noexcept;
    [[nodiscard]] std::uint64_t total_requests() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace pulsebench
