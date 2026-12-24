// Integration tests: real sockets against a Server running on an ephemeral port.
#include "test.hpp"

#include "ehs/auth.hpp"
#include "ehs/router.hpp"
#include "ehs/server.hpp"
#include "ehs/sse.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

namespace {

class Client {
public:
    explicit Client(std::uint16_t port) : fd_(::socket(AF_INET, SOCK_STREAM, 0)) {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        connected_ = ::connect(fd_.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0;
    }
    [[nodiscard]] bool connected() const { return connected_; }
    void send(std::string_view data) const {
        while (!data.empty()) {
            const auto n = ::send(fd_.get(), data.data(), data.size(), MSG_NOSIGNAL);
            if (n <= 0) {
                return;
            }
            data.remove_prefix(static_cast<std::size_t>(n));
        }
    }
    void shutdown_write() const { ::shutdown(fd_.get(), SHUT_WR); }
    // Reads until @p needle appears, the peer closes, or the timeout expires.
    std::string read_until(std::string_view needle, std::chrono::milliseconds timeout = 2000ms) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (buffer_.find(needle) == std::string::npos && !closed_) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
            if (left <= 0ms) {
                break;
            }
            pollfd pfd{fd_.get(), POLLIN, 0};
            if (::poll(&pfd, 1, static_cast<int>(left.count())) <= 0) {
                break;
            }
            char buf[4096];
            const auto n = ::recv(fd_.get(), buf, sizeof(buf), 0);
            if (n <= 0) {
                closed_ = true;
                break;
            }
            buffer_.append(buf, static_cast<std::size_t>(n));
        }
        auto out = std::move(buffer_);
        buffer_.clear();
        return out;
    }
    [[nodiscard]] bool closed() const { return closed_; }
    bool wait_closed(std::chrono::milliseconds timeout = 2000ms) {
        read_until("\x01never\x02", timeout);
        return closed_;
    }

private:
    ehs::UniqueFd fd_;
    bool connected_{false};
    bool closed_{false};
    std::string buffer_;
};

struct RunningServer {
    ehs::Router router;
    ehs::SseChannel events;
    std::unique_ptr<ehs::Server> server;
    std::thread thread;

    explicit RunningServer(ehs::ServerOptions options = {}, ehs::SseOptions sse = {}, ehs::Middleware guard = {})
        : events(sse) {
        if (guard) {
            router.use(std::move(guard));
        }
        router.get("/events", [this](ehs::Request&) { return events.subscribe(); });
        router.get("/hello", [](ehs::Request&) { return ehs::Response::text(ehs::Status::Ok, "hi"); });
        router.post("/echo", [](ehs::Request& r) { return ehs::Response::text(ehs::Status::Ok, r.body); });
        router.get("/big", [](ehs::Request&) {
            return ehs::Response::text(ehs::Status::Ok, std::string(4U * 1024U * 1024U, 'x'));
        });
        options.bind_address = "127.0.0.1";
        options.port = 0;
        server = std::make_unique<ehs::Server>([this](ehs::Request& r) { return router.handle(r); }, options);
        server->listen();
        thread = std::thread([this] { server->run(); });
    }
    ~RunningServer() {
        server->stop();
        thread.join();
    }
    RunningServer(const RunningServer&) = delete;
    RunningServer& operator=(const RunningServer&) = delete;
    RunningServer(RunningServer&&) = delete;
    RunningServer& operator=(RunningServer&&) = delete;
    [[nodiscard]] std::uint16_t port() const { return server->port(); }
    void publish(const std::string& data, const std::string& id) {
        events.publish(ehs::SseEvent{data, "telemetry", id});
        server->notify();
    }
};

constexpr std::string_view kSubscribe = "GET /events HTTP/1.1\r\nHost: t\r\n\r\n";

template <typename Predicate>
bool eventually(Predicate predicate, std::chrono::milliseconds timeout = 3000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(5ms);
    }
    return true;
}

}  // namespace

TEST(server, keep_alive_multiple_requests) {
    const RunningServer rs;
    Client c(rs.port());
    REQUIRE(c.connected());
    for (int i = 0; i < 3; ++i) {
        c.send("GET /hello HTTP/1.1\r\nHost: t\r\n\r\n");
        const auto res = c.read_until("hi");
        CHECK(res.find("HTTP/1.1 200 OK") == 0);
        CHECK(res.find("Connection: keep-alive") != std::string::npos);
    }
    CHECK(rs.server->stats().connections_accepted.load() == 1U);
}

TEST(server, pipelined_and_chunked_upload) {
    const RunningServer rs;
    Client c(rs.port());
    REQUIRE(c.connected());
    c.send("POST /echo HTTP/1.1\r\nHost: t\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\n\r\n"
           "GET /hello HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n");
    const auto res = c.read_until("hi");
    CHECK(res.find("abc") != std::string::npos);
    CHECK(res.find("abc") < res.find("hi"));
    CHECK(c.wait_closed());
}

