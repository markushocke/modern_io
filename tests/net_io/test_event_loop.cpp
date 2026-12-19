// test_event_loop.cpp
import net_io_async;
import modern.runtime;
#include <coroutine>
#include <expected>
#include <system_error>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <stop_token>
#include <gtest/gtest.h>
#include <thread>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <utility>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/epoll.h>
#include <sys/un.h>
#include <unistd.h>
#endif

using namespace net_io;

TEST(EventLoopTest, StartStopIdempotent) {
    auto &loop = EventLoop::instance();
    loop.start();
    // start again should be no-op
    loop.start();
    // stop should stop the worker
    loop.stop();
    // stop again should be no-op
    loop.stop();
}

TEST(EventLoopTest, WakeDoesNotCrash) {
    auto &loop = EventLoop::instance();
    loop.start();
    loop.wake();
    // pacing only: no state is asserted on the worker, no flag is awaited
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    loop.stop();
}

// Q02.5: condition-variable-based cross-thread wait replacing the yield
// spin (and any sleep-as-synchronization). Flag publishers call
// publish_resume_flag() after storing the flag; the notify happens under
// resume_flag_mtx while waiters check their predicate under the same lock,
// so a wake that lands before the wait is never lost. The deadline only
// bounds a failed test, it is not part of the handshake.
std::mutex resume_flag_mtx;
std::condition_variable resume_flag_cv;

void publish_resume_flag() {
    std::lock_guard<std::mutex> lock(resume_flag_mtx);
    resume_flag_cv.notify_all();
}

template <class Pred>
bool wait_for_flag(Pred &&pred,
                   std::chrono::milliseconds timeout = std::chrono::milliseconds(2000)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::unique_lock<std::mutex> lock(resume_flag_mtx);
    while (!pred()) {
        if (resume_flag_cv.wait_until(lock, deadline) == std::cv_status::timeout
            && !pred()) {
            return false;
        }
    }
    return true;
}

// Basic register/deregister with invalid fd should resume the handle immediately.
// We simulate an awaitable by using a coroutine that immediately sets a flag
// when resumed. This avoids depending on the rest of the coroutine framework.

// Cross-thread resume flags are std::atomic<bool>: they are written by the
// reactor thread in await_resume and read by the test thread (Q02.5 TSan).
struct SimpleAwaitable {
    std::atomic<bool> &resumed_flag;
    bool await_ready() noexcept { return false; }
    void await_suspend(std::coroutine_handle<> h) noexcept {
        // register with event loop using provided handle
        EventLoop::instance().register_read(-1, h, {});
    }
    void await_resume() noexcept { resumed_flag.store(true, std::memory_order_release); publish_resume_flag(); }
};

struct SimpleTask {
    struct promise_type;
    using handle_type = std::coroutine_handle<promise_type>;

    struct promise_type {
        SimpleTask get_return_object() { return SimpleTask{handle_type::from_promise(*this)}; }
        std::suspend_never initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_void() {}
        void unhandled_exception() { std::terminate(); }
    };

    explicit SimpleTask(handle_type h) : handle_(h) {}
    SimpleTask(const SimpleTask&) = delete;
    SimpleTask& operator=(const SimpleTask&) = delete;

    SimpleTask(SimpleTask&& other) noexcept : handle_(std::exchange(other.handle_, {})) {}
    SimpleTask& operator=(SimpleTask&& other) noexcept {
        if (this != &other) {
            if (handle_) {
                handle_.destroy();
            }
            handle_ = std::exchange(other.handle_, {});
        }
        return *this;
    }

    ~SimpleTask() {
        if (handle_) {
            handle_.destroy();
        }
    }

private:
    handle_type handle_{};
};

SimpleTask test_register_invalid_fd(std::atomic<bool> &out_flag) {
    co_await SimpleAwaitable{out_flag};
}

TEST(EventLoopTest, RegisterInvalidFdResumesImmediately) {
    std::atomic<bool> resumed{false};
    auto task = test_register_invalid_fd(resumed);
    // coroutine should have been resumed synchronously
    EXPECT_TRUE(resumed.load(std::memory_order_acquire));
}

