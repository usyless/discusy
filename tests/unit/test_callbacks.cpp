#include <catch2/catch_test_macros.hpp>
#include <discusy/callback.hpp>
#include <discusy/io_context.hpp>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

TEST_CASE("Callback: Short-circuiting execution on return false", "[callback]") {
    discusy::ctx::io_context ctx{1};
    discusy::Callback<int> cb{ctx};

    std::vector<int> executed;

    cb.listen([&](int) -> bool {
        executed.push_back(1);
        return true;
    });

    cb.listen([&](int) -> bool {
        executed.push_back(2);
        return false; // return false aborts subsequent user callbacks
    });

    cb.listen([&](int) -> bool {
        executed.push_back(3);
        return true;
    });

    cb.fire(100);
    ctx->run();

    REQUIRE(executed.size() == 2);
    CHECK(executed[0] == 1);
    CHECK(executed[1] == 2);
}

TEST_CASE("Callback: Priority ordering system runs before user", "[callback]") {
    discusy::ctx::io_context ctx{1};
    discusy::Callback<int> cb{ctx};

    std::vector<std::string> order;

    // Register user first
    cb.listen(discusy::callback_priority::user, [&](int) {
        order.emplace_back("user");
    });

    // Register system second
    cb.listen(discusy::callback_priority::system, [&](int) {
        order.emplace_back("system");
    });

    cb.fire(42);
    ctx->run();

    REQUIRE(order.size() == 2);
    CHECK(order[0] == "system");
    CHECK(order[1] == "user");
}

TEST_CASE("Callback: Unregister listener", "[callback]") {
    discusy::ctx::io_context ctx{1};
    discusy::Callback<int> cb{ctx};

    int call_count = 0;
    const auto id = cb.listen([&](int) {
        call_count++;
    });

    CHECK(cb.unregister(id));

    cb.fire(1);
    ctx->run();

    CHECK(call_count == 0);
}

TEST_CASE("CounterCallback: Thread-safe rendezvous trigger", "[callback]") {
    std::atomic<int> completions{0};
    constexpr int TARGET = 10;

    discusy::CounterCallback barrier{TARGET, [&] {
        completions.fetch_add(1, std::memory_order_relaxed);
    }};

    std::vector<std::thread> workers;
    workers.reserve(TARGET);
    for (int i = 0; i < TARGET; ++i) {
        workers.emplace_back([&barrier] {
            barrier.arrive();
        });
    }

    for (auto& t : workers) {
        t.join();
    }

    // Must have fired exactly once
    CHECK(completions.load() == 1);

    // Additional calls after target reached must NOT fire again
    barrier.arrive();
    CHECK(completions.load() == 1);
}

TEST_CASE("Callback: when() basic match and completion", "[callback]") {
    discusy::ctx::io_context ctx{1};
    discusy::Callback<int> cb{ctx};

    bool matched = false;
    int received_value = 0;

    cb.when(
        [](int val) { return val == 42; },
        [&](boost::system::error_code ec, int val) {
            CHECK(!ec);
            matched = true;
            received_value = val;
        }
    );

    // Fire non-matching event first
    cb.fire(10);
    ctx->poll();
    CHECK(!matched);

    ctx->restart();
    // Fire matching event
    cb.fire(42);
    ctx->run();
    CHECK(matched);
    CHECK(received_value == 42);
}

TEST_CASE("Callback: Execution order system -> when -> user", "[callback]") {
    discusy::ctx::io_context ctx{1};
    discusy::Callback<int> cb{ctx};

    std::vector<std::string> order;

    // Register user listener
    cb.listen(discusy::callback_priority::user, [&](int) {
        order.emplace_back("user");
    });

    // Register system listener
    cb.listen(discusy::callback_priority::system, [&](int) {
        order.emplace_back("system");
    });

    // Register when waiter
    cb.when(
        [&](int val) {
            CHECK(!order.empty());
            CHECK(order.front() == "system");
            return val == 100;
        },
        [&](boost::system::error_code ec, int) {
            CHECK(!ec);
            order.emplace_back("when");
        }
    );

    cb.fire(100);
    ctx->run();

    REQUIRE(order.size() == 3);
    CHECK(order[0] == "system");
    CHECK(order[1] == "when");
    CHECK(order[2] == "user");
}

