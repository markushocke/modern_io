module;

#include <atomic>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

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

module net_io.event_loop;

import net_io.async_concepts;

namespace modern::net {

namespace {
// Reserved ev.data.u64 identity for the wakeup pipe. Descriptor ADDs draw
// identities from next_epoll_identity_ starting at 1, so this value is
// never allocated to a descriptor.
constexpr std::uint64_t wakeup_identity = ~std::uint64_t{0};

void resume_waiter(FdWaiters::waiter waiter, IoCompletion completion) noexcept {
    if (waiter.operation_state && !waiter.operation_state->complete(completion))
        return;
    // Preserve the scheduler before moving the waiter's ownership tokens.
    const auto scheduler = waiter.completion_scheduler;
    auto resume = [waiter = std::move(waiter)]() mutable noexcept {
        if (waiter.handle && !waiter.handle.done()) {
            try { waiter.handle.resume(); } catch (...) {}
        }
    };
    if (scheduler.valid()) {
        try {
            // Keep an owning copy for inline fallback if submission fails.
            // A rejected submission must not execute the queued action.
            scheduler.execute(resume);
            return;
        } catch (...) {}
    }
    resume();
}
}

std::uint64_t EventLoop::assign_identity_locked(int fd) {
    // Allocates a fresh nonzero identity for an epoll ADD and indexes it to
    // fd. The current identity is published on FdWaiters before the ADD, so
    // a delivery racing the epoll_ctl still resolves to this registration.
    // Call with mtx_ held.
    const auto identity = next_epoll_identity_++;
    epoll_identities_[identity] = fd;
    return identity;
}

void EventLoop::erase_identity_locked(int fd) {
    // Invalidates the descriptor's current identity: removes the
    // identity -> fd index entry and clears FdWaiters::epoll_identity.
    // Later deliveries carrying the old identity fail the lookup in run()
    // and are ignored. Call with mtx_ held.
#ifndef _WIN32
    const auto record = waiters_.find(fd);
    if (record == waiters_.end())
        return;
    const auto entry = epoll_identities_.find(record->second.epoll_identity);
    if (entry != epoll_identities_.end() && entry->second == fd)
        epoll_identities_.erase(entry);
    record->second.epoll_identity = 0;
#else
    (void)fd;
#endif
}

EventLoop& EventLoop::instance() {
    static EventLoop loop;
    return loop;
}

void EventLoop::start() {
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true)) {
        return;
    }
    worker_ = std::thread([this] { run(); });
}

void EventLoop::stop() {
    bool expected = true;
    if (!running_.compare_exchange_strong(expected, false)) {
        return;
    }
#ifndef _WIN32
    if (wakeup_fd_ >= 0) {
        bool expected_wake = false;
        if (wake_pending_.compare_exchange_strong(expected_wake, true)) {
            uint64_t one = 1;
            (void)::write(wakeup_fd_, &one, sizeof(one));
        }
    }
#else
    {
        // running_ is already false; bump under the same lock the idle
        // waiter checks so the blocked wait returns and run() exits.
        std::scoped_lock lock(loop_wait_mtx_);
        ++loop_work_version_;
        loop_wait_cv_.notify_all();
    }
#endif
    if (worker_.joinable()) {
        worker_.join();
    }
}

void EventLoop::wake() {
#ifndef _WIN32
    if (wakeup_fd_ >= 0) {
        bool expected = false;
        if (wake_pending_.compare_exchange_strong(expected, true)) {
            uint64_t one = 1;
            (void)::write(wakeup_fd_, &one, sizeof(one));
        }
    }
#else
    {
        // Version bump under the same lock the idle waiter checks it with:
        // a wake racing the wait can never be missed (no sleep-polling).
        std::scoped_lock lock(loop_wait_mtx_);
        ++loop_work_version_;
        loop_wait_cv_.notify_all();
    }
#endif
}

bool EventLoop::debug_enabled() noexcept {
    return instance().diagnostics_enabled(IoLogLevel::trace);
}