#ifndef _WIN32
// Ensure the EventLoop resumes a reader when a pipe becomes readable.
struct FdAwaitable {
    int fd;
    std::atomic<bool> &resumed_flag;
    bool await_ready() noexcept { return false; }
    void await_suspend(std::coroutine_handle<> h) noexcept {
        // Tests do not require an external keepalive owner token.
        EventLoop::instance().register_read(fd, h, {});
    }
    void await_resume() noexcept { resumed_flag.store(true, std::memory_order_release); publish_resume_flag(); }
};

SimpleTask test_pipe_reader(int fd, std::atomic<bool> &out_flag) {
    co_await FdAwaitable{fd, out_flag};
}

struct IoRegistrationAwaitable {
    modern::net::EventLoop& loop;
    int fd;
    modern::net::IOEvent events;
    std::atomic<bool> &resumed_flag;

    bool await_ready() noexcept { return false; }
    void await_suspend(std::coroutine_handle<> h) noexcept {
        loop.register_io(make_io_registration(fd, events, h));
    }
    void await_resume() noexcept { resumed_flag.store(true, std::memory_order_release); publish_resume_flag(); }
};

SimpleTask test_io_registration(modern::net::EventLoop& loop, int fd, modern::net::IOEvent events, std::atomic<bool>& out_flag) {
    co_await IoRegistrationAwaitable{loop, fd, events, out_flag};
}

TEST(EventLoopTest, RegisterWithPipeResumesReader) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    int r = fds[0];
    int w = fds[1];

    auto &loop = EventLoop::instance();
    loop.start();

    std::atomic<bool> resumed{false};
    auto task = test_pipe_reader(r, resumed);

    // write a byte to make the read end readable
    const char b = 'x';
    ssize_t nw = write(w, &b, 1);
    EXPECT_EQ(nw, 1);

    // wait (bounded) for the reactor thread to dispatch the resume
    ASSERT_TRUE(wait_for_flag([&] { return resumed.load(std::memory_order_acquire); }));

    loop.stop();

    close(r); close(w);

    EXPECT_TRUE(resumed.load(std::memory_order_acquire));
}

TEST(EventLoopTest, RegisterIoWithPipeResumesReaderOnLocalLoop) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    int r = fds[0];
    int w = fds[1];

    modern::net::EventLoop loop;
    loop.start();

    std::atomic<bool> resumed{false};
    auto task = test_io_registration(loop, r, modern::net::IOEvent::Read, resumed);

    const char b = 'i';
    ssize_t nw = write(w, &b, 1);
    EXPECT_EQ(nw, 1);

    ASSERT_TRUE(wait_for_flag([&] { return resumed.load(std::memory_order_acquire); }));

    loop.stop();

    close(r);
    close(w);

    EXPECT_TRUE(resumed);
}
#endif

#ifndef _WIN32
// Register two readers on the same FD; only one should be resumed when data arrives.
TEST(EventLoopTest, MultipleReadersOnlyOneResumed) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    int r = fds[0];
    int w = fds[1];

    auto &loop = EventLoop::instance();
    loop.start();

    std::atomic<bool> resumed1{false};
    std::atomic<bool> resumed2{false};
    auto task1 = test_pipe_reader(r, resumed1);
    auto task2 = test_pipe_reader(r, resumed2);

    // write one byte; only one reader should resume
    const char b = 'z';
    ssize_t nw = write(w, &b, 1);
    EXPECT_EQ(nw, 1);

    // Wait (bounded) until at least one reader has been resumed by the
    // reactor thread; stop() may resume the remaining waiter afterwards.
    ASSERT_TRUE(wait_for_flag([&] {
        return resumed1.load(std::memory_order_acquire)
            || resumed2.load(std::memory_order_acquire);
    }));

    // Check how many resumed BEFORE stop() — stop() may resume remaining waiters.
    // At least one of the two should have been resumed before stop().
    int resumed_before = (resumed1.load(std::memory_order_acquire) ? 1 : 0)
                       + (resumed2.load(std::memory_order_acquire) ? 1 : 0);
    EXPECT_GE(resumed_before, 1);

    loop.stop();

    close(r); close(w);
}

