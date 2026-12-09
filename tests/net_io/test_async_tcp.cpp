#include "tests/test_net_async_helpers.hpp"
#include <gtest/gtest.h>
#include <coroutine>
#include <expected>
#include <system_error>
#include <future>
#include <span>
#include <array>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <cstring>
#include <thread>
#include <string>
#include <chrono>
#include <memory_resource>
#include <fcntl.h>
#include <poll.h>
#include <stop_token>
#include <vector>
#include <cerrno>

import modern.runtime;
import modern_io.connection_arena;
import net_io.async_tcp_server;
import net_io.async_tcp_socket;
import net_io.tcp_endpoint;
import net_io.event_loop;
import net_io.async_utils;
import net_io.async_stream_adapters;

// Use net_io::Task as the coroutine-based helper
using net_io::Task;

class CountingMemoryResource : public std::pmr::memory_resource {
public:
    std::size_t allocation_count = 0;
    std::size_t deallocation_count = 0;

private:
    void* do_allocate(std::size_t bytes, std::size_t alignment) override {
        ++allocation_count;
        return std::pmr::new_delete_resource()->allocate(bytes, alignment);
    }

    void do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override {
        ++deallocation_count;
        std::pmr::new_delete_resource()->deallocate(p, bytes, alignment);
    }

    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
        return this == &other;
    }
};

template<typename Awaitable>
auto sync_run_timeout(Awaitable awaitable, int ms) {
    auto runner = test_helpers::run_awaitable(std::move(awaitable));
    auto fut = std::async(std::launch::async, [runner = std::move(runner)]() mutable {
        return runner.get();
    });
    if (fut.wait_for(std::chrono::milliseconds(ms)) == std::future_status::ready) {
        return fut.get();
    }
    throw std::runtime_error("timeout");
}

static Task<void> accept_and_echo_once(modern::net::AsyncTcpServer& server) {
    auto asp = co_await server.accept();
    EXPECT_TRUE((bool)asp);
    auto server_sock = asp.value();

    char buf[5];

    modern::net::AsyncTcpStreamAdapter stream(server_sock);
    auto r = co_await stream.read_exact_async(std::span<char>(buf, 5));
    EXPECT_TRUE((bool)r);
    EXPECT_EQ(std::string(buf, 5), "hello");

    auto w = co_await stream.write_all_async(std::span<const char>(buf, 5));
    EXPECT_TRUE((bool)w);
}

static Task<void> accept_and_echo_buffered_once(modern::net::AsyncTcpServer& server) {
    auto asp = co_await server.accept();
    EXPECT_TRUE((bool)asp);
    auto server_sock = asp.value();
    EXPECT_NE(server_sock->connection_arena_handle(), nullptr);

    modern::net::AsyncTcpStreamAdapter stream(server_sock);
    EXPECT_EQ(stream.connection_arena_handle().get(), server_sock->connection_arena_handle().get());
    auto input = stream.buffered_input<64>();
    auto output = stream.buffered_output<64>();

    char buf[5];
    std::size_t total = 0;
    while (total < sizeof(buf)) {
        auto r = co_await input.read_async(buf + total, sizeof(buf) - total);
        EXPECT_TRUE((bool)r);
        if (!r || r.value() == 0) {
            co_return;
        }
        total += r.value();
    }

    EXPECT_EQ(std::string(buf, sizeof(buf)), "hello");

    auto w = co_await output.write_async(buf, sizeof(buf));
    EXPECT_TRUE((bool)w);
    if (!w) {
        co_return;
    }
    EXPECT_EQ(w.value(), sizeof(buf));

    auto flush = co_await output.flush_async();
    EXPECT_TRUE((bool)flush);
}

static Task<void> accept_and_check_connection_arena_settings(
    modern::net::AsyncTcpServer& server,
    std::size_t expected_initial_buffer_size) {
    auto asp = co_await server.accept();
    EXPECT_TRUE((bool)asp);
    if (!asp) {
        co_return;
    }

    auto server_sock = asp.value();
    EXPECT_NE(server_sock->connection_arena_handle(), nullptr);
    EXPECT_EQ(server_sock->connection_arena().initial_buffer_size(), expected_initial_buffer_size);

    modern::net::AsyncTcpStreamAdapter stream(server_sock);
    EXPECT_EQ(stream.connection_arena_handle().get(), server_sock->connection_arena_handle().get());
}

