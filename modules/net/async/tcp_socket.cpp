module;

#include <coroutine>
#include <expected>
#include <memory>
#include <new>
#include <span>
#include <system_error>
#include <type_traits>

#ifdef _WIN32
  #include <winsock2.h>
  #include <ws2tcpip.h>
#else
  #include <unistd.h>
  #include <errno.h>
  #include <fcntl.h>
  #include <sys/socket.h>
  #include <netinet/in.h>
#endif

#include "tcp_descriptor_state.h"

module net_io.async_tcp_socket;

import modern_io.connection_arena;
import net_io_base;
import net_io.event_loop;
import net_io.async_utils;
import net_io.generic_awaiter;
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
        try {
            generation_ = std::make_shared<TcpDescriptorGeneration>(fd);
        } catch (const std::bad_alloc&) {
            // Ownership transfer failed: no generation exists to own the
            // descriptor, so close the raw fd here exactly once.
            close_raw_descriptor(fd);
        }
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
        try {
            generation_ = std::make_shared<TcpDescriptorGeneration>(fd);
        } catch (const std::bad_alloc&) {
            // Ownership transfer failed: no generation exists to own the
            // descriptor, so close the raw fd here exactly once.
            close_raw_descriptor(fd);
        }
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
    // MSG_NOSIGNAL: a closed peer is an ordinary EPIPE error for callers,
    // not a reason to terminate the process.
    ssize_t ret = ::send(fd, data, n, MSG_NOSIGNAL);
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

// F4: descriptor creation and lease acquisition are one linearizable
// operation. The create-if-missing step and the lease hand-out run inside a
// single owner-mutex hold, so a racing close() cannot detach the generation
// between them. Only short setup syscalls run here — never a co_await, a
// reactor registration, or user code.
std::shared_ptr<TcpDescriptorGeneration>
AsyncTcpSocket::ensure_and_lease_socket(int family) {
    std::scoped_lock lock(owner_mutex_);
    if (!generation_) {
#ifdef _WIN32
        detail::ensure_wsa();
#endif
        sock_t fd = ::socket(family, SOCK_STREAM, IPPROTO_TCP);
        if (fd == invalid_socket) return nullptr;
        set_socket_option(fd, SocketOption::ReuseAddr, 1);
        if (!set_verified_nonblocking(fd)) {
            // Failure to reach a verified nonblocking state is a real error:
            // close the raw descriptor exactly once and report failure instead
            // of parking a blocking descriptor in the reactor.
            close_raw_descriptor(fd);
            return nullptr;
        }
        try {
            generation_ = std::make_shared<TcpDescriptorGeneration>(fd);
        } catch (const std::bad_alloc&) {
            // F5: the ownership transfer failed, so no generation exists to
            // own the descriptor; close the raw fd here exactly once.
            close_raw_descriptor(fd);
            return nullptr;
        }
    }
    return generation_;
}

bool AsyncTcpSocket::ensure_socket(int family) {
    // Creation runs under the owner mutex via the combined create+lease
    // operation; the lease is only used here to observe success.
    return ensure_and_lease_socket(family) != nullptr;
}