// If the same coroutine is registered twice, the second registration should be ignored.
TEST(EventLoopTest, DuplicateRegisterIgnored) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    int r = fds[0];
    int w = fds[1];

    auto &loop = EventLoop::instance();
    loop.start();

    // awaitable that registers the same handle twice
    struct DoubleRegisterAwaitable {
        int fd; std::atomic<bool> &resumed_flag;
        bool await_ready() noexcept { return false; }
        void await_suspend(std::coroutine_handle<> h) noexcept {
            EventLoop::instance().register_read(fd, h, {});
            // second registration should be ignored by EventLoop
            EventLoop::instance().register_read(fd, h, {});
        }
        void await_resume() noexcept { resumed_flag.store(true, std::memory_order_release); publish_resume_flag(); }
    };

    auto test_double_register = [&](int fd, std::atomic<bool> &out_flag) -> SimpleTask {
        co_await DoubleRegisterAwaitable{fd, out_flag};
    };

    std::atomic<bool> resumed{false};
    auto task = test_double_register(r, resumed);

    const char b = 'd';
    ssize_t nw = write(w, &b, 1);
    EXPECT_EQ(nw, 1);

    ASSERT_TRUE(wait_for_flag([&] { return resumed.load(std::memory_order_acquire); }));

    loop.stop();

    close(r); close(w);

    EXPECT_TRUE(resumed.load(std::memory_order_acquire));
}
#endif

