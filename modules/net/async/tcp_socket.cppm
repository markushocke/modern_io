module;

#include <coroutine>
#include <expected>
#include <span>
#include <system_error>
#include <memory>
#include <cstring>
#include <sstream>
#include <optional>
#include <stop_token>
#include <mutex>

#ifdef _WIN32
  #define NOMINMAX
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #pragma comment(lib, "ws2_32.lib")
#else
  #include <unistd.h>
  #include <errno.h>
  #include <fcntl.h>
  #include <sys/socket.h>
#endif

#include "tcp_descriptor_state.h"

export module net_io.async_tcp_socket;

import modern_io.connection_arena;
import net_io_base;
import net_io.event_loop;
import net_io.async_utils;
import net_io.task;
import modern.exec;
import net_io.tcp_endpoint;

namespace modern::net {

using net_io::invalid_socket;
using net_io::set_socket_option;
using net_io::sock_t;
using net_io::SocketOption;

// ---------------- AsyncTcpSocket Class ----------------
export class AsyncTcpSocket : public std::enable_shared_from_this<AsyncTcpSocket> {
    static std::shared_ptr<modern_io::ConnectionArena>
    normalize_arena(std::shared_ptr<modern_io::ConnectionArena> arena) {
        if (arena) {
            return arena;
        }
        return std::make_shared<modern_io::ConnectionArena>();
    }

public:
    explicit AsyncTcpSocket(
        EventReactor& loop = default_event_reactor(),
        std::shared_ptr<modern_io::ConnectionArena> arena = {});

    explicit AsyncTcpSocket(
        EventReactor& loop,
        modern_io::ConnectionArenaSettings arena_settings);

    explicit AsyncTcpSocket(
        sock_t fd,
        bool already_nonblocking = false,
        EventReactor& loop = default_event_reactor(),
        std::shared_ptr<modern_io::ConnectionArena> arena = {});

    explicit AsyncTcpSocket(
        sock_t fd,
        bool already_nonblocking,
        EventReactor& loop,
        modern_io::ConnectionArenaSettings arena_settings);

    ~AsyncTcpSocket();

    // Logical close is immediate: the generation is detached and marked
    // closed, parked waiters resume with bad_file_descriptor, and a nonblocking
    // shutdown wakes the peer. The physical descriptor closes only when the
    // last generation lease drops (in-flight operations drain); a syscall that
    // linearized before close may still return success. No synchronous wait
    // for reactor/task completion happens here.
    void close();

    // ---------------- Low-level read/write ----------------
    ssize_t low_level_read(char* data, std::size_t n, std::error_code& ec);

    ssize_t low_level_write(const char* data, std::size_t n, std::error_code& ec);

    // ---------------- Mid-level helpers for async_utils ----------------
    [[nodiscard]] std::expected<std::size_t, std::error_code> read_some(std::span<char> buf);

    [[nodiscard]] std::expected<std::size_t, std::error_code> write_some(std::span<const char> buf);

    // Synchronized diagnostic/borrowed snapshot of the current descriptor.
    // Returns invalid_socket once the socket is logically closed; the value
    // is only a snapshot and must not be cached across operations.
    [[nodiscard]] sock_t native_handle() const noexcept;

    [[nodiscard]] EventReactor& event_loop() noexcept { return *loop_; }
    [[nodiscard]] const EventReactor& event_loop() const noexcept { return *loop_; }
    [[nodiscard]] modern_io::ConnectionArena& connection_arena() noexcept { return *arena_; }
    [[nodiscard]] const modern_io::ConnectionArena& connection_arena() const noexcept { return *arena_; }
    [[nodiscard]] std::shared_ptr<modern_io::ConnectionArena> connection_arena_handle() const noexcept { return arena_; }
    [[nodiscard]] const std::optional<TcpEndpoint>& peer_endpoint() const noexcept { return peer_endpoint_; }
    void set_peer_endpoint(TcpEndpoint peer) { peer_endpoint_ = std::move(peer); }

    // Legacy overload: adopts the current task's completion scheduler and
    // stop token, then delegates to the managed overload. Defined
    // out-of-line in the implementation unit; the read loop itself lives in
    // an owning coroutine frame (generation lease, linked close/caller stop
    // token, generation rechecked before every syscall).
    [[nodiscard]] IoTask<std::expected<std::size_t, std::error_code>> async_read(
        std::span<char> buf);

    // Managed overload: leases the descriptor generation synchronously and
    // runs the whole read loop in the owning frame, so a concurrent close()
    // can never invalidate the fd mid-operation. A logical close that wins
    // before the report surfaces as closed/bad_file_descriptor; an explicit
    // caller stop token surfaces as operation_canceled.
    [[nodiscard]] IoTask<std::expected<std::size_t, std::error_code>> async_read(
        std::span<char> buf,
        modern::scheduler completion_scheduler,
        std::stop_token token);

    // Legacy overload: same delegation pattern as async_read.
    [[nodiscard]] IoTask<std::expected<std::size_t, std::error_code>> async_write(
        std::span<const char> buf);

    // Managed overload: same owning-frame contract as the managed async_read.
    [[nodiscard]] IoTask<std::expected<std::size_t, std::error_code>> async_write(
        std::span<const char> buf,
        modern::scheduler completion_scheduler,
        std::stop_token token);

    // Ensure a valid non-blocking socket exists.
    // Creates the descriptor generation under the owner mutex; on verified
    // nonblocking setup failure the raw descriptor is closed and false is
    // returned (callers report the failure; no descriptor is leaked).
    bool ensure_socket(int family = AF_INET);

    // Convenience overload: adopts the current task's completion scheduler
    // and stop token, then delegates to the managed overload below.
    [[nodiscard]] IoTask<std::expected<void, std::error_code>> async_connect(
        const sockaddr_storage& addr,
        socklen_t len);

    // Managed overload: leases the descriptor generation after ensure_socket
    // and uses the leased fd across the wait_io suspension, so a concurrent
    // close() cannot invalidate the fd while the connect is in flight. A
    // logical close that wins before the completion report surfaces as
    // closed/bad_file_descriptor; an explicit caller stop token surfaces as
    // operation_canceled. A syscall linearized before close() may still
    // return success (close() documents the winner).
    [[nodiscard]] IoTask<std::expected<void, std::error_code>> async_connect(
        const sockaddr_storage& addr,
        socklen_t len,
        modern::scheduler completion_scheduler,
        std::stop_token token);
private:
    // Borrow the descriptor generation (null when the socket is closed or
    // was never created). The lease keeps the physical descriptor alive
    // until the last lease drops.
    [[nodiscard]] std::shared_ptr<TcpDescriptorGeneration> lease_generation() const;

    // F4: create-if-missing plus lease acquisition as ONE owner-mutex-held
    // operation, so a racing close() cannot detach the generation between
    // creation and lease hand-out. Returns null on failure (creation error,
    // nonblocking-setup failure, or bad_alloc during ownership transfer —
    // the raw descriptor is closed exactly once on every failure path).
    // Only short setup syscalls run under the lock; never a co_await,
    // reactor registration, or user code.
    [[nodiscard]] std::shared_ptr<TcpDescriptorGeneration> ensure_and_lease_socket(int family);

    EventReactor* loop_;
    std::shared_ptr<modern_io::ConnectionArena> arena_;
    std::optional<TcpEndpoint> peer_endpoint_;
    std::shared_ptr<TcpDescriptorGeneration> generation_;
    mutable std::mutex owner_mutex_;
};
} // namespace modern::net

export namespace net_io {

using modern::net::AsyncTcpSocket;

} // namespace net_io
