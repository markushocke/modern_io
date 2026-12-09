module;

#ifndef _MSC_VER
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <span>
#include <expected>
#include <system_error>
#include <coroutine>
#include <atomic>
#include <stop_token>
#include <functional>
#include <string_view>
#endif

export module net_io.async_concepts;

export import modern.exec;

#ifdef _MSC_VER
import <concepts>;
import <cstddef>;
import <cstdint>;
import <memory>;
import <utility>;
import <span>;
import <expected>;
import <system_error>;
import <coroutine>;
import <functional>;
import <string_view>;
#endif

namespace net_io_concepts
{
    // Base awaiter with a result type
  template<typename A, typename R>
  concept AwaiterOf = requires(A a, std::coroutine_handle<> h) {
      { a.await_ready() } -> std::convertible_to<bool>;
      { a.await_suspend(h) };
      { a.await_resume() } -> std::same_as<R>;
  };

    // Awaiter for std::expected<void, std::error_code>
  template<typename A>
  concept AwaiterOfExpectedVoid = requires(A a, std::coroutine_handle<> h) {
      { a.await_ready() } -> std::convertible_to<bool>;
      { a.await_suspend(h) };
      { a.await_resume() } -> std::same_as<std::expected<void,std::error_code>>;
  };

    // Generic expected<V, std::error_code>
  template<typename A, typename V>
  concept AwaiterOfExpected = requires(A a, std::coroutine_handle<> h) {
      { a.await_ready() } -> std::convertible_to<bool>;
      { a.await_suspend(h) };
      { a.await_resume() } -> std::same_as<std::expected<V,std::error_code>>;
  };

    // Async read/write (use decltype(expr) as the awaiter type)
  export template<typename T>
  concept AsyncReadable = requires(T& t, char* buf, std::size_t n, std::span<char> s) {
      { t.read_async(buf, n) } -> std::same_as<decltype(t.read_async(buf, n))>; // syntaktisch ok
      requires AwaiterOfExpected<decltype(t.read_async(buf, n)), std::size_t>;
      { t.read_async(s) }     -> std::same_as<decltype(t.read_async(s))>;
      requires AwaiterOfExpected<decltype(t.read_async(s)), std::size_t>;
  };

  export template<typename T>
  concept AsyncWritable = requires(T& t, const char* buf, std::size_t n, std::span<const char> s) {
      { t.write_async(buf, n) } -> std::same_as<decltype(t.write_async(buf, n))>;
      requires AwaiterOfExpected<decltype(t.write_async(buf, n)), std::size_t>;
      { t.write_async(s) }      -> std::same_as<decltype(t.write_async(s))>;
      requires AwaiterOfExpected<decltype(t.write_async(s)), std::size_t>;
  };

        // Combination concepts
  export template<typename T>
  concept AsyncTransportable =
      AsyncReadable<T> && AsyncWritable<T> &&
      requires(T& t) {
        { t.open() }  -> std::same_as<void>;
        { t.close() } -> std::same_as<void>;
      };
    // Awaiter whose await_resume() returns an std::expected<V,std::error_code> where V is AsyncTransportable
  template<typename A>
  concept AwaiterOfExpectedTransport = requires(A a, std::coroutine_handle<> h) {
      { a.await_ready() } -> std::convertible_to<bool>;
      { a.await_suspend(h) };
      { a.await_resume() } -> std::same_as<std::expected<typename decltype(a.await_resume())::value_type, std::error_code>>;
      requires AsyncTransportable<typename decltype(a.await_resume())::value_type>;
  };

    // Optional synchronous additions (for hybrid adapters)
  template<typename T>
  concept HasSyncFlush = requires(T& t) {
      { t.flush() } -> std::same_as<std::expected<void,std::error_code>>;
  };
  template<typename T>
  concept HasSyncEof = requires(T& t) {
      { t.eof() } -> std::same_as<std::expected<bool,std::error_code>>;
  };