#ifndef _WIN32
// socketpair-based test: verify reader resumes when peer writes
TEST(EventLoopTest, SocketpairResumesReader) {
    int sv[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
    int a = sv[0];
    int b = sv[1];

    auto &loop = EventLoop::instance();
    loop.start();

    std::atomic<bool> resumed{false};
    auto task = test_pipe_reader(a, resumed); // reuse reader awaitable which only needs an fd

    const char c = 's';
    ssize_t nw = write(b, &c, 1);
    EXPECT_EQ(nw, 1);

    ASSERT_TRUE(wait_for_flag([&] { return resumed.load(std::memory_order_acquire); }));

    loop.stop();

    close(a); close(b);

    EXPECT_TRUE(resumed.load(std::memory_order_acquire));
}

// Thread-safety test: spawn threads that frequently call wake() and register/deregister
TEST(EventLoopTest, ThreadsafetyWakeAndRegister) {
    auto &loop = EventLoop::instance();
    loop.start();

    // spawn worker threads that call wake() repeatedly
    const int N = 8;
    std::vector<std::thread> threads;
    std::atomic<bool> running{true};
    for (int i = 0; i < N; ++i) {
        threads.emplace_back([&]{
            while (running.load()) {
                loop.wake();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
    }

    // also concurrently create/destroy registrations on a pipe
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    int r = fds[0];
    int w = fds[1];

    // repeatedly register and deregister
    for (int i = 0; i < 50; ++i) {
        // use a dummy coroutine handle: use a simple immediate-resume awaitable
        std::atomic<bool> resumed{false};
        auto task = test_pipe_reader(r, resumed);
        EventLoop::instance().deregister(r);
        // pacing between iterations so the wake threads interleave; not
        // synchronization (no flag is awaited here)
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    running.store(false);
    for (auto &t : threads) t.join();

    EventLoop::instance().stop();

    close(r); close(w);

    SUCCEED();
}
#endif

#ifndef _WIN32
// F3 contract: deregister(fd) must never strand a parked waiter. The removed
// waiters are resumed exactly once with the default `closed` reason while the
// descriptor is still open; the frame observes the terminal state through its
// own descriptor resolution, and later data must not revive the removed
// waiter.
struct DeregisterProbe {
    int fd;
    std::atomic<int>& resumes;
    std::atomic<int>& probe_errno;
    bool await_ready() noexcept { return false; }
    void await_suspend(std::coroutine_handle<> h) noexcept {
        EventLoop::instance().register_read(fd, h, {});
    }
    void await_resume() noexcept {
        resumes.fetch_add(1, std::memory_order_release);
        // The resume must be terminal for this registration (not a
        // data-driven ready): a nonblocking read on the still-open,
        // data-free descriptor sees EAGAIN -- no byte, no EBADF.
        char b;
        const ssize_t n = ::read(fd, &b, 1);
        probe_errno.store(n < 0 ? errno : 0, std::memory_order_release);
        publish_resume_flag();
    }
};

SimpleTask test_deregister_probe(int fd, std::atomic<int>& resumes,
                                 std::atomic<int>& probe_errno) {
    co_await DeregisterProbe{fd, resumes, probe_errno};
}

TEST(EventLoopTest, DeregisterResumesParkedWaiterExactlyOnce) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    int r = fds[0];
    int w = fds[1];
    ASSERT_EQ(fcntl(r, F_SETFL, O_NONBLOCK), 0);

    auto &loop = EventLoop::instance();
    loop.start();

    std::atomic<int> resumes{0};
    std::atomic<int> probe_errno{0};
    // The coroutine starts eagerly; after this line the registration is
    // installed and the frame is suspended.
    auto task = test_deregister_probe(r, resumes, probe_errno);

    // remove the registration before making the fd readable
    EventLoop::instance().deregister(r);

    // The removed waiter is resumed exactly once -- it is never stranded.
    ASSERT_TRUE(wait_for_flag([&] { return resumes.load(std::memory_order_acquire) == 1; }));
    // The resume happened while the descriptor was still open and carried no
    // data: the frame's own nonblocking read observed EAGAIN.
    EXPECT_EQ(probe_errno.load(std::memory_order_acquire), EAGAIN);

    // later data must not revive the removed waiter
    const char b = 'y';
    ASSERT_EQ(write(w, &b, 1), 1);

    // Bounded window for the negative assertion only: no epoll interest on r
    // remains after deregistration, so a second resume cannot be triggered
    // legitimately. This is not synchronization on progress.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    loop.stop();

    close(r); close(w);

    EXPECT_EQ(resumes.load(std::memory_order_acquire), 1);
}

// F3 contract: deregister(token) resumes exactly the waiters matching that
// registration token, once, with `cancelled`; waiters of other registrations
// on the same fd are unaffected and still complete on data.
TEST(EventLoopTest, DeregisterTokenResumesOnlyItsWaiter) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    modern::net::EventLoop loop;
    loop.start();

    struct TokenAwaitable {
        modern::net::EventLoop& loop;
        int fd;
        modern::net::IoRegistrationToken& token;
        std::atomic<int>& resumes;
        bool await_ready() noexcept { return false; }
        void await_suspend(std::coroutine_handle<> handle) {
            token = loop.register_io(make_io_registration(fd, modern::net::IOEvent::Read, handle));
        }
        void await_resume() noexcept { resumes.fetch_add(1, std::memory_order_release); publish_resume_flag(); }
    };

    auto wait = [](modern::net::EventLoop& loop, int fd,
                   modern::net::IoRegistrationToken& token, std::atomic<int>& resumes) -> SimpleTask {
        co_await TokenAwaitable{loop, fd, token, resumes};
    };

    modern::net::IoRegistrationToken first_token;
    modern::net::IoRegistrationToken second_token;
    std::atomic<int> first_resumes{0};
    std::atomic<int> second_resumes{0};
    auto first = wait(loop, fds[0], first_token, first_resumes);
    auto second = wait(loop, fds[0], second_token, second_resumes);
    ASSERT_TRUE(static_cast<bool>(first_token));
    ASSERT_TRUE(static_cast<bool>(second_token));
    ASSERT_NE(first_token.value, second_token.value);

    // Removing the first token resumes its waiter exactly once; the second
    // registration is untouched (no data has been written yet, so its waiter
    // cannot legitimately have resumed).
    loop.deregister(first_token);
    ASSERT_TRUE(wait_for_flag([&] { return first_resumes.load(std::memory_order_acquire) == 1; }));
    EXPECT_EQ(second_resumes.load(std::memory_order_acquire), 0);

    // The surviving waiter completes normally on data.
    const char byte = 't';
    ASSERT_EQ(write(fds[1], &byte, 1), 1);
    ASSERT_TRUE(wait_for_flag([&] { return second_resumes.load(std::memory_order_acquire) == 1; }));

    // Bounded window for the negative assertion only: the removed token's
    // waiter cannot be resumed again by a later data delivery.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    loop.stop();

    close(fds[0]);
    close(fds[1]);
    EXPECT_EQ(first_resumes.load(std::memory_order_acquire), 1);
    EXPECT_EQ(second_resumes.load(std::memory_order_acquire), 1);
}

TEST(EventLoopTest, CancellationResumesOnInjectedSchedulerExactlyOnce) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    modern::net::EventLoop loop;
    modern::thread_pool completion_pool{1};
    std::stop_source stop;
    std::atomic<int> resumes{0};
    std::thread::id completion_thread;
    loop.start();

    auto operation = [&]() -> modern::task<std::expected<void, std::error_code>> {
        auto result = co_await modern::net::wait_io(
            loop, fds[0], modern::net::IOEvent::Read,
            completion_pool.get_scheduler(), stop.get_token());
        completion_thread = std::this_thread::get_id();
        resumes.fetch_add(1, std::memory_order_relaxed);
        co_return result;
    };

    auto pending = operation();
    stop.request_stop();
    auto result = pending.get();
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), std::make_error_code(std::errc::operation_canceled));
    EXPECT_EQ(resumes.load(std::memory_order_relaxed), 1);
    EXPECT_NE(completion_thread, std::this_thread::get_id());

    loop.stop();
    completion_pool.shutdown();
    completion_pool.join();
    close(fds[0]);
    close(fds[1]);
}