TEST(AsyncTcpTest, AcceptAndEcho) {
    // Ensure network initialization on Windows
    test_helpers::NetInit netinit;

    // Start the EventLoop (background poller thread)
    net_io::EventLoop& loop = net_io::EventLoop::instance();
    loop.start();

    // Start the TCP server
    modern::net::AsyncTcpServer server;
    uint16_t port = net_io::get_free_tcp_port();
    net_io::TcpEndpoint server_ep("127.0.0.1", port);
    auto start_res = server.start(server_ep, 1);
    ASSERT_TRUE((bool)start_res);

    auto task = accept_and_echo_once(server);

    // Create a blocking client and connect to trigger the server accept
    int c = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
    int rc = ::connect(c, reinterpret_cast<sockaddr*>(&sa), sizeof(sa));
    ASSERT_EQ(rc, 0);

    // Send the message to the server to drive the coroutine
    const char* msg = "hello";
    ::send(c, msg, 5, 0);

    task.get();


    // Receive echoed data from the server
    char rbuf[32];
    int rn = ::recv(c, rbuf, sizeof(rbuf), 0);
    ASSERT_EQ(rn, 5);
    ASSERT_EQ(std::string(rbuf, rn), "hello");

    // Close client socket
#if defined(_WIN32)
    ::closesocket(c);
#else
    ::close(c);
#endif

    // Stop the server and EventLoop
    server.stop();
    loop.stop();
}

TEST(AsyncTcpTest, AcceptAndEchoWithInjectedLoop) {
    test_helpers::NetInit netinit;

    net_io::EventLoop loop;
    loop.start();

    modern::net::AsyncTcpServer server(loop);
    uint16_t port = net_io::get_free_tcp_port();
    net_io::TcpEndpoint server_ep("127.0.0.1", port);
    auto start_res = server.start(server_ep, 1);
    ASSERT_TRUE((bool)start_res);

    auto task = accept_and_echo_once(server);

    int c = ::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(c, 0);

    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
    int rc = ::connect(c, reinterpret_cast<sockaddr*>(&sa), sizeof(sa));
    ASSERT_EQ(rc, 0);

    const char* msg = "hello";
    ::send(c, msg, 5, 0);

    task.get();

    char rbuf[32];
    int rn = ::recv(c, rbuf, sizeof(rbuf), 0);
    ASSERT_EQ(rn, 5);
    ASSERT_EQ(std::string(rbuf, rn), "hello");

#if defined(_WIN32)
    ::closesocket(c);
#else
    ::close(c);
#endif

    server.stop();
    loop.stop();
}

TEST(AsyncTcpTest, AsyncConnectWithInjectedLoop) {
    test_helpers::NetInit netinit;

    net_io::EventLoop loop;
    loop.start();

    int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(listener, 0);

    int reuse = 1;
    ASSERT_EQ(::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)), 0);

    uint16_t port = net_io::get_free_tcp_port();
    sockaddr_in server_addr{};
    server_addr.sin_family = AF_INET;
    server_addr.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &server_addr.sin_addr);

    ASSERT_EQ(::bind(listener, reinterpret_cast<sockaddr*>(&server_addr), sizeof(server_addr)), 0);
    ASSERT_EQ(::listen(listener, 1), 0);

    auto accept_future = std::async(std::launch::async, [listener]() {
        sockaddr_in peer{};
        socklen_t peer_len = sizeof(peer);
        int accepted = ::accept(listener, reinterpret_cast<sockaddr*>(&peer), &peer_len);
        if (accepted >= 0) {
            ::close(accepted);
        }
        return accepted;
    });

    modern::net::AsyncTcpSocket client(loop);
    sockaddr_storage target{};
    auto* target_in = reinterpret_cast<sockaddr_in*>(&target);
    target_in->sin_family = AF_INET;
    target_in->sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &target_in->sin_addr);

    auto connect_res = sync_run_timeout(client.async_connect(target, sizeof(sockaddr_in)), 2000);
    ASSERT_TRUE((bool)connect_res);

    ASSERT_EQ(accept_future.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    ASSERT_GE(accept_future.get(), 0);

    client.close();
    ::close(listener);
    loop.stop();
}

