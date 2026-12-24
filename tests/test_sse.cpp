#include "test.hpp"

#include "ehs/session.hpp"
#include "ehs/sse.hpp"

#include <stdexcept>
#include <string>

using ehs::format_sse;
using ehs::SseChannel;
using ehs::SseEvent;

namespace {

std::string take_output(ehs::Session& session) {
    session.pump();
    std::string out(session.output());
    session.consume(out.size());
    return out;
}

ehs::SessionOptions quiet_options() {
    ehs::SessionOptions options;
    options.send_date = false;
    options.server_name.clear();
    return options;
}

constexpr std::string_view kGet = "GET /events HTTP/1.1\r\nHost: x\r\n\r\n";

}  // namespace

TEST(sse, frame_fields) {
    CHECK_EQ(format_sse(SseEvent{"hello", "", ""}), "data: hello\n\n");
    CHECK_EQ(format_sse(SseEvent{"hello", "status", "7"}), "event: status\nid: 7\ndata: hello\n\n");
    CHECK_EQ(format_sse(SseEvent{"", "ping", ""}), "event: ping\ndata: \n\n");
}

TEST(sse, multi_line_data) {
    CHECK_EQ(format_sse(SseEvent{"a\nb\r\nc\rd", "", ""}), "data: a\ndata: b\ndata: c\ndata: d\n\n");
    CHECK_EQ(format_sse(SseEvent{"a\n\nb\n", "", ""}), "data: a\ndata: \ndata: b\ndata: \n\n");
}

TEST(sse, line_breaks_cannot_inject_fields) {
    CHECK_EQ(format_sse(SseEvent{"x", "a\ndata: evil", "1\r\n\r\nevent: evil"}),
             "event: adata: evil\nid: 1event: evil\ndata: x\n\n");
    CHECK_EQ(format_sse(SseEvent{"x", "", std::string("1\0" "2", 3)}), "id: 12\ndata: x\n\n");
    CHECK_EQ(format_sse(SseEvent{"x\n\nevent: evil", "", ""}), "data: x\ndata: \ndata: event: evil\n\n");
}

TEST(sse, session_streams_published_events) {
    SseChannel channel;
    const ehs::Handler handler = [&](ehs::Request&) { return channel.subscribe(); };
    const auto options = quiet_options();
    ehs::Session a(handler, options);
    ehs::Session b(handler, options);
    a.receive(kGet);
    b.receive(kGet);
    CHECK_EQ(take_output(a),
             "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\n"
             "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n");
    static_cast<void>(take_output(b));
    CHECK(a.waiting());
    CHECK(!a.wants_input());
    CHECK_EQ(channel.publish(SseEvent{"1", "", ""}), 2U);
    CHECK_EQ(take_output(a), "9\r\ndata: 1\n\n\r\n");
    CHECK_EQ(take_output(b), "9\r\ndata: 1\n\n\r\n");
    CHECK(a.waiting());
}

TEST(sse, subscription_ends_with_session) {
    SseChannel channel;
    const ehs::Handler handler = [&](ehs::Request&) { return channel.subscribe(); };
    const auto options = quiet_options();
    {
        ehs::Session s(handler, options);
        s.receive(kGet);
        CHECK_EQ(channel.subscriber_count(), 1U);
    }
    CHECK_EQ(channel.subscriber_count(), 0U);
    CHECK_EQ(channel.publish(SseEvent{"nobody", "", ""}), 0U);

    ehs::Session head(handler, options);
    head.receive("HEAD /events HTTP/1.1\r\nHost: x\r\n\r\n");
    CHECK_EQ(channel.subscriber_count(), 0U);
    CHECK(head.wants_input());
}

TEST(sse, full_queue_drops_only_the_slow_subscriber) {
    ehs::SseOptions limits;
    limits.max_buffered_bytes = 20;
    SseChannel channel(limits);
    const auto slow = channel.subscribe();
    const auto fast = channel.subscribe();
    const SseEvent event{"12", "", ""};  // 10 bytes framed
    for (int i = 0; i < 2; ++i) {
        CHECK_EQ(channel.publish(event), 2U);
        CHECK_EQ(fast.producer().value_or("end"), "data: 12\n\n");
    }
    CHECK_EQ(channel.publish(event), 1U);
    CHECK_EQ(channel.dropped_subscribers(), 1U);
    CHECK_EQ(channel.subscriber_count(), 1U);
    CHECK(!slow.producer().has_value());
    CHECK_EQ(fast.producer().value_or("end"), "data: 12\n\n");
    CHECK_EQ(fast.producer().value_or("end"), "");
}

TEST(sse, oversized_event_is_rejected) {
    ehs::SseOptions limits;
    limits.max_buffered_bytes = 16;
    SseChannel channel(limits);
    const auto subscriber = channel.subscribe();
    bool threw = false;
    try {
        channel.publish(SseEvent{std::string(17, 'x'), "", ""});
    } catch (const std::length_error&) {
        threw = true;
    }
    CHECK(threw);
    CHECK_EQ(channel.subscriber_count(), 1U);
}

TEST(sse, subscriber_limit) {
    ehs::SseOptions limits;
    limits.max_subscribers = 1;
    SseChannel channel(limits);
    {
        const auto first = channel.subscribe();
        CHECK(first.status == ehs::Status::Ok);
        CHECK(channel.subscribe().status == ehs::Status::ServiceUnavailable);
    }
    CHECK(channel.subscribe().status == ehs::Status::Ok);
}

TEST(sse, close_delivers_queued_events_then_ends) {
    SseChannel channel;
    const ehs::Handler handler = [&](ehs::Request&) { return channel.subscribe(); };
    const auto options = quiet_options();
    ehs::Session s(handler, options);
    s.receive(kGet);
    static_cast<void>(take_output(s));
    channel.publish(SseEvent{"bye", "", ""});
    channel.close();
    CHECK_EQ(take_output(s), "b\r\ndata: bye\n\n\r\n0\r\n\r\n");
    CHECK(!s.live_stream());
    CHECK(s.wants_input());
    CHECK(channel.subscribe().status == ehs::Status::ServiceUnavailable);
}

TEST(sse, graceful_finish_ends_stream) {
    SseChannel channel;
    const ehs::Handler handler = [&](ehs::Request&) { return channel.subscribe(); };
    const auto options = quiet_options();
    ehs::Session s(handler, options);
    s.receive(kGet);
    static_cast<void>(take_output(s));
    channel.publish(SseEvent{"last", "", ""});
    s.finish_after_current();
    CHECK_EQ(take_output(s), "c\r\ndata: last\n\n\r\n0\r\n\r\n");
    CHECK(s.done());
    CHECK_EQ(channel.subscriber_count(), 0U);
}
