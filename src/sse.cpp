#include "ehs/sse.hpp"

#include <algorithm>
#include <optional>
#include <stdexcept>
#include <utility>

namespace ehs {

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::string_view kHeartbeat = ":\n\n";

void append_field(std::string& out, std::string_view name, std::string_view value) {
    if (value.empty()) {
        return;
    }
    out += name;
    out += ": ";
    for (const char c : value) {
        if (c != '\r' && c != '\n' && c != '\0') {
            out.push_back(c);
        }
    }
    out.push_back('\n');
}

}  // namespace

std::string format_sse(const SseEvent& event) {
    std::string out;
    out.reserve(event.data.size() + event.event.size() + event.id.size() + 32);
    append_field(out, "event", event.event);
    append_field(out, "id", event.id);
    std::string_view rest{event.data};
    while (true) {
        const auto end = rest.find_first_of("\r\n");
        out += "data: ";
        out += rest.substr(0, end);
        out.push_back('\n');
        if (end == std::string_view::npos) {
            break;
        }
        const bool crlf = rest.substr(end, 2) == "\r\n";
        rest.remove_prefix(end + (crlf ? 2U : 1U));
    }
    out.push_back('\n');
    return out;
}

/// Queue shared by the channel (weak reference) and the connection's body producer (owner).
struct SseChannel::Subscriber {
    std::mutex mutex;
    std::string pending;
    bool closed{false};
    Clock::time_point last_sent{Clock::now()};

    /// Returns false, and ends the stream, when @p frame does not fit.
    [[nodiscard]] bool push(std::string_view frame, std::size_t max_bytes) {
        const std::lock_guard<std::mutex> lock(mutex);
        if (pending.size() + frame.size() > max_bytes) {
            std::string().swap(pending);
            closed = true;
            return false;
        }
        pending += frame;
        return true;
    }

    void close() {
        const std::lock_guard<std::mutex> lock(mutex);
        closed = true;
    }

    /// BodyProducer step: queued frames, a due heartbeat, nothing yet (empty), or the end.
    [[nodiscard]] std::optional<std::string> pull(std::chrono::milliseconds heartbeat) {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto now = Clock::now();
        if (!pending.empty()) {
            last_sent = now;
            return std::exchange(pending, std::string{});
        }
        if (closed) {
            return std::nullopt;
        }
        if (heartbeat.count() > 0 && now - last_sent >= heartbeat) {
            last_sent = now;
            return std::string(kHeartbeat);
        }
        return std::string{};
    }
};

SseChannel::SseChannel(SseOptions options) : options_(options) {}

SseChannel::~SseChannel() { close(); }

Response SseChannel::subscribe() {
    const std::lock_guard<std::mutex> lock(mutex_);
    subscribers_.erase(std::remove_if(subscribers_.begin(), subscribers_.end(),
                                      [](const auto& weak) { return weak.expired(); }),
                       subscribers_.end());
    if (closed_ || subscribers_.size() >= options_.max_subscribers) {
        return Response::error(Status::ServiceUnavailable,
                               closed_ ? "event stream closed" : "too many event subscribers");
    }
    auto subscriber = std::make_shared<Subscriber>();
    subscribers_.push_back(subscriber);
    auto response = Response::stream(
        [subscriber, heartbeat = options_.heartbeat] { return subscriber->pull(heartbeat); },
        "text/event-stream");
    response.live = true;
    response.headers.set("Cache-Control", "no-cache");
    return response;
}

std::size_t SseChannel::publish(const SseEvent& event) {
    const auto frame = format_sse(event);
    if (frame.size() > options_.max_buffered_bytes) {
        throw std::length_error("event exceeds SseOptions::max_buffered_bytes");
    }
    const std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::weak_ptr<Subscriber>> kept;
    kept.reserve(subscribers_.size());
    for (const auto& weak : subscribers_) {
        const auto subscriber = weak.lock();
        if (!subscriber) {
            continue;
        }
        if (subscriber->push(frame, options_.max_buffered_bytes)) {
            kept.push_back(weak);
        } else {
            ++dropped_;
        }
    }
    subscribers_ = std::move(kept);
    return subscribers_.size();
}

void SseChannel::close() {
    const std::lock_guard<std::mutex> lock(mutex_);
    closed_ = true;
    for (const auto& weak : subscribers_) {
        if (const auto subscriber = weak.lock()) {
            subscriber->close();
        }
    }
    subscribers_.clear();
}

std::size_t SseChannel::subscriber_count() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<std::size_t>(std::count_if(subscribers_.begin(), subscribers_.end(),
                                                  [](const auto& weak) { return !weak.expired(); }));
}

std::uint64_t SseChannel::dropped_subscribers() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return dropped_;
}

}  // namespace ehs