namespace {

// Value-only setup bundle for one connect attempt. The 4-arg async_connect
// runs its synchronous prologue as a plain member call and moves this bundle
// into a file-local coroutine, so the member function never appears in a
// suspended coroutine frame and no raw `this`, fd, or reference to a
// caller-owned sockaddr can outlive the call.
struct ConnectSetup {
    std::expected<void, std::error_code> early_result{};
    std::shared_ptr<TcpDescriptorGeneration> gen;
    sockaddr_storage addr{};
    socklen_t addr_len = 0;
};

// Owning connect coroutine. Every value the frame touches is copied in:
// ConnectSetup carries the generation lease and an address copy, the
// LinkedCloseStop frame-local owns the stop source and both callbacks, and
// the descriptor is only ever reached through the generation lease. The
// connect attempt itself happens exactly once; EALREADY is never retried
// (it would be mis-mapped as a hard error instead of continuing the wait).
IoTask<std::expected<void, std::error_code>>
connect_task(
    EventReactor& loop,
    ConnectSetup setup,
    modern::scheduler completion_scheduler,
    std::stop_token caller_token) {
    if (!setup.early_result)
        co_return setup.early_result;
    auto& gen = setup.gen;
    LinkedCloseStop linked(caller_token, gen->get_token());
    const sock_t fd = gen->native_handle();

    const auto result = ::connect(
        fd, reinterpret_cast<const sockaddr*>(&setup.addr), setup.addr_len);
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
            loop, fd, IOEvent::Write, completion_scheduler, linked.get_token());
        if (!ready) co_return std::unexpected(ready.error());
        // The wait may have been resumed by the close protocol after the
        // descriptor was marked closed, or by caller cancellation: recheck
        // before touching the descriptor again.
        if (gen->is_closed())
            co_return std::unexpected(std::make_error_code(std::errc::bad_file_descriptor));
        if (caller_token.stop_requested())
            co_return std::unexpected(std::make_error_code(std::errc::operation_canceled));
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

// Owning stream operation used by BOTH the managed overloads (explicit
// scheduler/token) and the legacy overloads (task-environment adopted, then
// delegated here). The frame owns everything it touches: the generation
// lease, the buffer copy, the LinkedCloseStop source/callbacks. No member
// frame, no raw `this`, and no reactor registration outside wait_io:
//   - The generation is rechecked (open + caller stop) before every syscall,
//     so a close() or cancellation that lands during a wait never reaches a
//     recycled descriptor.
//   - Real EAGAIN/EWOULDBLOCK resumes through the same linked token and is
//     followed by another loop iteration, which is the normal path.
template<typename Buffer>
IoTask<std::expected<std::size_t, std::error_code>>
managed_stream_op(
    std::shared_ptr<TcpDescriptorGeneration> gen,
    EventReactor& loop,
    Buffer buf,
    modern::scheduler completion_scheduler,
    std::stop_token caller_token) {
    if (!gen)
        co_return std::unexpected(std::make_error_code(std::errc::bad_file_descriptor));
    LinkedCloseStop linked(caller_token, gen->get_token());
    constexpr bool kWrite = std::is_same_v<Buffer, std::span<const char>>;
    const sock_t fd = gen->native_handle();
    for (;;) {
        if (gen->is_closed())
            co_return std::unexpected(std::make_error_code(std::errc::bad_file_descriptor));
        if (caller_token.stop_requested())
            co_return std::unexpected(std::make_error_code(std::errc::operation_canceled));
        std::error_code ec;
        ssize_t n = -1;
        if constexpr (kWrite) {
#ifdef _WIN32
            n = ::send(fd, buf.data(), static_cast<int>(buf.size()), 0);
            if (n < 0) ec = map_tcp_errno(WSAGetLastError());
#else
            // MSG_NOSIGNAL: see low_level_write(); EPIPE is returned as an error.
            n = ::send(fd, buf.data(), buf.size(), MSG_NOSIGNAL);
            if (n < 0) ec = map_tcp_errno(errno);
#endif
        } else {
#ifdef _WIN32
            n = ::recv(fd, buf.data(), static_cast<int>(buf.size()), 0);
            if (n < 0) ec = map_tcp_errno(WSAGetLastError());
#else
            n = ::recv(fd, buf.data(), buf.size(), 0);
            if (n < 0) ec = map_tcp_errno(errno);
#endif
        }
        if (n >= 0)
            co_return static_cast<std::size_t>(n);  // 0 == EOF preserved
        if (!is_would_block(ec))
            co_return std::unexpected(ec);
        auto ready = co_await wait_io(
            loop, fd, kWrite ? IOEvent::Write : IOEvent::Read,
            completion_scheduler, linked.get_token());
        if (!ready) co_return std::unexpected(ready.error());
    }
}

} // namespace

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
    // Plain member prologue, not a coroutine: stop check, descriptor
    // creation, generation lease, and the caller's address copy all happen
    // here, and nothing from this call survives into the coroutine frame.
    // The lease keeps the physical descriptor alive across the connect
    // coroutine's wait_io suspension even if close() runs concurrently; a
    // close that wins before the completion report resumes the waiter with
    // closed -> bad_file_descriptor.
    ConnectSetup setup;
    setup.addr = addr;
    setup.addr_len = len;
    if (token.stop_requested()) {
        setup.early_result = std::unexpected(std::make_error_code(std::errc::operation_canceled));
    } else {
        // F4: creation and lease are one owner-mutex-held operation, so a
        // successful creation always yields a usable lease — there is no
        // window in which a racing close() could detach the generation
        // between the create and the lease hand-out.
        setup.gen = ensure_and_lease_socket(addr.ss_family);
        if (!setup.gen)
            setup.early_result = std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
    return connect_task(*loop_, std::move(setup), completion_scheduler, token);
}

IoTask<std::expected<std::size_t, std::error_code>>
AsyncTcpSocket::async_read(std::span<char> buf) {
    // Legacy overload: adopt the caller's task environment, then delegate to
    // the managed implementation. The wrapper frame holds `this` only to
    // forward; it takes no lease, touches no descriptor, and performs no
    // registration — all lifetime safety lives in managed_stream_op's frame.
    auto completion_scheduler = co_await modern::this_task::scheduler();
    auto token = co_await modern::this_task::stop_token();
    co_return co_await async_read(buf, completion_scheduler, token);
}

IoTask<std::expected<std::size_t, std::error_code>>
AsyncTcpSocket::async_read(
    std::span<char> buf,
    modern::scheduler completion_scheduler,
    std::stop_token token) {
    // Non-coroutine member: the generation lease is taken synchronously and
    // moved into the owning frame; no member frame is ever suspended.
    return managed_stream_op(lease_generation(), *loop_, buf, completion_scheduler, token);
}

IoTask<std::expected<std::size_t, std::error_code>>
AsyncTcpSocket::async_write(std::span<const char> buf) {
    // Legacy overload: same delegation pattern as async_read.
    auto completion_scheduler = co_await modern::this_task::scheduler();
    auto token = co_await modern::this_task::stop_token();
    co_return co_await async_write(buf, completion_scheduler, token);
}

IoTask<std::expected<std::size_t, std::error_code>>
AsyncTcpSocket::async_write(
    std::span<const char> buf,
    modern::scheduler completion_scheduler,
    std::stop_token token) {
    return managed_stream_op(lease_generation(), *loop_, buf, completion_scheduler, token);
}

} // namespace modern::net