void EventLoop::debug_log(const std::string& message) {
    instance().log(IoLogLevel::trace, message);
}

void EventLoop::set_diagnostics(IoDiagnostics diagnostics) {
    diagnostics_ = std::move(diagnostics);
}

bool EventLoop::diagnostics_enabled(IoLogLevel level) const noexcept {
    return static_cast<bool>(diagnostics_.write) && level >= diagnostics_.minimum_level;
}

void EventLoop::log(IoLogLevel level, std::string_view message) const noexcept {
    if (!diagnostics_enabled(level)) return;
    try {
        diagnostics_.write(level, message);
    } catch (...) {
        // Diagnostic sinks must not interfere with I/O completion.
    }
}

IoRegistrationToken EventLoop::register_read(
    int fd, std::coroutine_handle<> h, std::shared_ptr<void> owner,
    modern::scheduler completion_scheduler, IoRegistrationToken token,
    std::shared_ptr<IoOperationState> operation_state) {
    if (!token)
        token.value = next_registration_.fetch_add(1, std::memory_order_relaxed);
    if (fd < 0) {
        resume_waiter({token, h, std::move(owner), std::move(completion_scheduler), std::move(operation_state), {}}, IoCompletion::closed);
        return token;
    }
    std::unique_lock<std::mutex> lock(mtx_);
    auto& waiters = waiters_[fd];

    if (h && !h.done()) {
        for (auto& reader : waiters.readers) {
            if (reader.handle.address() == h.address()) {
                if (owner) {
                    reader.owner = owner;
                }
                return reader.token;
            }
        }
        waiters.readers.push_back({token, h, std::move(owner), std::move(completion_scheduler), std::move(operation_state), {}});
    }

#ifndef _WIN32
    update_epoll_locked(fd, EPOLLIN, lock);
#endif
    wake();
    return token;
}

IoRegistrationToken EventLoop::register_write(
    int fd, std::coroutine_handle<> h, std::shared_ptr<void> owner,
    modern::scheduler completion_scheduler, IoRegistrationToken token,
    std::shared_ptr<IoOperationState> operation_state) {
    if (!token)
        token.value = next_registration_.fetch_add(1, std::memory_order_relaxed);
    if (fd < 0) {
        resume_waiter({token, h, std::move(owner), std::move(completion_scheduler), std::move(operation_state), {}}, IoCompletion::closed);
        return token;
    }
    std::unique_lock<std::mutex> lock(mtx_);
    auto& waiters = waiters_[fd];

    if (h && !h.done()) {
        for (auto& writer : waiters.writers) {
            if (writer.handle.address() == h.address()) {
                if (owner) {
                    writer.owner = owner;
                }
                return writer.token;
            }
        }
        waiters.writers.push_back({token, h, std::move(owner), std::move(completion_scheduler), std::move(operation_state), {}});
    }

#ifndef _WIN32
    update_epoll_locked(fd, EPOLLOUT, lock);
#endif
    wake();
    return token;
}