TEST(AsyncTcpTest, AcceptUsesConfiguredConnectionArenaSettings) {
    test_helpers::NetInit netinit;

    net_io::EventLoop loop;
    loop.start();

    CountingMemoryResource upstream;
    modern::net::AsyncTcpServer server(loop, modern_io::ConnectionArenaSettings{256, &upstream});
    uint16_t port = net_io::get_free_tcp_port();
    net_io::TcpEndpoint server_ep("127.0.0.1", port);
    auto start_res = server.start(server_ep, 1);
    ASSERT_TRUE((bool)start_res);

    auto task = accept_and_check_connection_arena_settings(server, 256);

    int c = ::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(c, 0);

    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
    int rc = ::connect(c, reinterpret_cast<sockaddr*>(&sa), sizeof(sa));
    ASSERT_EQ(rc, 0);

    task.get();

#if defined(_WIN32)
    ::closesocket(c);
#else
    ::close(c);
#endif

    server.stop();
    loop.stop();
}

TEST(AsyncTcpTest, BufferedAdapterUsesSharedConnectionArena) {
    test_helpers::NetInit netinit;

    net_io::EventLoop loop;
    loop.start();

    modern::net::AsyncTcpServer server(loop);
    uint16_t port = net_io::get_free_tcp_port();
    net_io::TcpEndpoint server_ep("127.0.0.1", port);
    auto start_res = server.start(server_ep, 1);
    ASSERT_TRUE((bool)start_res);

    auto task = accept_and_echo_buffered_once(server);

    int c = ::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(c, 0);

    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
    int rc = ::connect(c, reinterpret_cast<sockaddr*>(&sa), sizeof(sa));
    ASSERT_EQ(rc, 0);

    const char* msg = "hello";
    ::send(c, msg, 5, 0);

    task.get();

    char rbuf[32];
    int rn = ::recv(c, rbuf, sizeof(rbuf), 0);
    ASSERT_EQ(rn, 5);
    ASSERT_EQ(std::string(rbuf, rn), "hello");

#if defined(_WIN32)
    ::closesocket(c);
#else
    ::close(c);
#endif

    server.stop();
    loop.stop();
}

#ifndef _WIN32
TEST(AsyncTcpTest, StopClearsPendingAcceptRegistration) {
    test_helpers::NetInit netinit;

    net_io::EventLoop& loop = net_io::EventLoop::instance();
    loop.start();

    modern::net::AsyncTcpServer first_server;
    uint16_t first_port = net_io::get_free_tcp_port();
    auto first_start = first_server.start(net_io::TcpEndpoint("127.0.0.1", first_port), 1);
    ASSERT_TRUE((bool)first_start);

    const int stale_fd = first_server.native_handle();
    {
        // Eager task: the accept registration exists before stop() below.
        auto pending_accept = first_server.accept();
        ASSERT_FALSE(pending_accept.ready());
        first_server.stop();
        // Observe the parked accept's actual terminal result (stop resumes
        // it with operation_canceled) instead of detaching.
        auto result = pending_accept.get();
        ASSERT_FALSE((bool)result);
        EXPECT_EQ(result.error(), std::make_error_code(std::errc::operation_canceled));
        // Scope exit destroys the accept frame, dropping its generation
        // lease; the stale listening descriptor is physically closed here,
        // before the fd-reuse loop below.
    }

    bool reused_fd = false;
    for (int attempt = 0; attempt < 16 && !reused_fd; ++attempt) {
        modern::net::AsyncTcpServer second_server;
        uint16_t second_port = net_io::get_free_tcp_port();
        auto second_start = second_server.start(net_io::TcpEndpoint("127.0.0.1", second_port), 1);
        ASSERT_TRUE((bool)second_start);

        if (second_server.native_handle() != stale_fd) {
            second_server.stop();
            continue;
        }

        reused_fd = true;
        auto task = accept_and_echo_once(second_server);

        int c = ::socket(AF_INET, SOCK_STREAM, 0);
        ASSERT_GE(c, 0);

        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(second_port);
        inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);

        int rc = ::connect(c, reinterpret_cast<sockaddr*>(&sa), sizeof(sa));
        ASSERT_EQ(rc, 0);

        const char* msg = "hello";
        ::send(c, msg, 5, 0);

        task.get();

        char rbuf[32];
        int rn = ::recv(c, rbuf, sizeof(rbuf), 0);
        ASSERT_EQ(rn, 5);
        ASSERT_EQ(std::string(rbuf, rn), "hello");

        ::close(c);
        second_server.stop();
    }

    EXPECT_TRUE(reused_fd) << "expected the OS to reuse the closed listening fd during regression test";
    loop.stop();
}

