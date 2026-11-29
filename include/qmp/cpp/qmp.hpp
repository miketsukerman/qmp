// SPDX-License-Identifier: Apache-2.0
//
// C++17 layer over the libqmp C ABI: header-only, no exceptions, no RTTI, no heap.
//
// Everything here wraps the C objects in place. The generated <svc>.qmp.hpp builds a typed
// Proxy and Skeleton on top of it; the payload types are the C structs of <svc>.qmp.h
// themselves (aliases), so a C peer and a C++ peer exchange the same bytes.
//
// Ownership: Client, Server and Subscription<T> hold the C object's storage and release it
// in their destructor. They cannot be copied or moved, because the runtime keeps pointers
// into that storage (mutexes, subscription table). Declare them where they are to live.
#ifndef QMP_CPP_QMP_HPP
#define QMP_CPP_QMP_HPP

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <type_traits>
#include <utility>

#include <qmp/qmp.h>
#include <qmp/qmp_client.h>
#include <qmp/qmp_server.h>

namespace qmp {

// ---- Status and Result ---------------------------------------------------------------------

// Outcome of a call or of a handler.
//   err   0 or a positive errno: the call did not complete (timeout, server gone, refused...)
//   ucode the application status the handler set (a uProtocol UCode by convention), 0 = OK;
//         only meaningful when err == 0
// ok() needs both to be 0. A handler additionally may return Status::deferred().
class Status {
  public:
    constexpr Status() noexcept = default;
    static constexpr Status ok() noexcept { return Status{}; }
    static constexpr Status app(int32_t ucode) noexcept { return Status{0, ucode, false}; }
    static constexpr Status errno_(int err) noexcept { return Status{err, 0, false}; }
    // Handler only: the reply comes later through the skeleton's reply<Method>().
    static constexpr Status deferred() noexcept { return Status{0, 0, true}; }

    constexpr int err() const noexcept { return err_; }
    constexpr int32_t ucode() const noexcept { return ucode_; }
    constexpr bool is_deferred() const noexcept { return deferred_; }
    constexpr bool is_ok() const noexcept { return err_ == 0 && ucode_ == 0 && !deferred_; }
    constexpr explicit operator bool() const noexcept { return is_ok(); }

  private:
    constexpr Status(int err, int32_t ucode, bool deferred) noexcept
        : err_(err), ucode_(ucode), deferred_(deferred) {}
    int err_ = 0;
    int32_t ucode_ = 0;
    bool deferred_ = false;
};

// A Status plus the reply. T is a C payload struct, so Result<T> is trivially copyable.
// value is the reply when status.err() == 0 (it may accompany a non-zero ucode); it is
// zeroed otherwise.
template <class T> struct Result {
    Status status;
    T value;

    constexpr bool is_ok() const noexcept { return status.is_ok(); }
    constexpr explicit operator bool() const noexcept { return status.is_ok(); }
    constexpr int err() const noexcept { return status.err(); }
    constexpr int32_t ucode() const noexcept { return status.ucode(); }
    constexpr const T &operator*() const noexcept { return value; }
    constexpr const T *operator->() const noexcept { return &value; }
};

// ---- options -------------------------------------------------------------------------------

struct CallOptions {
    std::chrono::nanoseconds timeout{0}; // 0 = the client's default
    uint8_t up_priority = 0;             // 0 = native call; 1..7 = UPriority CS0..CS6

    qmp_call_opts_t to_c() const noexcept {
        qmp_call_opts_t o;
        std::memset(&o, 0, sizeof(o));
        o.timeout_ns = timeout.count() > 0 ? static_cast<uint64_t>(timeout.count()) : 0U;
        o.up_priority = up_priority;
        return o;
    }
};

struct ClientConfig {
    const qmp_transport_t *transport = nullptr;  // nullptr = qmp_transport_default()
    std::chrono::nanoseconds default_timeout{0}; // 0 = block forever
    uint32_t reconnect_initial_ms = 0;           // 0 = runtime default
    uint32_t reconnect_max_ms = 0;
    uint32_t reconnect_attempts = 0;

