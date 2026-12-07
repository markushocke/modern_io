// Private implementation header for net_io.async_tcp_socket / net_io.async_tcp_server.
//
// Included from the global module fragment (module; section) of both the
// interface and the implementation unit of each module. TcpDescriptorGeneration
// is deliberately not exported: it identifies one physical OS descriptor
// across concurrent close/operation racing, and no inline/exported member
// function of a public class may require its complete type — every function
// touching a TcpDescriptorGeneration is defined out-of-line in a .cpp
// implementation unit, and no exported member function may return one.
//
// Lifecycle rules (Q02.2):
// - A generation is created exactly once per successfully constructed
//   descriptor, only after verified nonblocking setup.
// - close() on the owning class is idempotent: the first caller of
//   mark_closed() returns true and owns the close sequence (shutdown, then
//   release); a later caller sees false and returns immediately.
// - Operations borrow the generation via shared_ptr lease. The lease keeps
//   the descriptor alive (no physical close) until the last lease drops,
//   while mark_closed()/is_closed() let operations observe the logical
//   close state without holding the mutex across syscalls.
// - Physical close happens exactly once, in ~TcpDescriptorGeneration.
//
// Lock order: owner mutex -> generation mutex. Never the reverse, and never
// hold any mutex across a co_await, a reactor registration, or user code.

#ifndef MODERN_IO_NET_ASYNC_TCP_DESCRIPTOR_STATE_H
#define MODERN_IO_NET_ASYNC_TCP_DESCRIPTOR_STATE_H

#include <atomic>
#include <cerrno>
#include <mutex>
#include <optional>
#include <stop_token>
#include <system_error>
#include <utility>

#ifdef _WIN32
  #include <winsock2.h>
  #include <ws2tcpip.h>
#else
  #include <fcntl.h>
  #include <sys/socket.h>
  #include <unistd.h>
#endif

namespace modern::net {

class TcpDescriptorGeneration {
public:
    // `handle` is a fully configured descriptor (verified nonblocking for
    // socket generations created here). `handle` is never mutated: the
    // physical descriptor is closed only when the last lease drops.
    explicit TcpDescriptorGeneration(int handle) noexcept
        : handle_(handle) {}

    TcpDescriptorGeneration(const TcpDescriptorGeneration&) = delete;
    TcpDescriptorGeneration& operator=(const TcpDescriptorGeneration&) = delete;
    TcpDescriptorGeneration(TcpDescriptorGeneration&&) = delete;
    TcpDescriptorGeneration& operator=(TcpDescriptorGeneration&&) = delete;

    // Physical close happens exactly once, here — but only after every
    // borrowed lease has dropped.
    ~TcpDescriptorGeneration() {
        close_physical();
    }

    [[nodiscard]] int native_handle() const noexcept { return handle_; }

    // Logical close state, guarded by `mutex_` so the state transition and
    // any caller-side bookkeeping serialize. Returns whether THIS call was
    // the first closer; only the first closer runs the close sequence.
    bool mark_closed() {
        std::scoped_lock lock(mutex_);
        if (closed_) {
            return false;
        }
        closed_ = true;
        return true;
    }

    [[nodiscard]] bool is_closed() const {
        std::scoped_lock lock(mutex_);
        return closed_;
    }

    // Cooperative stop source for operations that accept a stop token.
    // The token is lock-free to copy; request_close_stop() is safe to call
    // from any thread, including from close() while a syscall is in flight.
    // Lock-free by design: never takes mutex_ (request_stop can run inside
    // stop-callback machinery while a caller holds mutex_).
    [[nodiscard]] std::stop_token get_token() noexcept { return stop_source_.get_token(); }
    void request_close_stop() noexcept { stop_source_.request_stop(); }

private:
    void close_physical() noexcept {
#ifdef _WIN32
        if (handle_ != INVALID_SOCKET) {
            ::closesocket(handle_);
            handle_ = INVALID_SOCKET;
        }
#else
        if (handle_ >= 0) {
            ::close(handle_);
            handle_ = -1;
        }
#endif
    }