    // Async lifecycle
  export template<typename T>
  concept AsyncConnectable = requires(T& t) {
      { t.connect_async() } -> std::same_as<decltype(t.connect_async())>;
      requires AwaiterOfExpectedVoid<decltype(t.connect_async())>;
  };
  export template<typename T>
  concept AsyncClosable = requires(T& t) {
      { t.close_async() } -> std::same_as<decltype(t.close_async())>;
      requires AwaiterOfExpectedVoid<decltype(t.close_async())>;
  };
  export template<typename T, typename Endpoint>
  concept AsyncConnectableTo = requires(T& t, const Endpoint& ep) {
      { t.connect_async(ep) } -> std::same_as<decltype(t.connect_async(ep))>;
      requires AwaiterOfExpectedVoid<decltype(t.connect_async(ep))>;
  };

    // Flush/EOF asynchronous
  export template<typename T>
  concept AsyncFlushable = requires(T& t) {
      { t.flush_async() } -> std::same_as<decltype(t.flush_async())>;
      requires AwaiterOfExpectedVoid<decltype(t.flush_async())>;
  };
  export template<typename T>
  concept AsyncEOFAware = requires(T& t) {
      { t.eof_async() } -> std::same_as<decltype(t.eof_async())>;
      requires AwaiterOfExpected<decltype(t.eof_async()), bool>;
  };

  export template<typename T>
  concept PureAsyncTransport =
      AsyncReadable<T> && AsyncWritable<T> &&
      AsyncConnectable<T> && AsyncClosable<T>;

  export template<typename T>
  concept AsyncTransportWithFlush =
      AsyncTransportable<T> &&
      (AsyncFlushable<T> || HasSyncFlush<T>);

  export template<typename T>
  concept AsyncFullDuplex =
      AsyncReadable<T> &&
      AsyncWritable<T> &&
      (AsyncConnectable<T> || true) &&
      (AsyncClosable<T>   || true) &&
      (AsyncFlushable<T>  || HasSyncFlush<T> || true) &&
      (AsyncEOFAware<T>   || HasSyncEof<T>   || true);

  // Server (async accept)
  export template<typename S>
  concept AsyncAcceptable = requires(S& s) {
      { s.start() } -> std::same_as<void>;
      { s.stop() } -> std::same_as<void>;
  };
}

export namespace modern::net
{
  enum class IOEvent : std::uint8_t {
      None  = 0,
      Read  = 1u << 0,
      Write = 1u << 1,
      Error = 1u << 2,
      Hangup = 1u << 3
  };

  [[nodiscard]] constexpr IOEvent operator|(IOEvent lhs, IOEvent rhs) noexcept {
      return static_cast<IOEvent>(
          static_cast<std::uint8_t>(lhs) | static_cast<std::uint8_t>(rhs));
  }

  [[nodiscard]] constexpr IOEvent operator&(IOEvent lhs, IOEvent rhs) noexcept {
      return static_cast<IOEvent>(
          static_cast<std::uint8_t>(lhs) & static_cast<std::uint8_t>(rhs));
  }

  [[nodiscard]] constexpr bool has_event(IOEvent events, IOEvent event) noexcept {
      return (static_cast<std::uint8_t>(events) & static_cast<std::uint8_t>(event)) != 0;
  }

#ifdef _WIN32
  using NativeIoHandleType = void*;
#else
  using NativeIoHandleType = int;
#endif

  struct IoRegistrationToken {
      std::uint64_t value{};
      [[nodiscard]] explicit constexpr operator bool() const noexcept { return value != 0; }
      friend constexpr bool operator==(IoRegistrationToken, IoRegistrationToken) noexcept = default;
  };

  enum class IoCompletion : std::uint8_t {
      pending,
      ready,
      cancelled,
      closed,
      reactor_shutdown
  };