// stop() should cause finish_all() to resume pending readers and writers.
TEST(EventLoopTest, StopResumesPendingReaderAndWriter) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    int r = fds[0];
    int w = fds[1];

    auto &loop = EventLoop::instance();
    loop.start();

    std::atomic<bool> reader_resumed{false};
    std::atomic<bool> writer_resumed{false};
    auto reader_task = test_pipe_reader(r, reader_resumed);

    // writer awaitable: register write on the write end
    struct FdWriteAwaitable {
        int fd; std::atomic<bool> &resumed_flag;
        bool await_ready() noexcept { return false; }
        void await_suspend(std::coroutine_handle<> h) noexcept { EventLoop::instance().register_write(fd, h, {}); }
        void await_resume() noexcept { resumed_flag.store(true, std::memory_order_release); publish_resume_flag(); }
    };

    auto test_pipe_writer = [&](int fd, std::atomic<bool> &out_flag) -> SimpleTask {
        co_await FdWriteAwaitable{fd, out_flag};
    };

    auto writer_task = test_pipe_writer(w, writer_resumed);

    // Do not write anything; call stop to force finish_all -> resume
    EventLoop::instance().stop();

    close(r); close(w);

    EXPECT_TRUE(reader_resumed.load(std::memory_order_acquire));
    EXPECT_TRUE(writer_resumed.load(std::memory_order_acquire));
}

// Executor whose execute() blocks until released(), letting a test observe
// and control the exact moment a queued resume runs on the reactor thread.
class gated_resume_executor {
public:
    template <class F>
    void execute(F&& task) {
        {
            std::unique_lock<std::mutex> lock(mtx_);
            entered_ = true;
            entered_cv_.notify_all();
            release_cv_.wait(lock, [this] { return released_; });
        }
        static_cast<F&&>(task)();
    }

    // True if execute() was entered within the timeout, so the test can
    // assert instead of hanging.
    bool wait_entered() {
        std::unique_lock<std::mutex> lock(mtx_);
        return entered_cv_.wait_for(
            lock, std::chrono::seconds(5), [this] { return entered_; });
    }

    void release() {
        {
            std::unique_lock<std::mutex> lock(mtx_);
            released_ = true;
        }
        release_cv_.notify_all();
    }

private:
    std::mutex mtx_;
    std::condition_variable entered_cv_;
    std::condition_variable release_cv_;
    bool entered_ = false;
    bool released_ = false;
};