TEST(AsyncTcpTest, StopResumesPendingAcceptWithOperationCanceled) {
    test_helpers::NetInit netinit;
    net_io::EventLoop& loop = net_io::EventLoop::instance();
    loop.start();

    modern::net::AsyncTcpServer server;
    uint16_t port = net_io::get_free_tcp_port();
    auto start_res = server.start(net_io::TcpEndpoint("127.0.0.1", port), 1);
    ASSERT_TRUE((bool)start_res);

    // Eager task: accept() runs until the wait_io suspension, so the
    // registration exists before stop() below.
    auto task = server.accept();
    ASSERT_FALSE(task.ready());

    // Explicit stop deregisters the parked waiter with
    // IoCompletion::cancelled; the terminal result must be
    // operation_canceled (not a hang, not bad_file_descriptor).
    server.stop();

    auto result = task.get();
    ASSERT_FALSE((bool)result);
    EXPECT_EQ(result.error(), std::make_error_code(std::errc::operation_canceled));

    loop.stop();
}

TEST(AsyncTcpTest, RestartAfterStopReusesListeningState) {
    test_helpers::NetInit netinit;
    net_io::EventLoop& loop = net_io::EventLoop::instance();
    loop.start();

    modern::net::AsyncTcpServer server;
    uint16_t port = net_io::get_free_tcp_port();
    ASSERT_TRUE((bool)server.start(net_io::TcpEndpoint("127.0.0.1", port), 1));
    server.stop();
    // stop() detached the generation, so the server is reusable.
    ASSERT_TRUE((bool)server.start(net_io::TcpEndpoint("127.0.0.1", port), 1));
    EXPECT_NE(server.native_handle(), modern::net::invalid_socket);

    auto task = accept_and_echo_once(server);
    int c = ::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(c, 0);
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
    ASSERT_EQ(::connect(c, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)), 0);
    const char* msg = "hello";
    ASSERT_EQ(::send(c, msg, 5, 0), 5);
    task.get();
    char rbuf[32];
    int rn = ::recv(c, rbuf, sizeof(rbuf), 0);
    ASSERT_EQ(rn, 5);
    ASSERT_EQ(std::string(rbuf, rn), "hello");
    ::close(c);

    server.stop();
    loop.stop();
}

TEST(AsyncTcpTest, AcceptBeforeStartRejectsWithBadFileDescriptor) {
    test_helpers::NetInit netinit;
    net_io::EventLoop& loop = net_io::EventLoop::instance();
    loop.start();

    modern::net::AsyncTcpServer server;
    auto task = server.accept();
    ASSERT_TRUE(task.ready());
    auto result = task.get();
    ASSERT_FALSE((bool)result);
    EXPECT_EQ(result.error(), std::make_error_code(std::errc::bad_file_descriptor));

    loop.stop();
}