  // Atomic phase/reason protocol for one managed I/O operation.
  //
  // A managed wait is born in `arming`. The awaiting coroutine calls
  // `arm()` only after the reactor registration has fully returned;
  // the arming -> armed CAS is the point after which the reactor may
  // safely resume the coroutine handle. A completion landing while
  // the state is still `arming` stores the reason without resuming:
  // the terminal transition publishes the reason atomically with the
  // phase, and the failed `arm()` lets the coroutine continue inline
  // and observe the reason instead of suspending forever. Terminal
  // wins once: the first completion fixes the reason and later
  // completions lose.
  class IoOperationState {
  public:
      // Arm transition for the awaiting coroutine. Returns true only
      // when the state was still `arming`, in which case it becomes
      // `armed` and the caller may suspend safely. False means a
      // completion already won and published the terminal reason.
      [[nodiscard]] bool arm() noexcept {
          auto current = state_.load(std::memory_order_acquire);
          if (decode_phase(current) != Phase::arming)
              return false;
          return state_.compare_exchange_strong(
              current, encode(Phase::armed, IoCompletion::pending),
              std::memory_order_acq_rel, std::memory_order_acquire);
      }

      // Completion protocol. Returns true only when this completion
      // won the CAS from `armed`; the caller then owns the single
      // coroutine-handle resume. A completion landing during `arming`
      // stores the reason and returns false (no resume; the awaiting
      // coroutine observes the reason inline when its arm() fails).
      // Once terminal, the first reason wins.
      [[nodiscard]] bool complete(IoCompletion desired) noexcept {
          for (;;) {
              auto current = state_.load(std::memory_order_acquire);
              if (decode_phase(current) == Phase::terminal)
                  return false;
              if (state_.compare_exchange_strong(
                      current, encode(Phase::terminal, desired),
                      std::memory_order_acq_rel, std::memory_order_acquire)) {
                  return decode_phase(current) == Phase::armed;
              }
              // Lost a concurrent arm()/complete() race; retry on the
              // fresh state so a completion never strands an operation.
          }
      }

      [[nodiscard]] IoCompletion completion() const noexcept {
          auto current = state_.load(std::memory_order_acquire);
          if (decode_phase(current) != Phase::terminal)
              return IoCompletion::pending;
          return static_cast<IoCompletion>(current & kReasonMask);
      }

  private:
      enum class Phase : std::uint32_t { arming = 0, armed = 1, terminal = 2 };
      static constexpr std::uint32_t kPhaseShift = 4;
      static constexpr std::uint32_t kPhaseMask = 0x30;
      static constexpr std::uint32_t kReasonMask = 0x0F;

      static constexpr std::uint32_t encode(Phase phase, IoCompletion reason) noexcept {
          return (static_cast<std::uint32_t>(phase) << kPhaseShift)
              | static_cast<std::uint32_t>(reason);
      }
      static constexpr Phase decode_phase(std::uint32_t state) noexcept {
          return static_cast<Phase>((state & kPhaseMask) >> kPhaseShift);
      }

      std::atomic<std::uint32_t> state_{encode(Phase::arming, IoCompletion::pending)};
  };

  struct IoRegistration {
      NativeIoHandleType handle{};
      IOEvent events{IOEvent::None};
      std::coroutine_handle<> resume_handle{};
      std::shared_ptr<void> owner{};
      modern::scheduler completion_scheduler{};
      std::stop_token stop_token{};
      std::shared_ptr<IoOperationState> operation_state{};
  };

    // A dependency-free diagnostics boundary. Applications can adapt their
    // own logger without introducing a modern_io -> modern_log dependency.
    enum class IoLogLevel : std::uint8_t { trace, debug, info, warn, error, fatal };

    struct IoDiagnostics {
        IoLogLevel minimum_level{IoLogLevel::warn};
        // Called synchronously on producer threads.
        // Must be thread-safe, keep work bounded and not re-enter this reactor.
        // The message view is valid only for the duration of this call.
        std::function<void(IoLogLevel, std::string_view)> write{};
    };

