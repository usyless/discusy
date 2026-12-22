#pragma once

#include <algorithm>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <version>

#include <boost/container/small_vector.hpp>

#include <glaze/util/inline.hpp>

#include "coro.hpp"
#include "io_context.hpp"
#include "types.hpp"
#include "log.hpp" // IWYU pragma: keep
#ifdef DISCUSY_USE_ETF
#include "etf.hpp"
#else
#include "json.hpp"
#endif
#include "asio_helpers.hpp"
#include "atomic_shared_ptr.hpp"

namespace discusy {

#ifdef DISCUSY_USE_ETF
namespace gateway_protocol = etf;
#else
namespace gateway_protocol = json;
#endif

enum class callback_priority : std::uint8_t {
    user = 0,
    system = 1,
};

class bot;

template <typename Obj>
GLZ_ALWAYS_INLINE void attach_bot(Obj& obj, bot* b) noexcept {
    if constexpr (requires { obj.set_bot_void(b); }) {
        obj.set_bot_void(b);
    }
}

namespace detail {

struct callback_interface {
    boost::asio::any_io_executor ex;
    std::atomic<bool> unregistered{false};
    bool is_async_{false};

    explicit callback_interface(boost::asio::any_io_executor exec, bool is_async = false) noexcept
        : ex{std::move(exec)}, is_async_{is_async} {}
    callback_interface() noexcept = default;
    callback_interface(const callback_interface&) = delete;
    callback_interface& operator=(const callback_interface&) = delete;
    callback_interface(callback_interface&&) = delete;
    callback_interface& operator=(callback_interface&&) = delete;

    virtual ~callback_interface() noexcept = default;

    [[nodiscard]] constexpr bool is_async() const noexcept { return is_async_; }
    [[nodiscard]] const boost::asio::any_io_executor& get_executor() const noexcept { return ex; }
    virtual bool invoke_sync(const void*) { return true; }
    virtual coro::awaitable<bool> invoke_async(const void*) { co_return true; }
};

template <typename F, typename T>
concept callback_predicate =
    !ctx::detail::is_known_token_v<F> &&
    std::invocable<std::decay_t<F>&, const T&> &&
    std::same_as<std::invoke_result_t<std::decay_t<F>&, const T&>, bool>;

struct once_interface : std::enable_shared_from_this<once_interface> {
    callback_id id{0};
    std::atomic<bool> completed{false};

    explicit once_interface(const callback_id cb_id = 0) noexcept : id{cb_id} {}
    virtual ~once_interface() noexcept = default;
    once_interface(const once_interface&) = delete;
    once_interface& operator=(const once_interface&) = delete;
    once_interface(once_interface&&) = delete;
    once_interface& operator=(once_interface&&) = delete;

    virtual void trigger(const void* data, const boost::asio::any_io_executor& core_exec) noexcept = 0;
    virtual void on_callback_destroyed(const ctx::io_context::executor_t& io_exec) noexcept = 0;
};

struct when_interface : std::enable_shared_from_this<when_interface> {
    static constexpr auto INVALID_IDX = std::numeric_limits<std::size_t>::max();

    // Serializes predicate invocations on this node and ensures any in-flight
    // predicate finishes before cancellation/destruction resumes the caller.
    std::mutex match_mtx;
    std::atomic<bool> completed{false};
    std::atomic<bool> complete_entered{false};
    std::size_t vector_idx{INVALID_IDX};

    when_interface() noexcept = default;
    virtual ~when_interface() noexcept = default;
    when_interface(const when_interface&) = delete;
    when_interface& operator=(const when_interface&) = delete;
    when_interface(when_interface&&) = delete;
    when_interface& operator=(when_interface&&) = delete;

    // Returns true if this waiter is now completed (matched, cancelled, or aborted).
    virtual bool try_match(const void* data) noexcept = 0;
    virtual void on_callback_destroyed(const ctx::io_context::executor_t& io_exec) noexcept = 0;

    constexpr void set_invalid_idx() noexcept {
        vector_idx = INVALID_IDX;
    }

    [[nodiscard]] constexpr bool is_invalid_idx() const noexcept {
        return vector_idx == INVALID_IDX;
    }
};

enum class push_waiter_result : std::uint8_t {
    pushed,
    already_completed,
    destroyed,
    no_memory,
};

struct callback_entry {
    callback_id id{0};
    std::shared_ptr<callback_interface> func{};
};

struct callback_snapshot {
    boost::container::small_vector<std::shared_ptr<callback_interface>, 2> system_callbacks;
    boost::container::small_vector<std::shared_ptr<callback_interface>, 4> user_callbacks;
    std::size_t async_count{0};

    [[nodiscard]] bool empty() const noexcept {
        return system_callbacks.empty() && user_callbacks.empty();
    }
};

struct erased_event_data {
    void* owner{nullptr};
    const void* data{nullptr};
    void (*destroy)(void*) noexcept {nullptr};

    erased_event_data() noexcept = default;
    erased_event_data(void* o, const void* d, void (*fn)(void*) noexcept) noexcept
        : owner{o}, data{d}, destroy{fn} {}
    erased_event_data(const erased_event_data&) = delete;
    erased_event_data& operator=(const erased_event_data&) = delete;
    erased_event_data(erased_event_data&& other) noexcept
        : owner{std::exchange(other.owner, nullptr)},
          data{std::exchange(other.data, nullptr)},
          destroy{std::exchange(other.destroy, nullptr)} {}
    erased_event_data& operator=(erased_event_data&& other) noexcept {
        if (this != &other) {
            reset();
            owner = std::exchange(other.owner, nullptr);
            data = std::exchange(other.data, nullptr);
            destroy = std::exchange(other.destroy, nullptr);
        }
        return *this;
    }
    ~erased_event_data() noexcept { reset(); }

    void reset() noexcept {
        if (owner != nullptr && destroy != nullptr) {
            destroy(owner);
        }
        owner = nullptr;
        data = nullptr;
        destroy = nullptr;
    }

    [[nodiscard]] explicit operator bool() const noexcept { return data != nullptr; }
};

struct callback_core;

using payload_sync_fn = void (*)(std::shared_ptr<callback_core>, std::shared_ptr<const callback_snapshot>, bot*, std::string&);
using payload_parse_fn = erased_event_data (*)(bot*, std::string&);

struct callback_core {
    ctx::io_context::executor_t exec;
    boost::asio::any_io_executor any_exec;
    boost::container::small_vector<callback_entry, 2> system_callbacks;
    boost::container::small_vector<callback_entry, 4> user_callbacks;
    std::atomic<callback_id> cb_idx{0};
    atomic_shared_ptr<const callback_snapshot> snapshot{nullptr};
    std::atomic<std::size_t> active_count{0};
    std::mutex mtx;