IoRegistrationToken EventLoop::register_io(const IoRegistration& registration) {
    IoRegistrationToken token{next_registration_.fetch_add(1, std::memory_order_relaxed)};
    if (registration.stop_token.stop_requested()) {
        resume_waiter(
            {token, registration.resume_handle, registration.owner,
             registration.completion_scheduler, registration.operation_state, {}},
            IoCompletion::cancelled);
        return token;
    }
#ifdef _WIN32
    const int fd = static_cast<int>(reinterpret_cast<std::uintptr_t>(registration.handle));
#else
    const int fd = static_cast<int>(registration.handle);
#endif
    if (fd < 0) {
        // Publish closed exactly once: the previous split into
        // register_read + register_write resumed the same waiter twice
        // for a combined Read|Write interest.
        resume_waiter(
            {token, registration.resume_handle, registration.owner,
             registration.completion_scheduler, registration.operation_state, {}},
            IoCompletion::closed);
        return token;
    }
    const bool want_read = has_event(registration.events, IOEvent::Read)
        || has_event(registration.events, IOEvent::Error)
        || has_event(registration.events, IOEvent::Hangup);
    const bool want_write = has_event(registration.events, IOEvent::Write);

#ifdef MODERN_IO_TEST_SEAMS
    // Deterministic interleaving seam (test builds only): runs after the
    // stop-token early check and fd extraction, before the waiter becomes
    // visible. A test interceptor that calls request_stop() here lands the
    // stop request in exactly the window the old code lost cancellations in.
    if (registration_interceptor_)
        registration_interceptor_(registration);
#endif

    {
        // Readers and writers must be installed under ONE lock
        // acquisition: with two acquisitions the loop thread could fire
        // the read interest after the first registration, dispatch and
        // free the frame, and the second registration would then read
        // the freed handle and re-arm a stale epoll interest.
        std::unique_lock<std::mutex> lock(mtx_);
        auto& waiters = waiters_[fd];
        bool inserted_read = false;
        bool inserted_write = false;
        auto insert = [&](bool writer_queue) {
            auto& queue = writer_queue ? waiters.writers : waiters.readers;
            if (registration.resume_handle && !registration.resume_handle.done()) {
                for (auto& entry : queue) {
                    if (entry.handle.address() == registration.resume_handle.address()) {
                        if (registration.owner) {
                            entry.owner = registration.owner;
                        }
                        return;
                    }
                }
                queue.push_back({token, registration.resume_handle, registration.owner,
                                 registration.completion_scheduler, registration.operation_state, {}});
                if (writer_queue)
                    inserted_write = true;
                else
                    inserted_read = true;
            }
        };
        if (want_read) insert(false);
        if (want_write) insert(true);
        // The stop callback is constructed and attached INSIDE the same
        // mtx_ hold, strictly AFTER the waiters are visible. If stop was
        // requested before or during this window, the std::stop_callback
        // constructor fires immediately; the callback only takes
        // cancellation_mtx_ and calls wake() (never mtx_), so it cannot
        // deadlock against this hold, and the enqueued token is guaranteed
        // to find the waiter when the loop drains cancellations. The
        // stop-wins side is covered by the stop_requested() early path
        // above; this closes the lost-cancellation window between callback
        // construction and waiter insertion.
        if (registration.stop_token.stop_possible() && (inserted_read || inserted_write)) {
            using callback_type = std::stop_callback<std::function<void()>>;
            auto callback = std::make_shared<callback_type>(
                registration.stop_token,
                std::function<void()>{[this, token] { enqueue_cancellation(token); }});
            if (inserted_read)
                waiters.readers.back().cancellation_callback = callback;
            if (inserted_write)
                waiters.writers.back().cancellation_callback = callback;
        }

        // epoll_ctl failure erases the entire waiter record and temporarily
        // releases mtx_ to publish terminal completion. It must be the last
        // operation on this record; neither waiters nor its queues may be
        // accessed afterwards. Attach the stop callback before arming.
#ifndef _WIN32
        uint32_t add_flags = 0;
        if (want_read) add_flags |= EPOLLIN;
        if (want_write) add_flags |= EPOLLOUT;
        if (add_flags != 0)
            update_epoll_locked(fd, add_flags, lock);
#endif
    }
    wake();
    return token;
}

void EventLoop::enqueue_cancellation(IoRegistrationToken token) {
    {
        std::scoped_lock lock(cancellation_mtx_);
        pending_cancellations_.push_back(token);
    }
    wake();
}

void EventLoop::process_cancellations() {
    std::vector<IoRegistrationToken> pending;
    {
        std::scoped_lock lock(cancellation_mtx_);
        pending.swap(pending_cancellations_);
    }
    for (auto token : pending)
        cancel_registration(token);
}