TEST(server, large_response_survives_slow_reader) {
    const RunningServer rs;
    Client c(rs.port());
    REQUIRE(c.connected());
    c.send("GET /big HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n");
    std::this_thread::sleep_for(100ms);
    std::size_t total = 0;
    for (int i = 0; i < 100 && !c.closed(); ++i) {
        total += c.read_until("\x01never\x02", 100ms).size();
    }
    CHECK(total > 4U * 1024U * 1024U);
}

TEST(server, half_close_still_gets_response) {
    const RunningServer rs;
    Client c(rs.port());
    REQUIRE(c.connected());
    c.send("GET /hello HTTP/1.1\r\nHost: t\r\n\r\n");
    c.shutdown_write();
    const auto res = c.read_until("hi");
    CHECK(res.find("200 OK") != std::string::npos);
    CHECK(c.wait_closed());
}

TEST(server, bearer_auth_over_socket) {
    const ehs::BearerAuth auth("device", {"token-one", "token-two"});
    const RunningServer rs({}, {}, auth.middleware());
    Client c(rs.port());
    REQUIRE(c.connected());

    c.send("GET /hello HTTP/1.1\r\nHost: t\r\n\r\n");
    const auto missing = c.read_until("}");
    CHECK_EQ(missing.find("HTTP/1.1 401 Unauthorized\r\n"), 0U);
    CHECK(missing.find("WWW-Authenticate: Bearer realm=\"device\"\r\n") != std::string::npos);

    c.send("GET /hello HTTP/1.1\r\nHost: t\r\nAuthorization: Bearer token-on\r\n\r\n");
    const auto wrong = c.read_until("}");
    CHECK_EQ(wrong.find("HTTP/1.1 401 Unauthorized\r\n"), 0U);
    CHECK(wrong.find("error=\"invalid_token\"") != std::string::npos);

    // The refused connection stays usable, and a token split across writes is still accepted.
    c.send("GET /hello HTTP/1.1\r\nHost: t\r\nAuthorization: Bearer token");
    std::this_thread::sleep_for(20ms);
    c.send("-two\r\n\r\n");
    const auto accepted = c.read_until("\r\n\r\nhi");
    CHECK_EQ(accepted.find("HTTP/1.1 200 OK\r\n"), 0U);
    CHECK(accepted.find("\r\n\r\nhi") != std::string::npos);
    CHECK_EQ(rs.server->stats().connections_accepted.load(), 1U);
}

TEST(server, request_timeout_sends_408) {
    ehs::ServerOptions options;
    options.request_timeout = 200ms;
    const RunningServer rs(options);
    Client c(rs.port());
    REQUIRE(c.connected());
    c.send("GET /hello HTTP/1.1\r\nHo");
    const auto res = c.read_until("408", 3000ms);
    CHECK(res.find("HTTP/1.1 408 Request Timeout") == 0);
    CHECK(c.wait_closed());
    CHECK(rs.server->stats().timeouts.load() >= 1U);
}

TEST(server, idle_keep_alive_timeout) {
    ehs::ServerOptions options;
    options.idle_timeout = 200ms;
    const RunningServer rs(options);
    Client c(rs.port());
    REQUIRE(c.connected());
    c.send("GET /hello HTTP/1.1\r\nHost: t\r\n\r\n");
    CHECK(c.read_until("hi").find("200") != std::string::npos);
    CHECK(c.wait_closed(3000ms));
}

TEST(server, connection_limit_returns_503) {
    ehs::ServerOptions options;
    options.max_connections = 1;
    const RunningServer rs(options);
    Client first(rs.port());
    REQUIRE(first.connected());
    first.send("GET /hello HTTP/1.1\r\nHost: t\r\n\r\n");
    CHECK(first.read_until("hi").find("200") != std::string::npos);
    Client second(rs.port());
    REQUIRE(second.connected());
    CHECK(second.read_until("\r\n\r\n").find("503") != std::string::npos);
    CHECK(rs.server->stats().connections_rejected.load() == 1U);
}

TEST(server, graceful_shutdown_closes_idle_connections) {
    auto rs = std::make_unique<RunningServer>();
    Client idle(rs->port());
    REQUIRE(idle.connected());
    idle.send("GET /hello HTTP/1.1\r\nHost: t\r\n\r\n");
    CHECK(idle.read_until("hi").find("200") != std::string::npos);
    const auto start = std::chrono::steady_clock::now();
    rs.reset();
    CHECK(std::chrono::steady_clock::now() - start < 1s);
    CHECK(idle.wait_closed(500ms));
}

TEST(server, sse_broadcast_reaches_all_subscribers) {
    RunningServer rs;
    Client a(rs.port());
    Client b(rs.port());
    REQUIRE(a.connected() && b.connected());
    a.send(kSubscribe);
    b.send(kSubscribe);
    const auto head = a.read_until("\r\n\r\n");
    CHECK(head.find("HTTP/1.1 200 OK") == 0);
    CHECK(head.find("Content-Type: text/event-stream\r\n") != std::string::npos);
    CHECK(b.read_until("\r\n\r\n").find("200 OK") != std::string::npos);
    CHECK_EQ(rs.events.subscriber_count(), 2U);
    for (const std::string id : {"1", "2"}) {
        rs.publish("temp\n4" + id, id);
        const auto frame = "event: telemetry\nid: " + id + "\ndata: temp\ndata: 4" + id + "\n\n";
        CHECK(a.read_until(frame).find(frame) != std::string::npos);
        CHECK(b.read_until(frame).find(frame) != std::string::npos);
    }
}