    std::atomic<payload_sync_fn> payload_sync{nullptr};
    std::atomic<payload_parse_fn> payload_parse{nullptr};

    std::mutex incoming_mtx;
    boost::container::small_vector<std::shared_ptr<when_interface>, 8> incoming_waiters;
    bool waiters_destroyed{false};
    std::atomic<std::size_t> when_waiters_count{0};
    std::mutex when_mtx;
    boost::container::small_vector<std::shared_ptr<when_interface>, 8> active_waiters;

    std::mutex once_mtx;
    boost::container::small_vector<std::shared_ptr<once_interface>, 8> once_waiters;
    bool once_waiters_destroyed{false};
    std::atomic<std::size_t> once_waiters_count{0};

    callback_core(const callback_core&) = delete;
    callback_core& operator=(const callback_core&) = delete;
    callback_core(callback_core&&) = delete;
    callback_core& operator=(callback_core&&) = delete;

    explicit callback_core(const ctx::io_context::executor_t& ex)
        : exec{ex}, any_exec{ex} {}

    ~callback_core() noexcept = default;

    void register_payload_parsers(const payload_sync_fn sync_fn, const payload_parse_fn parse_fn) noexcept {
        if (payload_sync.load(std::memory_order_relaxed) == nullptr) {
            payload_sync.store(sync_fn, std::memory_order_release);
        }
        if (payload_parse.load(std::memory_order_relaxed) == nullptr) {
            payload_parse.store(parse_fn, std::memory_order_release);
        }
    }

    push_waiter_result push_when_waiter(std::shared_ptr<when_interface> node) noexcept;

    push_waiter_result push_once_waiter(std::shared_ptr<once_interface> node) noexcept;

    // Must be called with when_mtx held. Returns any waiters that could not be
    // moved into active_waiters due to OOM so the caller can abort them outside locks.
    boost::container::small_vector<std::shared_ptr<when_interface>, 8> drain_incoming_when_waiters() noexcept;

    void dispatch_once_waiters(const void* data);

    void dispatch_when_waiters(const void* data);

    // Clean up completed/cancelled waiters when events are not triggering matches.
    // Zero-allocation and noexcept.
    void clear_completed_waiter(const std::shared_ptr<when_interface>& node) noexcept;

    void clear_completed_once_waiter(const std::shared_ptr<once_interface>& node) noexcept;

    bool unregister_once(callback_id id) noexcept;

    void abort_all_when_waiters() noexcept;

    [[nodiscard]] bool has_any_waiters() const noexcept {
        return when_waiters_count.load(std::memory_order_acquire) != 0 ||
               once_waiters_count.load(std::memory_order_acquire) != 0;
    }

    // Must be called with mtx held. Returns the replaced snapshot so the caller
    // destroys it outside mtx.
    [[nodiscard]] std::shared_ptr<const callback_snapshot> rebuild_snapshot();

    bool unregister(callback_id id);

    [[nodiscard]] std::shared_ptr<const callback_snapshot> get_snapshot() const noexcept {
        return snapshot.load(std::memory_order_acquire);
    }
};

class callback_base {
protected:
    std::shared_ptr<callback_core> core_;
    ctx::io_context& io_ctx_;
    std::atomic<bot*> bot_ptr_{nullptr};

    static void fire_sync_internal(
        std::shared_ptr<callback_core> core,
        std::shared_ptr<const callback_snapshot> snap,
        const void* data
    );

    static coro::awaitable<void> fire_async_internal(
        std::shared_ptr<callback_core> core,
        std::shared_ptr<const callback_snapshot> snap,
        erased_event_data data_box
    );

    void launch_async_erased(
        std::shared_ptr<callback_core> core,
        std::shared_ptr<const callback_snapshot> snap,
        erased_event_data data
    );

    void fire_payload_erased(
        std::string_view payload,
        payload_sync_fn sync_fn,
        payload_parse_fn parse_fn
    );

    callback_id register_callback(
        callback_id id,
        callback_priority prio,
        std::shared_ptr<callback_interface> ptr
    );

public:
    callback_base(const callback_base&) = delete;
    callback_base& operator=(const callback_base&) = delete;
    callback_base(callback_base&&) = delete;
    callback_base& operator=(callback_base&&) = delete;

    explicit callback_base(ctx::io_context& ctx);

    void set_bot(bot* b) noexcept {
        bot_ptr_.store(b, std::memory_order_relaxed);
    }

    ~callback_base() noexcept;

    [[nodiscard]] callback_id reserve_id() noexcept {
        return ++core_->cb_idx;
    }

    bool unregister(const callback_id id) {
        if (!core_) return false;
        return core_->unregister(id);
    }

    [[nodiscard]] bool has_listeners() const noexcept {
        if (!core_) return false;
        return core_->active_count.load(std::memory_order_acquire) != 0 ||
               core_->has_any_waiters();
    }

    void abort_waiters() noexcept {
        if (core_) core_->abort_all_when_waiters();
    }

    // Dispatches a raw gateway payload using the parser lazily registered by
    // listen*() or when(). Events with no registered listener never instantiate
    // their Glaze parser and short-circuit here at zero cost.
    void fire_registered_payload(std::string_view payload);
};

} // namespace detail

// should callback unregister and register be dispatch or post?
// if im currently running callbacks and i unregister one should i unregister it immediately
// or unregister it after theyve all run?
//
// there will also be some mutex contention here but just dont register or unregister too much and its fine
template <typename T>
class Callback : private detail::callback_base {
    template <typename F>
    struct sync_callback final : detail::callback_interface {
        F func;

        template <typename FF>
        explicit sync_callback(FF&& f, boost::asio::any_io_executor executor) noexcept(std::is_nothrow_constructible_v<F, FF&&>)
            : detail::callback_interface{std::move(executor), false}, func(std::forward<FF>(f)) {}

        bool invoke_sync(const void* data_ptr) override final {
            const auto& data = *static_cast<const T*>(data_ptr);
            using Result = std::invoke_result_t<F&, const T&>;
            if constexpr (std::is_same_v<Result, bool>) {
                return std::invoke(func, data);
            } else {
                std::invoke(func, data);
                return true;
            }
        }
    };

