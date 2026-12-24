// libFuzzer target for RequestParser and Session.
//
// The input is a raw inbound byte stream. It is processed whole and again in fragments, and
// every run must report the same requests, errors and responses: TCP may split a stream
// anywhere. Fragment sizes derive from a hash of the input, so a crash file reproduces alone.
#include "ehs/parser.hpp"
#include "ehs/session.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// Unlike assert(), stays active in release builds.
#define FUZZ_CHECK(expr)                                                                   \
    do {                                                                                   \
        if (!(expr)) {                                                                     \
            std::fprintf(stderr, "%s:%d: FUZZ_CHECK(%s) failed\n", __FILE__, __LINE__, #expr); \
            std::abort();                                                                  \
        }                                                                                  \
    } while (false)

namespace {

using Rng = std::minstd_rand;

constexpr std::string_view kContinue = "HTTP/1.1 100 Continue\r\n\r\n";

// Small limits keep every limit reachable with short inputs.
ehs::Limits small_limits() {
    ehs::Limits limits;
    limits.max_request_line = 128;
    limits.max_header_bytes = 256;
    limits.max_headers = 8;
    limits.max_body = 256;
    return limits;
}

ehs::SessionOptions session_options() {
    ehs::SessionOptions options;
    options.limits = small_limits();
    options.max_requests_per_connection = 16;
    options.output_high_water = 256;  // A few responses are enough to trigger back-pressure.
    options.send_date = false;
    return options;
}

std::uint32_t hash(std::string_view data) {
    std::uint32_t h = 2166136261U;
    for (const char c : data) {
        h = (h ^ static_cast<unsigned char>(c)) * 16777619U;
    }
    return h;
}

// Cuts @p data into random fragments of at most @p max_fragment bytes.
std::vector<std::string_view> split(std::string_view data, Rng& rng, std::size_t max_fragment) {
    std::vector<std::string_view> fragments;
    while (!data.empty()) {
        const auto size = std::min<std::size_t>(1 + rng() % max_fragment, data.size());
        fragments.push_back(data.substr(0, size));
        data.remove_prefix(size);
    }
    return fragments;
}

void append_field(std::string& out, std::string_view value) {
    out += std::to_string(value.size());
    out += ':';
    out += value;
}

// Unambiguous text form of everything a handler can see.
std::string describe(const ehs::Request& request) {
    std::string out{ehs::to_string(request.method)};
    out += std::to_string(request.version_minor);
    append_field(out, request.target);
    append_field(out, request.path);
    append_field(out, request.query);
    for (const auto& header : request.headers) {
        append_field(out, header.name);
        append_field(out, header.value);
    }
    append_field(out, request.body);
    return out;
}

struct ParserResult {
    std::vector<std::string> requests;
    bool failed{false};
    ehs::Status error{ehs::Status::Ok};
    std::string detail;
    bool in_progress{false};
    bool headers_complete{false};
    bool expects_continue{false};
};

ParserResult run_parser(const std::vector<std::string_view>& fragments) {
    const auto limits = small_limits();
    ehs::RequestParser parser(limits);
    ParserResult result;
    for (auto fragment : fragments) {
        while (!fragment.empty() && !parser.failed()) {
            const auto used = parser.feed(fragment);
            FUZZ_CHECK(used <= fragment.size());
            FUZZ_CHECK(!(parser.complete() && parser.failed()));
            fragment.remove_prefix(used);
            if (parser.complete()) {
                const auto request = parser.take();
                FUZZ_CHECK(!request.target.empty());
                FUZZ_CHECK(request.body.size() <= limits.max_body);
                FUZZ_CHECK(request.headers.size() <= limits.max_headers);
                static_cast<void>(request.query_param("a"));
                result.requests.push_back(describe(request));
            } else if (!parser.failed()) {
                FUZZ_CHECK(fragment.empty());
            }
        }
    }
    result.failed = parser.failed();
    if (result.failed) {
        // in_progress() is not compared here: an oversized line is refused before any of it is
        // consumed when it arrives whole, but only after its first bytes when it is split.
        result.error = parser.error();
        result.detail = std::string(parser.error_detail());
    } else {
        result.in_progress = parser.in_progress();
        result.headers_complete = parser.headers_complete();
        result.expects_continue = parser.expects_continue();
    }
    return result;
}

void check_same(const ParserResult& a, const ParserResult& b) {
    FUZZ_CHECK(a.requests == b.requests);
    FUZZ_CHECK(a.failed == b.failed);
    FUZZ_CHECK(a.error == b.error);
    FUZZ_CHECK(a.detail == b.detail);
    FUZZ_CHECK(a.in_progress == b.in_progress);
    FUZZ_CHECK(a.headers_complete == b.headers_complete);
    FUZZ_CHECK(a.expects_continue == b.expects_continue);
}

ehs::Response respond(const ehs::Request& request) {
    const auto starts_with = [&](std::string_view prefix) {
        return request.path.compare(0, prefix.size(), prefix) == 0;
    };
    if (starts_with("/throw")) {
        throw std::runtime_error("handler failure");
    }
    if (starts_with("/big")) {
        return ehs::Response::text(ehs::Status::Ok, std::string(600, 'b'));
    }
    if (starts_with("/stream")) {
        return ehs::Response::stream(
            [left = 4]() mutable -> std::optional<std::string> {
                if (left == 0) {
                    return std::nullopt;
                }
                --left;
                return std::string(100, 's');
            },
            "text/plain");
    }
    return ehs::Response::text(ehs::Status::Ok, "ok");
}

struct SessionResult {
    std::vector<std::string> requests;
    std::string output;
};

// Writes everything out the way Server::flush() does.
void drain(ehs::Session& session, std::string& out) {
    while (true) {
        auto pending = session.output();
        if (pending.empty()) {
            session.pump();
            pending = session.output();
            if (pending.empty()) {
                return;
            }
        }
        out += pending;
        session.consume(pending.size());
    }
}

// Writes a random part of the pending output, like a full socket buffer would.
void drain_some(ehs::Session& session, std::string& out, Rng& rng) {
    const auto pending = session.output();
    const auto count = static_cast<std::size_t>(rng() % (pending.size() + 1));
    out += pending.substr(0, count);
    session.consume(count);
}

void replace_all(std::string& text, std::string_view from, std::string_view to) {
    for (auto pos = text.find(from); pos != std::string::npos; pos = text.find(from, pos + to.size())) {
        text.replace(pos, from.size(), to);
    }
}

// With @p slow_reader set, output is written in random pieces between fragments. With
// @p early_eof set, the peer half-closes before any response has been written.
SessionResult run_session(const std::vector<std::string_view>& fragments, Rng* slow_reader, bool early_eof) {
    SessionResult result;
    const auto options = session_options();
    const ehs::Handler handler = [&result](ehs::Request& request) {
        result.requests.push_back(describe(request));
        return respond(request);
    };
    ehs::Session session(handler, options);
    for (const auto fragment : fragments) {
        session.receive(fragment);
        if (slow_reader != nullptr) {
            drain_some(session, result.output, *slow_reader);
        }
    }
    if (!early_eof) {
        drain(session, result.output);
    }
    session.receive_eof();
    drain(session, result.output);
    FUZZ_CHECK(session.done());
    FUZZ_CHECK(session.requests_handled() == result.requests.size());
    // The interim response is legitimately skipped when the body arrives with the headers.
    // No handler above echoes input, so this cannot hide response content.
    replace_all(result.output, kContinue, "");
    return result;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::string input(data, data + size);
    const std::string_view text{input};
    Rng rng(hash(text));

    const std::vector<std::string_view> whole{text};
    const auto random = split(text, rng, 32);
    const auto bytes = split(text, rng, 1);

    const auto parsed = run_parser(whole);
    check_same(parsed, run_parser(random));
    check_same(parsed, run_parser(bytes));

    auto served = run_session(whole, nullptr, false);
    // The session stops at "Connection: close" or its request limit; until then it must hand
    // over exactly what the parser produced.
    FUZZ_CHECK(served.requests.size() <= parsed.requests.size());
    FUZZ_CHECK(std::equal(served.requests.begin(), served.requests.end(), parsed.requests.begin()));

    const auto fragmented = run_session(random, &rng, false);
    FUZZ_CHECK(served.requests == fragmented.requests);
    FUZZ_CHECK(served.output == fragmented.output);
    const auto trickled = run_session(bytes, nullptr, false);
    FUZZ_CHECK(served.requests == trickled.requests);
    FUZZ_CHECK(served.output == trickled.output);

    // A half-close may turn the last "keep-alive" into "close" but must not lose requests.
    auto half_closed = run_session(whole, nullptr, true);
    FUZZ_CHECK(served.requests == half_closed.requests);
    replace_all(served.output, "Connection: keep-alive", "Connection: close");
    replace_all(half_closed.output, "Connection: keep-alive", "Connection: close");
    FUZZ_CHECK(served.output == half_closed.output);
    return 0;
}