void EventLoop::cancel_registration(IoRegistrationToken token) {
    std::vector<FdWaiters::waiter> cancelled;
    {
        std::scoped_lock lock(mtx_);
        for (auto it = waiters_.begin(); it != waiters_.end();) {
            auto& waiters = it->second;
            auto collect = [&](auto& queue) {
                for (auto entry = queue.begin(); entry != queue.end();) {
                    if (entry->token == token) {
                        cancelled.push_back(std::move(*entry));
                        entry = queue.erase(entry);
                    } else ++entry;
                }
            };
            collect(waiters.readers);
            collect(waiters.writers);
#ifndef _WIN32
            uint32_t new_mask = 0;
            if (!waiters.readers.empty()) new_mask |= EPOLLIN;
            if (!waiters.writers.empty()) new_mask |= EPOLLOUT;
            if (new_mask == 0) {
                ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, it->first, nullptr);
                erase_identity_locked(it->first);
                it = waiters_.erase(it);
                continue;
            }
#endif
            ++it;
        }
    }
    for (auto& waiter : cancelled)
        resume_waiter(std::move(waiter), IoCompletion::cancelled);
}

void EventLoop::deregister(IoRegistrationToken token) {
    if (!token)
        return;
    // Collect matching waiters under the lock and resume them outside with
    // `cancelled`: a dropped registration must never strand its waiter. The
    // frame observes operation_canceled through its managed state (or the
    // raw path resolves on the descriptor).
    std::vector<FdWaiters::waiter> removed;
    {
    std::scoped_lock lock(mtx_);
    for (auto it = waiters_.begin(); it != waiters_.end();) {
        auto& waiters = it->second;
        auto collect = [&](auto& queue) {
            for (auto entry = queue.begin(); entry != queue.end();) {
                if (entry->token == token) {
                    removed.push_back(std::move(*entry));
                    entry = queue.erase(entry);
                } else ++entry;
            }
        };
        collect(waiters.readers);
        collect(waiters.writers);
#ifndef _WIN32
        uint32_t new_mask = 0;
        if (!waiters.readers.empty()) new_mask |= EPOLLIN;
        if (!waiters.writers.empty()) new_mask |= EPOLLOUT;
        if (new_mask == 0) {
            ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, it->first, nullptr);
            erase_identity_locked(it->first);
            it = waiters_.erase(it);
            continue;
        }
        if (new_mask != waiters.current_mask) {
            epoll_event ev{};
            ev.events = new_mask;
            // MOD preserves the registration's current identity.
            ev.data.u64 = waiters.epoll_identity;
            if (::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, it->first, &ev) == 0)
                waiters.current_mask = new_mask;
        }
#else
        if (waiters.readers.empty() && waiters.writers.empty()) {
            it = waiters_.erase(it);
            continue;
        }
#endif
        ++it;
    }
    }
    for (auto& waiter : removed)
        resume_waiter(std::move(waiter), IoCompletion::cancelled);
}

void EventLoop::deregister(int fd, IoCompletion reason) {
    if (fd < 0) {
        return;
    }
    std::vector<FdWaiters::waiter> closed;
    {
    std::scoped_lock lock(mtx_);
#ifndef _WIN32
    ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
    erase_identity_locked(fd);
#endif
    auto found = waiters_.find(fd);
    if (found != waiters_.end()) {
        // Resume every waiter on this fd, stateful or raw: dropping the
        // registrations without resuming would strand their frames.
        for (auto& waiter : found->second.readers)
            closed.push_back(std::move(waiter));
        for (auto& waiter : found->second.writers)
            closed.push_back(std::move(waiter));
        waiters_.erase(found);
    }
    }
    for (auto& waiter : closed)
        resume_waiter(std::move(waiter), reason);
}

bool EventLoop::is_debug_enabled() const noexcept {
    return diagnostics_enabled(IoLogLevel::debug);
}

EventLoop::EventLoop() : EventLoop(IoDiagnostics{}) {}