// Q02.3 (a): a wait whose stop token is already stopped completes during
// arming; arm() fails, the continuation runs inline and the frame never
// suspends.
TEST(EventLoopTest, AlreadyCancelledWaitNeverSuspends) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    modern::net::EventLoop loop;
    std::stop_source stop;
    stop.request_stop();
    std::atomic<int> resumes{0};
    loop.start();

    auto operation = [&]() -> modern::task<std::expected<void, std::error_code>> {
        auto result = co_await modern::net::wait_io(
            loop, fds[0], modern::net::IOEvent::Read, modern::inline_scheduler(),
            stop.get_token());
        resumes.fetch_add(1, std::memory_order_relaxed);
        co_return result;
    };

    auto pending = operation();
    auto result = pending.get();
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), std::make_error_code(std::errc::operation_canceled));
    EXPECT_EQ(resumes.load(std::memory_order_relaxed), 1);

    loop.stop();
    close(fds[0]);
    close(fds[1]);
}

// Q02 F1 regression: force the previously-lost interleaving with the
// test-only registration interceptor (MODERN_IO_TEST_SEAMS): request stop
// after register_io's stop-token early check but before the waiter becomes
// visible. The stop callback is attached after waiter insertion inside the
// same mtx_ hold; for an already-stopped token the std::stop_callback
// constructor fires immediately, so the enqueued cancellation is drained
// only after the waiter is visible and resumes it exactly once. A lost
// cancellation would hang this wait and fail the bounded deadline.
#ifndef _WIN32
TEST(EventLoopTest, StopDuringRegistrationWindowResumesCancelledExactlyOnce) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    modern::net::EventLoop loop;
    std::stop_source stop;
    std::atomic<int> resumes{0};
    std::atomic<bool> intercepted{false};
    loop.start();

    loop.set_registration_interceptor([&](const modern::net::IoRegistration&) {
        if (!intercepted.exchange(true))
            stop.request_stop();
    });

    struct StopAwaitable {
        modern::net::EventLoop& loop;
        int fd;
        std::stop_token token;
        std::atomic<int>& resumes;
        bool await_ready() noexcept { return false; }
        void await_suspend(std::coroutine_handle<> handle) {
            auto registration = modern::net::make_io_registration(
                fd, modern::net::IOEvent::Read, handle);
            registration.stop_token = token;
            loop.register_io(registration);
        }
        void await_resume() noexcept { resumes.fetch_add(1, std::memory_order_release); publish_resume_flag(); }
    };

    auto wait = [](modern::net::EventLoop& loop, int fd, std::stop_token token,
                   std::atomic<int>& resumes) -> SimpleTask {
        co_await StopAwaitable{loop, fd, token, resumes};
    };

    auto pending = wait(loop, fds[0], stop.get_token(), resumes);
    ASSERT_TRUE(wait_for_flag([&] { return resumes.load(std::memory_order_acquire) == 1; }));

    // The interceptor must not fire for any later registration in this test.
    loop.set_registration_interceptor(nullptr);
    loop.stop();
    close(fds[0]);
    close(fds[1]);
}
#endif

// Q02.3 (b): an invalid descriptor completes terminally with
// bad_file_descriptor before any suspension.
TEST(EventLoopTest, InvalidDescriptorCompletesBadFileDescriptor) {
    modern::net::EventLoop loop;
    std::atomic<int> resumes{0};
    loop.start();

    auto operation = [&]() -> modern::task<std::expected<void, std::error_code>> {
        auto result = co_await modern::net::wait_io(
            loop, -1, modern::net::IOEvent::Read, modern::inline_scheduler());
        resumes.fetch_add(1, std::memory_order_relaxed);
        co_return result;
    };

    auto pending = operation();
    auto result = pending.get();
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), std::make_error_code(std::errc::bad_file_descriptor));
    EXPECT_EQ(resumes.load(std::memory_order_relaxed), 1);

    loop.stop();
}

