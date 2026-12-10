#include "net/socket_utils.hpp"

#include <array>
#include <cerrno>
#include <sys/epoll.h>
#include <unordered_map>

namespace pulsebench::net {
namespace {
epoll_event interests(NativeSocket fd, std::uint32_t events) {
    epoll_event result{};
    result.data.fd = fd;
    result.events = EPOLLRDHUP;
    if (events & kEventRead) result.events |= EPOLLIN;
    if (events & kEventWrite) result.events |= EPOLLOUT;
    return result;
}

class EpollLoop final : public EventLoop {
public:
    bool ready() const noexcept { return epoll_.valid(); }
    bool add(NativeSocket fd, std::uint32_t events, void* user_data) override {
        if (fd < 0) return false;
        const auto [it, added] = users_.try_emplace(fd, user_data);
        if (!added) return false;
        auto entry = interests(fd, events);
        if (epoll_ctl(epoll_.native_handle(), EPOLL_CTL_ADD, fd, &entry) == 0) return true;
        users_.erase(it);
        return false;
    }
    bool modify(NativeSocket fd, std::uint32_t events, void* user_data) override {
        const auto it = users_.find(fd);
        if (it == users_.end()) return false;
        auto entry = interests(fd, events);
        if (epoll_ctl(epoll_.native_handle(), EPOLL_CTL_MOD, fd, &entry) != 0) return false;
        it->second = user_data;
        return true;
    }
    bool remove(NativeSocket fd) override {
        if (users_.erase(fd) == 0) return false;
        return epoll_ctl(epoll_.native_handle(), EPOLL_CTL_DEL, fd, nullptr) == 0;
    }
    int poll(std::vector<Event>& out, int timeout_ms) override {
        out.clear();
        const int count = epoll_wait(epoll_.native_handle(), ready_.data(), static_cast<int>(ready_.size()), timeout_ms);
        if (count < 0) return errno == EINTR ? 0 : -1;
        for (int i = 0; i < count; ++i) {
            const auto& entry = ready_[static_cast<std::size_t>(i)];
            const NativeSocket fd = entry.data.fd;
            const auto it = users_.find(fd);
            if (it == users_.end()) continue;
            std::uint32_t events = kEventNone;
            if (entry.events & EPOLLIN) events |= kEventRead;
            if (entry.events & EPOLLOUT) events |= kEventWrite;
            if (entry.events & EPOLLERR) events |= kEventError;
            if (entry.events & (EPOLLHUP | EPOLLRDHUP)) events |= kEventHup;
            if (events) out.push_back({fd, events, it->second});
        }
        return static_cast<int>(out.size());
    }
    const char* backend_name() const noexcept override { return "epoll"; }

private:
    SocketHandle epoll_{epoll_create1(EPOLL_CLOEXEC)};
    std::unordered_map<NativeSocket, void*> users_;
    std::array<epoll_event, 256> ready_{};
};
}

std::unique_ptr<EventLoop> create_event_loop() {
    auto loop = std::make_unique<EpollLoop>();
    if (!loop->ready()) return {};
    return loop;
}
} // namespace pulsebench::net