TEST_CASE("Callback: when() aborted on Callback destruction", "[callback]") {
    discusy::ctx::io_context ctx{1};
    bool aborted = false;

    {
        discusy::Callback<int> cb{ctx};
        cb.when(
            [](int) { return true; },
            [&](boost::system::error_code ec, int) {
                if (ec == boost::asio::error::operation_aborted) {
                    aborted = true;
                }
            }
        );
        // cb destroyed here without firing
    }

    ctx->run();
    CHECK(aborted);
}

TEST_CASE("Callback: when() cancellation slot support", "[callback]") {
    discusy::ctx::io_context ctx{1};
    discusy::Callback<int> cb{ctx};

    boost::asio::cancellation_signal sig;
    bool cancelled = false;

    cb.when(
        [](int) { return true; },
        boost::asio::bind_cancellation_slot(
            sig.slot(),
            [&](boost::system::error_code ec, int) {
                if (ec == boost::asio::error::operation_aborted) {
                    cancelled = true;
                }
            }
        )
    );

    // Cancel before any fire
    sig.emit(boost::asio::cancellation_type::terminal);

    ctx->run();
    CHECK(cancelled);
}

TEST_CASE("Callback: when() coroutine awaitable support", "[callback]") {
    discusy::ctx::io_context ctx{1};
    discusy::Callback<int> cb{ctx};

    bool coroutine_completed = false;
    int result = 0;

    ctx.co_launch_detached([&] -> discusy::coro::awaitable<void> {
        result = co_await cb.when([](int x) { return x == 777; }, boost::asio::use_awaitable);
        coroutine_completed = true;
    });

    ctx.post([&] {
        cb.fire(1);
        cb.fire(777);
    });

    ctx->run();
    CHECK(coroutine_completed);
    CHECK(result == 777);
}

