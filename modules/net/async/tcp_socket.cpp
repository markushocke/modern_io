module;

#include <coroutine>
#include <expected>
#include <memory>
#include <span>
#include <system_error>

#ifdef _WIN32
  #include <winsock2.h>
  #include <ws2tcpip.h>
#else
  #include <unistd.h>
  #include <errno.h>
  #include <fcntl.h>
  #include <sys/socket.h>
#endif

#include "tcp_descriptor_state.h"

module net_io.async_tcp_socket;

import modern_io.connection_arena;
import net_io_base;
import net_io.event_loop;
import net_io.async_utils;
import net_io.task;
import modern.task_environment;

namespace modern::net {

AsyncTcpSocket::AsyncTcpSocket(
    EventReactor& loop,
    std::shared_ptr<modern_io::ConnectionArena> arena)
    : loop_(&loop), arena_(normalize_arena(std::move(arena))) {}

AsyncTcpSocket::AsyncTcpSocket(
    EventReactor& loop,
    modern_io::ConnectionArenaSettings arena_settings)
    : loop_(&loop), arena_(modern_io::make_connection_arena(arena_settings)) {}

AsyncTcpSocket::AsyncTcpSocket(
    sock_t fd,
    bool already_nonblocking,
    EventReactor& loop,
    std::shared_ptr<modern_io::ConnectionArena> arena)
    : loop_(&loop), arena_(normalize_arena(std::move(arena))) {
    if (fd != invalid_socket) {
        if (!already_nonblocking && !set_verified_nonblocking(fd)) {
            // No error channel on a constructor: close exactly once and
            // leave the generation null; later operations report
            // bad_file_descriptor.
            close_raw_descriptor(fd);
            return;
        }
        generation_ = std::make_shared<TcpDescriptorGeneration>(fd);
    }
}

AsyncTcpSocket::AsyncTcpSocket(
    sock_t fd,
    bool already_nonblocking,
    EventReactor& loop,
    modern_io::ConnectionArenaSettings arena_settings)
    : loop_(&loop), arena_(modern_io::make_connection_arena(arena_settings)) {
    if (fd != invalid_socket) {
        if (!already_nonblocking && !set_verified_nonblocking(fd)) {
            close_raw_descriptor(fd);
            return;
        }
        generation_ = std::make_shared<TcpDescriptorGeneration>(fd);
    }
}

AsyncTcpSocket::~AsyncTcpSocket() { close(); }

void AsyncTcpSocket::close() {
    // Logical close: detach the generation under the owner mutex, then run
    // the close sequence without holding any lock. The first caller of
    // mark_closed() owns the sequence; the physical descriptor closes in
    // ~TcpDescriptorGeneration, i.e. when the last lease drops — a syscall
    // linearized before this point may still complete successfully.
    std::shared_ptr<TcpDescriptorGeneration> gen;
    {
        std::scoped_lock lock(owner_mutex_);
        gen = std::move(generation_);
    }
    if (!gen) return;

    const sock_t fd = gen->native_handle();
    // Logical close won: resume parked waiters with IoCompletion::closed
    // (-> bad_file_descriptor) while the descriptor is still open, so the
    // reactor never sees the fd after its physical close. An explicit
    // AsyncTcpServer::stop() instead resumes with operation_canceled.
    // A nonblocking syscall that linearized before this point may still
    // return success; close() itself never waits for that drain.
    loop_->deregister(fd);
    if (gen->mark_closed()) {
        shutdown_descriptor(fd);
        gen->request_close_stop();
    }
    // `gen` (plus any in-flight operation lease) releases the descriptor on
    // the last drop.
}

sock_t AsyncTcpSocket::native_handle() const noexcept {
    std::scoped_lock lock(owner_mutex_);
    return generation_ ? generation_->native_handle() : invalid_socket;
}

std::shared_ptr<TcpDescriptorGeneration> AsyncTcpSocket::lease_generation() const {
    std::scoped_lock lock(owner_mutex_);
    if (!generation_) return nullptr;
    if (generation_->is_closed()) return nullptr;
    return generation_;
}

ssize_t AsyncTcpSocket::low_level_read(char* data, std::size_t n, std::error_code& ec) {
    ec.clear();
    auto gen = lease_generation();
    if (!gen) {
        ec = std::make_error_code(std::errc::bad_file_descriptor);
        return -1;
    }
    const sock_t fd = gen->native_handle();
#ifdef _WIN32
    int ret = ::recv(fd, data, static_cast<int>(n), 0);
    if (ret < 0) ec = map_tcp_errno(WSAGetLastError());
    return ret;
#else
    ssize_t ret = ::recv(fd, data, n, 0);
    if (ret < 0) ec = map_tcp_errno(errno);
    return ret;
#endif
}

ssize_t AsyncTcpSocket::low_level_write(const char* data, std::size_t n, std::error_code& ec) {
    ec.clear();
    auto gen = lease_generation();
    if (!gen) {
        ec = std::make_error_code(std::errc::bad_file_descriptor);
        return -1;
    }
    const sock_t fd = gen->native_handle();
#ifdef _WIN32
    int ret = ::send(fd, data, static_cast<int>(n), 0);
    if (ret < 0) ec = map_tcp_errno(WSAGetLastError());
    return ret;
#else
    ssize_t ret = ::send(fd, data, n, 0);
    if (ret < 0) ec = map_tcp_errno(errno);
    return ret;
#endif
}

std::expected<std::size_t, std::error_code> AsyncTcpSocket::read_some(std::span<char> buf) {
    std::error_code ec;
    ssize_t n = low_level_read(buf.data(), buf.size(), ec);
    if (n < 0) return std::unexpected(ec);
    return static_cast<std::size_t>(n);
}

std::expected<std::size_t, std::error_code> AsyncTcpSocket::write_some(std::span<const char> buf) {
    std::error_code ec;
    ssize_t n = low_level_write(buf.data(), buf.size(), ec);
    if (n < 0) return std::unexpected(ec);
    return static_cast<std::size_t>(n);
}

bool AsyncTcpSocket::ensure_socket(int family) {
    // Creation runs under the owner mutex: only short setup syscalls happen
    // here, never a co_await or user code. A racing closer cannot detach a
    // generation mid-creation because detaching also requires this mutex.
    std::scoped_lock lock(owner_mutex_);
    if (generation_) return true;
#ifdef _WIN32
    detail::ensure_wsa();
#endif
    sock_t fd = ::socket(family, SOCK_STREAM, IPPROTO_TCP);
    if (fd == invalid_socket) return false;
    set_socket_option(fd, SocketOption::ReuseAddr, 1);
    if (!set_verified_nonblocking(fd)) {
        // Failure to reach a verified nonblocking state is a real error:
        // close the raw descriptor exactly once and report failure instead
        // of parking a blocking descriptor in the reactor.
        close_raw_descriptor(fd);
        return false;
    }
    generation_ = std::make_shared<TcpDescriptorGeneration>(fd);
    return true;
}

IoTask<std::expected<void, std::error_code>>
AsyncTcpSocket::async_connect(const sockaddr_storage& addr, socklen_t len) {
    // Named coroutine (not a lambda): the frame's captures must outlive any
    // suspension. Adopt the task environment, then delegate.
    auto completion_scheduler = co_await modern::this_task::scheduler();
    auto token = co_await modern::this_task::stop_token();
    co_return co_await async_connect(addr, len, completion_scheduler, token);
}

IoTask<std::expected<void, std::error_code>>
AsyncTcpSocket::async_connect(
    const sockaddr_storage& addr,
    socklen_t len,
    modern::scheduler completion_scheduler,
    std::stop_token token) {
    if (token.stop_requested())
        co_return std::unexpected(std::make_error_code(std::errc::operation_canceled));
    if (!ensure_socket(addr.ss_family))
        co_return std::unexpected(std::make_error_code(std::errc::not_enough_memory));

    // Lease the generation after creation: the lease keeps the physical
    // descriptor alive across the wait_io suspension even if close() runs
    // concurrently. A close that wins before the completion report resumes
    // the waiter with closed -> bad_file_descriptor.
    auto gen = lease_generation();
    if (!gen)
        co_return std::unexpected(std::make_error_code(std::errc::bad_file_descriptor));
    const sock_t fd = gen->native_handle();

    const auto result = ::connect(
        fd, reinterpret_cast<const sockaddr*>(&addr), len);
    if (result != 0) {
#ifdef _WIN32
        const auto error = WSAGetLastError();
        if (error != WSAEWOULDBLOCK && error != WSAEINPROGRESS)
            co_return std::unexpected(map_tcp_errno(error));
#else
        const auto error = errno;
        if (error != EINPROGRESS && error != EAGAIN && error != EWOULDBLOCK)
            co_return std::unexpected(map_tcp_errno(error));
#endif
        auto ready = co_await wait_io(
            *loop_, fd, IOEvent::Write, completion_scheduler, token);
        if (!ready) co_return std::unexpected(ready.error());
    }

    int socket_error = 0;
    socklen_t error_size = sizeof(socket_error);
#ifdef _WIN32
    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR,
            reinterpret_cast<char*>(&socket_error), &error_size) < 0)
        socket_error = WSAGetLastError();
#else
    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &socket_error, &error_size) < 0)
        socket_error = errno;
#endif
    if (socket_error != 0)
        co_return std::unexpected(std::error_code(socket_error, std::system_category()));
    co_return std::expected<void, std::error_code> {};
}

} // namespace modern::net