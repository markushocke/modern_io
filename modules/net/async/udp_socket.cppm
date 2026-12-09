module;

#include <coroutine>
#include <system_error>
#include <span>
#include <memory>
#include <cassert>
#include <cstring>
#include <functional>
#include <optional>
#include <cerrno>
#include <iostream>

#if __has_include(<expected>)
#include <expected>
#elif __has_include(<experimental/expected>)
#include <experimental/expected>
namespace std {
    using std::experimental::expected;
    using std::experimental::unexpected;
}
#else
#error "No <expected> header found."
#endif

#ifdef _WIN32
  #define NOMINMAX
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #pragma comment(lib, "ws2_32.lib")
#else
  #include <netdb.h>
  #include <unistd.h>
  #include <errno.h>
  #include <arpa/inet.h>
  #include <fcntl.h>
#endif

export module net_io.async_udp_socket;
import modern_io.connection_arena;
import net_io_base;
import net_io.event_loop;
import net_io.generic_awaiter;
import net_io.async_utils;
import net_io.async_concepts;

namespace modern::net
{

using net_io::invalid_socket;
using net_io::set_socket_option;
using net_io::sock_t;
using net_io::SocketOption;

inline std::error_code map_udp_block(int e) {
#ifdef _WIN32
    if (e == WSAEWOULDBLOCK || e == WSAEINPROGRESS)
        return std::make_error_code(std::errc::operation_would_block);
#else
    if (e == EAGAIN || e == EWOULDBLOCK)
        return std::make_error_code(std::errc::operation_would_block);
#endif
    return std::error_code(e, std::system_category());
}

namespace {
inline std::error_code map_udp_errno(int e) {
#ifdef _WIN32
    if (e == WSAEWOULDBLOCK || e == WSAEINPROGRESS)
        return std::make_error_code(std::errc::operation_would_block);
    if (e == WSAEDESTADDRREQ)
        return std::make_error_code(std::errc::destination_address_required);
    return std::error_code(e, std::system_category());
#else
    switch (e) {
        case EAGAIN:
#if defined(EWOULDBLOCK) && (EWOULDBLOCK != EAGAIN)
        case EWOULDBLOCK:
#endif
        case EINPROGRESS:
            return std::make_error_code(std::errc::operation_would_block);
        case EDESTADDRREQ:
            return std::make_error_code(std::errc::destination_address_required);
        default:
            return std::error_code(e, std::system_category());
    }
#endif
}
} // namespace

export class AsyncUdpSocket : public std::enable_shared_from_this<AsyncUdpSocket> {
    static std::shared_ptr<modern_io::ConnectionArena>
    normalize_arena(std::shared_ptr<modern_io::ConnectionArena> arena) {
        if (arena) {
            return arena;
        }
        return std::make_shared<modern_io::ConnectionArena>();
    }

public:
    explicit AsyncUdpSocket(
        EventReactor& loop = default_event_reactor(),
        std::shared_ptr<modern_io::ConnectionArena> arena = {});

    explicit AsyncUdpSocket(
        EventReactor& loop,
        modern_io::ConnectionArenaSettings arena_settings);

    ~AsyncUdpSocket();

    [[nodiscard]] std::expected<void, std::error_code> bind(const sockaddr_storage& sa, socklen_t len);

    // Optional: already_bound() helper
    bool is_bound() const noexcept { return local_addrlen_ != 0; }

private:
    sock_t fd_{invalid_socket};
    EventReactor* loop_;
    std::shared_ptr<modern_io::ConnectionArena> arena_;
    sockaddr_storage local_addr_{};
    socklen_t local_addrlen_{0};
    sockaddr_storage peer_{}; // target address for send()
    socklen_t peer_len_{0};   // length of the target address
    bool connected_{false};   // Connect wurde aufgerufen

public:
    [[nodiscard]] EventReactor& event_loop() noexcept { return *loop_; }
    [[nodiscard]] const EventReactor& event_loop() const noexcept { return *loop_; }
    [[nodiscard]] modern_io::ConnectionArena& connection_arena() noexcept { return *arena_; }
    [[nodiscard]] const modern_io::ConnectionArena& connection_arena() const noexcept { return *arena_; }
    [[nodiscard]] std::shared_ptr<modern_io::ConnectionArena> connection_arena_handle() const noexcept { return arena_; }