    qmp_client_cfg_t to_c() const noexcept {
        qmp_client_cfg_t c;
        std::memset(&c, 0, sizeof(c));
        c.transport = transport;
        c.default_timeout_ns =
            default_timeout.count() > 0 ? static_cast<uint64_t>(default_timeout.count()) : 0U;
        c.reconnect_initial_ms = reconnect_initial_ms;
        c.reconnect_max_ms = reconnect_max_ms;
        c.reconnect_attempts = reconnect_attempts;
        return c;
    }
};

// The C configuration struct as it is: the application provides the work buffer, the
// deferred pool and the topic storage (see <qmp/qmp_server.h>).
using ServerConfig = ::qmp_server_cfg_t;
using RequestInfo = ::qmp_req_info_t;
using Credentials = ::qmp_cred_t;

// ---- Callback: a bounded, allocation-free callable ------------------------------------------

// Holds a callable of at most 32 bytes that is trivially copyable (a function pointer, or a
// lambda capturing a few pointers or references). Larger or non-trivial callables do not
// compile: nothing is ever allocated or destroyed behind the caller's back.
template <class Signature> class Callback;

template <class R, class... Args> class Callback<R(Args...)> {
  public:
    static constexpr std::size_t kCapacity = 32;

    Callback() noexcept = default;

    template <class F, class = std::enable_if_t<!std::is_same<std::decay_t<F>, Callback>::value>>
    Callback(F &&f) noexcept { // NOLINT(google-explicit-constructor)
        using Fn = std::decay_t<F>;
        static_assert(sizeof(Fn) <= kCapacity, "qmp::Callback: the callable exceeds 32 bytes");
        static_assert(alignof(Fn) <= alignof(std::max_align_t), "qmp::Callback: over-aligned");
        static_assert(std::is_trivially_copyable<Fn>::value,
                      "qmp::Callback: the callable must be trivially copyable");
        static_assert(std::is_trivially_destructible<Fn>::value,
                      "qmp::Callback: the callable must be trivially destructible");
        ::new (static_cast<void *>(storage_)) Fn(std::forward<F>(f));
        invoke_ = [](const void *self, Args... args) -> R {
            return (*static_cast<const Fn *>(self))(std::forward<Args>(args)...);
        };
    }

    explicit operator bool() const noexcept { return invoke_ != nullptr; }
    R operator()(Args... args) const { return invoke_(storage_, std::forward<Args>(args)...); }

  private:
    alignas(std::max_align_t) unsigned char storage_[kCapacity] = {};
    R (*invoke_)(const void *, Args...) = nullptr;
};

// ---- Client --------------------------------------------------------------------------------

// Owns one qmp_client_t. The generated Proxy derives its typed calls from this.
class Client {
  public:
    Client() noexcept { std::memset(&c_, 0, sizeof(c_)); }
    ~Client() { close(); }
    Client(const Client &) = delete;
    Client &operator=(const Client &) = delete;

    // Disconnect and release the notification channel. Subscriptions of this client must
    // have been destroyed (or unsubscribed) before. Safe to call twice.
    Status close() noexcept {
        if (!open_) {
            return Status::ok();
        }
        open_ = false;
        return Status::errno_(qmp_client_close(&c_));
    }

    // Wait up to `timeout` for a topic notification, then deliver every pending update to
    // the subscription callbacks on the calling thread. As in the C API a timeout of zero
    // waits without limit. ETIMEDOUT when nothing arrived, ESRCH when the server died
    // (call reconnect()), EINVAL without an active subscription.
    Status poll(std::chrono::nanoseconds timeout) noexcept {
        return Status::errno_(qmp_client_poll(
            &c_, timeout.count() > 0 ? static_cast<uint64_t>(timeout.count()) : 0U));
    }

    // Connect again after the server died, with the configured backoff; subscriptions are
    // re-established on the new session.
    Status reconnect() noexcept { return Status::errno_(qmp_client_reconnect(&c_)); }

    bool connected() const noexcept { return open_ && qmp_client_is_connected(&c_) != 0; }
    // Changes whenever the server restarts.
    uint32_t server_generation() const noexcept { return qmp_client_server_generation(&c_); }
    uint8_t server_minor() const noexcept { return qmp_client_server_minor(&c_); }

    // The C object, for the parts of the C API that have no wrapper.
    qmp_client_t *raw() noexcept { return &c_; }
    const qmp_client_t *raw() const noexcept { return &c_; }

  protected:
    // For the generated Proxy::connect(): rc is the result of the generated C connect.
    Status opened(int rc) noexcept {
        open_ = rc == 0;
        return Status::errno_(rc);
    }
    static Status from_call(int rc, int32_t ucode) noexcept {
        return rc != 0 ? Status::errno_(rc) : Status::app(ucode);
    }

