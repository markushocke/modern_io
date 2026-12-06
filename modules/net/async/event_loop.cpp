module;

#include <atomic>
#include <algorithm>
#include <chrono>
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
    if (has_event(registration.events, IOEvent::Read)
        || has_event(registration.events, IOEvent::Error)
        || has_event(registration.events, IOEvent::Hangup)) {
#ifdef _WIN32
        (void)register_read(static_cast<int>(reinterpret_cast<std::uintptr_t>(registration.handle)), registration.resume_handle, registration.owner, registration.completion_scheduler, token, registration.operation_state);
#else
        (void)register_read(static_cast<int>(registration.handle), registration.resume_handle, registration.owner, registration.completion_scheduler, token, registration.operation_state);
#endif
    }

    if (has_event(registration.events, IOEvent::Write)) {
#ifdef _WIN32
        (void)register_write(static_cast<int>(reinterpret_cast<std::uintptr_t>(registration.handle)), registration.resume_handle, registration.owner, registration.completion_scheduler, token, registration.operation_state);
#else
        (void)register_write(static_cast<int>(registration.handle), registration.resume_handle, registration.owner, registration.completion_scheduler, token, registration.operation_state);
#endif
    }

    if (registration.stop_token.stop_possible()) {
        using callback_type = std::stop_callback<std::function<void()>>;
        auto callback = std::make_shared<callback_type>(
            registration.stop_token,
            std::function<void()>{[this, token] { enqueue_cancellation(token); }});
        std::scoped_lock lock(mtx_);
        for (auto& [fd, waiters] : waiters_) {
            for (auto& waiter : waiters.readers)
                if (waiter.token == token) waiter.cancellation_callback = callback;
            for (auto& waiter : waiters.writers)
                if (waiter.token == token) waiter.cancellation_callback = callback;
        }
    }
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
    std::scoped_lock lock(mtx_);
    for (auto it = waiters_.begin(); it != waiters_.end();) {
        auto& waiters = it->second;
        std::erase_if(waiters.readers, [token](const auto& waiter) { return waiter.token == token; });
        std::erase_if(waiters.writers, [token](const auto& waiter) { return waiter.token == token; });
#ifndef _WIN32
        uint32_t new_mask = 0;
        if (!waiters.readers.empty()) new_mask |= EPOLLIN;
        if (!waiters.writers.empty()) new_mask |= EPOLLOUT;
        if (new_mask == 0) {
            ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, it->first, nullptr);
            it = waiters_.erase(it);
            continue;
        }
        if (new_mask != waiters.current_mask) {
            epoll_event ev{};
            ev.events = new_mask;
            ev.data.fd = it->first;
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

void EventLoop::deregister(int fd, IoCompletion reason) {
    if (fd < 0) {
        return;
    }
    std::vector<FdWaiters::waiter> closed;
    {
    std::scoped_lock lock(mtx_);
#ifndef _WIN32
    ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
#endif
    auto found = waiters_.find(fd);
    if (found != waiters_.end()) {
        for (auto& waiter : found->second.readers)
            if (waiter.operation_state) closed.push_back(std::move(waiter));
        for (auto& waiter : found->second.writers)
            if (waiter.operation_state) closed.push_back(std::move(waiter));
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
        ev.data.fd = wakeup_fd_;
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
            int fd = events[i].data.fd;
            if (fd == wakeup_fd_) {
                drain_wake_fd();
                continue;
            }
            dispatch_fd(fd, events[i].events);
        }

        if (n == 0) {
            drain_wake_fd();
        }
    }

    finish_all();
#else
    while (running_) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    finish_all();
#endif
}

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

void EventLoop::dispatch_fd(int fd, uint32_t revents) {
    std::vector<FdWaiters::waiter> to_resume;
    std::vector<std::string> trace_messages;
    {
        std::scoped_lock lock(mtx_);
        auto it = waiters_.find(fd);
        if (it == waiters_.end()) {
            return;
        }
        auto& waiters = it->second;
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
                to_resume.push_back(std::move(*reader));
                waiters.readers.erase(reader);
                break;
            }
        }
        if (revents & (EPOLLOUT | EPOLLERR)) {
            for (auto& writer : waiters.writers) {
                auto& handle = writer.handle;
                auto& owner = writer.owner;
                if (diagnostics_enabled(IoLogLevel::trace)) {
                    std::ostringstream oss;
                    oss << "[EventLoop] dispatch_fd: writer owner_ptr=" << owner.get() << " handle=" << handle.address();
                    trace_messages.push_back(oss.str());
                }
                to_resume.push_back(std::move(writer));
            }
            waiters.writers.clear();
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
            waiters_.erase(it);
        } else if (new_mask != waiters.current_mask) {
            epoll_event ev{};
            ev.events = new_mask;
            ev.data.fd = fd;
            if (::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &ev) == 0) {
                waiters.current_mask = new_mask;
            } else {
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
    ev.data.fd = fd;

    int op = (waiters.current_mask == 0) ? EPOLL_CTL_ADD : EPOLL_CTL_MOD;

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