    template <typename F>
    struct async_callback final : detail::callback_interface {
        F func;

        template <typename FF>
        explicit async_callback(FF&& f, boost::asio::any_io_executor executor) noexcept(std::is_nothrow_constructible_v<F, FF&&>)
            : detail::callback_interface{std::move(executor), true}, func(std::forward<FF>(f)) {}

        coro::awaitable<bool> invoke_async(const void* data_ptr) override final {
            const auto& data = *static_cast<const T*>(data_ptr);
            using Result = std::invoke_result_t<F&, const T&>;
            if constexpr (std::is_same_v<Result, coro::awaitable<bool>>) {
                return std::invoke(func, data);
            } else {
                // reference is fine here for coro as itll live throughout and is in a shared ptr
                return [](auto& cb, const T& arg) -> coro::awaitable<bool> {
                    using Awaiter = coro::get_awaiter_t<Result>;
                    using ResumeResult = decltype(std::declval<Awaiter&>().await_resume());
                    if constexpr (std::is_same_v<ResumeResult, bool>) {
                        co_return co_await std::invoke(cb, arg);
                    } else {
                        co_await std::invoke(cb, arg);
                        co_return true;
                    }
                }(func, data);
            }
        }
    };

    template <typename W>
    #ifdef _MSC_VER
    __declspec(noinline)
    #elif defined(__GNUC__) || defined(__clang__)
    __attribute__((noinline))
    #endif
    static bool parse_and_attach_payload(W& p, bot* bot_ptr, std::string& payload) {
        if (gateway_protocol::parse(p, payload)) return false;
        attach_bot(p.d, bot_ptr);
        return true;
    }

    template <typename W>
    static void dispatch_payload_sync(
        std::shared_ptr<detail::callback_core> core,
        std::shared_ptr<const detail::callback_snapshot> snap,
        bot* bot_ptr,
        std::string& payload
    ) {
        W p{};
        if (!parse_and_attach_payload(p, bot_ptr, payload)) return;
        detail::callback_base::fire_sync_internal(std::move(core), std::move(snap), std::addressof(p.d));
    }

    template <typename W>
    static detail::erased_event_data parse_payload_boxed(bot* bot_ptr, std::string& payload) {
        auto holder = std::make_unique<W>();
        if (!parse_and_attach_payload(*holder, bot_ptr, payload)) return {};
        W* raw = holder.release();
        return detail::erased_event_data{
            raw,
            std::addressof(raw->d),
            [](void* ptr) noexcept { delete static_cast<W*>(ptr); },
        };
    }

    static void ensure_gateway_parsers(detail::callback_core& core) noexcept {
        if constexpr (recieve_event::is_gateway_event_v<T>) {
            using wire_payload_t = recieve_event::payload<T>;
            core.register_payload_parsers(
                &dispatch_payload_sync<wire_payload_t>,
                &parse_payload_boxed<wire_payload_t>
            );
        }
    }

    template <typename Predicate, typename Handler, typename Executor>
    struct when_node final : detail::when_interface {
        Predicate pred;
        Handler handler;
        boost::asio::executor_work_guard<Executor> work;
        Executor ex;

        when_node(auto&& p, auto&& h, auto&& e)
            : pred(std::forward<decltype(p)>(p)),
              handler(std::forward<decltype(h)>(h)),
              work(boost::asio::make_work_guard(e)),
              ex(std::forward<decltype(e)>(e)) {}

        static void complete(std::shared_ptr<detail::when_interface> self_ptr, boost::system::error_code ec, T data = T{}) {
            auto* self = static_cast<when_node*>(self_ptr.get());
            self->complete_entered.store(true, std::memory_order_release);
            auto h = std::move(self->handler); // NOLINT(misc-const-correctness)
            auto slot = boost::asio::get_associated_cancellation_slot(h);
            if (slot.is_connected()) slot.clear();
            self->work.reset();
            self_ptr.reset();
            std::move(h)(ec, std::move(data));
        }

        bool try_match(const void* data_ptr) noexcept override final {
            if (this->completed.load(std::memory_order_acquire)) return true;

            const auto& data = *static_cast<const T*>(data_ptr);
            bool matched = false;
            {
                const std::scoped_lock lock{this->match_mtx};
                if (this->completed.load(std::memory_order_acquire)) return true;

                try {
                    matched = std::invoke(pred, data);
                }
                #ifdef DISCUSY_LOGGING
                catch (const std::exception& e) {
                    DISCUSY_LOG(log::level::error, log::category::callbacks, "When predicate exception: {}", e.what());
                }
                #endif
                catch (...) { // NOLINT(bugprone-empty-catch)
                    DISCUSY_LOG(log::level::error, log::category::callbacks, "When predicate unknown exception");
                }

                if (!matched) return false;

                if (this->completed.exchange(true, std::memory_order_acq_rel)) return true;
            }

            const auto alloc = boost::asio::get_associated_allocator(
                handler,
                boost::asio::recycling_allocator<void>{}
            );

            std::optional<T> copied_data;
            try {
                copied_data.emplace(data);
            } catch (...) {
                DISCUSY_LOG(log::level::error, log::category::callbacks, "When data copy exception");
                try {
                    boost::asio::dispatch(ex,
                        boost::asio::bind_allocator(alloc, [self = this->shared_from_this()] mutable {
                            when_node::complete(std::move(self), boost::asio::error::make_error_code(boost::asio::error::no_memory));
                        })
                    );
                } catch (...) { // NOLINT(bugprone-empty-catch)
                    DISCUSY_LOG(log::level::error, log::category::callbacks, "When handler no_memory dispatch exception");
                }
                return true;
            }

            try {
                boost::asio::dispatch(ex,
                    boost::asio::bind_allocator(alloc, [self = this->shared_from_this(), d = std::move(*copied_data)] mutable {
                        when_node::complete(std::move(self), boost::system::error_code{}, std::move(d));
                    })
                );
            } catch (...) {
                if (!this->complete_entered.load(std::memory_order_acquire)) {
                    DISCUSY_LOG(log::level::error, log::category::callbacks, "When handler dispatch exception");
                    try {
                        boost::asio::dispatch(ex,
                            boost::asio::bind_allocator(alloc, [self = this->shared_from_this()] mutable {
                                when_node::complete(std::move(self), boost::asio::error::make_error_code(boost::asio::error::no_memory));
                            })
                        );
                    } catch (...) {} // NOLINT(bugprone-empty-catch)
                } else {
                    DISCUSY_LOG(log::level::error, log::category::callbacks, "When completion handler threw exception");
                }
            }
            return true;
        }