    class EventReactor {
    public:
      virtual ~EventReactor() = default;
      [[nodiscard]] virtual IoRegistrationToken register_io(const IoRegistration& registration) = 0;
      // Drop one registration. The matching waiter is resumed exactly once
      // with `cancelled` (mapped to operation_canceled); a dropped
      // registration never strands its coroutine frame.
      virtual void deregister(IoRegistrationToken token) = 0;
      // Remove all registrations for fd and resume EVERY waiter on it with
      // `reason` — stateful and raw waiters alike, never stranded
      // (default: closed -> bad_file_descriptor for logical close;
      // an explicit caller stop passes cancelled -> operation_canceled).
      virtual void deregister(int fd, IoCompletion reason = IoCompletion::closed) = 0;
      [[nodiscard]] virtual bool diagnostics_enabled(IoLogLevel) const noexcept { return false; }
      virtual void log(IoLogLevel, std::string_view) const noexcept {}
      [[nodiscard]] virtual bool is_debug_enabled() const noexcept {
          return diagnostics_enabled(IoLogLevel::debug);
      }
    };

    template<typename T>
    concept NativeIoHandle = requires(T& t) {
      { t.native_handle() } -> std::convertible_to<NativeIoHandleType>;
    };

    template<typename Handle>
    requires std::convertible_to<Handle, NativeIoHandleType>
    [[nodiscard]] inline IoRegistration make_io_registration(
      Handle handle,
      IOEvent events,
      std::coroutine_handle<> resume_handle,
      std::shared_ptr<void> owner = {}) {
      return IoRegistration{
        static_cast<NativeIoHandleType>(handle),
        events,
        resume_handle,
        std::move(owner),
        {},
        {},
        {}
      };
    }

    // Stateful variant: attaches the managed IoOperationState so the
    // reactor resumes the coroutine only through the state protocol.
    template<typename Handle>
    requires std::convertible_to<Handle, NativeIoHandleType>
    [[nodiscard]] inline IoRegistration make_io_registration(
      Handle handle,
      IOEvent events,
      std::coroutine_handle<> resume_handle,
      std::shared_ptr<void> owner,
      std::shared_ptr<IoOperationState> operation_state) {
      return IoRegistration{
        static_cast<NativeIoHandleType>(handle),
        events,
        resume_handle,
        std::move(owner),
        {},
        {},
        std::move(operation_state)
      };
    }

  template<NativeIoHandle T>
    [[nodiscard]] inline IoRegistration make_io_registration(
      T& io_device,
      IOEvent events,
      std::coroutine_handle<> resume_handle,
      std::shared_ptr<void> owner = {}) {
      return make_io_registration(io_device.native_handle(), events, resume_handle, std::move(owner));
    }

    template<typename T>
  concept IoRegistrationLike = requires(T r) {
      { r.handle } -> std::convertible_to<NativeIoHandleType>;
      { r.events } -> std::convertible_to<IOEvent>;
      { r.resume_handle } -> std::same_as<std::coroutine_handle<>&>;
      { r.owner } -> std::same_as<std::shared_ptr<void>&>;
  };

  template<typename T>
  concept EventReactorLike = requires(T& reactor, const IoRegistration& registration, int fd) {
      { reactor.register_io(registration) } -> std::same_as<IoRegistrationToken>;
      reactor.deregister(IoRegistrationToken{});
      { reactor.deregister(fd) } -> std::same_as<void>;
  };
} // namespace modern::net

export namespace net_io {

using NativeIoHandleType = modern::net::NativeIoHandleType;
using modern::net::EventReactor;
using modern::net::IoLogLevel;
using modern::net::IoDiagnostics;
using modern::net::has_event;
using modern::net::IOEvent;
using modern::net::IoRegistration;
using modern::net::IoRegistrationToken;
using modern::net::IoCompletion;
using modern::net::IoOperationState;
using modern::net::make_io_registration;

template<typename T>
concept NativeIoHandle = modern::net::NativeIoHandle<T>;

template<typename T>
concept IoRegistrationLike = modern::net::IoRegistrationLike<T>;

template<typename T>
concept EventReactorLike = modern::net::EventReactorLike<T>;

} // namespace net_io
