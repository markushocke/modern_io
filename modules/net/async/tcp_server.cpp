module;

#include <system_error>
#include <iostream>
#include <memory>
#include <functional>
#include <coroutine>
#include <expected>
#include <new>
#include <sstream>
#include <array>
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

module net_io.async_tcp_server;

import modern_io.connection_arena;
import net_io_base;
import net_io.tcp_endpoint;
import net_io.async_tcp_socket;
import net_io.event_loop;
import net_io.async_utils;
import modern.task_environment;

namespace modern::net {

AsyncTcpServer::AsyncTcpServer(
    EventReactor& loop,
    modern_io::ConnectionArenaSettings accepted_socket_arena_settings)
    : loop_(&loop),
      accepted_socket_arena_settings_(accepted_socket_arena_settings) {}

AsyncTcpServer::~AsyncTcpServer() { stop(); }

sock_t AsyncTcpServer::native_handle() const noexcept {
    std::scoped_lock lock(owner_mutex_);
    return generation_ ? generation_->native_handle() : invalid_socket;
}

std::shared_ptr<TcpDescriptorGeneration> AsyncTcpServer::lease_generation() const {
    std::scoped_lock lock(owner_mutex_);
    if (!generation_) return nullptr;
    if (generation_->is_closed()) return nullptr;
    return generation_;
}

std::expected<void, std::error_code> AsyncTcpServer::start(const TcpEndpoint& ep, int backlog) {
#ifdef _WIN32
    detail::ensure_wsa();
#endif
    auto addr = ep.to_sockaddr(true);
    std::shared_ptr<TcpDescriptorGeneration> gen;
    {
        // Creation and the listening-state check run under the owner mutex:
        // only short setup syscalls happen here. A racing stop() cannot
        // detach a generation mid-start because detaching also requires this
        // mutex; failure paths close the raw descriptor exactly once and
        // never install a generation.
        std::scoped_lock lock(owner_mutex_);
        if (generation_) return {};
        sock_t fd = ::socket(addr.ss_family, SOCK_STREAM, 0);
        if (fd == invalid_socket) return std::unexpected(last_socket_error());
        if (!set_verified_nonblocking(fd)) {
            // Failure to reach a verified nonblocking state is a real error:
            // close the raw descriptor exactly once instead of parking a
            // blocking listener in the reactor.
            auto ec = last_socket_error();
            close_raw_descriptor(fd);
            return std::unexpected(ec);
        }
        set_socket_option(fd, SocketOption::ReuseAddr, 1);
        if (::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) < 0) {
            auto ec = last_socket_error();
            close_raw_descriptor(fd);
            return std::unexpected(ec);
        }
        if (::listen(fd, backlog) < 0) {
            auto ec = last_socket_error();
            close_raw_descriptor(fd);
            return std::unexpected(ec);
        }
        try {
            gen = std::make_shared<TcpDescriptorGeneration>(fd);
        } catch (const std::bad_alloc&) {
            // F5: the ownership transfer failed, so no generation exists to
            // own the descriptor; close the raw fd here exactly once.
            close_raw_descriptor(fd);
            return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
        }
        generation_ = gen;
    }
    if (loop_->diagnostics_enabled(IoLogLevel::debug)) {
        std::ostringstream oss;
        oss << "[AsyncTcpServer] start fd=" << gen->native_handle();
        loop_->log(IoLogLevel::debug, oss.str());
    }
    return {};
}

void AsyncTcpServer::stop() {
    // Logical close: detach the generation under the owner mutex (the
    // listening state clears immediately, so restart works), then run the
    // close sequence without holding any lock. The physical descriptor
    // closes in ~TcpDescriptorGeneration when the last accept() lease
    // drops — a syscall linearized before this point may still complete
    // successfully (close() documents the winner).
    std::shared_ptr<TcpDescriptorGeneration> gen;
    {
        std::scoped_lock lock(owner_mutex_);
        gen = std::move(generation_);
    }
    if (!gen) return;

    const sock_t fd = gen->native_handle();
    // Explicit caller stop: resume parked waiters with IoCompletion::cancelled
    // (-> operation_canceled) while the descriptor is still open, so the
    // reactor never sees the fd after its physical close. A logical close
    // (AsyncTcpSocket::close) instead reports bad_file_descriptor.
    loop_->deregister(fd, IoCompletion::cancelled);
    if (gen->mark_closed()) {
        shutdown_descriptor(fd);
        gen->request_close_stop();
    }
    // `gen` (plus any in-flight accept() lease) releases the descriptor on
    // the last drop.
}

