# HTTP/1.1 Server in C++23

A from-scratch, event-driven HTTP/1.1 server written in C++23 on top of raw POSIX
sockets. No HTTP frameworks, no Boost.Asio — just `socket`/`bind`/`listen`,
`epoll`, a fixed worker pool, and a small hand-written request parser.

Built for the [CodeCrafters "Build Your Own HTTP Server" challenge](https://app.codecrafters.io/courses/http-server/overview),
where each stage adds a real protocol feature (routing, headers, request bodies,
concurrency) that is verified against the reference implementation.

---

## Table of Contents

- [Overview](#overview)
- [Features](#features)
- [Architecture](#architecture)
- [Request Lifecycle](#request-lifecycle)
- [Project Layout](#project-layout)
- [Getting Started](#getting-started)
- [HTTP API](#http-api)
- [Configuration](#configuration)
- [Testing](#testing)
- [Design Decisions](#design-decisions)
- [Limitations](#limitations)
- [Roadmap](#roadmap)
- [Tech Stack](#tech-stack)
- [License](#license)

---

## Overview

The server listens on `0.0.0.0:4221` and handles concurrent HTTP/1.1 requests
using a **reactor + worker pool** model:

- A single **reactor thread** owns an `epoll` instance and all socket I/O.
- Complete requests are handed off to a **fixed pool of 8 worker threads** that
  parse, route, and write responses.
- A **bounded queue** applies backpressure: bursts above 10,000 pending requests
  receive `503 Service Unavailable` instead of exhausting memory.
- Shutdown is **graceful and signal-safe**: `SIGINT`/`SIGTERM` only flip an atomic
  flag, and the reactor drains and joins workers on the way out.

The goal of the project is deliberately *not* to replace production servers, but
to implement the protocol and the concurrency plumbing by hand and understand
every byte on the wire.

## Features

- **Raw TCP server** — `AF_INET`/`SOCK_STREAM`, `SO_REUSEADDR`, non-blocking
  `accept4` with `SOCK_NONBLOCK | SOCK_CLOEXEC`.
- **Event-driven I/O** — level-triggered `epoll` reactor, `MAX_EVENTS = 64`,
  per-connection receive buffers, and a 500 ms tick so shutdown is observed
  promptly.
- **HTTP/1.1 request parsing** — request line (`METHOD PATH VERSION`), headers
  (`Key: Value`), and `Content-Length`-framed bodies.
- **Routing** — exact matches (`/`, `/user-agent`) and wildcard prefix routes
  (`/echo/*`), where the suffix is exposed to the handler as the request body.
- **Responses** — `200 OK`, `404 Not Found`, and `503 Service Unavailable`,
  always with `Content-Length` and `Connection: close`.
- **Concurrency** — fixed thread pool (`THREAD_POOL_SIZE = 8`) fed by a
  mutex + condition-variable queue.
- **Backpressure** — bounded queue (`MAX_QUEUE_SIZE = 10_000`) with
  `try_enqueue`; overflow yields `503` + `Retry-After: 1`, with a high-water
  warning at 8,000.
- **Robustness** — `EAGAIN`/`EWOULDBLOCK`/`EINTR` handling, a 64 KiB header-size
  guard against slowloris-style memory abuse, `SIGPIPE` ignored, and graceful
  shutdown that closes idle sockets and joins workers.
- **RAII everywhere** — move-only `Socket` wrapper closes descriptors
  automatically; no leaks on error paths.

## Architecture

```
                          EPOLLIN / EPOLLRDHUP
   ┌──────────┐          ┌──────────────────────┐
   │ Clients  │─────────▶│   TcpServer (reactor)│
   │  TCP     │◀─────────│   epoll_wait loop    │
   └──────────┘  send()  └──────────┬───────────┘
                                     │
                     read into conn_buffers_[fd]
                     until request complete
                                     │
                          try_enqueue (bounded 10k)
                                     ▼
                          ┌────────────────────┐
                          │    ThreadPool       │
                          │  8 worker threads   │
                          └─────────┬──────────┘
                                    │ route(request)
                                    ▼
                          ┌────────────────────┐
                          │      Router         │
                          │  exact + wildcard   │
                          └─────────┬──────────┘
                                    │ handler(req)
                                    ▼
                          ┌────────────────────┐
                          │    HttpResponse     │──send()──▶ client socket
                          └────────────────────┘
```

### Components

| Component | Files | Responsibility |
|-----------|-------|----------------|
| `TcpServer` | `src/server.{hpp,cpp}` | Owns the listening socket, `epoll` loop, connection buffers, request reassembly, dispatch, and shutdown. |
| `EventLoop` | `src/event_loop.{hpp,cpp}` | Thin RAII wrapper over `epoll_create1`, `epoll_ctl`, `epoll_wait`. |
| `ThreadPool` | `src/thread_pool.{hpp,cpp}` | Fixed workers, bounded task queue, `try_enqueue`, graceful drain on shutdown. |
| `Router` | `src/router.{hpp,cpp}` | `add_route(method, path, handler)`; `*`-suffixed paths act as prefix routes and copy the matched suffix into `req.body`. |
| `HttpRequest` | `src/request.{hpp,cpp}` | `{ method, path, headers, body }` plus `get_header_value()`. |
| `HttpResponse` | `src/response.{hpp,cpp}` | Factories `ok`, `not_found`, `service_unavailable`; blocking full-write `send()` loop. |
| `Socket` | `src/socket.{hpp,cpp}` | Move-only RAII file descriptor, `send`/`recv`, `set_nonblocking`, `release`, `shutdown_write`. |
| `constants` | `src/constants.hpp` | Port, backlog, pool/queue sizes, buffer sizes, HTTP status lines and route strings. |
| `main` | `src/main.cpp` | Wires signal handlers and registers routes. |

## Request Lifecycle

1. **Accept.** The listening socket is registered `EPOLLIN`. On a readiness event,
   the reactor drains all pending connections via non-blocking `accept4`, adding
   each client fd with `EPOLLIN | EPOLLRDHUP | EPOLLERR | EPOLLHUP`.
2. **Buffer.** On `EPOLLIN`, the reactor drains `recv()` into `conn_buffers_[fd]`
   until `EAGAIN`.
3. **Reassemble.** `is_request_complete()` looks for the header terminator
   (`\r\n\r\n`) and a `Content-Length` value, and only proceeds once the body
   bytes are fully buffered. Incomplete requests stay buffered for the next event;
   an incomplete request whose buffer grows past 64 KiB is dropped to guard
   against abuse.
4. **Hand off.** A complete request is sliced out of the buffer, the fd is removed
   from `epoll`, and a task capturing `(fd, raw_request)` is enqueued. If the
   queue is full, the server immediately writes `503 Service Unavailable`.
5. **Parse.** A worker builds an `HttpRequest`: method/path from the request line,
   headers into an `unordered_map`, and the body sliced to `Content-Length`.
6. **Route.** `Router::route()` returns the first matching handler's
   `HttpResponse`, or `404` if nothing matches.
7. **Respond.** The worker performs a full-write loop with `send()`. Because every
   response is `Connection: close`, the `Socket` destructor closes the fd — ending
   the request/connection pair cleanly.

## Project Layout

```
.
├── src/
│   ├── main.cpp           # entry point, signal handling, route registration
│   ├── constants.hpp      # tunables and protocol constants
│   ├── server.{hpp,cpp}   # reactor, accept, buffering, dispatch, shutdown
│   ├── event_loop.{hpp,cpp}
│   ├── thread_pool.{hpp,cpp}
│   ├── router.{hpp,cpp}
│   ├── request.{hpp,cpp}
│   ├── response.{hpp,cpp}
│   └── socket.{hpp,cpp}
├── .codecrafters/
│   ├── compile.sh         # remote build (vcpkg toolchain)
│   └── run.sh             # remote run
├── CMakeLists.txt         # C++23, Threads, ZLIB
├── vcpkg.json             # pthreads, zlib
├── your_program.sh        # local build + run helper
├── codecrafters.yml       # CodeCrafters buildpack (cpp-23)
└── README.md
```

## Getting Started

### Prerequisites

- **Linux** (uses `epoll` and `accept4`; not portable to macOS/Windows as-is)
- **CMake ≥ 3.13**
- A **C++23** compiler (GCC 13+ or Clang 16+)
- **pthreads** and **zlib** (resolved via `vcpkg` for CodeCrafters)

### Build

Using the helper script (configures and builds, then runs):

```sh
./your_program.sh
```

Or manually:

```sh
cmake -B build -S .
cmake --build ./build
./build/http-server
```

The server binds `0.0.0.0:4221` and logs accepted connections and handled
requests to stdout.

### CodeCrafters

```sh
codecrafters test      # run the remote test suite
codecrafters submit    # submit the current stage
```

## HTTP API

| Method | Path | Description | Response |
|--------|------|-------------|----------|
| `GET` | `/` | Root / liveness | `200 OK`, empty body |
| `GET` | `/echo/{text}` | Echo the path suffix | `200 OK`, `text/plain`, `{text}` |
| `GET` | `/user-agent` | Reflect the `User-Agent` header | `200 OK`, `text/plain`, header value |
| `*` | anything else | No route matched | `404 Not Found`, empty body |
| `*` | any | Queue overflow (> 10k) | `503 Service Unavailable`, `Retry-After: 1` |

All responses include `Content-Type: text/plain`, `Content-Length`, and
`Connection: close`.

### Examples

```sh
# Root
curl -i http://localhost:4221/

# Echo
curl -i http://localhost:4221/echo/hello          # → hello

# User-Agent reflection
curl -i -H "User-Agent: curl/8.0" http://localhost:4221/user-agent

# 404
curl -i http://localhost:4221/unknown

# Method mismatch (only GET routes are registered) → 404
curl -i -X POST http://localhost:4221/echo/test
```

> Request parsing already frames bodies via `Content-Length`, but only `GET`
> handlers are wired up so far. Route registration lives in `src/main.cpp:31`;
> adding a method is a one-liner with `TcpServer::add_route`.

## Configuration

Tunables live in `src/constants.hpp`:

| Constant | Value | Purpose |
|----------|-------|---------|
| `PORT` | `4221` | Listening port |
| `BACKLOG` | `128` | `listen()` backlog |
| `THREAD_POOL_SIZE` | `8` | Worker threads |
| `MAX_QUEUE_SIZE` | `10_000` | Bounded task queue capacity |
| `MAX_EVENTS` | `64` | Max events per `epoll_wait` |
| `BUFFER_SIZE` | `4096` | Socket read buffer |

The 64 KiB header-size guard and the 8,000 high-water log threshold are defined
inline in `server.cpp`.

## Testing

The primary test harness is CodeCrafters (`codecrafters test`). For local
sanity checks, run the server and exercise the endpoints with `curl` as shown
above. Since every response closes the connection, each `curl` call is an
independent end-to-end request/parse/route/respond cycle.

## Design Decisions

- **Level-triggered `epoll` (not edge-triggered).** LT re-reports a readable fd
  until it is drained, so a handler that stops at `EAGAIN` never loses wakeups.
  ET would require draining every fd to `EAGAIN` on every visit; LT trades a
  redundant event or two for correctness.
- **`Connection: close`.** One request per connection removes idle-socket timers,
  pipelining framing, and partial-read boundary bugs. Upgrading to keep-alive is
  a matter of re-arming `EPOLLIN` and retaining the buffered remainder.
- **Bounded queue instead of unbounded.** Backpressure with an explicit `503` is
  preferable to unbounded memory growth under load.
- **Single reactor thread.** All socket I/O stays on one thread, avoiding
  `epoll` ownership races; workers only touch their own connection's fd after it
  has been removed from the reactor.
- **Signal-safe shutdown.** The signal handler only performs an atomic store;
  the reactor notices within its 500 ms `epoll_wait` tick, then closes idle
  sockets and joins workers through the normal path.
- **RAII descriptors.** `Socket` is move-only and closes on destruction, so error
  paths cannot leak fds.

## Limitations

- **Linux-only** by design (`epoll`, `accept4`).
- **No keep-alive/pipelining** — every response closes the connection; any
  pipelined bytes after the first request are discarded.
- **Header handling is case-sensitive** (`Content-Length:`, `User-Agent`), and
  there is no support for folded headers, chunked transfer, or 100-continue.
- **Routing is static** — routes are registered at startup in `main.cpp`; no
  file serving, static assets, or TLS yet.
- **`Content-Type` is always `text/plain`** regardless of payload.
- **No timeouts** on slow/incomplete requests beyond the 64 KiB header guard.
- **No automated test suite in-repo** — validation is via CodeCrafters.

## Roadmap

- [ ] **HTTP compression** — negotiate `Accept-Encoding: gzip` and emit
      `Content-Encoding: gzip` via zlib (already linked).
- [ ] **Persistent connections** — `Connection: keep-alive`, request pipelining,
      idle timeouts.
- [ ] **File serving** — `GET`/`POST` on `/files/{name}` with a `--directory` flag.
- [ ] **More methods & headers** — `POST` handlers beyond the echo route,
      case-insensitive header lookup, chunked transfer encoding.
- [ ] **In-repo tests** — unit tests for parsing/routing and an integration
      harness against `curl`.

## Tech Stack

- **Language:** C++23
- **Build:** CMake, vcpkg
- **OS APIs:** POSIX sockets, `epoll`, `fcntl`, `accept4`, pthreads
- **Libraries:** `Threads`, `ZLIB`

## License

MIT — based on the CodeCrafters starter template.
