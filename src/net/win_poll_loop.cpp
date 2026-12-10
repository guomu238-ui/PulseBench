#include "net/socket_utils.hpp"

#include <chrono>
#include <limits>
#include <thread>

namespace pulsebench::net {
namespace {
short interests(std::uint32_t events) {
    short result = 0;
    if (events & kEventRead) result |= POLLRDNORM;
    if (events & kEventWrite) result |= POLLWRNORM;
    return result;
}

class WinPollLoop final : public EventLoop {
public:
    bool ready() const noexcept { return runtime_.ok(); }
    bool add(NativeSocket fd, std::uint32_t events, void* user_data) override {
        if (fd == kInvalidSocket || find(fd) != descriptors_.size()) return false;
        descriptors_.push_back({fd, interests(events), 0});
        try {
            users_.push_back(user_data);
        } catch (...) {
            descriptors_.pop_back();
            throw;
        }
        return true;
    }
    bool modify(NativeSocket fd, std::uint32_t events, void* user_data) override {
        const auto index = find(fd);
        if (index == descriptors_.size()) return false;
        descriptors_[index].events = interests(events);
        users_[index] = user_data;
        return true;
    }
    bool remove(NativeSocket fd) override {
        const auto index = find(fd);
        if (index == descriptors_.size()) return false;
        descriptors_[index] = descriptors_.back();
        users_[index] = users_.back();
        descriptors_.pop_back();
        users_.pop_back();
        return true;
    }
    int poll(std::vector<Event>& out, int timeout_ms) override {
        out.clear();
        if (descriptors_.empty()) {
            if (timeout_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(timeout_ms));
            return 0;
        }
        if (descriptors_.size() > std::numeric_limits<ULONG>::max()) return -1;
        const int count = WSAPoll(descriptors_.data(), static_cast<ULONG>(descriptors_.size()), timeout_ms);
        if (count <= 0) return count;
        for (std::size_t i = 0; i < descriptors_.size(); ++i) {
            const auto& descriptor = descriptors_[i];
            const auto flags = descriptor.revents;
            std::uint32_t events = kEventNone;
            if (flags & POLLIN) events |= kEventRead;
            if (flags & POLLOUT) events |= kEventWrite;
            if (flags & (POLLERR | POLLNVAL)) events |= kEventError;
            if (flags & POLLHUP) events |= kEventHup;
            if (events) out.push_back({descriptor.fd, events, users_[i]});
        }
        return static_cast<int>(out.size());
    }
    const char* backend_name() const noexcept override { return "WSAPoll"; }

private:
    std::size_t find(NativeSocket fd) const noexcept {
        std::size_t index = 0;
        while (index < descriptors_.size() && descriptors_[index].fd != fd) ++index;
        return index;
    }

    NetworkRuntime runtime_;
    std::vector<WSAPOLLFD> descriptors_;
    std::vector<void*> users_;
};
}

std::unique_ptr<EventLoop> create_event_loop() {
    auto loop = std::make_unique<WinPollLoop>();
    if (!loop->ready()) return {};
    return loop;
}
} // namespace pulsebench::net
