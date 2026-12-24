# Changelog

All notable changes to this project are documented in this file.
The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and the project
adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Added

- Server-Sent Events: `SseChannel` broadcasts events to subscribed connections with a bounded
  queue per client, slow-client eviction and heartbeats; `format_sse()` does the framing.
- `Response::live` for long-lived streamed bodies that are exempt from the idle timeout, and
  `Server::notify()` to wake the event loop from any thread.
- Bearer token authentication: `BearerAuth` accepts any token from a fixed set,
  `parse_token_list()` reads one token per line, and `require_any()` combines guards so that
  Basic and Bearer clients can share the same routes.
- `ehs-panel --token-file FILE` to accept bearer tokens, alone or together with `--auth`.
- libFuzzer target for the request parser and session (`EHS_BUILD_FUZZERS`, off by default) with a
  seed corpus, and a 60-second CI job that uploads any crashing input.

### Fixed

- Pipelined requests that were already received are all answered when the client half-closes while
  output is pending. Previously only the next one was answered and the rest were dropped, which
  also affected `ehs-panel --replay`.
- `Expect: 100-continue` in an HTTP/1.0 request no longer triggers an interim response.

## [1.0.0] - 2026-11-04

### Added

- Single-threaded epoll HTTP/1.1 server with keep-alive, pipelining, `Expect: 100-continue`,
  per-connection request limits and request/idle/write timeouts.
- Incremental request parser with hard limits (request line, header bytes, header count, body)
  and request-smuggling defences (conflicting `Content-Length`, `Content-Length` +
  `Transfer-Encoding`, obsolete line folding).
- Chunked transfer encoding for request bodies and streamed responses, with back-pressure.
- Router with `:param` segments, `*` wildcards, middleware, automatic 404/405/`OPTIONS`/`HEAD`.
- Strict RFC 8259 JSON value type with parser, serializer and nesting limit.
- Streaming static file handler with path-traversal and symlink-escape protection and ETags.
- HTTP Basic authentication with constant-time credential comparison.
- Graceful shutdown that drains in-flight responses (async-signal-safe `Server::stop()`).
- `ehs-panel` device configuration panel (web UI + REST API) with simulated, procfs/sysfs and
  replay backends; `ehs-hello` minimal example.
- Unit, fuzz-style and socket integration tests; wrk benchmark suite.
- CI for GCC, Clang, ASan/UBSan, clang-tidy, cppcheck, coverage and CodeQL; release packages
  for linux-x86_64 and linux-aarch64.

[Unreleased]: https://github.com/bekirhankarakurt/embedded-http-server/compare/v1.0.0...HEAD
[1.0.0]: https://github.com/bekirhankarakurt/embedded-http-server/releases/tag/v1.0.0