namespace {

// F8: deterministic, fully local replacement for an external blackhole
// address. A loopback listener with backlog 0 plus one filler connection that
// completes the three-way handshake (poll-synchronized on the writable edge,
// no sleeps) saturates the accept queue. On Linux the kernel then stops
// completing new connections (SYNs are dropped), so a connect() to the
// listener stays EINPROGRESS in SYN_SENT and never becomes writable — the
// exact parked-interleaving precondition a regression test needs, without
// reaching an external network.
class ParkedConnectFixture {
public:
    ParkedConnectFixture() = default;
    ParkedConnectFixture(const ParkedConnectFixture&) = delete;
    ParkedConnectFixture& operator=(const ParkedConnectFixture&) = delete;
    ~ParkedConnectFixture() {
        for (int fd : fillers_) {
            ::close(fd);
        }
        if (listener_ >= 0) {
            ::close(listener_);
        }
    }

    // Arms the listener and the queue-saturating filler. Returns false when
    // any setup step fails or the filler did not reach ESTABLISHED within
    // the bounded poll window; callers must treat false as a test failure.
    bool arm() {
        listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listener_ < 0) return false;
        const int one = 1;
        ::setsockopt(listener_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in sin{};
        sin.sin_family = AF_INET;
        if (::inet_pton(AF_INET, "127.0.0.1", &sin.sin_addr) != 1) return false;
        sin.sin_port = 0;
        if (::bind(listener_, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin)) < 0) {
            return false;
        }
        socklen_t len = sizeof(sin);
        if (::getsockname(listener_, reinterpret_cast<sockaddr*>(&sin), &len) < 0) {
            return false;
        }
        // backlog 0: one completed handshake fills the accept queue.
        if (::listen(listener_, 0) < 0) return false;

        const int filler = nonblocking_loopback_connect(sin.sin_port);
        if (filler < 0) return false;
        pollfd pfd{filler, POLLOUT, 0};
        if (::poll(&pfd, 1, 2000) != 1) {
            ::close(filler);
            return false;
        }
        int so_error = -1;
        socklen_t err_len = sizeof(so_error);
        if (::getsockopt(filler, SOL_SOCKET, SO_ERROR, &so_error, &err_len) < 0 ||
            so_error != 0) {
            ::close(filler);
            return false;
        }
        fillers_.push_back(filler);

        sockaddr_in target{};
        target.sin_family = AF_INET;
        target.sin_addr.s_addr = sin.sin_addr.s_addr;
        target.sin_port = sin.sin_port;
        std::memcpy(&addr_, &target, sizeof(target));
        addr_len_ = static_cast<socklen_t>(sizeof(target));
        return true;
    }

    [[nodiscard]] const sockaddr_storage& addr() const noexcept { return addr_; }
    [[nodiscard]] socklen_t addr_len() const noexcept { return addr_len_; }

private:
    static int nonblocking_loopback_connect(std::uint16_t port) {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return -1;
        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
            ::close(fd);
            return -1;
        }
        sockaddr_in sin{};
        sin.sin_family = AF_INET;
        if (::inet_pton(AF_INET, "127.0.0.1", &sin.sin_addr) != 1) {
            ::close(fd);
            return -1;
        }
        sin.sin_port = port;
        if (::connect(fd, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin)) == 0) {
            // Already completed; still a valid queue occupant.
            return fd;
        }
        if (errno == EINPROGRESS) return fd;
        ::close(fd);
        return -1;
    }

    int listener_ = -1;
    std::vector<int> fillers_;
    sockaddr_storage addr_{};
    socklen_t addr_len_ = 0;
};

// Fill this socket's send buffer so a ::send() reports EAGAIN (the peer's
// receive window bounds AF_UNIX flow control, hence both sides are sized).
// Returns true when EAGAIN was observed.
static bool prefill_send_buffer_to_eagain(int fd, int peer_fd) {
    int size = 2048;
    ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
    ::setsockopt(peer_fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
    int flags = ::fcntl(fd, F_GETFL, 0);
    EXPECT_GE(flags, 0);
    EXPECT_EQ(::fcntl(fd, F_SETFL, flags | O_NONBLOCK), 0);
    std::vector<char> chunk(1024);
    for (int i = 0; i < 4096; ++i) {
        const auto sent = ::send(fd, chunk.data(), chunk.size(), MSG_NOSIGNAL);
        if (sent < 0) {
            if (errno == EAGAIN) {
                return true;
            }
            EXPECT_EQ(errno, EAGAIN);
            return false;
        }
    }
    return false;
}

} // namespace

