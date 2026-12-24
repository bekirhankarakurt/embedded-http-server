/// @file auth.hpp
/// @brief HTTP Basic (RFC 7617) and Bearer token (RFC 6750) authentication, Base64 helpers.
#pragma once

#include "ehs/http.hpp"
#include "ehs/router.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ehs {

/// Standard Base64 encoding with padding.
[[nodiscard]] std::string base64_encode(std::string_view input);
/// Strict Base64 decoding; rejects bad characters and padding.
[[nodiscard]] std::optional<std::string> base64_decode(std::string_view input);
/// Compares two strings in time that depends only on their lengths.
[[nodiscard]] bool constant_time_equals(std::string_view lhs, std::string_view rhs) noexcept;

/// User name and password extracted from an Authorization header.
struct Credentials {
    std::string user;
    std::string password;
};

/// Parses "Basic <base64(user:password)>".
[[nodiscard]] std::optional<Credentials> parse_basic_auth(std::string_view header_value);

/// Single-user Basic authentication guard.
class BasicAuth {
public:
    BasicAuth(std::string realm, std::string user, std::string password);

    /// True when @p request carries the configured credentials.
    [[nodiscard]] bool authorized(const Request& request) const;
    /// 401 response with a WWW-Authenticate challenge.
    [[nodiscard]] Response challenge() const;
    /// Middleware that protects every path except those starting with one of @p public_prefixes.
    [[nodiscard]] Middleware middleware(std::vector<std::string> public_prefixes = {}) const;

private:
    std::string realm_;
    std::string user_;
    std::string password_;
};

/// Extracts the token from "Bearer <token>". Returns std::nullopt for other schemes and for
/// tokens outside the RFC 6750 b64token alphabet. The view points into @p header_value.
[[nodiscard]] std::optional<std::string_view> parse_bearer_auth(std::string_view header_value) noexcept;

/// Parses a token list with one token per line. Blank lines, lines starting with '#' and
/// surrounding whitespace are ignored. Throws std::invalid_argument naming the line number,
/// never its content, when a token is malformed.
[[nodiscard]] std::vector<std::string> parse_token_list(std::string_view text);

/// Bearer token guard accepting any token from a fixed set, so each client can have its own.
class BearerAuth {
public:
    /// Throws std::invalid_argument when @p tokens is empty or contains a malformed token.
    BearerAuth(std::string realm, std::vector<std::string> tokens);

    /// True when @p request carries exactly one Authorization header with a configured token.
    /// Every configured token is compared, so timing does not reveal which one matched.
    [[nodiscard]] bool authorized(const Request& request) const;
    /// 401 response with a WWW-Authenticate challenge. Carries error="invalid_token" when
    /// @p request presented a bearer token.
    [[nodiscard]] Response challenge(const Request& request) const;
    /// Middleware that protects every path except those starting with one of @p public_prefixes.
    /// The guard must outlive the returned middleware.
    [[nodiscard]] Middleware middleware(std::vector<std::string> public_prefixes = {}) const;

private:
    std::string realm_;
    std::vector<std::string> tokens_;
};

/// Combines guards so that a request passes when at least one of them lets it through. Otherwise
/// the first guard's response is returned with the WWW-Authenticate challenges of all guards.
/// Throws std::invalid_argument when @p guards is empty or contains an empty function.
[[nodiscard]] Middleware require_any(std::vector<Middleware> guards);

}  // namespace ehs
