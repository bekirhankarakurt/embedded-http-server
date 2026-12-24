/// @file sse.hpp
/// @brief Server-Sent Events: text/event-stream framing and a thread-safe broadcast channel.
#pragma once

#include "ehs/http.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace ehs {

/// One server-sent event.
struct SseEvent {
    std::string data;   ///< Payload; CR, LF and CRLF line breaks become separate "data:" lines.
    std::string event;  ///< Event type; omitted when empty (browsers then use "message").
    std::string id;     ///< Event id, echoed by clients in Last-Event-ID; omitted when empty.
};

/// Serializes @p event as a text/event-stream frame, including the terminating blank line.
/// CR, LF and NUL are removed from `event` and `id`, so they cannot inject extra fields.
[[nodiscard]] std::string format_sse(const SseEvent& event);

/// Per-channel limits.
struct SseOptions {
    std::size_t max_subscribers{32};  ///< Further subscriptions are answered with 503.
    /// Bytes queued per subscriber while its connection is not draining; exceeding it ends the stream.
    std::size_t max_buffered_bytes{std::size_t{64} * 1024U};
    /// A comment line is sent after this much silence; zero disables heartbeats.
    std::chrono::milliseconds heartbeat{15000};
};

/// Broadcasts events to every subscribed connection. All member functions are thread-safe.
///
/// A subscription lives exactly as long as its connection; nothing has to be unregistered.
/// A subscriber whose queue would exceed SseOptions::max_buffered_bytes is dropped: its queue is
/// discarded and its stream ends, so EventSource clients reconnect instead of missing events
/// silently. The other subscribers are not affected.
class SseChannel {
public:
    explicit SseChannel(SseOptions options = {});
    /// Ends all streams.
    ~SseChannel();
    SseChannel(const SseChannel&) = delete;
    SseChannel& operator=(const SseChannel&) = delete;
    SseChannel(SseChannel&&) = delete;
    SseChannel& operator=(SseChannel&&) = delete;

    /// Response that streams this channel; return it from a GET handler.
    /// Answers 503 when the channel is full or closed.
    [[nodiscard]] Response subscribe();
    /// Queues @p event for all subscribers and returns how many accepted it. The event loop picks
    /// it up on its next tick (100 ms at most); call Server::notify() to send it right away.
    /// Throws std::length_error when the frame alone exceeds SseOptions::max_buffered_bytes.
    std::size_t publish(const SseEvent& event);
    /// Ends all streams once their queued events are sent and refuses new subscribers.
    void close();

    /// Number of connected subscribers.
    [[nodiscard]] std::size_t subscriber_count() const;
    /// Number of subscribers dropped because they were too slow.
    [[nodiscard]] std::uint64_t dropped_subscribers() const;

private:
    struct Subscriber;

    SseOptions options_;
    mutable std::mutex mutex_;
    std::vector<std::weak_ptr<Subscriber>> subscribers_;
    std::uint64_t dropped_{0};
    bool closed_{false};
};

}  // namespace ehs