        void on_callback_destroyed(const ctx::io_context::executor_t& io_exec) noexcept override final {
            if (this->completed.exchange(true, std::memory_order_acq_rel)) return;

            const auto alloc = boost::asio::get_associated_allocator(
                handler,
                boost::asio::recycling_allocator<void>{}
            );

            try {
                boost::asio::post(io_exec,
                    boost::asio::bind_allocator(alloc, [self = this->shared_from_this(), ex = this->ex, alloc] mutable {
                        boost::asio::dispatch(ex,
                            boost::asio::bind_allocator(alloc, [self = std::move(self)] mutable {
                                {
                                    const std::scoped_lock lock{self->match_mtx};
                                }
                                when_node::complete(std::move(self), boost::asio::error::make_error_code(boost::asio::error::operation_aborted));
                            })
                        );
                    })
                );
            } catch (...) { // NOLINT(bugprone-empty-catch)
                DISCUSY_LOG(log::level::error, log::category::callbacks, "When on_callback_destroyed post exception");
            }
        }
    };

    struct initiate_when {
        using executor_type = ctx::io_context::executor_t;

        ctx::io_context::executor_t executor;

        // left out on purpose so users are explicit
        // [[nodiscard]] executor_type get_executor() const noexcept {
        //     return executor;
        // }

        template <discusy::asio::chf<T> Handler, typename Pred>
        void operator()(Handler&& handler, const std::weak_ptr<detail::callback_core>& weak_core, Pred&& p) const {
            using handler_t = std::decay_t<Handler>;

            const auto alloc = boost::asio::get_associated_allocator(
                handler,
                boost::asio::recycling_allocator<void>{}
            );

            const auto ex = boost::asio::get_associated_executor(handler, executor);
            using executor_type_h = std::decay_t<decltype(ex)>;
            using pred_t = std::decay_t<Pred>;

            const auto core = weak_core.lock();
            if (!core) {
                const auto ex_imm = boost::asio::get_associated_immediate_executor(handler, executor);
                boost::asio::dispatch(
                    ex_imm,
                    boost::asio::append(std::forward<decltype(handler)>(handler), boost::asio::error::make_error_code(boost::asio::error::operation_aborted), T{})
                );
                return;
            }

            ensure_gateway_parsers(*core);

            using node_t = when_node<pred_t, handler_t, executor_type_h>;

            auto node = std::allocate_shared<node_t>(
                alloc,
                std::forward<Pred>(p),
                std::forward<Handler>(handler),
                ex
            );

            auto slot = boost::asio::get_associated_cancellation_slot(node->handler);
            if (slot.is_connected()) {
                slot.assign([node_weak = std::weak_ptr<node_t>{node}, io_exec = executor, ex, alloc, weak_core](boost::asio::cancellation_type type) noexcept {
                    if (type == boost::asio::cancellation_type::none) return;
                    auto n = node_weak.lock();
                    if (!n) return;

                    if (n->completed.exchange(true, std::memory_order_acq_rel)) return;

                    try {
                        boost::asio::post(io_exec,
                            boost::asio::bind_allocator(alloc, [n = std::move(n), ex, alloc, weak_core] mutable {
                                boost::asio::dispatch(ex,
                                    boost::asio::bind_allocator(alloc, [n = std::move(n), weak_core] mutable {
                                        {
                                            const std::scoped_lock lock{n->match_mtx};
                                        }
                                        if (const auto c = weak_core.lock()) {
                                            c->clear_completed_waiter(n);
                                        }
                                        node_t::complete(std::move(n), boost::asio::error::make_error_code(boost::asio::error::operation_aborted));
                                    })
                                );
                            })
                        );
                    } catch (...) { // NOLINT(bugprone-empty-catch)
                        DISCUSY_LOG(log::level::error, log::category::callbacks, "When cancellation post exception");
                    }
                });
            }

            const auto push_res = core->push_when_waiter(node);
            if (push_res == detail::push_waiter_result::destroyed || push_res == detail::push_waiter_result::no_memory) {
                if (node->completed.exchange(true, std::memory_order_acq_rel)) return;

                auto h = std::move(node->handler);
                auto cancel_slot = boost::asio::get_associated_cancellation_slot(h);
                if (cancel_slot.is_connected()) cancel_slot.clear();
                const auto ex_imm = boost::asio::get_associated_immediate_executor(h, executor);
                node->work.reset();
                node.reset();

                const auto ec = (push_res == detail::push_waiter_result::destroyed)
                    ? boost::asio::error::make_error_code(boost::asio::error::operation_aborted)
                    : boost::asio::error::make_error_code(boost::asio::error::no_memory);

                boost::asio::dispatch(
                    ex_imm,
                    boost::asio::append(std::move(h), ec, T{})
                );
            }
        }
    };

    template <typename Handler, typename Executor>
    struct when_always_node final : detail::once_interface {
        Handler handler;
        boost::asio::executor_work_guard<Executor> work;
        Executor ex;
        std::atomic<bool> complete_entered{false};

        when_always_node(auto&& h, auto&& e)
            : detail::once_interface{0},
              handler(std::forward<decltype(h)>(h)),
              work(boost::asio::make_work_guard(e)),
              ex(std::forward<decltype(e)>(e)) {}

        static void complete(std::shared_ptr<detail::once_interface> self_ptr, boost::system::error_code ec, T data = T{}) {
            auto* self = static_cast<when_always_node*>(self_ptr.get());
            self->complete_entered.store(true, std::memory_order_release);
            auto h = std::move(self->handler); // NOLINT(misc-const-correctness)
            auto slot = boost::asio::get_associated_cancellation_slot(h);
            if (slot.is_connected()) slot.clear();
            self->work.reset();
            self_ptr.reset();
            std::move(h)(ec, std::move(data));
        }

