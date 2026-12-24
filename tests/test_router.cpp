#include "test.hpp"

#include "ehs/auth.hpp"
#include "ehs/router.hpp"

#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using ehs::Method;
using ehs::Request;
using ehs::Response;
using ehs::Router;
using ehs::Status;

namespace {

Request make(Method method, std::string target) {
    Request r;
    r.method = method;
    r.target = std::move(target);
    r.path = r.target.substr(0, r.target.find('?'));
    return r;
}

Response ok(std::string body) { return Response::text(Status::Ok, std::move(body)); }

Request with_auth(std::string value) {
    auto r = make(Method::Get, "/private");
    r.headers.add("Authorization", std::move(value));
    return r;
}

template <typename F>
std::string invalid_argument_message(F&& f) {
    try {
        std::forward<F>(f)();
    } catch (const std::invalid_argument& e) {
        return e.what();
    }
    return {};
}

}  // namespace

TEST(router, literal_param_wildcard_precedence) {
    Router router;
    router.get("/*", [](Request& r) { return ok("static:" + std::string(r.param("*"))); });
    router.get("/users/:id", [](Request& r) { return ok("user:" + std::string(r.param("id"))); });
    router.get("/users/me", [](Request&) { return ok("me"); });
    router.get("/", [](Request&) { return ok("root"); });

    auto a = make(Method::Get, "/users/me");
    CHECK_EQ(router.handle(a).body, "me");
    auto b = make(Method::Get, "/users/42?x=1");
    CHECK_EQ(router.handle(b).body, "user:42");
    auto c = make(Method::Get, "/css/site.css");
    CHECK_EQ(router.handle(c).body, "static:css/site.css");
    auto d = make(Method::Get, "/");
    CHECK_EQ(router.handle(d).body, "root");
    auto e = make(Method::Get, "/users/");
    CHECK_EQ(router.handle(e).body, "static:users/");
}

TEST(router, params_are_decoded_per_segment) {
    Router router;
    router.get("/files/:name", [](Request& r) { return ok(std::string(r.param("name"))); });
    auto r = make(Method::Get, "/files/a%2Fb%20c");
    CHECK_EQ(router.handle(r).body, "a/b c");
    auto bad = make(Method::Get, "/files/%G0");
    CHECK_EQ(ehs::code(router.handle(bad).status), 400);
}

TEST(router, not_found_and_method_not_allowed) {
    Router router;
    router.get("/x", [](Request&) { return ok("x"); });
    router.post("/x", [](Request&) { return ok("posted"); });

    auto missing = make(Method::Get, "/y");
    CHECK_EQ(ehs::code(router.handle(missing).status), 404);

    auto wrong = make(Method::Delete, "/x");
    const auto res = router.handle(wrong);
    CHECK_EQ(ehs::code(res.status), 405);
    CHECK_EQ(res.headers.get("Allow").value_or(""), "GET, POST, HEAD, OPTIONS");

    auto options = make(Method::Options, "/x");
    CHECK_EQ(ehs::code(router.handle(options).status), 204);

    auto head = make(Method::Head, "/x");
    CHECK_EQ(router.handle(head).body, "x");
}

TEST(router, middleware_short_circuits) {
    Router router;
    int calls = 0;
    router.use([&calls](Request& r) -> std::optional<Response> {
        ++calls;
        if (r.path == "/blocked") {
            return Response::error(Status::Forbidden);
        }
        return std::nullopt;
    });
    router.get("/*", [](Request&) { return ok("pass"); });
    auto blocked = make(Method::Get, "/blocked");
    CHECK_EQ(ehs::code(router.handle(blocked).status), 403);
    auto open = make(Method::Get, "/open");
    CHECK_EQ(router.handle(open).body, "pass");
    CHECK_EQ(calls, 2);
}

TEST(router, invalid_patterns_throw) {
    Router router;
    const auto h = [](Request&) { return ok(""); };
    bool threw = false;
    try {
        router.get("nope", h);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);
    threw = false;
    try {
        router.get("/a/*/b", h);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);
    threw = false;
    try {
        router.get("/a/:", h);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);
}