  private:
    qmp_client_t c_;
    bool open_ = false;
};

// ---- Subscription --------------------------------------------------------------------------

// One topic subscription: the runtime state, the buffer the newest sample is copied into
// and the callback. Declare it next to the proxy, pass it to proxy.subscribe<Topic>(), and
// keep it alive for as long as updates are wanted; the destructor unsubscribes. It must be
// destroyed before its proxy.
//
// The callback runs on the thread that calls poll(), with the sample, its sequence number
// and the number of updates lost since the previous one (never hidden).
template <class Sample> class Subscription {
  public:
    using Handler = Callback<void(const Sample &, uint64_t seq, uint64_t dropped)>;

    Subscription() noexcept {
        std::memset(&sub_, 0, sizeof(sub_));
        std::memset(&sample_, 0, sizeof(sample_));
    }
    ~Subscription() { reset(); }
    Subscription(const Subscription &) = delete;
    Subscription &operator=(const Subscription &) = delete;

    bool active() const noexcept { return client_ != nullptr; }

    // Unsubscribe now. Safe to call twice.
    Status reset() noexcept {
        if (client_ == nullptr) {
            return Status::ok();
        }
        qmp_client_t *c = client_;
        client_ = nullptr;
        return Status::errno_(qmp_client_unsubscribe(c, &sub_));
    }

    // Used by the generated Proxy::subscribe<Topic>().
    Status start(qmp_client_t *c, uint16_t topic_id, Handler handler) noexcept {
        if (client_ != nullptr) {
            return Status::errno_(EBUSY);
        }
        handler_ = handler;
        int rc = qmp_client_subscribe(c, topic_id, &sample_, sizeof(sample_), &Subscription::tramp,
                                      this, &sub_);
        if (rc == 0) {
            client_ = c;
        }
        return Status::errno_(rc);
    }

  private:
    static void tramp(void *ctx, const void *sample, uint32_t len, uint64_t seq, uint64_t dropped) {
        auto *self = static_cast<Subscription *>(ctx);
        if (len == sizeof(Sample) && self->handler_) {
            self->handler_(*static_cast<const Sample *>(sample), seq, dropped);
        }
    }

    qmp_sub_t sub_;
    Sample sample_;
    Handler handler_;
    qmp_client_t *client_ = nullptr;
};

// ---- Server --------------------------------------------------------------------------------

// Owns one qmp_server_t. A generated Skeleton is registered on it with
// skeleton.registerOn(server).
class Server {
  public:
    Server() noexcept { std::memset(&s_, 0, sizeof(s_)); }
    ~Server() { close(); }
    Server(const Server &) = delete;
    Server &operator=(const Server &) = delete;

    Status init(const ServerConfig &cfg) noexcept {
        if (open_) {
            return Status::errno_(EBUSY);
        }
        int rc = qmp_server_init(&s_, &cfg);
        open_ = rc == 0;
        return Status::errno_(rc);
    }
    // Serve on the calling thread plus nthreads - 1 workers until stop().
    Status run() noexcept { return Status::errno_(qmp_server_run(&s_)); }
    // Any thread; run() then returns.
    Status stop() noexcept { return Status::errno_(qmp_server_stop(&s_)); }
    // After run() has returned. Safe to call twice.
    Status close() noexcept {
        if (!open_) {
            return Status::ok();
        }
        open_ = false;
        return Status::errno_(qmp_server_close(&s_));
    }
    uint32_t generation() const noexcept { return qmp_server_generation(&s_); }
    qmp_server_t *raw() noexcept { return &s_; }

  private:
    qmp_server_t s_;
    bool open_ = false;
};

// ---- Request -------------------------------------------------------------------------------

// The request a handler is serving. Valid inside the handler; after Status::deferred()
// until it has been answered with the skeleton's reply<Method>(), was cancelled
// (onCancel) or its client went away.
class Request {
  public:
    explicit Request(qmp_req_t *req) noexcept : req_(req) {}

    RequestInfo info() const noexcept {
        RequestInfo i;
        std::memset(&i, 0, sizeof(i));
        (void)qmp_req_get_info(req_, &i);
        return i;
    }
    bool canceled() const noexcept { return qmp_req_canceled(req_) != 0; }
    qmp_req_t *raw() const noexcept { return req_; }

  private:
    qmp_req_t *req_;
};

namespace detail {

// What a C handler returns for a Status (see qmp_handler_fn): QMP_HANDLED with *status, or
// QMP_DEFERRED, or a positive errno that the client sees as the call's error.
inline int handler_result(Status s, int32_t *status) noexcept {
    if (s.is_deferred()) {
        return QMP_DEFERRED;
    }
    if (s.err() != 0) {
        return s.err();
    }
    *status = s.ucode();
    return QMP_HANDLED;
}

} // namespace detail

} // namespace qmp

#endif // QMP_CPP_QMP_HPP