TEST_CASE("Callback: Concurrent when() and fire() stress test", "[callback]") {
    discusy::ctx::io_context ctx{2};
    discusy::Callback<std::size_t> cb{ctx};

    constexpr std::size_t NUM_WAITERS = 100;
    std::atomic<std::size_t> completed_count{0};

    // Register waiters across multiple threads
    std::vector<std::thread> threads;
    static constexpr std::size_t num_threads = 4;
    threads.reserve(num_threads);
    for (std::size_t t = 0; t < num_threads; ++t) {
        threads.emplace_back([&, t] {
            for (std::size_t i = 0; i < NUM_WAITERS / num_threads; ++i) {
                cb.when(
                    [val = (t * 100) + i](std::size_t x) { return x == val; },
                    [&](boost::system::error_code ec, std::size_t) {
                        if (!ec) {
                            completed_count.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                );
            }
        });
    }

    for (auto& t : threads) {
        t.join();
    }
    threads.clear();

    // Fire matching events concurrently
    for (std::size_t t = 0; t < num_threads; ++t) {
        threads.emplace_back([&, t] {
            for (std::size_t i = 0; i < NUM_WAITERS / num_threads; ++i) {
                cb.fire((t * 100) + i);
            }
        });
    }

    for (auto& t : threads) {
        t.join();
    }

    ctx->run();
    CHECK(completed_count.load() == NUM_WAITERS);
}

TEST_CASE("Callback: Async and mixed sync/async callbacks with strand and short-circuiting", "[callback]") {
    discusy::ctx::io_context ctx{2};
    discusy::Callback<int> cb{ctx};
    auto strand = ctx.make_strand();

    std::vector<std::string> log;
    std::mutex log_mtx;
    auto push = [&](std::string s) {
        const std::scoped_lock lock{log_mtx};
        log.emplace_back(std::move(s));
    };

    cb.listen_system([&](const int&) {
        push("sys_sync");
    });

    cb.listen_system([&](const int&) -> discusy::coro::awaitable<void> {
        co_await boost::asio::post(ctx.executor_, boost::asio::deferred);
        push("sys_async");
    });

    cb.listen(strand, [&](const int&) {
        CHECK(strand.running_in_this_thread());
        push("user_strand_sync");
    });

    cb.listen(strand, [&](const int&) -> discusy::coro::awaitable<bool> {
        CHECK(strand.running_in_this_thread());
        co_await boost::asio::post(strand, boost::asio::deferred);
        CHECK(strand.running_in_this_thread());
        push("user_strand_async_stop");
        co_return false;
    });

    cb.listen([&](const int&) {
        push("user_should_not_run");
    });

    cb.fire(7);
    ctx->run();

    REQUIRE(log.size() == 4);
    CHECK(log[0] == "sys_sync");
    CHECK(log[1] == "sys_async");
    CHECK(log[2] == "user_strand_sync");
    CHECK(log[3] == "user_strand_async_stop");
}

TEST_CASE("Callback: Sync callback on strand exception does not halt subsequent callbacks", "[callback]") {
    discusy::ctx::io_context ctx{1};
    discusy::Callback<int> cb{ctx};
    const auto strand = ctx.make_strand();

    bool second_ran = false;

    cb.listen(strand, [](const int&) {
        throw std::runtime_error("boom");
    });

    cb.listen([&](const int&) {
        second_ran = true;
    });

    cb.fire(1);
    ctx->run();

    CHECK(second_ran);
}

TEST_CASE("Callback: Functor with operator bool() returning false still registers", "[callback]") {
    struct StatefulFunctor {
        int* count;
        explicit operator bool() const noexcept { return false; }
        void operator()(const int& v) const { *count += v; }
    };

    discusy::ctx::io_context ctx{1};
    discusy::Callback<int> cb{ctx};

    int total = 0;
    const auto id = cb.listen(StatefulFunctor{&total});
    CHECK(id != 0);

    cb.fire(5);
    ctx->run();
    CHECK(total == 5);
}

namespace {

struct PropagatingInlineExecutor {
    discusy::ctx::io_context::executor_t fallback;

    bool operator==(const PropagatingInlineExecutor&) const noexcept = default;

    auto require(boost::asio::execution::blocking_t::never_t) const {
        return boost::asio::require(fallback, boost::asio::execution::blocking_t::never);
    }

    auto require(boost::asio::execution::blocking_t::possibly_t) const noexcept {
        return *this;
    }

    static constexpr boost::asio::execution::blocking_t query(boost::asio::execution::blocking_t) noexcept {
        return boost::asio::execution::blocking_t::possibly;
    }

    template <typename F>
    void execute(F&& f) const {
        std::forward<F>(f)();
    }
};

} // namespace

TEST_CASE("Callback: when() inline completion handler exception does not double-complete", "[callback]") {
    SECTION("Default io_context executor") {
        discusy::ctx::io_context ctx{1};
        discusy::Callback<int> cb{ctx};

        int invocations = 0;
        cb.when(
            [](int v) { return v == 1; },
            [&](boost::system::error_code ec, int v) {
                ++invocations;
                CHECK(!ec);
                CHECK(v == 1);
                throw std::runtime_error("handler error");
            }
        );

        cb.fire(1);
        CHECK_THROWS_AS(ctx->run(), std::runtime_error);
        CHECK(invocations == 1);
    }

    SECTION("Propagating inline executor") {
        discusy::ctx::io_context ctx{1};
        discusy::Callback<int> cb{ctx};

        int invocations = 0;
        cb.when(
            [](int v) { return v == 1; },
            boost::asio::bind_executor(
                PropagatingInlineExecutor{ctx.executor_},
                [&](boost::system::error_code ec, int v) {
                    ++invocations;
                    CHECK(!ec);
                    CHECK(v == 1);
                    throw std::runtime_error("inline handler error");
                }
            )
        );

        cb.fire(1);
        ctx->run();
        CHECK(invocations == 1);
    }
}

TEST_CASE("Callback: Deferred when() initiated after destruction respects bound strand", "[callback]") {
    discusy::ctx::io_context ctx{1};
    auto strand = ctx.make_strand();

    bool completed_on_strand = false;
    boost::system::error_code captured_ec;

    auto deferred_op = [&] {
        discusy::Callback<int> cb{ctx};
        return cb.when([](int) { return true; }, boost::asio::deferred);
    }();

    std::move(deferred_op)(
        boost::asio::bind_executor(strand, [&](boost::system::error_code ec, int) {
            captured_ec = ec;
            completed_on_strand = strand.running_in_this_thread();
        })
    );

    ctx->run();
    CHECK(captured_ec == boost::asio::error::operation_aborted);
    CHECK(completed_on_strand);
}

TEST_CASE("Callback: Destroying Callback inside when() completion handler does not deadlock", "[callback]") {
    discusy::ctx::io_context ctx{1};
    auto cb = std::make_unique<discusy::Callback<int>>(ctx);

    bool first_matched = false;
    bool second_aborted = false;

    cb->when(
        [](int v) { return v == 1; },
        [&](boost::system::error_code ec, int) {
            CHECK(!ec);
            first_matched = true;
            cb.reset();
        }
    );

    cb->when(
        [](int v) { return v == 2; },
        [&](boost::system::error_code ec, int) {
            second_aborted = (ec == boost::asio::error::operation_aborted);
        }
    );

    cb->fire(1);
    ctx->run();

    CHECK(first_matched);
    CHECK(second_aborted);
}

TEST_CASE("Callback: Multi-threaded when() predicate reference lifetime vs cancellation", "[callback]") {
    discusy::ctx::io_context ctx{4};
    discusy::Callback<int> cb{ctx};

    constexpr int ITERS = 60;
    std::atomic<int> done{0};
    std::atomic<bool> stop_firing{false};

    std::thread firer([&] {
        int v = 0;
        while (!stop_firing.load(std::memory_order_relaxed)) {
            cb.fire(v++);
            if ((v & 15U) == 0) {
                std::this_thread::yield();
            }
        }
    });

    auto work = boost::asio::make_work_guard(ctx.io_ctx_);
    std::vector<std::thread> workers;
    workers.reserve(3);
    for (int i = 0; i < 3; ++i) {
        workers.emplace_back([&] { ctx->run(); });
    }

    for (int i = 0; i < ITERS; ++i) {
        const auto strand = ctx.make_strand();
        ctx.co_launch_detached([&, strand] -> discusy::coro::awaitable<void> {
            co_await boost::asio::dispatch(strand, boost::asio::deferred);
            std::string local_sentinel = "alive_sentinel_value_for_uaf_check";
            discusy::ctx::io_context::strand_timer_t timer{strand};

            auto [ec, val] = co_await cb.when(
                [&local_sentinel](int) -> bool {
                    return local_sentinel == "never_matches";
                },
                boost::asio::cancel_after(
                    timer,
                    std::chrono::milliseconds{1},
                    boost::asio::bind_executor(strand, boost::asio::as_tuple(boost::asio::deferred))
                )
            );
            CHECK(ec == boost::asio::error::operation_aborted);
            (void)val;
            if (done.fetch_add(1, std::memory_order_acq_rel) + 1 == ITERS) {
                stop_firing.store(true, std::memory_order_relaxed);
                work.reset();
            }
        });
    }

    ctx->run();
    for (auto& t : workers) t.join();
    firer.join();

    CHECK(done.load() == ITERS);
}

TEST_CASE("CounterCallback: Saturates without wrap-around and supports self-destruction", "[callback]") {
    int count = 0;
    discusy::CounterCallback<std::uint8_t> narrow{2, [&] { ++count; }};
    for (int i = 0; i < 300; ++i) {
        narrow.arrive();
    }
    CHECK(count == 1);

    // Self-destruction inside callback
    std::unique_ptr<discusy::CounterCallback<int>> self_ptr;
    bool self_fired = false;
    self_ptr = std::make_unique<discusy::CounterCallback<int>>(1, [&] {
        self_fired = true;
        self_ptr.reset();
    });
    self_ptr->arrive();
    CHECK(self_fired);
    CHECK(self_ptr == nullptr);
}

TEST_CASE("Callback: once() sync fires exactly once with zero copy on default executor", "[callback]") {
    struct CopyCounter {
        std::shared_ptr<std::atomic<int>> copies;
        int value{0};

        CopyCounter() = default;
        ~CopyCounter() = default;
        CopyCounter(std::shared_ptr<std::atomic<int>> c, int v) : copies{std::move(c)}, value{v} {}
        CopyCounter(const CopyCounter& other) : copies{other.copies}, value{other.value} {
            if (copies) copies->fetch_add(1, std::memory_order_relaxed);
        }
        CopyCounter(CopyCounter&&) noexcept = default;
        CopyCounter& operator=(const CopyCounter&) = default;
        CopyCounter& operator=(CopyCounter&&) noexcept = default;
    };

    discusy::ctx::io_context ctx{1};
    discusy::Callback<CopyCounter> cb{ctx};

    const auto copies = std::make_shared<std::atomic<int>>(0);
    int call_count = 0;
    int received = 0;

    const auto id = cb.once([&](const CopyCounter& c) {
        ++call_count;
        received = c.value;
    });
    CHECK(id != 0);
    CHECK(cb.has_listeners());

    cb.fire(CopyCounter{copies, 42});
    cb.fire(CopyCounter{copies, 99});
    ctx->run();

    CHECK(call_count == 1);
    CHECK(received == 42);
    CHECK(copies->load() == 0);
    CHECK(!cb.has_listeners());
}

TEST_CASE("Callback: once() async coroutine fires exactly once", "[callback]") {
    discusy::ctx::io_context ctx{1};
    discusy::Callback<int> cb{ctx};

    std::atomic<int> call_count{0};
    int received = 0;

    cb.once([&](const int& v) -> discusy::coro::awaitable<void> {
        co_await boost::asio::post(ctx.executor_, boost::asio::deferred);
        call_count.fetch_add(1, std::memory_order_relaxed);
        received = v;
        co_return;
    });

    cb.fire(123);
    cb.fire(456);
    ctx->run();

    CHECK(call_count.load() == 1);
    CHECK(received == 123);
    CHECK(!cb.has_listeners());
}

TEST_CASE("Callback: once() with strand executor", "[callback]") {
    discusy::ctx::io_context ctx{2};
    discusy::Callback<int> cb{ctx};
    auto strand = ctx.make_strand();

    bool sync_on_strand = false;
    bool async_on_strand = false;
    int sync_count = 0;
    int async_count = 0;

    cb.once(strand, [&](const int& v) {
        CHECK(v == 7);
        sync_on_strand = strand.running_in_this_thread();
        ++sync_count;
    });

    cb.once([&](const int& v) -> discusy::coro::awaitable<void> {
        CHECK(v == 7);
        CHECK(strand.running_in_this_thread());
        co_await boost::asio::post(strand, boost::asio::deferred);
        async_on_strand = strand.running_in_this_thread();
        ++async_count;
        co_return;
    }, strand);

    cb.fire(7);
    cb.fire(8);
    ctx->run();

    CHECK(sync_count == 1);
    CHECK(async_count == 1);
    CHECK(sync_on_strand);
    CHECK(async_on_strand);
}

TEST_CASE("Callback: once() unregister before fire cancels invocation", "[callback]") {
    discusy::ctx::io_context ctx{1};
    discusy::Callback<int> cb{ctx};

    int call_count = 0;
    const auto id = cb.once([&](const int&) {
        ++call_count;
    });

    CHECK(cb.has_listeners());
    CHECK(cb.unregister(id));
    CHECK(!cb.unregister(id));
    CHECK(!cb.has_listeners());

    cb.fire(1);
    ctx->run();

    CHECK(call_count == 0);
}

TEST_CASE("Callback: once() multi-threaded concurrent fire executes exactly once", "[callback]") {
    discusy::ctx::io_context ctx{4};
    discusy::Callback<int> cb{ctx};

    std::atomic<int> call_count{0};
    cb.once([&](const int&) {
        call_count.fetch_add(1, std::memory_order_relaxed);
    });

    std::vector<std::thread> firers;
    firers.reserve(4);
    for (int t = 0; t < 4; ++t) {
        firers.emplace_back([&, t] {
            for (int i = 0; i < 25; ++i) {
                cb.fire((t * 100) + i);
            }
        });
    }
    for (auto& t : firers) t.join();

    ctx->run();
    CHECK(call_count.load() == 1);
}

TEST_CASE("Callback: unconditional when() without predicate", "[callback]") {
    SECTION("Basic match and completion") {
        discusy::ctx::io_context ctx{1};
        discusy::Callback<int> cb{ctx};

        int invocations = 0;
        int received = 0;
        cb.when([&](boost::system::error_code ec, int val) {
            CHECK(!ec);
            ++invocations;
            received = val;
        });

        cb.fire(42);
        cb.fire(99);
        ctx->run();

        CHECK(invocations == 1);
        CHECK(received == 42);
        CHECK(!cb.has_listeners());
    }

    SECTION("Coroutine awaitable support") {
        discusy::ctx::io_context ctx{1};
        discusy::Callback<int> cb{ctx};

        int result = 0;
        ctx.co_launch_detached([&] -> discusy::coro::awaitable<void> {
            result = co_await cb.when(boost::asio::use_awaitable);
        });

        ctx.post([&] {
            cb.fire(777);
            cb.fire(888);
        });

        ctx->run();
        CHECK(result == 777);
    }

    SECTION("Cancellation slot support") {
        discusy::ctx::io_context ctx{1};
        discusy::Callback<int> cb{ctx};

        boost::asio::cancellation_signal sig;
        bool cancelled = false;

        cb.when(
            boost::asio::bind_cancellation_slot(
                sig.slot(),
                [&](boost::system::error_code ec, int) {
                    cancelled = (ec == boost::asio::error::operation_aborted);
                }
            )
        );

        sig.emit(boost::asio::cancellation_type::terminal);
        ctx->run();
        CHECK(cancelled);
        CHECK(!cb.has_listeners());
    }

    SECTION("Aborted on Callback destruction") {
        discusy::ctx::io_context ctx{1};
        bool aborted = false;

        {
            discusy::Callback<int> cb{ctx};
            cb.when([&](boost::system::error_code ec, int) {
                aborted = (ec == boost::asio::error::operation_aborted);
            });
        }

        ctx->run();
        CHECK(aborted);
    }

    SECTION("Deferred unconditional when() initiated after destruction respects bound strand") {
        discusy::ctx::io_context ctx{1};
        auto strand = ctx.make_strand();

        bool completed_on_strand = false;
        boost::system::error_code captured_ec;

        auto deferred_op = [&] {
            discusy::Callback<int> cb{ctx};
            return cb.when(boost::asio::deferred);
        }();

        std::move(deferred_op)(
            boost::asio::bind_executor(strand, [&](boost::system::error_code ec, int) {
                captured_ec = ec;
                completed_on_strand = strand.running_in_this_thread();
            })
        );

        ctx->run();
        CHECK(captured_ec == boost::asio::error::operation_aborted);
        CHECK(completed_on_strand);
    }

    SECTION("Destroying Callback inside unconditional when() handler does not deadlock") {
        discusy::ctx::io_context ctx{1};
        auto cb = std::make_unique<discusy::Callback<int>>(ctx);

        bool first_matched = false;
        bool second_aborted = false;

        cb->when([&](boost::system::error_code ec, int v) {
            CHECK(!ec);
            CHECK(v == 1);
            first_matched = true;
            cb.reset();
        });

        cb->when(
            [](int v) { return v == 2; },
            [&](boost::system::error_code ec, int) {
                second_aborted = (ec == boost::asio::error::operation_aborted);
            }
        );

        cb->fire(1);
        ctx->run();

        CHECK(first_matched);
        CHECK(second_aborted);
    }

    SECTION("Inline completion handler exception does not double-complete") {
        discusy::ctx::io_context ctx{1};
        discusy::Callback<int> cb{ctx};

        int invocations = 0;
        cb.when(
            boost::asio::bind_executor(
                PropagatingInlineExecutor{ctx.executor_},
                [&](boost::system::error_code ec, int v) {
                    ++invocations;
                    CHECK(!ec);
                    CHECK(v == 1);
                    throw std::runtime_error("inline handler error");
                }
            )
        );

        cb.fire(1);
        ctx->run();
        CHECK(invocations == 1);
    }
}