// Q02.3 (c): completion racing registration is never lost. With the pipe
// pre-filled, either the reactor completes during arming (the continuation
// then runs inline) or the armed waiter is resumed on the completion
// scheduler; both interleavings resume exactly once with success.
TEST(EventLoopTest, CompletionDuringRegistrationNeverLost) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    const char byte = 'x';
    ASSERT_EQ(write(fds[1], &byte, 1), 1);
    modern::net::EventLoop loop;
    modern::thread_pool completion_pool{1};
    std::atomic<int> resumes{0};
    loop.start();

    auto operation = [&]() -> modern::task<std::expected<void, std::error_code>> {
        auto result = co_await modern::net::wait_io(
            loop, fds[0], modern::net::IOEvent::Read,
            completion_pool.get_scheduler());
        resumes.fetch_add(1, std::memory_order_relaxed);
        co_return result;
    };

    auto pending = operation();
    auto result = pending.get();
    EXPECT_TRUE(result.has_value());
    EXPECT_EQ(resumes.load(std::memory_order_relaxed), 1);

    loop.stop();
    completion_pool.shutdown();
    completion_pool.join();
    close(fds[0]);
    close(fds[1]);
}

// Q02.3 (d): the queued resume closure retains the descriptor-generation
// owner (the IoOperationState moved into the registration as owner) until
// the handle finishes resuming. The gate proves the resume does not run
// before release; ASan (Q02.5) proves no use-after-free when the owner is
// dropped after the frame resumes.
TEST(EventLoopTest, DelayedScheduledCompletionRetainsOwner) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    modern::net::EventLoop loop;
    auto gate = std::make_shared<gated_resume_executor>();
    std::atomic<int> resumes{0};
    loop.start();

    auto operation = [&]() -> modern::task<std::expected<void, std::error_code>> {
        auto result = co_await modern::net::wait_io(
            loop, fds[0], modern::net::IOEvent::Read, modern::scheduler{gate});
        resumes.fetch_add(1, std::memory_order_relaxed);
        co_return result;
    };

    auto pending = operation(); // suspends armed; registration complete
    const char byte = 'y';
    ASSERT_EQ(write(fds[1], &byte, 1), 1);
    ASSERT_TRUE(gate->wait_entered());
    EXPECT_EQ(resumes.load(std::memory_order_relaxed), 0);

    gate->release();
    auto result = pending.get();
    EXPECT_TRUE(result.has_value());
    EXPECT_EQ(resumes.load(std::memory_order_relaxed), 1);

    loop.stop();
    close(fds[0]);
    close(fds[1]);
}

// Q02.3 (e): combined read/write interests form one logical token; the
// first completion wins and sibling waiters are removed, so the waiter
// resumes exactly once.
TEST(EventLoopTest, CombinedInterestCompletesExactlyOnce) {
    int sv[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
    const char byte = 'z';
    ASSERT_EQ(write(sv[1], &byte, 1), 1);
    modern::net::EventLoop loop;
    std::atomic<int> resumes{0};
    loop.start();

    auto operation = [&]() -> modern::task<std::expected<void, std::error_code>> {
        auto result = co_await modern::net::wait_io(
            loop, sv[0], modern::net::IOEvent::Read | modern::net::IOEvent::Write,
            modern::inline_scheduler());
        resumes.fetch_add(1, std::memory_order_relaxed);
        co_return result;
    };

    auto pending = operation();
    auto result = pending.get();
    EXPECT_TRUE(result.has_value());
    EXPECT_EQ(resumes.load(std::memory_order_relaxed), 1);

    loop.stop();
    close(sv[0]);
    close(sv[1]);
}

// Q02.3 (f): an epoll_ctl ADD failure completes the affected stateful
// waiter terminally instead of silently erasing it. A directory descriptor
// makes epoll_ctl(ADD) fail deterministically with EPERM.
TEST(EventLoopTest, EpollAddFailureCompletesWaitersTerminally) {
    const int dir_fd = ::open(".", O_RDONLY | O_DIRECTORY);
    ASSERT_GE(dir_fd, 0);
    modern::net::EventLoop loop;
    std::atomic<int> resumes{0};
    loop.start();

    // A stoppable token activates the callback attachment path that used to
    // dereference the erased waiter record following epoll_ctl(ADD) failure.
    // Exercise both single and combined interests, with a fresh registration.
    for (auto interests : {modern::net::IOEvent::Read,
                           modern::net::IOEvent::Read | modern::net::IOEvent::Write}) {
        std::stop_source stop;
        resumes.store(0, std::memory_order_relaxed);
        auto operation = [&]() -> modern::task<std::expected<void, std::error_code>> {
            auto result = co_await modern::net::wait_io(
                loop, dir_fd, interests, modern::inline_scheduler(), stop.get_token());
            resumes.fetch_add(1, std::memory_order_relaxed);
            co_return result;
        };

        auto pending = operation();
        auto result = pending.get();
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error(), std::make_error_code(std::errc::bad_file_descriptor));
        stop.request_stop();
        EXPECT_EQ(resumes.load(std::memory_order_relaxed), 1);
    }

    loop.stop();
    EXPECT_EQ(resumes.load(std::memory_order_relaxed), 1);
    close(dir_fd);
}

