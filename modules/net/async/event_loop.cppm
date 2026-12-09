module;

#include <coroutine>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <atomic>
#include <system_error>
#include <vector>
#include <deque>
#include <cassert>
#include <iostream>
#include <cstdlib>
#include <unordered_set>
#include <sstream>
#include <mutex>

#if defined(_WIN32)
  #include <winsock2.h>
  #include <windows.h>
#else
    #include <sys/epoll.h>
    #include <unistd.h>
    #include <fcntl.h>
  #include <errno.h>
  #include <sys/eventfd.h>
#endif

export module net_io.event_loop;

export import net_io.async_concepts;

namespace modern::net {

struct FdWaiters {
    // Store coroutine handle + strong ownership token. Keeping a strong
    // reference ensures the awaiter object remains alive until we resume it,
    // which prevents races where handles point at destroyed coroutine frames.
    struct waiter {
        IoRegistrationToken token{};
        std::coroutine_handle<> handle{};
        std::shared_ptr<void> owner{};
        modern::scheduler completion_scheduler{};
        std::shared_ptr<IoOperationState> operation_state{};
        std::shared_ptr<void> cancellation_callback{};
    };
    std::deque<waiter> readers;
    std::deque<waiter> writers;
    uint32_t current_mask{0}; // epoll registration mask
    // Identity of the current epoll ADD for this descriptor (0 when not
    // registered). Re-ADD of the same numeric fd gets a fresh identity,
    // so events from a previous incarnation are rejected as stale.
    std::uint64_t epoll_identity{0};
};

export class EventLoop final : public EventReactor {
public:
    // Legacy convenience singleton for existing call sites.
    // New integrations should inject an EventReactor explicitly.
    static EventLoop& instance();

    // Start the event loop (idempotent)
    void start();

    // Stop the event loop and wake the poller
    void stop();

    // Manual wake to make newly registered FDs visible to the poller
    void wake();

    static bool debug_enabled() noexcept;

    static void debug_log(const std::string &s);

    // Register read interest for fd
    [[nodiscard]] IoRegistrationToken register_read(
        int fd, std::coroutine_handle<> h, std::shared_ptr<void> owner = {},
        modern::scheduler completion_scheduler = {}, IoRegistrationToken token = {},
        std::shared_ptr<IoOperationState> operation_state = {});

    // Register write interest for fd
    [[nodiscard]] IoRegistrationToken register_write(
        int fd, std::coroutine_handle<> h, std::shared_ptr<void> owner = {},
        modern::scheduler completion_scheduler = {}, IoRegistrationToken token = {},
        std::shared_ptr<IoOperationState> operation_state = {});

    [[nodiscard]] IoRegistrationToken register_io(const IoRegistration& registration) override;

    template<NativeIoHandle T>
    [[nodiscard]] IoRegistrationToken register_io(T& io_device, IOEvent events, std::coroutine_handle<> resume_handle, std::shared_ptr<void> owner = {}) {
        return register_io(make_io_registration(io_device, events, resume_handle, std::move(owner)));
    }

    void deregister(IoRegistrationToken token) override;

    // Remove all registrations for fd, resuming stateful waiters with reason
    void deregister(int fd, IoCompletion reason = IoCompletion::closed) override;

    [[nodiscard]] bool is_debug_enabled() const noexcept override;

    EventLoop();
    explicit EventLoop(IoDiagnostics diagnostics);

    // Setup only: call before sharing/starting the reactor. Not a runtime setter.
    void set_diagnostics(IoDiagnostics diagnostics);
    [[nodiscard]] bool diagnostics_enabled(IoLogLevel level) const noexcept override;
    void log(IoLogLevel level, std::string_view message) const noexcept override;

#if !defined(_WIN32) && defined(MODERN_IO_TEST_SEAMS)
    // ---- Test-only seams (not part of the production API) -------------
    // Compiled only into test builds (CMake defines MODERN_IO_TEST_SEAMS
    // for the reactor target when BUILD_TESTING is on); production builds
    // do not export these symbols at all.
    // Deliver one synthetic epoll event through the same identity
    // resolution and dispatch path run() uses, so stale-identity
    // behavior can be tested deterministically without loop timing.
    void inject_epoll_event_for_test(std::uint64_t identity, uint32_t revents);