TEST(server, sse_disconnect_frees_subscription_and_connection_slot) {
    ehs::ServerOptions options;
    options.max_connections = 1;
    RunningServer rs(options);
    {
        Client subscriber(rs.port());
        REQUIRE(subscriber.connected());
        subscriber.send(kSubscribe);
        CHECK(subscriber.read_until("\r\n\r\n").find("200 OK") != std::string::npos);
        CHECK_EQ(rs.events.subscriber_count(), 1U);
        Client refused(rs.port());
        CHECK(refused.read_until("\r\n\r\n").find("503") != std::string::npos);
    }
    // Nothing is published: the hang-up alone must release everything.
    CHECK(eventually([&] { return rs.events.subscriber_count() == 0U; }));
    CHECK(eventually([&] { return rs.server->stats().connections_active.load() == 0U; }));
    Client next(rs.port());
    next.send("GET /hello HTTP/1.1\r\nHost: t\r\n\r\n");
    CHECK(next.read_until("hi").find("200 OK") != std::string::npos);
}

TEST(server, sse_quiet_stream_outlives_timeouts) {
    ehs::ServerOptions options;
    options.idle_timeout = 100ms;
    options.write_timeout = 100ms;
    ehs::SseOptions sse;
    sse.heartbeat = 0ms;
    RunningServer rs(options, sse);
    Client c(rs.port());
    REQUIRE(c.connected());
    c.send(kSubscribe);
    CHECK(c.read_until("\r\n\r\n").find("200 OK") != std::string::npos);
    CHECK(!c.wait_closed(600ms));
    rs.publish("still here", "1");
    CHECK(c.read_until("still here").find("still here") != std::string::npos);
    CHECK_EQ(rs.server->stats().timeouts.load(), 0U);
}

TEST(server, sse_heartbeat_comment) {
    ehs::SseOptions sse;
    sse.heartbeat = 50ms;
    const RunningServer rs({}, sse);
    Client c(rs.port());
    REQUIRE(c.connected());
    c.send(kSubscribe);
    CHECK(c.read_until("3\r\n:\n\n\r\n").find("3\r\n:\n\n\r\n") != std::string::npos);
}

TEST(server, sse_slow_client_is_dropped_without_affecting_others) {
    ehs::ServerOptions options;
    options.write_timeout = 1000ms;
    RunningServer rs(options);
    Client slow(rs.port());
    Client healthy(rs.port());
    REQUIRE(slow.connected() && healthy.connected());
    slow.send(kSubscribe);
    healthy.send(kSubscribe);
    CHECK(healthy.read_until("\r\n\r\n").find("200 OK") != std::string::npos);
    REQUIRE(eventually([&] { return rs.events.subscriber_count() == 2U; }));
    // `slow` never reads: the kernel buffers fill first, then the session, then the queue.
    const std::string payload(32U * 1024U, 'x');
    bool delivered = true;
    for (int i = 0; i < 4000 && delivered && rs.events.dropped_subscribers() == 0U; ++i) {
        const auto tail = "end-" + std::to_string(i);
        rs.publish(payload + tail, std::to_string(i));
        delivered = healthy.read_until(tail + "\n\n").find(tail) != std::string::npos;
    }
    CHECK(delivered);
    CHECK_EQ(rs.events.dropped_subscribers(), 1U);
    CHECK_EQ(rs.events.subscriber_count(), 1U);
    CHECK(eventually([&] { return rs.server->stats().connections_active.load() == 1U; }));
    rs.publish("after", "last");
    CHECK(healthy.read_until("data: after\n\n").find("data: after") != std::string::npos);
}

TEST(server, sse_stream_ends_on_graceful_shutdown) {
    auto rs = std::make_unique<RunningServer>();
    Client c(rs->port());
    REQUIRE(c.connected());
    c.send(kSubscribe);
    CHECK(c.read_until("\r\n\r\n").find("200 OK") != std::string::npos);
    const auto start = std::chrono::steady_clock::now();
    rs.reset();
    CHECK(std::chrono::steady_clock::now() - start < 1s);
    CHECK_EQ(c.read_until("0\r\n\r\n"), "0\r\n\r\n");
    CHECK(c.wait_closed(500ms));
}

TEST(server, invalid_bind_address_throws) {
    ehs::ServerOptions options;
    options.bind_address = "not-an-ip";
    ehs::Server server([](ehs::Request&) { return ehs::Response{}; }, options);
    bool threw = false;
    try {
        server.listen();
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);
}

TEST(server, ipv6_loopback) {
    ehs::ServerOptions options;
    options.bind_address = "::1";
    options.port = 0;
    ehs::Server server([](ehs::Request&) { return ehs::Response{}; }, options);
    try {
        server.listen();
        CHECK(server.port() != 0);
    } catch (const std::system_error&) {
        // IPv6 may be disabled in some containers; binding failure is acceptable there.
    }
}