        void trigger(const void* data_ptr, const boost::asio::any_io_executor&) noexcept override final {
            if (this->completed.exchange(true, std::memory_order_acq_rel)) return;

            const auto& data = *static_cast<const T*>(data_ptr);
            const auto alloc = boost::asio::get_associated_allocator(
                handler,
                boost::asio::recycling_allocator<void>{}
            );

            std::optional<T> copied_data;
            try {
                copied_data.emplace(data);
            } catch (...) {
                DISCUSY_LOG(log::level::error, log::category::callbacks, "When data copy exception");
                try {
                    boost::asio::dispatch(ex,
                        boost::asio::bind_allocator(alloc, [self = this->shared_from_this()] mutable {
                            when_always_node::complete(std::move(self), boost::asio::error::make_error_code(boost::asio::error::no_memory));
                        })
                    );
                } catch (...) { // NOLINT(bugprone-empty-catch)
                    DISCUSY_LOG(log::level::error, log::category::callbacks, "When handler no_memory dispatch exception");
                }
                return;
            }

            try {
                boost::asio::dispatch(ex,
                    boost::asio::bind_allocator(alloc, [self = this->shared_from_this(), d = std::move(*copied_data)] mutable {
                        when_always_node::complete(std::move(self), boost::system::error_code{}, std::move(d));
                    })
                );
            } catch (...) {
                if (!this->complete_entered.load(std::memory_order_acquire)) {
                    DISCUSY_LOG(log::level::error, log::category::callbacks, "When handler dispatch exception");
                    try {
                        boost::asio::dispatch(ex,
                            boost::asio::bind_allocator(alloc, [self = this->shared_from_this()] mutable {
                                when_always_node::complete(std::move(self), boost::asio::error::make_error_code(boost::asio::error::no_memory));
                            })
                        );
                    } catch (...) {} // NOLINT(bugprone-empty-catch)
                } else {
                    DISCUSY_LOG(log::level::error, log::category::callbacks, "When completion handler threw exception");
                }
            }
        }

        void on_callback_destroyed(const ctx::io_context::executor_t& io_exec) noexcept override final {
            if (this->completed.exchange(true, std::memory_order_acq_rel)) return;

            const auto alloc = boost::asio::get_associated_allocator(
                handler,
                boost::asio::recycling_allocator<void>{}
            );

            try {
                boost::asio::post(io_exec,
                    boost::asio::bind_allocator(alloc, [self = this->shared_from_this(), ex = this->ex, alloc] mutable {
                        boost::asio::dispatch(ex,
                            boost::asio::bind_allocator(alloc, [self = std::move(self)] mutable {
                                when_always_node::complete(std::move(self), boost::asio::error::make_error_code(boost::asio::error::operation_aborted));
                            })
                        );
                    })
                );
            } catch (...) { // NOLINT(bugprone-empty-catch)
                DISCUSY_LOG(log::level::error, log::category::callbacks, "When on_callback_destroyed post exception");
            }
        }
    };

    struct initiate_when_always {
        using executor_type = ctx::io_context::executor_t;

        ctx::io_context::executor_t executor;

        template <discusy::asio::chf<T> Handler>
        void operator()(Handler&& handler, const std::weak_ptr<detail::callback_core>& weak_core) const {
            using handler_t = std::decay_t<Handler>;

            const auto alloc = boost::asio::get_associated_allocator(
                handler,
                boost::asio::recycling_allocator<void>{}
            );

            const auto ex = boost::asio::get_associated_executor(handler, executor);
            using executor_type_h = std::decay_t<decltype(ex)>;

            const auto core = weak_core.lock();
            if (!core) {
                const auto ex_imm = boost::asio::get_associated_immediate_executor(handler, executor);
                boost::asio::dispatch(
                    ex_imm,
                    boost::asio::append(std::forward<decltype(handler)>(handler), boost::asio::error::make_error_code(boost::asio::error::operation_aborted), T{})
                );
                return;
            }

            ensure_gateway_parsers(*core);

            using node_t = when_always_node<handler_t, executor_type_h>;

            auto node = std::allocate_shared<node_t>(
                alloc,
                std::forward<Handler>(handler),
                ex
            );

            auto slot = boost::asio::get_associated_cancellation_slot(node->handler);
            if (slot.is_connected()) {
                slot.assign([node_weak = std::weak_ptr<node_t>{node}, io_exec = executor, ex, alloc, weak_core](boost::asio::cancellation_type type) noexcept {
                    if (type == boost::asio::cancellation_type::none) return;
                    auto n = node_weak.lock();
                    if (!n) return;

                    if (n->completed.exchange(true, std::memory_order_acq_rel)) return;

                    try {
                        boost::asio::post(io_exec,
                            boost::asio::bind_allocator(alloc, [n = std::move(n), ex, alloc, weak_core] mutable {
                                boost::asio::dispatch(ex,
                                    boost::asio::bind_allocator(alloc, [n = std::move(n), weak_core] mutable {
                                        if (const auto c = weak_core.lock()) {
                                            c->clear_completed_once_waiter(n);
                                        }
                                        node_t::complete(std::move(n), boost::asio::error::make_error_code(boost::asio::error::operation_aborted));
                                    })
                                );
                            })
                        );
                    } catch (...) { // NOLINT(bugprone-empty-catch)
                        DISCUSY_LOG(log::level::error, log::category::callbacks, "When cancellation post exception");
                    }
                });
            }

            const auto push_res = core->push_once_waiter(node);
            if (push_res == detail::push_waiter_result::destroyed || push_res == detail::push_waiter_result::no_memory) {
                if (node->completed.exchange(true, std::memory_order_acq_rel)) return;

                auto h = std::move(node->handler);
                auto cancel_slot = boost::asio::get_associated_cancellation_slot(h);
                if (cancel_slot.is_connected()) cancel_slot.clear();
                const auto ex_imm = boost::asio::get_associated_immediate_executor(h, executor);
                node->work.reset();
                node.reset();

                const auto ec = (push_res == detail::push_waiter_result::destroyed)
                    ? boost::asio::error::make_error_code(boost::asio::error::operation_aborted)
                    : boost::asio::error::make_error_code(boost::asio::error::no_memory);

                boost::asio::dispatch(
                    ex_imm,
                    boost::asio::append(std::move(h), ec, T{})
                );
            }
        }
    };

    template <typename F>
    struct once_sync_node final : detail::once_interface {
        F func;
        boost::asio::any_io_executor ex;

        template <typename FF>
        once_sync_node(const callback_id cb_id, FF&& f, boost::asio::any_io_executor executor) noexcept(std::is_nothrow_constructible_v<F, FF&&>)
            : detail::once_interface{cb_id}, func(std::forward<FF>(f)), ex{std::move(executor)} {}

