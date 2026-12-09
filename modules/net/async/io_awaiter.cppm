module;

#include <coroutine>
#include <expected>
#include <system_error>
#include <utility>
#include <type_traits>
#include <memory>
#include <functional>
#include <sstream>

export module net_io.generic_awaiter;

import net_io.event_loop;
import net_io_base;

export namespace modern::net {

inline bool is_would_block(const std::error_code& ec) {
    using std::errc;
    return ec == errc::operation_would_block
        || ec == errc::resource_unavailable_try_again;
}

// True when the registrar can attach a managed IoOperationState to the
// registration. The reactor then mediates every resume through the
// state's arming/armed/terminal protocol, closing the race where a
// completion lands between registration and suspension and resumes a
// frame that has not suspended yet.
template<typename Registrar>
inline constexpr bool kStatefulRegistrar = requires(
    Registrar& r, int fd, std::coroutine_handle<> h,
    std::shared_ptr<void> owner, std::shared_ptr<IoOperationState> state) {
    { r.register_stateful(fd, h, owner, state) } -> std::same_as<IoRegistrationToken>;
};

// Heap-allocated awaiter implementation
template<typename Ret, typename Op, typename Registrar>
class GenericAwaiterImpl {
    int fd_;
    Op op_;
    Registrar reg_;
    std::expected<Ret,std::error_code> result_;
    bool ready_{false};
    std::weak_ptr<void> self_;
    bool is_write_{false};
    // Registration token of the pending reactor wait, set only while this
    // awaiter is actually suspended. Invariant: a reactor registration may
    // exist only for a suspended coroutine — every not-suspend decision must
    // deregister before returning false, or the reactor can later read the
    // destroyed frame's handle.
    IoRegistrationToken reg_token_{};
    // Managed operation state for stateful registrars
    // (kStatefulRegistrar<Registrar>). Held across suspension so
    // await_resume()/retry() observe a terminal reason published by the
    // reactor instead of racing on the descriptor.
    std::shared_ptr<IoOperationState> state_;

    void deregister_if_possible() {
        if (reg_token_) {
            if constexpr (requires(Registrar& r, IoRegistrationToken t) { r.deregister(t); }) {
                reg_.deregister(reg_token_);
            }
            reg_token_ = {};
        }
    }
public:
    GenericAwaiterImpl(int fd, Op op, Registrar reg, bool is_write)
        : fd_(fd), op_(std::move(op)), reg_(std::move(reg)), is_write_(is_write) {}

    ~GenericAwaiterImpl() {
        if (runtime_debug_enabled()) {
            std::ostringstream oss; oss << "[GenericAwaiterImpl] dtor this=" << this << " fd=" << fd_; runtime_debug_log(oss.str());
        }
    }

    GenericAwaiterImpl(const GenericAwaiterImpl&) = delete;
    GenericAwaiterImpl& operator=(const GenericAwaiterImpl&) = delete;

    bool await_ready() noexcept { return false; }