// Plan Q02.4.4: simultaneous close vs. a blocked managed read. The close
// token must resume the parked operation with a terminal error; the caller
// sees bad_file_descriptor and no second completion is delivered.
TEST(AsyncTcpTest, CloseResumesParkedManagedReadWithBadFileDescriptor) {
    test_helpers::NetInit netinit;
    net_io::EventLoop& loop = net_io::EventLoop::instance();
    loop.start();

    int sv[2] = {-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
    modern::net::AsyncTcpSocket client(sv[0], false, loop);

    std::array<char, 16> buf{};
    std::stop_source source;
    auto pending = client.async_read(std::span<char>(buf.data(), buf.size()),
                                     modern::inline_scheduler(), source.get_token());
    ASSERT_FALSE(pending.ready()) << "expected the read to park on an idle socket";

    client.close();
    auto result = pending.get();
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), std::make_error_code(std::errc::bad_file_descriptor));

    ::close(sv[1]);
    loop.stop();
}

// Plan Q02.4.4: simultaneous close vs. a blocked managed write. Same
// terminal contract as the read case, with a real EAGAIN wait.
TEST(AsyncTcpTest, CloseResumesParkedManagedWriteWithBadFileDescriptor) {
    test_helpers::NetInit netinit;
    net_io::EventLoop& loop = net_io::EventLoop::instance();
    loop.start();

    int sv[2] = {-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
    ASSERT_TRUE(prefill_send_buffer_to_eagain(sv[0], sv[1]));
    modern::net::AsyncTcpSocket client(sv[0], false, loop);

    std::stop_source source;
    std::vector<char> payload(8192);
    auto pending = client.async_write(std::span<const char>(payload.data(), payload.size()),
                                      modern::inline_scheduler(), source.get_token());
    ASSERT_FALSE(pending.ready()) << "expected the write to park on a full send buffer";

    client.close();
    auto result = pending.get();
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), std::make_error_code(std::errc::bad_file_descriptor));

    ::close(sv[1]);
    loop.stop();
}

// Plan Q02.4.4: caller stop races a parked managed accept. The linked token
// resumes the parked accept exactly once with operation_canceled; server
// stop() afterwards is still clean.
TEST(AsyncTcpTest, CallerStopResumesPendingManagedAcceptWithOperationCanceled) {
    test_helpers::NetInit netinit;
    net_io::EventLoop& loop = net_io::EventLoop::instance();
    loop.start();

    modern::net::AsyncTcpServer server;
    uint16_t port = net_io::get_free_tcp_port();
    ASSERT_TRUE((bool)server.start(net_io::TcpEndpoint("127.0.0.1", port), 1));

    std::stop_source source;
    auto pending = server.accept(modern::inline_scheduler(), source.get_token());
    ASSERT_FALSE(pending.ready()) << "expected accept to park with no pending connection";

    source.request_stop();
    auto result = pending.get();
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), std::make_error_code(std::errc::operation_canceled));

    server.stop();
    loop.stop();
}

// Plan Q02.4.4: caller stop races a parked managed read; the operation ends
// with operation_canceled (no close is involved).
TEST(AsyncTcpTest, CallerStopResumesParkedManagedReadWithOperationCanceled) {
    test_helpers::NetInit netinit;
    net_io::EventLoop& loop = net_io::EventLoop::instance();
    loop.start();

    int sv[2] = {-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
    modern::net::AsyncTcpSocket client(sv[0], false, loop);

    std::array<char, 16> buf{};
    std::stop_source source;
    auto pending = client.async_read(std::span<char>(buf.data(), buf.size()),
                                     modern::inline_scheduler(), source.get_token());
    ASSERT_FALSE(pending.ready()) << "expected the read to park on an idle socket";

    source.request_stop();
    auto result = pending.get();
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), std::make_error_code(std::errc::operation_canceled));

    ::close(sv[1]);
    loop.stop();
}

