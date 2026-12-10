#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#endif

namespace pulsebench::net {
#ifdef _WIN32
using NativeSocket = SOCKET;
inline constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;
#else
using NativeSocket = int;
inline constexpr NativeSocket kInvalidSocket = -1;
#endif

inline constexpr std::uint32_t kEventNone = 0;
inline constexpr std::uint32_t kEventRead = 1u << 0;
inline constexpr std::uint32_t kEventWrite = 1u << 1;
inline constexpr std::uint32_t kEventError = 1u << 2;
inline constexpr std::uint32_t kEventHup = 1u << 3;

struct Event {
    NativeSocket fd = kInvalidSocket;
    std::uint32_t events = kEventNone;
    void* user_data = nullptr;
};

// An instance and all of its registrations belong to one worker thread.
class EventLoop {
public:
    virtual ~EventLoop() = default;
    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;
    virtual bool add(NativeSocket fd, std::uint32_t events, void* user_data = nullptr) = 0;
    virtual bool modify(NativeSocket fd, std::uint32_t events, void* user_data = nullptr) = 0;
    virtual bool remove(NativeSocket fd) = 0;
    // The result is a snapshot. Callers own the lifetime of user_data.
    // Returns the number of events or -1 on error, and always clears out_events first.
    virtual int poll(std::vector<Event>& out_events, int timeout_ms) = 0;
    [[nodiscard]] virtual const char* backend_name() const noexcept = 0;
    [[nodiscard]] std::weak_ptr<const void> lifetime() const noexcept { return lifetime_; }

protected:
    EventLoop() = default;

private:
    std::shared_ptr<const void> lifetime_ = std::make_shared<const int>(0);
};

std::unique_ptr<EventLoop> create_event_loop();
} // namespace pulsebench::net