EventLoop::EventLoop(IoDiagnostics diagnostics) : diagnostics_(std::move(diagnostics)) {
#ifndef _WIN32
    epoll_fd_ = ::epoll_create1(0);
    if (epoll_fd_ < 0) {
        std::abort();
    }
    wakeup_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakeup_fd_ >= 0) {
        epoll_event ev{};
        ev.events = EPOLLIN;
        ev.data.u64 = wakeup_identity;
        ::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, wakeup_fd_, &ev);
    }
#endif
}

EventLoop::~EventLoop() {
    stop();
#ifndef _WIN32
    if (wakeup_fd_ >= 0) {
        ::close(wakeup_fd_);
    }
    if (epoll_fd_ >= 0) {
        ::close(epoll_fd_);
    }
#endif
}

void EventLoop::run() {
#ifndef _WIN32
    constexpr int max_events = 64;
    std::vector<epoll_event> events(max_events);

    while (running_) {
        if (diagnostics_enabled(IoLogLevel::trace)) {
            std::ostringstream oss;
            oss << "[EventLoop] epoll_wait entering...";
            log(IoLogLevel::trace, oss.str());
        }

        auto start = std::chrono::steady_clock::now();
        int n = ::epoll_wait(epoll_fd_, events.data(), max_events, 1000);
        const int poll_error = n < 0 ? errno : 0;
        auto end = std::chrono::steady_clock::now();

        if (diagnostics_enabled(IoLogLevel::trace)) {
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();
            std::ostringstream oss;
            oss << "[EventLoop] epoll_wait returned=" << n << " elapsed_ms=" << ms << " errno=" << poll_error;
            log(IoLogLevel::trace, oss.str());
        }

        if (n < 0) {
            if (poll_error == EINTR) {
                drain_wake_fd();
                continue;
            }
            if (diagnostics_enabled(IoLogLevel::error)) {
                std::ostringstream oss;
                oss << "[EventLoop] epoll_wait failed errno=" << poll_error;
                log(IoLogLevel::error, oss.str());
            }
            break;
        }

        for (int i = 0; i < n; ++i) {
            process_epoll_event(events[i].data.u64, events[i].events);
        }

        if (n == 0) {
            drain_wake_fd();
        }
    }

    finish_all();
#else
    // Idle wait driven by wake()/stop(): each caller bumps
    // loop_work_version_ under loop_wait_mtx_ and notifies, and the wait
    // predicate re-checks the version under the same lock, so a wake that
    // lands before the wait is observed instead of slept over.
    while (running_) {
        std::unique_lock<std::mutex> lock(loop_wait_mtx_);
        const std::uint64_t observed_version = loop_work_version_;
        loop_wait_cv_.wait(lock, [this, observed_version] {
            return !running_.load(std::memory_order_acquire)
                || loop_work_version_ != observed_version;
        });
    }
    finish_all();
#endif
}

void EventLoop::process_epoll_event(std::uint64_t identity, uint32_t revents) {
#ifndef _WIN32
    if (identity == wakeup_identity) {
        drain_wake_fd();
        return;
    }
    int fd = -1;
    {
        // Only dispatch when the event identity still names the
        // descriptor's current registration; stale deliveries from
        // removed or re-ADDed registrations are ignored.
        std::scoped_lock lock(mtx_);
        const auto entry = epoll_identities_.find(identity);
        if (entry == epoll_identities_.end())
            return;
        const auto record = waiters_.find(entry->second);
        if (record == waiters_.end() || record->second.epoll_identity != identity)
            return;
        fd = entry->second;
    }
    dispatch_fd(fd, revents, identity);
#endif
}

#if !defined(_WIN32) && defined(MODERN_IO_TEST_SEAMS)
void EventLoop::inject_epoll_event_for_test(std::uint64_t identity, uint32_t revents) {
    process_epoll_event(identity, revents);
}

std::uint64_t EventLoop::epoll_identity_for_test(int fd) {
    std::scoped_lock lock(mtx_);
    const auto record = waiters_.find(fd);
    if (record == waiters_.end())
        return 0;
    return record->second.epoll_identity;
}
#endif