    // Current epoll ADD identity for fd (0 when not registered).
    // Non-const: identity bookkeeping is mtx_-guarded.
    std::uint64_t epoll_identity_for_test(int fd);
#endif

#ifdef MODERN_IO_TEST_SEAMS
    // Deterministic interleaving seam for register_io: invoked (when set)
    // after the stop-token early check and fd extraction, BEFORE the waiter
    // is registered. Lets a test request stop() at exactly the window in
    // which a cancellation could otherwise be lost between stop-callback
    // construction and waiter visibility. Not a production API.
    void set_registration_interceptor(std::function<void(const IoRegistration&)> interceptor);
#endif

    ~EventLoop();

    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;
    EventLoop(EventLoop&&) = delete;
    EventLoop& operator=(EventLoop&&) = delete;

private:

    void run();

    // Hilfsfunktion zum Entleeren von wakeup_fd
    void drain_wake_fd();

    // The event identity is re-verified under mtx_: an event resolved by
    // run() may race a deregister/re-ADD before dispatch acquires the lock.
    void dispatch_fd(int fd, uint32_t revents, std::uint64_t identity);

    // Resolve one epoll event payload: wakeup identities drain the wake
    // pipe, descriptor identities are resolved against the identity->fd
    // index and rejected when stale, then dispatch_fd re-verifies under
    // mtx_. Shared by run() and the test-only injection seam.
    void process_epoll_event(std::uint64_t identity, uint32_t revents);

    void cancel_registration(IoRegistrationToken token);
    void enqueue_cancellation(IoRegistrationToken token);
    void process_cancellations();

    void finish_all();

    void update_epoll_locked(int fd, uint32_t add_flags, std::unique_lock<std::mutex>& lk);

    // Identity bookkeeping (mtx_ held). assign_identity_locked allocates a
    // fresh nonzero identity for an epoll ADD and indexes it to fd; MOD keeps
    // the descriptor's current identity. erase_identity_locked removes the
    // identity->fd index entry and clears the descriptor's current identity,
    // invalidating any already-queued epoll events for it.
    std::uint64_t assign_identity_locked(int fd);
    void erase_identity_locked(int fd);

private:
    IoDiagnostics diagnostics_{};
    std::mutex mtx_;
    std::unordered_map<int, FdWaiters> waiters_;
    std::atomic<bool> running_{false};
#ifndef _WIN32
    int epoll_fd_{-1};
    int wakeup_fd_{-1};
#else
    // Windows: HANDLE IOCP etc. (TODO)
    // Event-driven idle wait for run(): wake() and stop() bump the version
    // and notify loop_wait_cv_ so the loop never sleep-polls. The version
    // counter is guarded by loop_wait_mtx_ (bumped under the same lock the
    // waiter checks it with), so no wake can be missed.
    std::mutex loop_wait_mtx_;
    std::condition_variable loop_wait_cv_;
    std::uint64_t loop_work_version_{0};
#endif
    std::thread worker_;
    std::atomic<bool> wake_pending_{false};
    std::atomic<std::uint64_t> next_registration_{1};
    std::mutex cancellation_mtx_;
    std::vector<IoRegistrationToken> pending_cancellations_;
#ifdef MODERN_IO_TEST_SEAMS
    // Set once before use; only read by register_io. Test builds only.
    std::function<void(const IoRegistration&)> registration_interceptor_;
#endif
#ifndef _WIN32
    // Monotonic source of epoll event identities; must never yield the
    // reserved wakeup identity. Guarded by mtx_.
    std::uint64_t next_epoll_identity_{1};
    // Identity -> fd index. Guarded by mtx_; entries are removed on every
    // epoll DEL / waiter-erase path so a stale event cannot hit a recycled fd.
    std::unordered_map<std::uint64_t, int> epoll_identities_;
#endif
};

// Compatibility default reactor used by legacy convenience overloads.
// Runtime integrations should prefer explicit EventReactor injection.
export [[nodiscard]] EventReactor& default_event_reactor();

export [[nodiscard]] bool runtime_debug_enabled();

export void runtime_debug_log(const std::string& message);

} // namespace modern::net

export namespace net_io {

using modern::net::default_event_reactor;
using modern::net::EventLoop;
using modern::net::runtime_debug_enabled;
using modern::net::runtime_debug_log;

} // namespace net_io