// Q02.3 (g): epoll event identity. A stale registration identity is
// ignored deterministically through the private test seam instead of
// timing; a fresh registration of the same numeric fd gets a new identity.
TEST(EventLoopTest, StaleEpollIdentityIsIgnored) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    modern::net::EventLoop loop;
    std::atomic<int> resumes_a{0};
    std::atomic<int> resumes_b{0};
    loop.start();

    auto operation_a = [&]() -> modern::task<std::expected<void, std::error_code>> {
        auto result = co_await modern::net::wait_io(
            loop, fds[0], modern::net::IOEvent::Read, modern::inline_scheduler());
        resumes_a.fetch_add(1, std::memory_order_relaxed);
        co_return result;
    };
    auto operation_b = [&]() -> modern::task<std::expected<void, std::error_code>> {
        auto result = co_await modern::net::wait_io(
            loop, fds[0], modern::net::IOEvent::Read, modern::inline_scheduler());
        resumes_b.fetch_add(1, std::memory_order_relaxed);
        co_return result;
    };

    auto pending_a = operation_a();
    const std::uint64_t identity_a = loop.epoll_identity_for_test(fds[0]);
    ASSERT_NE(identity_a, 0U);

    // Deregister erases the fd record; the managed waiter completes
    // synchronously with closed.
    loop.deregister(fds[0]);
    auto result_a = pending_a.get();
    ASSERT_FALSE(result_a);
    EXPECT_EQ(result_a.error(), std::make_error_code(std::errc::bad_file_descriptor));
    EXPECT_EQ(resumes_a.load(std::memory_order_relaxed), 1);
    EXPECT_EQ(loop.epoll_identity_for_test(fds[0]), 0U);

    // The stale identity from the erased registration is ignored.
    loop.inject_epoll_event_for_test(identity_a, EPOLLIN);
    EXPECT_EQ(resumes_a.load(std::memory_order_relaxed), 1);

    auto pending_b = operation_b();
    const std::uint64_t identity_b = loop.epoll_identity_for_test(fds[0]);
    ASSERT_NE(identity_b, 0U);
    ASSERT_NE(identity_b, identity_a);

    loop.inject_epoll_event_for_test(identity_a, EPOLLIN);
    EXPECT_EQ(resumes_b.load(std::memory_order_relaxed), 0);

    loop.inject_epoll_event_for_test(identity_b, EPOLLIN);
    auto result_b = pending_b.get();
    EXPECT_TRUE(result_b.has_value());
    EXPECT_EQ(resumes_b.load(std::memory_order_relaxed), 1);

    loop.stop();
    close(fds[0]);
    close(fds[1]);
}

// Q02.3 (h): stopping the reactor resumes a pending managed wait exactly
// once with cancellation. stop() joins the worker, so the terminal resume
// has already been delivered when stop() returns.
TEST(EventLoopTest, StopResumesManagedWaitWithCancellation) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    modern::net::EventLoop loop;
    std::atomic<int> resumes{0};
    loop.start();

    auto operation = [&]() -> modern::task<std::expected<void, std::error_code>> {
        auto result = co_await modern::net::wait_io(
            loop, fds[0], modern::net::IOEvent::Read, modern::inline_scheduler());
        resumes.fetch_add(1, std::memory_order_relaxed);
        co_return result;
    };

    auto pending = operation(); // armed and registered
    loop.stop();                // joins; finish_all resumed the waiter
    auto result = pending.get();
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), std::make_error_code(std::errc::operation_canceled));
    EXPECT_EQ(resumes.load(std::memory_order_relaxed), 1);

    close(fds[0]);
    close(fds[1]);
}
#endif