#ifdef MODERN_IO_TEST_SEAMS
void EventLoop::set_registration_interceptor(std::function<void(const IoRegistration&)> interceptor) {
    registration_interceptor_ = std::move(interceptor);
}
#endif

void EventLoop::drain_wake_fd() {
#ifndef _WIN32
    if (wakeup_fd_ < 0) {
        return;
    }
    uint64_t dummy;
    while (true) {
        ssize_t r = ::read(wakeup_fd_, &dummy, sizeof(dummy));
        if (r < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            break;
        }
    }
    wake_pending_.store(false);
#endif
    process_cancellations();
}

void EventLoop::dispatch_fd(int fd, uint32_t revents, std::uint64_t identity) {
    std::vector<FdWaiters::waiter> to_resume;
    std::vector<FdWaiters::waiter> to_close;
    std::vector<std::string> trace_messages;
    {
        std::scoped_lock lock(mtx_);
        auto it = waiters_.find(fd);
        if (it == waiters_.end()) {
            return;
        }
        auto& waiters = it->second;
        if (waiters.epoll_identity != identity) {
            // The registration was torn down or re-ADDed after run() resolved
            // the event; this delivery belongs to a previous incarnation.
            return;
        }
        if (diagnostics_enabled(IoLogLevel::trace)) {
            std::ostringstream oss;
            oss << "[EventLoop] dispatch_fd fd=" << fd << " events=" << revents << " readers=" << waiters.readers.size() << " writers=" << waiters.writers.size();
            oss << " reader_handles=[";
            for (auto& reader : waiters.readers) oss << reader.handle.address() << ",";
            oss << "] writer_handles=[";
            for (auto& writer : waiters.writers) oss << writer.handle.address() << ",";
            oss << "]";
            trace_messages.push_back(oss.str());
        }
#ifndef _WIN32
        if (revents & (EPOLLIN | EPOLLHUP | EPOLLERR)) {
            for (auto reader = waiters.readers.begin(); reader != waiters.readers.end(); ++reader) {
                auto& handle = reader->handle;
                auto& owner = reader->owner;
                if (diagnostics_enabled(IoLogLevel::trace)) {
                    std::ostringstream oss;
                    oss << "[EventLoop] dispatch_fd: reader owner_ptr=" << owner.get() << " handle=" << handle.address();
                    trace_messages.push_back(oss.str());
                }
                // A read/write registration shares one logical token; when
                // one interest fires, every sibling of that token is part of
                // the same operation and must not complete it a second time.
                const auto leader_token = reader->token;
                to_resume.push_back(std::move(*reader));
                reader = waiters.readers.erase(reader);
                for (auto sibling = waiters.readers.begin(); sibling != waiters.readers.end();) {
                    if (sibling->token == leader_token)
                        sibling = waiters.readers.erase(sibling);
                    else
                        ++sibling;
                }
                for (auto sibling = waiters.writers.begin(); sibling != waiters.writers.end();) {
                    if (sibling->token == leader_token)
                        sibling = waiters.writers.erase(sibling);
                    else
                        ++sibling;
                }
                break;
            }
        }
        if (revents & (EPOLLOUT | EPOLLERR)) {
            std::vector<IoRegistrationToken> fired_write_tokens;
            for (auto& writer : waiters.writers) {
                auto& handle = writer.handle;
                auto& owner = writer.owner;
                if (diagnostics_enabled(IoLogLevel::trace)) {
                    std::ostringstream oss;
                    oss << "[EventLoop] dispatch_fd: writer owner_ptr=" << owner.get() << " handle=" << handle.address();
                    trace_messages.push_back(oss.str());
                }
                fired_write_tokens.push_back(writer.token);
                to_resume.push_back(std::move(writer));
            }
            waiters.writers.clear();
            // Drop combined-interest read siblings of operations completed
            // through their write interest so the token cannot fire twice.
            for (auto sibling = waiters.readers.begin(); sibling != waiters.readers.end();) {
                const bool fired = std::any_of(fired_write_tokens.begin(), fired_write_tokens.end(),
                                               [&](IoRegistrationToken token) { return sibling->token == token; });
                if (fired)
                    sibling = waiters.readers.erase(sibling);
                else
                    ++sibling;
            }
        }

        uint32_t new_mask = 0;
        if (!waiters.readers.empty()) {
            new_mask |= EPOLLIN;
        }
        if (!waiters.writers.empty()) {
            new_mask |= EPOLLOUT;
        }

        if (new_mask == 0) {
            if (waiters.current_mask != 0) {
                ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
            }
            erase_identity_locked(fd);
            waiters_.erase(it);
        } else if (new_mask != waiters.current_mask) {
            epoll_event ev{};
            ev.events = new_mask;
            // MOD preserves the registration's current identity.
            ev.data.u64 = waiters.epoll_identity;
            if (::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &ev) == 0) {
                waiters.current_mask = new_mask;
            } else {
                // The epoll registration could not be updated: tear it down
                // completely so no stale identity survives, drain the
                // remaining waiters, and complete them terminally below.
                ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
                erase_identity_locked(fd);
                for (auto& reader : waiters.readers)
                    to_close.push_back(std::move(reader));
                for (auto& writer : waiters.writers)
                    to_close.push_back(std::move(writer));
                waiters_.erase(it);
            }
        }
#else
        for (auto& reader : waiters.readers) {
            to_resume.push_back(std::move(reader));
        }
        for (auto& writer : waiters.writers) {
            to_resume.push_back(std::move(writer));
        }
        waiters_.erase(it);
#endif
    }

    // Never call a user-provided sink while holding the waiter mutex.
    for (const auto& message : trace_messages)
        log(IoLogLevel::trace, message);

    std::unordered_set<const void*> seen;
    std::vector<FdWaiters::waiter> filtered;
    for (auto& waiter : to_resume) {
        const void* address = waiter.handle.address();
        if (seen.find(address) != seen.end()) {
            if (diagnostics_enabled(IoLogLevel::trace)) {
                std::ostringstream oss;
                oss << "[EventLoop] duplicate to_resume skipped handle=" << address;
                log(IoLogLevel::trace, oss.str());
            }
            continue;
        }
        seen.insert(address);
        filtered.push_back(std::move(waiter));
    }
    to_resume.swap(filtered);

    if (diagnostics_enabled(IoLogLevel::trace)) {
        std::ostringstream oss;
        oss << "[EventLoop] about to resume " << to_resume.size() << " handles for fd=" << fd << " handles=[";
        for (auto& waiter : to_resume) oss << waiter.handle.address() << ",";
        oss << "]";
        log(IoLogLevel::trace, oss.str());
    }

    for (auto& waiter : to_resume) {
        auto handle = waiter.handle;
        const void* address = handle.address();
        bool done = false;
        try {
            done = handle.done();
        } catch (...) {
            done = false;
        }
        if (diagnostics_enabled(IoLogLevel::trace)) {
            std::ostringstream oss;
            oss << "[EventLoop] resume-candidate handle=" << address << " done=" << done;
            log(IoLogLevel::trace, oss.str());
        }
        if (handle && !done)
            resume_waiter(std::move(waiter), IoCompletion::ready);
    }

    // epoll_ctl failures complete affected stateful waiters with a terminal
    // error instead of silently dropping them; still outside the mutex.
    for (auto& waiter : to_close)
        resume_waiter(std::move(waiter), IoCompletion::closed);
}