IoTask<std::expected<std::shared_ptr<AsyncTcpSocket>, std::error_code>> AsyncTcpServer::accept() {
    auto completion_scheduler = co_await modern::this_task::scheduler();
    auto token = co_await modern::this_task::stop_token();
    co_return co_await accept(completion_scheduler, token);
}

IoTask<std::expected<std::shared_ptr<AsyncTcpSocket>, std::error_code>> AsyncTcpServer::accept(
    modern::scheduler completion_scheduler,
    std::stop_token token) {
    if (loop_->diagnostics_enabled(IoLogLevel::trace)) {
        loop_->log(IoLogLevel::trace, "[AsyncTcpServer] accept call");
    }

    // Lease the generation once: the lease keeps the physical descriptor
    // alive (and blocks fd-number reuse) across every wait_io suspension
    // below, even if stop() runs concurrently. The fd is re-read from the
    // generation each loop iteration, never cached across a suspension.
    auto gen = lease_generation();
    if (!gen) {
        if (loop_->diagnostics_enabled(IoLogLevel::trace)) {
            loop_->log(IoLogLevel::trace, "[AsyncTcpServer] accept early bad_file_descriptor");
        }
        co_return std::unexpected(std::make_error_code(std::errc::bad_file_descriptor));
    }

    // Forward the caller token and the listener generation's close signal
    // into one stop_source: whichever fires first cancels the blocked wait.
    // The source and its callbacks live as frame locals so they outlive every
    // suspension of the accepting coroutine.
    LinkedCloseStop linked(token, gen->get_token());

    for (;;) {
        if (gen->is_closed()) {
            // Logical close won while we held the lease: report it instead
            // of touching a descriptor that is no longer listening.
            co_return std::unexpected(std::make_error_code(std::errc::bad_file_descriptor));
        }
        if (token.stop_requested())
            co_return std::unexpected(std::make_error_code(std::errc::operation_canceled));

        const sock_t fd = gen->native_handle();

        sockaddr_storage peer{};
        socklen_t sl = sizeof(peer);
#ifdef _WIN32
        sock_t client = ::accept(fd, reinterpret_cast<sockaddr*>(&peer), &sl);
        if (client != INVALID_SOCKET) {
            set_socket_option(client, SocketOption::NonBlocking, 1);
        }
        int accept_error = client == INVALID_SOCKET ? WSAGetLastError() : 0;
#else
        sock_t client;
        do {
            client = ::accept4(fd, reinterpret_cast<sockaddr*>(&peer), &sl, SOCK_NONBLOCK);
        } while (client < 0 && errno == EINTR);
        int accept_error = client < 0 ? errno : 0;
#endif
        if (accept_error == 0) {
            auto socket = std::make_shared<AsyncTcpSocket>(
                client, true, *loop_, accepted_socket_arena_settings_);
            std::array<char, NI_MAXHOST> host{};
            std::array<char, NI_MAXSERV> service{};
            if (::getnameinfo(
                  reinterpret_cast<const sockaddr*>(&peer), sl,
                  host.data(), static_cast<socklen_t>(host.size()),
                  service.data(), static_cast<socklen_t>(service.size()),
                  NI_NUMERICHOST | NI_NUMERICSERV) == 0) {
                socket->set_peer_endpoint(TcpEndpoint{
                    host.data(), static_cast<std::uint16_t>(std::stoul(service.data()))});
            }
            if (loop_->diagnostics_enabled(IoLogLevel::debug)) {
                std::ostringstream oss;
                oss << "[AsyncTcpServer] accepted fd=" << client;
                loop_->log(IoLogLevel::debug, oss.str());
            }
            co_return socket;
        }

#ifdef _WIN32
        const bool would_block = accept_error == WSAEWOULDBLOCK || accept_error == WSAEINPROGRESS;
#else
        const bool would_block = accept_error == EAGAIN || accept_error == EWOULDBLOCK;
#endif
        if (!would_block) {
            if (loop_->diagnostics_enabled(IoLogLevel::error)) {
                std::ostringstream oss;
                oss << "[AsyncTcpServer] accept failed error=" << accept_error;
                loop_->log(IoLogLevel::error, oss.str());
            }
            co_return std::unexpected(std::error_code(accept_error, std::system_category()));
        }

        auto ready = co_await wait_io(
            *loop_, fd, IOEvent::Read, completion_scheduler, linked.get_token());
        if (!ready)
            co_return std::unexpected(ready.error());
    }
}

std::error_code AsyncTcpServer::last_socket_error() {
#ifdef _WIN32
    return std::error_code(WSAGetLastError(), std::system_category());
#else
    return std::error_code(errno, std::system_category());
#endif
}

} // namespace modern::net