// Plan Q02.4.4: caller stop races a parked managed write; same contract as
// the read case.
TEST(AsyncTcpTest, CallerStopResumesParkedManagedWriteWithOperationCanceled) {
    test_helpers::NetInit netinit;
    net_io::EventLoop& loop = net_io::EventLoop::instance();
    loop.start();

    int sv[2] = {-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
    ASSERT_TRUE(prefill_send_buffer_to_eagain(sv[0], sv[1]));
    modern::net::AsyncTcpSocket client(sv[0], false, loop);

    std::stop_source source;
    std::vector<char> payload(8192);
    auto pending = client.async_write(std::span<const char>(payload.data(), payload.size()),
                                      modern::inline_scheduler(), source.get_token());
    ASSERT_FALSE(pending.ready()) << "expected the write to park on a full send buffer";

    source.request_stop();
    auto result = pending.get();
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), std::make_error_code(std::errc::operation_canceled));

    ::close(sv[1]);
    loop.stop();
}

// Plan Q02.4.4: close races a blocked managed connect. The parked connect
// must terminate with a terminal error (the close path wins the race, or the
// caller-stop path applies), without hanging or leaking the descriptor.
TEST(AsyncTcpTest, CloseResumesBlockedManagedConnectWithTerminalError) {
    test_helpers::NetInit netinit;
    net_io::EventLoop& loop = net_io::EventLoop::instance();
    loop.start();

    // F8: a locally parked connect (saturated accept queue, no external
    // address) provides the deterministic precondition for this race.
    ParkedConnectFixture fixture;
    ASSERT_TRUE(fixture.arm()) << "failed to arm the parked-connect fixture";
    modern::net::AsyncTcpSocket client;
    std::stop_source source;

    auto pending = client.async_connect(fixture.addr(), fixture.addr_len(),
                                        modern::inline_scheduler(), source.get_token());
    ASSERT_FALSE(pending.ready()) << "expected connect to park in SYN_SENT";

    client.close();
    auto result = pending.get();
    ASSERT_FALSE(result.has_value());
    EXPECT_TRUE(result.error() == std::make_error_code(std::errc::bad_file_descriptor) ||
                result.error() == std::make_error_code(std::errc::operation_canceled))
        << "unexpected error: " << result.error().message();

    loop.stop();
}

// Plan Q02.4.4: caller stop races a blocked managed connect; the linked
// token resumes the parked connect with operation_canceled exactly once.
TEST(AsyncTcpTest, CallerStopResumesBlockedConnectWithOperationCanceled) {
    test_helpers::NetInit netinit;
    net_io::EventLoop& loop = net_io::EventLoop::instance();
    loop.start();

    ParkedConnectFixture fixture;
    ASSERT_TRUE(fixture.arm()) << "failed to arm the parked-connect fixture";
    modern::net::AsyncTcpSocket client;
    std::stop_source source;

    auto pending = client.async_connect(fixture.addr(), fixture.addr_len(),
                                        modern::inline_scheduler(), source.get_token());
    ASSERT_FALSE(pending.ready()) << "expected connect to park in SYN_SENT";

    source.request_stop();
    auto result = pending.get();
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), std::make_error_code(std::errc::operation_canceled));

    loop.stop();
}