    // UDP connect sets the default target address for send/recv
    [[nodiscard]] auto async_connect(const sockaddr_storage& addr, socklen_t len) {
        struct ConnectAwaiter {
            AsyncUdpSocket* self; // Pointer to the enclosing class
            sock_t& fd;
            const sockaddr_storage& addr;
            socklen_t len;
            bool& connected;
            sockaddr_storage& peer;
            socklen_t& peer_len;
            // Managed operation state: the reactor resumes this frame only
            // through the arming/armed/terminal protocol, so a completion
            // landing during registration cannot resume a frame that has
            // not suspended yet.
            std::shared_ptr<IoOperationState> state_;

            bool await_ready() {
                // create the socket if needed
                if (fd == invalid_socket) {
                    if (!self->ensure_socket(addr.ss_family)) { // self->
                        return true; // Report error immediately
                    }
                }

                // UDP connect blockiert nie wirklich
                int res = ::connect(fd, reinterpret_cast<const sockaddr*>(&addr), len);
                if (res == 0) {
                    connected = true;
                    peer = addr;
                    peer_len = len;
                    return true;
                }

#ifdef _WIN32
                int err = WSAGetLastError();
                if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS)
#else
                int err = errno;
                if (err != EAGAIN && err != EWOULDBLOCK && err != EINPROGRESS)
#endif
                {
                    return true; // Hard error, report immediately
                }

                // store for sendto fallback
                peer = addr;
                peer_len = len;
                return false;
            }

            // Returns false when a completion was already published before
            // this suspension armed the state: the coroutine then continues
            // inline and await_resume() observes the terminal reason instead
            // of suspending on a lost race.
            bool await_suspend(std::coroutine_handle<> h) {
                // Bei UDP connected nach erfolgreichem connect sofort resumieren
                state_ = std::make_shared<IoOperationState>();
                self->event_loop().register_io(
                    make_io_registration(fd, IOEvent::Write, h,
                                         std::shared_ptr<void>{}, state_));
                return state_->arm();
            }

            std::expected<void, std::error_code> await_resume() {
                // A terminal managed reason (cancel / shutdown / fd closed
                // under us) wins over the descriptor probe: never touch the
                // (possibly invalid) fd after close.
                if (state_) {
                    switch (state_->completion()) {
                        case IoCompletion::cancelled:
                        case IoCompletion::reactor_shutdown:
                            return std::unexpected(
                                std::make_error_code(std::errc::operation_canceled));
                        case IoCompletion::closed:
                            return std::unexpected(
                                std::make_error_code(std::errc::bad_file_descriptor));
                        case IoCompletion::ready:
                        case IoCompletion::pending:
                            break;
                    }
                }
#ifdef _WIN32
                int err = 0;
                int len = sizeof(err);
                if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len) < 0) {
                    err = WSAGetLastError();
                }
#else
                int err = 0;
                socklen_t len = sizeof(err);
                if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0) {
                    err = errno;
                }
#endif

                if (err != 0) {
                    return std::unexpected(std::error_code(err, std::system_category()));
                }

                connected = true;
                return {};
            }
        };

        return ConnectAwaiter{
            this, // pass pointer to current instance
            fd_, addr, len, connected_, peer_, peer_len_
        };
    }

    // Manually set the peer (if using connect is not desired)
    void set_peer(const sockaddr_storage& addr, socklen_t len) {
        peer_ = addr;
        peer_len_ = len;
    }

    // Helper functions for async read/write in the GenericAwaiter style

    ssize_t low_level_read(char* data, std::size_t n, std::error_code& ec);

    ssize_t low_level_write(const char* data, std::size_t n, std::error_code& ec);

    [[nodiscard]] auto native_handle() const noexcept { return fd_; }

    // Mid-level read_some/write_some for use by adapters (mirror TCP API)
    [[nodiscard]] std::expected<std::size_t, std::error_code> read_some(std::span<char> buf);

    [[nodiscard]] std::expected<std::size_t, std::error_code> write_some(std::span<const char> buf);

    [[nodiscard]] auto async_read(std::span<char> buf) {
        return read_some_async_on(
            *loop_,
            [this]() -> sock_t { return this->native_handle(); },
            [this, buf](sock_t&) -> std::expected<std::size_t, std::error_code> {
                std::error_code ec;
                auto n = low_level_read(buf.data(), buf.size(), ec);
                if (ec) return std::unexpected(ec);
                return static_cast<std::size_t>(n);
            }
        );
    }

    [[nodiscard]] auto async_write(std::span<const char> buf) {
        return write_some_async_on(
            *loop_,
            [this]() -> sock_t { return this->native_handle(); },
            [this, buf](sock_t&) -> std::expected<std::size_t, std::error_code> {
                std::error_code ec;
                auto n = low_level_write(buf.data(), buf.size(), ec);
                if (ec) return std::unexpected(ec);
                return static_cast<std::size_t>(n);
            }
        );
    }

    bool is_connected() const noexcept { return connected_; }
    bool has_peer() const noexcept { return peer_len_ > 0; }

    void close();

    // Create socket using ensure_socket
    bool ensure_socket(int family = AF_INET);

    // Add these getter methods:
    const sockaddr_storage& peer() const noexcept { 
        return peer_; 
    }
    
    socklen_t peer_length() const noexcept { 
        return peer_len_; 
    }
    
        // (No static_assert here: AsyncUdpSocket API is custom and may not match the generic async concepts exactly.)
    };

    } // namespace modern::net

    export namespace net_io {

    using modern::net::AsyncUdpSocket;

    } // namespace net_io