    bool await_suspend(std::coroutine_handle<> h) {
        auto owner = self_.lock();
        if (runtime_debug_enabled()) {
            std::ostringstream oss;
            oss << "[GenericAwaiterImpl] await_suspend entry fd=" << fd_
                << " this=" << this << " self_ptr=" << owner.get();
            runtime_debug_log(oss.str());
        }

        if (fd_ < 0) {
            result_ = std::unexpected(std::make_error_code(std::errc::bad_file_descriptor));
            ready_ = true;
            return false;
        }

        // First attempt
        auto r = op_(fd_);
        if (r) {
            result_ = *r;
            ready_ = true;
            return false; // no suspend, immediate result
        }

        auto ec = r.error();
        if (is_would_block(ec)) {
            // Register for readiness
            if (runtime_debug_enabled()) {
                std::ostringstream oss;
                oss << "[GenericAwaiterImpl] await_suspend registering fd=" << fd_
                    << " handle=" << h.address()
                    << " self_ptr=" << owner.get();
                runtime_debug_log(oss.str());
            }
            if constexpr (kStatefulRegistrar<Registrar>) {
                // Managed registration: attach the IoOperationState so a
                // completion landing between registration and suspension
                // can never resume this frame directly. A completion that
                // wins before arm() stores the reason without resuming;
                // arm() then fails and we continue inline, with
                // await_resume() observing the terminal reason via state_.
                state_ = std::make_shared<IoOperationState>();
                reg_token_ = reg_.register_stateful(fd_, h, owner, state_);
                if (state_->arm())
                    return true; // suspend; the reactor resumes via state_
                // Completion already won the race: the reactor removed the
                // waiter before publishing the reason, so this token is
                // dead; deregister is a no-op safety net.
                deregister_if_possible();
                return false;
            }

            // Legacy raw registrar without state support: register and
            // suspend. The completion-vs-suspension race is inherent to
            // this path; in-repo callers use the stateful reactor_registrar.
            reg_token_ = reg_(fd_, h, owner);
            return true;
        }

        // terminal error on first attempt
        result_ = std::unexpected(ec);
        ready_ = true;
        return false;
    }

    // Maps a terminal managed-state reason to its error. Returns false
    // when there is no state or it is not terminal, in which case the
    // caller consumes the descriptor directly. `closed` means the reactor
    // closed the fd under us: report bad_file_descriptor without touching
    // the (now invalid) descriptor.
    bool resolve_terminal_state(std::expected<Ret,std::error_code>* out) noexcept {
        if constexpr (!kStatefulRegistrar<Registrar>) {
            return false;
        } else {
            if (!state_)
                return false;
            switch (state_->completion()) {
                case IoCompletion::cancelled:
                case IoCompletion::reactor_shutdown:
                    *out = std::unexpected(std::make_error_code(std::errc::operation_canceled));
                    return true;
                case IoCompletion::closed:
                    *out = std::unexpected(std::make_error_code(std::errc::bad_file_descriptor));
                    return true;
                case IoCompletion::ready:
                case IoCompletion::pending:
                    break;
            }
            return false;
        }
    }

    std::expected<Ret,std::error_code> await_resume() noexcept {
        auto owner = self_.lock();
        if (runtime_debug_enabled()) {
            std::ostringstream oss; oss << "[GenericAwaiterImpl] await_resume fd=" << fd_ << " this=" << this << " self_ptr=" << owner.get(); runtime_debug_log(oss.str());
        }
        if (!ready_) {
            if (runtime_debug_enabled()) {
                std::ostringstream oss; oss << "[GenericAwaiterImpl] await_resume retry fd=" << fd_ << " self_ptr=" << owner.get(); runtime_debug_log(oss.str());
            }
            if (!resolve_terminal_state(&result_)) {
                auto r = op_(fd_);
                if (r) {
                    result_ = *r;
                } else {
                    result_ = std::unexpected(r.error());
                }
            }
            ready_ = true;
        }
        return std::move(result_);
    }

    void retry(std::coroutine_handle<> h) {
        auto owner = self_.lock();
        if (runtime_debug_enabled()) {
            std::ostringstream oss;
            oss << "[GenericAwaiterImpl] retry fd=" << fd_
                << " this=" << this
                << " self_ptr=" << owner.get();
            runtime_debug_log(oss.str());
        }

        if (ready_) return;

        // Drop any lingering registration/state so the retry starts from a
        // clean frame: a live registration would later be resumed with
        // `cancelled` and double-resume this frame.
        deregister_if_possible();
        state_.reset();

        auto r = op_(fd_);
        if (r) {
            result_ = *r;
            ready_ = true;
            h.resume();
            return;
        }

        auto ec = r.error();
        if (is_would_block(ec)) {
            if (runtime_debug_enabled()) {
                std::ostringstream oss;
                oss << "[GenericAwaiterImpl] retry register fd=" << fd_
                    << " handle=" << h.address()
                    << " self_ptr=" << owner.get();
                runtime_debug_log(oss.str());
            }
            if constexpr (kStatefulRegistrar<Registrar>) {
                state_ = std::make_shared<IoOperationState>();
                reg_token_ = reg_.register_stateful(fd_, h, owner, state_);
                if (state_->arm())
                    return; // stay suspended; the reactor resumes via state_
                // Completion won during arming: resolve inline below.
                deregister_if_possible();
            } else {
                // Legacy raw registrar: the coroutine remains suspended
                // after a would_block retry, so the registration may stay;
                // track the token so a later terminal resolution can
                // deregister it.
                reg_token_ = reg_(fd_, h, owner);
                return;
            }
        }

        // Terminal error, or the arm race was lost: resolve once and resume.
        if (!resolve_terminal_state(&result_)) {
            result_ = std::unexpected(ec);
        }
        ready_ = true;
        h.resume();
    }