void EventLoop::finish_all() {
    std::vector<FdWaiters::waiter> all;
    std::vector<std::string> trace_messages;
    {
        std::scoped_lock lock(mtx_);
        for (auto& [fd, waiters] : waiters_) {
            if (diagnostics_enabled(IoLogLevel::trace)) {
                std::ostringstream oss;
                oss << "[EventLoop] finish_all fd=" << fd << " readers=" << waiters.readers.size() << " writers=" << waiters.writers.size();
                oss << " reader_handles=[";
                for (auto& reader : waiters.readers) oss << reader.handle.address() << ",";
                oss << "] writer_handles=[";
                for (auto& writer : waiters.writers) oss << writer.handle.address() << ",";
                oss << "]";
                trace_messages.push_back(oss.str());
            }
            for (auto& reader : waiters.readers) {
                auto& handle = reader.handle;
                auto& owner = reader.owner;
                if (diagnostics_enabled(IoLogLevel::trace)) {
                    std::ostringstream oss;
                    oss << "[EventLoop] finish_all reader handle=" << handle.address() << " owner_ptr=" << owner.get();
                    trace_messages.push_back(oss.str());
                }
                if (handle && !handle.done()) {
                    all.push_back(std::move(reader));
                }
            }
            for (auto& writer : waiters.writers) {
                auto& handle = writer.handle;
                auto& owner = writer.owner;
                if (diagnostics_enabled(IoLogLevel::trace)) {
                    std::ostringstream oss;
                    oss << "[EventLoop] finish_all writer handle=" << handle.address() << " owner_ptr=" << owner.get();
                    trace_messages.push_back(oss.str());
                }
                if (handle && !handle.done()) {
                    all.push_back(std::move(writer));
                }
            }
        }
        waiters_.clear();
    }
    // Never call a user-provided sink while holding the waiter mutex.
    for (const auto& message : trace_messages)
        log(IoLogLevel::trace, message);

    for (auto& waiter : all)
        resume_waiter(std::move(waiter), IoCompletion::reactor_shutdown);
}