        void trigger(const void* data_ptr, const boost::asio::any_io_executor& core_exec) noexcept override final {
            if (this->completed.exchange(true, std::memory_order_acq_rel)) return;

            const auto& data = *static_cast<const T*>(data_ptr);
            if (ex == core_exec) {
                auto f = std::move(func);
                try {
                    std::invoke(f, data);
                }
                #ifdef DISCUSY_LOGGING
                catch (const std::exception& e) {
                    DISCUSY_LOG(log::level::error, log::category::callbacks, "Once callback handler exception: {}", e.what());
                }
                #endif
                catch (...) { // NOLINT(bugprone-empty-catch)
                    DISCUSY_LOG(log::level::error, log::category::callbacks, "Once callback handler unknown exception");
                }
                return;
            }

            try {
                boost::asio::dispatch(
                    ex,
                    [f = std::move(func), d = T(data)] mutable {
                        try {
                            std::invoke(f, d);
                        }
                        #ifdef DISCUSY_LOGGING
                        catch (const std::exception& e) {
                            DISCUSY_LOG(log::level::error, log::category::callbacks, "Once callback handler exception: {}", e.what());
                        }
                        #endif
                        catch (...) { // NOLINT(bugprone-empty-catch)
                            DISCUSY_LOG(log::level::error, log::category::callbacks, "Once callback handler unknown exception");
                        }
                    }
                );
            } catch (...) { // NOLINT(bugprone-empty-catch)
                DISCUSY_LOG(log::level::error, log::category::callbacks, "Once callback dispatch exception");
            }
        }

        void on_callback_destroyed(const ctx::io_context::executor_t&) noexcept override final {
            this->completed.store(true, std::memory_order_release);
        }
    };

    template <typename F>
    struct once_async_node final : detail::once_interface {
        F func;
        boost::asio::any_io_executor ex;

        template <typename FF>
        once_async_node(const callback_id cb_id, FF&& f, boost::asio::any_io_executor executor) noexcept(std::is_nothrow_constructible_v<F, FF&&>)
            : detail::once_interface{cb_id}, func(std::forward<FF>(f)), ex{std::move(executor)} {}

        void trigger(const void* data_ptr, const boost::asio::any_io_executor&) noexcept override final {
            if (this->completed.exchange(true, std::memory_order_acq_rel)) return;

            const auto& data = *static_cast<const T*>(data_ptr);
            try {
                ctx::io_context::co_launch_detached(
                    [f = std::move(func), d = T(data)] mutable -> coro::awaitable<void> {
                        auto local_f = std::move(f);
                        const auto local_d = std::move(d);
                        co_await std::invoke(local_f, local_d);
                        co_return;
                    },
                    ex
                );
            } catch (...) { // NOLINT(bugprone-empty-catch)
                DISCUSY_LOG(log::level::error, log::category::callbacks, "Once async callback launch exception");
            }
        }

        void on_callback_destroyed(const ctx::io_context::executor_t&) noexcept override final {
            this->completed.store(true, std::memory_order_release);
        }
    };

public:
    Callback(const Callback&) = delete;
    Callback& operator=(const Callback&) = delete;
    Callback(Callback&&) = delete;
    Callback& operator=(Callback&&) = delete;

    explicit Callback(ctx::io_context& ctx) : detail::callback_base{ctx} {}
    ~Callback() noexcept = default;

    using detail::callback_base::set_bot;
    using detail::callback_base::reserve_id;
    using detail::callback_base::unregister;
    using detail::callback_base::has_listeners;
    using detail::callback_base::abort_waiters;
    using detail::callback_base::fire_registered_payload;

    template <typename F>
    requires ( std::invocable<std::decay_t<F>&, const T&> )
    callback_id listen_with_id(const callback_id id, callback_priority prio, F&& cb, boost::asio::any_io_executor ex) {
        if (id == 0 || !core_) return 0;

        if constexpr (requires { static_cast<bool>(cb == nullptr); }) {
            if (cb == nullptr) return 0;
        }

        if (!ex) {
            ex = io_ctx_.executor_;
        }

        ensure_gateway_parsers(*core_);

        std::shared_ptr<detail::callback_interface> ptr;

        using DecayedF = std::decay_t<F>;
        using Result = std::invoke_result_t<DecayedF&, const T&>;
        if constexpr (!coro::IsAwaitable<Result>) {
            ptr = std::make_shared<sync_callback<DecayedF>>(std::forward<F>(cb), std::move(ex));
        } else {
            ptr = std::make_shared<async_callback<DecayedF>>(std::forward<F>(cb), std::move(ex));
        }

        return register_callback(id, prio, std::move(ptr));
    }

    template <typename F>
    requires ( std::invocable<std::decay_t<F>&, const T&> )
    callback_id listen_with_id(const callback_id id, F&& cb, boost::asio::any_io_executor ex) {
        return listen_with_id(id, callback_priority::user, std::forward<F>(cb), std::move(ex));
    }

    template <typename F, typename Executor>
    requires ( std::invocable<std::decay_t<F>&, const T&> && std::is_constructible_v<boost::asio::any_io_executor, std::decay_t<Executor>> && !std::is_same_v<std::decay_t<Executor>, boost::asio::any_io_executor> && !std::invocable<std::decay_t<Executor>&, const T&> )
    callback_id listen_with_id(const callback_id id, callback_priority prio, F&& cb, Executor&& ex) {
        return listen_with_id(id, prio, std::forward<F>(cb), boost::asio::any_io_executor(std::forward<Executor>(ex)));
    }

    template <typename F, typename Executor>
    requires ( std::invocable<std::decay_t<F>&, const T&> && std::is_constructible_v<boost::asio::any_io_executor, std::decay_t<Executor>> && !std::is_same_v<std::decay_t<Executor>, boost::asio::any_io_executor> && !std::invocable<std::decay_t<Executor>&, const T&> )
    callback_id listen_with_id(const callback_id id, F&& cb, Executor&& ex) {
        return listen_with_id(id, callback_priority::user, std::forward<F>(cb), std::forward<Executor>(ex));
    }

    template <typename Executor, typename F>
    requires ( std::invocable<std::decay_t<F>&, const T&> && std::is_constructible_v<boost::asio::any_io_executor, std::decay_t<Executor>> && !std::invocable<std::decay_t<Executor>&, const T&> )
    callback_id listen_with_id(const callback_id id, callback_priority prio, Executor&& ex, F&& cb) {
        return listen_with_id(id, prio, std::forward<F>(cb), boost::asio::any_io_executor(std::forward<Executor>(ex)));
    }

    template <typename Executor, typename F>
    requires ( std::invocable<std::decay_t<F>&, const T&> && std::is_constructible_v<boost::asio::any_io_executor, std::decay_t<Executor>> && !std::invocable<std::decay_t<Executor>&, const T&> )
    callback_id listen_with_id(const callback_id id, Executor&& ex, F&& cb) {
        return listen_with_id(id, callback_priority::user, std::forward<Executor>(ex), std::forward<F>(cb));
    }