TEST(auth, base64_roundtrip) {
    CHECK_EQ(ehs::base64_encode(""), "");
    CHECK_EQ(ehs::base64_encode("f"), "Zg==");
    CHECK_EQ(ehs::base64_encode("fo"), "Zm8=");
    CHECK_EQ(ehs::base64_encode("foo"), "Zm9v");
    CHECK_EQ(ehs::base64_encode("foobar"), "Zm9vYmFy");
    CHECK_EQ(ehs::base64_decode("Zm9vYmE=").value_or("?"), "fooba");
    CHECK_EQ(ehs::base64_decode("Zg==").value_or("?"), "f");
    CHECK(!ehs::base64_decode("Zg=").has_value());
    CHECK(!ehs::base64_decode("Z===").has_value());
    CHECK(!ehs::base64_decode("Zg=a").has_value());
    CHECK(!ehs::base64_decode("Zm9v!A==").has_value());
}

TEST(auth, basic_header_parsing) {
    const auto c = ehs::parse_basic_auth("Basic " + ehs::base64_encode("admin:pa:ss"));
    REQUIRE(c.has_value());
    CHECK_EQ(c->user, "admin");
    CHECK_EQ(c->password, "pa:ss");
    CHECK(!ehs::parse_basic_auth("Bearer abc").has_value());
    CHECK(!ehs::parse_basic_auth("Basic " + ehs::base64_encode("nocolon")).has_value());
    CHECK(ehs::constant_time_equals("abc", "abc"));
    CHECK(!ehs::constant_time_equals("abc", "abd"));
    CHECK(!ehs::constant_time_equals("abc", "ab"));
}

TEST(auth, middleware_protects_routes) {
    const ehs::BasicAuth auth("dev", "admin", "secret");
    Router router;
    router.use(auth.middleware({"/public"}));
    router.get("/*", [](Request&) { return ok("in"); });

    auto anon = make(Method::Get, "/private");
    const auto denied = router.handle(anon);
    CHECK_EQ(ehs::code(denied.status), 401);
    CHECK(denied.headers.get("WWW-Authenticate").value_or("").find("realm=\"dev\"") != std::string::npos);

    auto wrong = make(Method::Get, "/private");
    wrong.headers.add("Authorization", "Basic " + ehs::base64_encode("admin:nope"));
    CHECK_EQ(ehs::code(router.handle(wrong).status), 401);

    auto good = make(Method::Get, "/private");
    good.headers.add("Authorization", "basic " + ehs::base64_encode("admin:secret"));
    CHECK_EQ(router.handle(good).body, "in");

    auto open = make(Method::Get, "/public/x");
    CHECK_EQ(router.handle(open).body, "in");
}

TEST(auth, bearer_header_parsing) {
    CHECK_EQ(ehs::parse_bearer_auth("Bearer aZ09-._~+/==").value_or("?"), "aZ09-._~+/==");
    CHECK_EQ(ehs::parse_bearer_auth("bEARER   abc").value_or("?"), "abc");
    for (const std::string_view bad : {"", "Bearer", "Bearer ", "Bearer    ", "Bearerabc", "Bearer\tabc", "Basic abc",
                                       "Bearer ==", "Bearer a=b", "Bearer a b", "Bearer abc ", "Bearer a,b",
                                       "Bearer \"abc\"", "Bearer t\xC3\xB6ken"}) {
        CHECK(!ehs::parse_bearer_auth(bad).has_value());
    }
    CHECK(!ehs::parse_bearer_auth(std::string_view("Bearer a\0b", 10)).has_value());
}