    int handle_;
    mutable std::mutex mutex_;
    bool closed_ = false;
    std::stop_source stop_source_;
};

// Combines a caller-supplied stop token with a descriptor generation's
// close token into one local stop source, so the reactor wait sees a single
// linked token (Q02.4): whichever fires first — caller stop or concurrent
// close — forwards request_stop() to `source_`, and an already-requested
// source is observed immediately by callback construction.
//
// Use ONLY as a named coroutine-frame (or block-scope) local, never as a
// member or heap object:
// - `source_` is declared first, so both callbacks can safely fire during
//   construction (immediate invocation for already-requested tokens).
// - The callbacks are declared after `source_`, so destruction uninstalls
//   them before the source dies; a callback can never observe a destroyed
//   source, and the frame's lifetime guarantees the callbacks and the lease
//   outlive every suspension point.
//
// Lock-free: forwarding runs inside stop-callback machinery, so it must not
// take any mutex.
class LinkedCloseStop {
    // Named forwarding functor: std::stop_callback takes the CALLABLE's type
    // as its template argument, so an unnamed lambda cannot be spelled here.
    struct ForwardStop {
        std::stop_source* source;
        void operator()() const noexcept { source->request_stop(); }
    };

public:
    LinkedCloseStop(std::stop_token caller_token, std::stop_token close_token) {
        caller_cb_.emplace(caller_token, ForwardStop{&source_});
        close_cb_.emplace(close_token, ForwardStop{&source_});
    }

    LinkedCloseStop(const LinkedCloseStop&) = delete;
    LinkedCloseStop& operator=(const LinkedCloseStop&) = delete;
    LinkedCloseStop(LinkedCloseStop&&) = delete;
    LinkedCloseStop& operator=(LinkedCloseStop&&) = delete;

    [[nodiscard]] std::stop_token get_token() noexcept { return source_.get_token(); }

private:
    std::stop_source source_;
    std::optional<std::stop_callback<ForwardStop>> caller_cb_;
    std::optional<std::stop_callback<ForwardStop>> close_cb_;
};

// Unwind a partially constructed descriptor: exactly-once physical close.
// Used on the failure paths that precede generation creation (socket()/
// nonblocking-setup/bind/listen failures), where no lease exists yet.
inline void close_raw_descriptor(int handle) noexcept {
#ifdef _WIN32
    if (handle != INVALID_SOCKET) {
        ::closesocket(handle);
    }
#else
    if (handle >= 0) {
        ::close(handle);
    }
#endif
}

// Cooperative shutdown of a descriptor that is still open, to wake blocked
// or in-flight operations before the physical close. Best-effort:
// not-connected / already-closed descriptors are ignored (the logical close
// state is what callers observe, not this call's result).
inline void shutdown_descriptor(int handle) noexcept {
#ifdef _WIN32
    ::shutdown(handle, SD_BOTH);
#else
    ::shutdown(handle, SHUT_RDWR);
#endif
}

// Shared error mapping for TCP operations. Consolidates the former local
// map_errno_blocking in tcp_socket.cpp; would-block/in-progress map to
// operation_would_block, everything else to the system category.
inline std::error_code map_tcp_errno(int error) {
#ifdef _WIN32
    if (error == WSAEWOULDBLOCK || error == WSAEINPROGRESS) {
        return std::make_error_code(std::errc::operation_would_block);
    }
#else
    if (error == EAGAIN || error == EWOULDBLOCK || error == EINPROGRESS) {
        return std::make_error_code(std::errc::operation_would_block);
    }
#endif
    return std::error_code(error, std::system_category());
}

// Verified nonblocking setup. Returns true only when the descriptor is
// observably in nonblocking mode afterwards (re-read on POSIX; the
// ioctlsocket return value is checked on Windows). On failure the caller
// must close the raw descriptor exactly once and surface the real error.
inline bool set_verified_nonblocking(int handle) {
#ifdef _WIN32
    u_long nonblocking = 1;
    return ::ioctlsocket(handle, FIONBIO, &nonblocking) == 0;
#else
    int flags = ::fcntl(handle, F_GETFL, 0);
    if (flags == -1) {
        return false;
    }
    if (::fcntl(handle, F_SETFL, flags | O_NONBLOCK) == -1) {
        return false;
    }
    // Re-read: the setup is only complete once the flag is observably set.
    flags = ::fcntl(handle, F_GETFL, 0);
    return flags != -1 && (flags & O_NONBLOCK) != 0;
#endif
}

} // namespace modern::net

#endif // MODERN_IO_NET_ASYNC_TCP_DESCRIPTOR_STATE_H