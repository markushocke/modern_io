module;

#include <system_error>
#include <iostream>
#include <memory>
#include <unordered_map>
#include <deque>
#include <mutex>
#include <functional>
#include <coroutine>
#include <expected>
#include <cassert>
#include <thread>
#include <stop_token>

#ifdef _WIN32
  #include <winsock2.h>
  #include <ws2tcpip.h>
#else
  #include <netdb.h>
  #include <sys/socket.h>
  #include <unistd.h>
  #include <fcntl.h>
  #include <errno.h>
#endif

#include "tcp_descriptor_state.h"

export module net_io.async_tcp_server;

import modern_io.connection_arena;
import net_io_base;
import net_io.tcp_endpoint;
import net_io.async_tcp_socket;
import net_io.event_loop;
import net_io.async_concepts; // optional for future concept checks
import net_io.generic_awaiter;
import net_io.async_utils;

namespace modern::net
{

using net_io::invalid_socket;
using net_io::set_socket_option;
using net_io::sock_t;
using net_io::SocketOption;

export class AsyncTcpServer {
public:
    explicit AsyncTcpServer(
        EventReactor& loop = default_event_reactor(),
        modern_io::ConnectionArenaSettings accepted_socket_arena_settings = {});
    ~AsyncTcpServer();

    std::expected<void, std::error_code> start(const TcpEndpoint& ep, int backlog = SOMAXCONN);

    // Explicit stop: logical close is immediate (the listening generation is
    // detached, so restart works) and parked waiters resume with
    // operation_canceled. The physical descriptor closes only when the last
    // generation lease drops (in-flight accept() drains); a syscall that
    // linearized before stop may still return success. No synchronous wait
    // for reactor/task completion happens here.
    void stop();

    // Synchronized diagnostic/borrowed snapshot of the listening descriptor.
    // Returns invalid_socket when not listening; the value is only a snapshot
    // and must not be cached across operations.
    [[nodiscard]] sock_t native_handle() const noexcept;
    [[nodiscard]] EventReactor& event_loop() noexcept { return *loop_; }
    [[nodiscard]] const EventReactor& event_loop() const noexcept { return *loop_; }
    [[nodiscard]] modern_io::ConnectionArenaSettings connection_arena_settings() const noexcept {
        return accepted_socket_arena_settings_;
    }

    void set_connection_arena_settings(modern_io::ConnectionArenaSettings settings) noexcept {
        accepted_socket_arena_settings_ = settings;
    }

    // Async accept: returns IoTask with a shared_ptr<AsyncTcpSocket>
    IoTask<std::expected<std::shared_ptr<AsyncTcpSocket>, std::error_code>> accept();
    IoTask<std::expected<std::shared_ptr<AsyncTcpSocket>, std::error_code>> accept(
        modern::scheduler completion_scheduler,
        std::stop_token token);

private:
    static std::error_code last_socket_error();

    // Borrow the listening generation (null when not listening or logically
    // closed). The lease keeps the physical descriptor alive across the
    // accept() suspension even if stop() runs concurrently; fd-number reuse
    // is blocked until the last lease drops.
    [[nodiscard]] std::shared_ptr<TcpDescriptorGeneration> lease_generation() const;

    // Generation presence IS the listening state: start() installs one,
    // stop() detaches it (restart-safe).
    std::shared_ptr<TcpDescriptorGeneration> generation_;
    mutable std::mutex owner_mutex_;
    EventReactor* loop_;
    modern_io::ConnectionArenaSettings accepted_socket_arena_settings_{};
};

} // namespace modern::net

export namespace net_io {

using modern::net::AsyncTcpServer;

} // namespace net_io