// Plan Q02.4.4: fd-reuse safety. After the generation drained (the frame is
// destroyed on completion), the kernel may hand the same fd number to a new
// socket; operations on the replacement descriptor must work and must not be
// confused with the stale registration. Never dup2: real kernel allocation
// only, bounded reclaim loop.
TEST(AsyncTcpTest, FdReuseAfterManagedOpFrameDrain) {
    test_helpers::NetInit netinit;
    net_io::EventLoop& loop = net_io::EventLoop::instance();
    loop.start();

    int sv[2] = {-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
    const int stale_fd = sv[0];

    {
        modern::net::AsyncTcpSocket client(stale_fd, false, loop);
        std::array<char, 16> buf{};
        std::stop_source source;
        auto pending = client.async_read(std::span<char>(buf.data(), buf.size()),
                                         modern::inline_scheduler(), source.get_token());
        ASSERT_FALSE(pending.ready()) << "expected the read to park on an idle socket";

        // Probe while the frame is parked: allocate a throwaway socket; if the
        // kernel hands out stale_fd the descriptor is not yet reusable, so
        // close it and retry.
        int probe = ::socket(AF_INET, SOCK_STREAM, 0);
        ASSERT_GE(probe, 0);
        EXPECT_NE(probe, stale_fd)
            << "stale fd was handed out while the generation still held it";
        ::close(probe);

        client.close();
        auto result = pending.get();
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error(), std::make_error_code(std::errc::bad_file_descriptor));
    }
    // Generation drained; bounded loop to reclaim the exact fd number.
    bool reused = false;
    std::vector<int> held;
    for (int i = 0; i < 256; ++i) {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        ASSERT_GE(fd, 0);
        held.push_back(fd);
        if (fd == stale_fd) {
            reused = true;
            break;
        }
    }
    EXPECT_TRUE(reused) << "stale fd number was not reclaimed within 256 allocations";

    // End-to-end on EXACTLY the reclaimed descriptor: a blocking loopback
    // connection on stale_fd proves the kernel handed that number out again,
    // then a replacement AsyncTcpSocket performs managed read/write I/O on
    // the same fd while the peer verifies both directions. The replacement
    // must see no stale registrations or completions. No dup2 anywhere.
    int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(listener, 0);
    sockaddr_in listen_addr{};
    listen_addr.sin_family = AF_INET;
    ASSERT_EQ(::inet_pton(AF_INET, "127.0.0.1", &listen_addr.sin_addr), 1);
    listen_addr.sin_port = 0;
    ASSERT_EQ(::bind(listener, reinterpret_cast<const sockaddr*>(&listen_addr),
                     sizeof(listen_addr)), 0);
    socklen_t listen_len = sizeof(listen_addr);
    ASSERT_EQ(::getsockname(listener, reinterpret_cast<sockaddr*>(&listen_addr),
                            &listen_len), 0);
    ASSERT_EQ(::listen(listener, 1), 0);

    ASSERT_EQ(::connect(stale_fd, reinterpret_cast<const sockaddr*>(&listen_addr),
                        sizeof(listen_addr)), 0)
        << "blocking loopback connect on the reclaimed fd failed";
    const int peer = ::accept(listener, nullptr, nullptr);
    ASSERT_GE(peer, 0);

    {
        modern::net::AsyncTcpSocket replacement(stale_fd, false, loop);
        ASSERT_EQ(::send(peer, "hello", 5, 0), 5);
        std::stop_source source;
        std::array<char, 16> buf{};
        auto read_pending = replacement.async_read(std::span<char>(buf.data(), buf.size()),
                                                   modern::inline_scheduler(),
                                                   source.get_token());
        ASSERT_TRUE(read_pending.ready()) << "read should complete with data pending";
        auto read_result = read_pending.get();
        ASSERT_TRUE(read_result.has_value());
        EXPECT_EQ(*read_result, 5);
        EXPECT_EQ(std::string(buf.data(), 5), "hello");

        const char msg[] = "bye";
        auto write_pending = replacement.async_write(
            std::span<const char>(msg, sizeof(msg)), modern::inline_scheduler(),
            source.get_token());
        ASSERT_TRUE(write_pending.ready()) << "write should complete synchronously";
        auto write_result = write_pending.get();
        ASSERT_TRUE(write_result.has_value());
        EXPECT_EQ(*write_result, sizeof(msg));
    }
    // Scope exit ran the replacement's destructor: close() detached and the
    // generation physically closed stale_fd exactly once.

    char ack[16]{};
    const auto ack_len = ::recv(peer, ack, sizeof(ack), 0);
    ASSERT_EQ(ack_len, 4) << "peer should receive the managed write";
    EXPECT_EQ(std::string(ack, 4), std::string("bye", 4));

    for (int fd : held) {
        if (fd != stale_fd) {
            ::close(fd);
        }
    }
    ::close(peer);
    ::close(listener);
    ::close(sv[1]);
    loop.stop();
}

#endif