TEST(auth, token_list_parsing) {
    const auto tokens = ehs::parse_token_list("# provisioning\r\nalpha\r\n\n  \t\n  beta==\t\n#gamma\ndelta");
    REQUIRE(tokens.size() == 3);
    CHECK_EQ(tokens[0], "alpha");
    CHECK_EQ(tokens[1], "beta==");
    CHECK_EQ(tokens[2], "delta");
    CHECK(ehs::parse_token_list("").empty());
    CHECK(ehs::parse_token_list("\n# only a comment\n").empty());

    const auto message = invalid_argument_message([] {
        static_cast<void>(ehs::parse_token_list("good\n\nsecret value\n"));
    });
    CHECK(message.find("line 3") != std::string::npos);
    CHECK(message.find("secret") == std::string::npos);
}

TEST(auth, bearer_rejects_bad_configuration) {
    const auto construct = [](std::vector<std::string> tokens) {
        return invalid_argument_message([&tokens] { const ehs::BearerAuth auth("dev", std::move(tokens)); });
    };
    CHECK(!construct({}).empty());
    CHECK(!construct({""}).empty());
    CHECK(!construct({"good", "not good"}).empty());
    CHECK(construct({"good"}).empty());
}

TEST(auth, bearer_middleware_protects_routes) {
    const ehs::BearerAuth auth("dev", {"first-token", "second-token"});
    Router router;
    router.use(auth.middleware({"/public"}));
    router.get("/*", [](Request&) { return ok("in"); });

    auto anon = make(Method::Get, "/private");
    const auto denied = router.handle(anon);
    CHECK_EQ(ehs::code(denied.status), 401);
    CHECK_EQ(denied.headers.get("WWW-Authenticate").value_or(""), "Bearer realm=\"dev\"");

    for (const char* value : {"Bearer first-token", "bearer second-token"}) {
        auto good = with_auth(value);
        CHECK_EQ(router.handle(good).body, "in");
    }
    for (const char* value : {"Bearer first-toke", "Bearer first-token2", "Bearer third-token", "Bearer FIRST-TOKEN"}) {
        auto wrong = with_auth(value);
        const auto response = router.handle(wrong);
        CHECK_EQ(ehs::code(response.status), 401);
        CHECK_EQ(response.headers.get("WWW-Authenticate").value_or(""),
                 "Bearer realm=\"dev\", error=\"invalid_token\"");
    }

    auto open = make(Method::Get, "/public/x");
    CHECK_EQ(router.handle(open).body, "in");
}

TEST(auth, bearer_rejects_repeated_authorization) {
    const ehs::BearerAuth auth("dev", {"token"});
    auto request = with_auth("Bearer token");
    CHECK(auth.authorized(request));
    request.headers.add("authorization", "Bearer token");
    CHECK(!auth.authorized(request));
}

TEST(auth, require_any_accepts_either_scheme) {
    const ehs::BasicAuth basic("dev", "admin", "secret");
    const ehs::BearerAuth bearer("dev", {"token"});
    Router router;
    router.use(ehs::require_any({basic.middleware(), bearer.middleware()}));
    router.get("/*", [](Request&) { return ok("in"); });

    auto by_password = with_auth("Basic " + ehs::base64_encode("admin:secret"));
    CHECK_EQ(router.handle(by_password).body, "in");
    auto by_token = with_auth("Bearer token");
    CHECK_EQ(router.handle(by_token).body, "in");

    auto anon = make(Method::Get, "/private");
    const auto denied = router.handle(anon);
    CHECK_EQ(ehs::code(denied.status), 401);
    std::vector<std::string> challenges;
    for (const auto& header : denied.headers) {
        if (header.name == "WWW-Authenticate") {
            challenges.push_back(header.value);
        }
    }
    REQUIRE(challenges.size() == 2);
    CHECK_EQ(challenges[0], "Basic realm=\"dev\", charset=\"UTF-8\"");
    CHECK_EQ(challenges[1], "Bearer realm=\"dev\"");
}

TEST(auth, require_any_rejects_missing_guards) {
    CHECK(!invalid_argument_message([] { static_cast<void>(ehs::require_any({})); }).empty());
    CHECK(!invalid_argument_message([] {
        static_cast<void>(ehs::require_any(std::vector<ehs::Middleware>(1)));
    }).empty());
}