void EventLoop::update_epoll_locked(int fd, uint32_t add_flags, std::unique_lock<std::mutex>& lock) {
#ifndef _WIN32
    auto& waiters = waiters_[fd];
    uint32_t new_mask = waiters.current_mask | add_flags;

    epoll_event ev{};
    ev.events = new_mask;

    int op = (waiters.current_mask == 0) ? EPOLL_CTL_ADD : EPOLL_CTL_MOD;
    if (op == EPOLL_CTL_ADD) {
        // Every ADD, including a re-ADD of a recycled numeric fd, gets a
        // fresh identity so deliveries queued for the previous registration
        // can never be attributed to it.
        waiters.epoll_identity = assign_identity_locked(fd);
    }
    ev.data.u64 = waiters.epoll_identity;

    if (::epoll_ctl(epoll_fd_, op, fd, &ev) == 0) {
        waiters.current_mask = new_mask;

        if (wakeup_fd_ >= 0) {
            bool expected = false;
            if (wake_pending_.compare_exchange_strong(expected, true)) {
                uint64_t one = 1;
                (void)::write(wakeup_fd_, &one, sizeof(one));
            }
        }
    } else {
        if (op == EPOLL_CTL_MOD) {
            // A failed MOD leaves the old registration armed; remove it so
            // no stale identity keeps delivering into a torn-down record.
            ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
        }
        erase_identity_locked(fd);
        std::vector<FdWaiters::waiter> to_resume;
        for (auto& reader : waiters.readers) {
            to_resume.push_back(std::move(reader));
        }
        for (auto& writer : waiters.writers) {
            to_resume.push_back(std::move(writer));
        }
        waiters_.erase(fd);
        lock.unlock();
        for (auto& waiter : to_resume)
            resume_waiter(std::move(waiter), IoCompletion::closed);
        lock.lock();
    }
#else
    (void)fd;
    (void)add_flags;
    (void)lock;
#endif
}

EventReactor& default_event_reactor() {
    return EventLoop::instance();
}

bool runtime_debug_enabled() {
    return default_event_reactor().diagnostics_enabled(IoLogLevel::trace);
}

void runtime_debug_log(const std::string& message) {
    EventLoop::debug_log(message);
}

} // namespace modern::net