    template <typename F>
    requires ( std::invocable<std::decay_t<F>&, const T&> )
    callback_id listen_with_id(const callback_id id, callback_priority prio, F&& cb) {
        auto ex = boost::asio::get_associated_executor(cb, io_ctx_.executor_);
        return listen_with_id(id, prio, std::forward<F>(cb), std::move(ex));
    }

    template <typename F>
    requires ( std::invocable<std::decay_t<F>&, const T&> )
    callback_id listen_with_id(const callback_id id, F&& cb) {
        return listen_with_id(id, callback_priority::user, std::forward<F>(cb));
    }

    template <typename Executor, typename F>
    requires ( std::invocable<std::decay_t<F>&, const T&> && std::is_constructible_v<boost::asio::any_io_executor, std::decay_t<Executor>> && !std::invocable<std::decay_t<Executor>&, const T&> )
    callback_id listen(callback_priority prio, Executor&& ex, F&& cb) {
        return listen_with_id(reserve_id(), prio, std::forward<Executor>(ex), std::forward<F>(cb));
    }

    template <typename Executor, typename F>
    requires ( std::invocable<std::decay_t<F>&, const T&> && std::is_constructible_v<boost::asio::any_io_executor, std::decay_t<Executor>> && !std::invocable<std::decay_t<Executor>&, const T&> )
    callback_id listen(Executor&& ex, F&& cb) {
        return listen_with_id(reserve_id(), callback_priority::user, std::forward<Executor>(ex), std::forward<F>(cb));
    }

    template <typename F, typename Executor>
    requires ( std::invocable<std::decay_t<F>&, const T&> && std::is_constructible_v<boost::asio::any_io_executor, std::decay_t<Executor>> && !std::invocable<std::decay_t<Executor>&, const T&> )
    callback_id listen(callback_priority prio, F&& cb, Executor&& ex) {
        return listen_with_id(reserve_id(), prio, std::forward<Executor>(ex), std::forward<F>(cb));
    }

    template <typename F, typename Executor>
    requires ( std::invocable<std::decay_t<F>&, const T&> && std::is_constructible_v<boost::asio::any_io_executor, std::decay_t<Executor>> && !std::invocable<std::decay_t<Executor>&, const T&> )
    callback_id listen(F&& cb, Executor&& ex) {
        return listen_with_id(reserve_id(), callback_priority::user, std::forward<Executor>(ex), std::forward<F>(cb));
    }

    template <typename F>
    requires ( std::invocable<std::decay_t<F>&, const T&> )
    callback_id listen(callback_priority prio, F&& cb) {
        return listen_with_id(reserve_id(), prio, std::forward<F>(cb));
    }

    template <typename F>
    requires ( std::invocable<std::decay_t<F>&, const T&> )
    callback_id listen(F&& cb) {
        return listen_with_id(reserve_id(), callback_priority::user, std::forward<F>(cb));
    }

    template <typename Executor, typename F>
    requires ( std::invocable<std::decay_t<F>&, const T&> && std::is_constructible_v<boost::asio::any_io_executor, std::decay_t<Executor>> && !std::invocable<std::decay_t<Executor>&, const T&> )
    callback_id listen_system(Executor&& ex, F&& cb) {
        return listen(callback_priority::system, std::forward<Executor>(ex), std::forward<F>(cb));
    }

    template <typename F, typename Executor>
    requires ( std::invocable<std::decay_t<F>&, const T&> && std::is_constructible_v<boost::asio::any_io_executor, std::decay_t<Executor>> && !std::invocable<std::decay_t<Executor>&, const T&> )
    callback_id listen_system(F&& cb, Executor&& ex) {
        return listen(callback_priority::system, std::forward<F>(cb), std::forward<Executor>(ex));
    }

    template <typename F>
    requires ( std::invocable<std::decay_t<F>&, const T&> )
    callback_id listen_system(F&& cb) {
        return listen(callback_priority::system, std::forward<F>(cb));
    }

    template <typename F>
    requires ( std::invocable<std::decay_t<F>&, const T&> )
    callback_id once_with_id(const callback_id id, F&& cb, boost::asio::any_io_executor ex) {
        if (id == 0 || !core_) return 0;

        if constexpr (requires { static_cast<bool>(cb == nullptr); }) {
            if (cb == nullptr) return 0;
        }

        if (!ex) {
            ex = io_ctx_.executor_;
        }

        ensure_gateway_parsers(*core_);

        std::shared_ptr<detail::once_interface> node;
        using DecayedF = std::decay_t<F>;
        using Result = std::invoke_result_t<DecayedF&, const T&>;
        if constexpr (!coro::IsAwaitable<Result>) {
            node = std::make_shared<once_sync_node<DecayedF>>(id, std::forward<F>(cb), std::move(ex));
        } else {
            node = std::make_shared<once_async_node<DecayedF>>(id, std::forward<F>(cb), std::move(ex));
        }

        const auto push_res = core_->push_once_waiter(std::move(node));
        return push_res == detail::push_waiter_result::pushed ? id : 0;
    }

    template <typename F, typename Executor>
    requires ( std::invocable<std::decay_t<F>&, const T&> && std::is_constructible_v<boost::asio::any_io_executor, std::decay_t<Executor>> && !std::is_same_v<std::decay_t<Executor>, boost::asio::any_io_executor> && !std::invocable<std::decay_t<Executor>&, const T&> )
    callback_id once_with_id(const callback_id id, F&& cb, Executor&& ex) {
        return once_with_id(id, std::forward<F>(cb), boost::asio::any_io_executor(std::forward<Executor>(ex)));
    }

    template <typename Executor, typename F>
    requires ( std::invocable<std::decay_t<F>&, const T&> && std::is_constructible_v<boost::asio::any_io_executor, std::decay_t<Executor>> && !std::invocable<std::decay_t<Executor>&, const T&> )
    callback_id once_with_id(const callback_id id, Executor&& ex, F&& cb) {
        return once_with_id(id, std::forward<F>(cb), boost::asio::any_io_executor(std::forward<Executor>(ex)));
    }

    template <typename F>
    requires ( std::invocable<std::decay_t<F>&, const T&> )
    callback_id once_with_id(const callback_id id, F&& cb) {
        auto ex = boost::asio::get_associated_executor(cb, io_ctx_.executor_);
        return once_with_id(id, std::forward<F>(cb), std::move(ex));
    }