    void set_self(const std::shared_ptr<void>& self) { self_ = self; }
};

// Proxy awaiter type
template<typename Ret, typename Op, typename Registrar>
class GenericAwaiter {
    std::shared_ptr<GenericAwaiterImpl<Ret, Op, Registrar>> impl_;
public:
    GenericAwaiter(int fd, Op op, Registrar reg, bool is_write = false)
        : impl_(std::make_shared<GenericAwaiterImpl<Ret, Op, Registrar>>(fd, std::move(op), std::move(reg), is_write))
    {
        impl_->set_self(impl_);
    }
    bool await_ready() noexcept { return impl_->await_ready(); }
    bool await_suspend(std::coroutine_handle<> h) {
        if (runtime_debug_enabled()) {
            std::ostringstream oss; oss << "[GenericAwaiter] await_suspend proxy impl_=" << impl_.get();
            try { if (impl_) oss << " impl_use_count=" << impl_.use_count(); } catch(...) {}
            runtime_debug_log(oss.str());
        }
        return impl_->await_suspend(h);
    }
    std::expected<Ret,std::error_code> await_resume() noexcept { return impl_->await_resume(); }
    void retry(std::coroutine_handle<> h) { impl_->retry(h); }
};

// Hilfs-Trait zur Ableitung des value_type aus std::expected<..>
template<typename T>
struct expected_value_type;
template<typename V, typename E>
struct expected_value_type<std::expected<V,E>> { using type = V; };

// Revised factory: deduces Ret from the return type of Op::operator()
template<typename FD, typename Op, typename Reg>
auto make_awaiter(FD fd, Op op, Reg reg, bool is_write = false) {
    using ExpectedT = std::invoke_result_t<Op&, FD&>;
    using Ret = typename expected_value_type<ExpectedT>::type;
    return GenericAwaiter<Ret, Op, Reg>(fd, std::move(op), std::move(reg), is_write);
}

} // namespace modern::net

// --- New lightweight awaiter with start/finish hooks (for migration) ---
export namespace modern::net {

template<typename ResultT>
struct GenericAwaiterHooks {
    std::function<void(std::coroutine_handle<>)> start_hook; // register with scheduler
    std::function<ResultT()> finish_hook; // extract result after readiness

    GenericAwaiterHooks(std::function<void(std::coroutine_handle<>)> s,
                       std::function<ResultT()> f)
        : start_hook(std::move(s)), finish_hook(std::move(f)) {}

    bool await_ready() const noexcept {
        // We do not know if result is ready; let user-provided finish_hook decide
        return false;
    }

    void await_suspend(std::coroutine_handle<> h) noexcept {
        if (start_hook) start_hook(h);
    }

    ResultT await_resume() {
        if (finish_hook) return finish_hook();
        return ResultT{};
    }
};

template<typename ResultT>
auto make_awaitable_with_hooks(std::function<void(std::coroutine_handle<>)> start,
                              std::function<ResultT()> finish) {
    return GenericAwaiterHooks<ResultT>{std::move(start), std::move(finish)};
}

} // namespace modern::net

export namespace net_io {

using modern::net::GenericAwaiterHooks;
using modern::net::make_awaiter;
using modern::net::make_awaitable_with_hooks;

} // namespace net_io