    template <typename Executor, typename F>
    requires ( std::invocable<std::decay_t<F>&, const T&> && std::is_constructible_v<boost::asio::any_io_executor, std::decay_t<Executor>> && !std::invocable<std::decay_t<Executor>&, const T&> )
    callback_id once(Executor&& ex, F&& cb) {
        return once_with_id(reserve_id(), std::forward<Executor>(ex), std::forward<F>(cb));
    }

    template <typename F, typename Executor>
    requires ( std::invocable<std::decay_t<F>&, const T&> && std::is_constructible_v<boost::asio::any_io_executor, std::decay_t<Executor>> && !std::invocable<std::decay_t<Executor>&, const T&> )
    callback_id once(F&& cb, Executor&& ex) {
        return once_with_id(reserve_id(), std::forward<F>(cb), std::forward<Executor>(ex));
    }

    template <typename F>
    requires ( std::invocable<std::decay_t<F>&, const T&> )
    callback_id once(F&& cb) {
        return once_with_id(reserve_id(), std::forward<F>(cb));
    }

    template <typename Executor, typename F>
    requires ( std::invocable<std::decay_t<F>&, const T&> && std::is_constructible_v<boost::asio::any_io_executor, std::decay_t<Executor>> && !std::invocable<std::decay_t<Executor>&, const T&> )
    callback_id operator()(Executor&& ex, F&& cb) {
        return listen(std::forward<Executor>(ex), std::forward<F>(cb));
    }

    template <typename F, typename Executor>
    requires ( std::invocable<std::decay_t<F>&, const T&> && std::is_constructible_v<boost::asio::any_io_executor, std::decay_t<Executor>> && !std::invocable<std::decay_t<Executor>&, const T&> )
    callback_id operator()(F&& cb, Executor&& ex) {
        return listen(std::forward<F>(cb), std::forward<Executor>(ex));
    }

    template <typename F>
    requires ( std::invocable<std::decay_t<F>&, const T&> )
    callback_id operator()(F&& cb) {
        return listen(std::forward<F>(cb));
    }

    void fire(T&& data) {
        if (!core_) return;
        const auto active_c = core_->active_count.load(std::memory_order_acquire);
        const auto has_waiters = core_->has_any_waiters();
        if (active_c == 0 && !has_waiters) return;

        auto snap = active_c != 0 ? core_->get_snapshot() : nullptr;
        if ((!snap || snap->empty()) && !core_->has_any_waiters()) return;

        attach_bot(data, bot_ptr_.load(std::memory_order_relaxed));

        try {
            if (!snap || snap->async_count == 0) {
                io_ctx_.submit([core = core_, snap = std::move(snap), data = std::move(data)] mutable {
                    detail::callback_base::fire_sync_internal(std::move(core), std::move(snap), std::addressof(data));
                });
            } else {
                auto holder = std::make_unique<T>(std::move(data));
                T* raw = holder.release();
                launch_async_erased(
                    core_,
                    std::move(snap),
                    detail::erased_event_data{
                        raw,
                        raw,
                        [](void* ptr) noexcept { delete static_cast<T*>(ptr); },
                    }
                );
            }
        }
        #ifdef DISCUSY_LOGGING
        catch (const std::exception& e) {
            DISCUSY_LOG(log::level::error, log::category::callbacks, "Callback fire exception: {}", e.what());
        }
        #endif
        catch (...) { // NOLINT(bugprone-empty-catch)
            DISCUSY_LOG(log::level::error, log::category::callbacks, "Callback fire unknown exception");
        }
    }

    template <typename W = T>
    void fire_payload(std::string_view payload) {
        fire_payload_erased(payload, &dispatch_payload_sync<W>, &parse_payload_boxed<W>);
    }

    template <typename W = T>
    void fire_json(std::string_view json) {
        fire_payload<W>(json);
    }

    // makes a copy of the data, unideal
    // if you want to use it with awaitable operators, pass in boost::asio::use_awaitable
    template <typename Predicate, discusy::asio::ctf<T> CompletionToken = ctx::io_context::dct_t>
    requires detail::callback_predicate<Predicate, T>
    auto when(Predicate&& pred, CompletionToken&& token = ctx::io_context::dct_t()) {
        return boost::asio::async_initiate<CompletionToken, void(boost::system::error_code, T)>(
            initiate_when{io_ctx_.executor_},
            token,
            std::weak_ptr<detail::callback_core>(core_),
            std::forward<Predicate>(pred)
        );
    }

    // Unconditional one-shot waiter (always matches the next fired event).
    // Uses the fast lock-free unconditional waiter path (no predicate, no match_mtx, O(1) drain).
    template <discusy::asio::ctf<T> CompletionToken = ctx::io_context::dct_t>
    requires (!detail::callback_predicate<CompletionToken, T>)
    auto when(CompletionToken&& token = ctx::io_context::dct_t()) {
        return boost::asio::async_initiate<CompletionToken, void(boost::system::error_code, T)>(
            initiate_when_always{io_ctx_.executor_},
            token,
            std::weak_ptr<detail::callback_core>(core_)
        );
    }
};

template <std::integral N>
requires (!std::same_as<N, bool>)
class CounterCallback {
public:
    CounterCallback(N target,
    #if defined(__cpp_lib_move_only_function) && __cpp_lib_move_only_function >= 202110L
        std::move_only_function<void()>
    #else
        std::function<void()>
    #endif
        callback) noexcept
        : counter_{target}, callback_{std::move(callback)} {}

    ~CounterCallback() = default;
    CounterCallback(const CounterCallback&) = delete;
    CounterCallback& operator=(const CounterCallback&) = delete;
    CounterCallback(CounterCallback&&) = delete;
    CounterCallback& operator=(CounterCallback&&) = delete;

    void arrive() {
        N cur = counter_.load(std::memory_order_acquire);
        while (cur > 0) {
            if (counter_.compare_exchange_weak(cur, static_cast<N>(cur - 1),
                                               std::memory_order_acq_rel,
                                               std::memory_order_acquire)) {
                if (cur == 1 && callback_) {
                    auto cb = std::move(callback_);
                    std::invoke(cb);
                }
                return;
            }
        }
    }

private:
    std::atomic<N> counter_;
    #if defined(__cpp_lib_move_only_function) && __cpp_lib_move_only_function >= 202110L
    std::move_only_function<void()> callback_;
    #else
    std::function<void()> callback_;
    #endif
};

}
