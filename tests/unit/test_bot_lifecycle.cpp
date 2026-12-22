#include <atomic>
#include <chrono>
#include <future>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <boost/asio.hpp>
#include <catch2/catch_test_macros.hpp>

#include <discusy/discusy.hpp>

using namespace std::chrono_literals;

TEST_CASE("Bot lifecycle: run after stop throws std::logic_error", "[bot][lifecycle]") {
    SECTION("Stop before ever running") {
        discusy::bot b{2};
        CHECK_FALSE(b.is_running());
        CHECK_FALSE(b.is_stopped());

        b.stop();
        CHECK(b.is_stopped());
        CHECK_FALSE(b.is_running());

        CHECK_THROWS_AS(b.run(false), std::logic_error);
        CHECK_THROWS_AS(b.run(true), std::logic_error);
    }

    SECTION("Stop after running then attempt restart") {
        discusy::bot b{2};
        b.run(false);
        CHECK(b.is_running());

        b.stop();
        CHECK(b.is_stopped());
        CHECK_FALSE(b.is_running());

        CHECK_THROWS_AS(b.run(false), std::logic_error);
    }

    SECTION("Double run while already running throws std::logic_error") {
        discusy::bot b{2};
        b.run(false);
        CHECK(b.is_running());

        CHECK_THROWS_AS(b.run(false), std::logic_error);

        b.stop();
        CHECK(b.is_stopped());
    }
}

TEST_CASE("Bot lifecycle: stop from worker thread does not deadlock", "[bot][lifecycle]") {
    SECTION("run(false) + stop from worker + wait()") {
        discusy::bot b{2};
        b.run(false);

        std::atomic<bool> callback_ran{false};
        b.timers.start_timer([&](discusy::timer) {
            callback_ran.store(true, std::memory_order_release);
            b.stop();
        }, 10ms);

        b.wait();
        CHECK(callback_ran.load(std::memory_order_acquire));
        CHECK(b.is_stopped());
    }

    SECTION("run(true) + stop from worker") {
        discusy::bot b{2};
        std::atomic<bool> callback_ran{false};

        b.timers.start_timer([&](discusy::timer) {
            callback_ran.store(true, std::memory_order_release);
            b.stop();
        }, 10ms);

        b.run(true);
        CHECK(callback_ran.load(std::memory_order_acquire));
        CHECK(b.is_stopped());
    }
}

TEST_CASE("Bot lifecycle: destroying running bot drains timers, waiters, and in-flight HTTP", "[bot][lifecycle]") {
    // Local TCP listener that accepts a connection and never replies so the HTTP request stays in-flight.
    boost::asio::io_context server_io;
    boost::asio::ip::tcp::acceptor acceptor{server_io, {boost::asio::ip::make_address("127.0.0.1"), 0}};
    const auto port = acceptor.local_endpoint().port();

    boost::asio::ip::tcp::socket server_sock{server_io};
    acceptor.async_accept(server_sock, [](const boost::system::error_code&) {});
    std::jthread server_thread{[&] { server_io.run(); }};

    std::promise<boost::system::error_code> when_ec_promise;
    auto when_ec_future = when_ec_promise.get_future();

    std::promise<boost::system::error_code> http_ec_promise;
    auto http_ec_future = http_ec_promise.get_future();

    {
        discusy::bot b{4};
        b.run(false);

        b.timers.start_interval([](discusy::timer) {}, 50ms);

        b.gateway_callbacks.on_message_create.when(
            [](const discusy::recieve_event::message_create&) { return false; },
            [&](const boost::system::error_code ec, discusy::recieve_event::message_create) {
                when_ec_promise.set_value(ec);
            }
        );

        const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/hang";
        b.client.request(
            discusy::http::method::get,
            url,
            {},
            {},
            discusy::http::options{.request_timeout = 30s},
            [&](const boost::system::error_code ec, discusy::http::response) {
                http_ec_promise.set_value(ec);
            }
        );

        // Give the HTTP request a moment to connect and stall.
        std::this_thread::sleep_for(50ms);

        // Let ~bot() run directly while everything is active.
    }

    REQUIRE(when_ec_future.wait_for(2s) == std::future_status::ready);
    CHECK(when_ec_future.get() == boost::asio::error::operation_aborted);

    REQUIRE(http_ec_future.wait_for(2s) == std::future_status::ready);
    CHECK(http_ec_future.get() == boost::asio::error::operation_aborted);

    server_io.stop();
}

TEST_CASE("Bot lifecycle: external-executor when() waiter is aborted on stop()", "[bot][lifecycle]") {
    boost::asio::io_context ext_io;
    auto ext_guard = boost::asio::make_work_guard(ext_io);
    std::jthread ext_thread{[&] { ext_io.run(); }};

    std::promise<boost::system::error_code> ec_promise;
    auto ec_future = ec_promise.get_future();

    {
        discusy::bot b{2};
        b.run(false);

        b.gateway_callbacks.on_message_create.when(
            [](const discusy::recieve_event::message_create&) { return false; },
            boost::asio::bind_executor(
                ext_io.get_executor(),
                [&](const boost::system::error_code ec, discusy::recieve_event::message_create) {
                    ec_promise.set_value(ec);
                }
            )
        );

        b.stop();
    }

    REQUIRE(ec_future.wait_for(2s) == std::future_status::ready);
    CHECK(ec_future.get() == boost::asio::error::operation_aborted);

    ext_guard.reset();
    ext_io.stop();
}

TEST_CASE("Bot lifecycle: drain timeout falls back to forced stop safely", "[bot][lifecycle]") {
    discusy::bot b{2};
    b.run(false);

    // Artificially keep io_ctx alive past stop()'s drain timeout.
    auto stuck_guard = std::make_optional(boost::asio::make_work_guard(b.io_ctx.io_ctx_));

    const auto start = std::chrono::steady_clock::now();
    b.stop(100ms);
    const auto elapsed = std::chrono::steady_clock::now() - start;

    CHECK(b.is_stopped());
    CHECK(elapsed < 2s);

    stuck_guard.reset();
}

TEST_CASE("Bot lifecycle: concurrent stop() calls from multiple threads", "[bot][lifecycle]") {
    discusy::bot b{4};
    b.run(false);

    b.timers.start_interval([](discusy::timer) {}, 25ms);

    std::vector<std::jthread> stoppers;
    stoppers.reserve(4);
    for (int i = 0; i < 4; ++i) {
        stoppers.emplace_back([&] { b.stop(); });
    }
    stoppers.clear();

    CHECK(b.is_stopped());
    CHECK_THROWS_AS(b.run(false), std::logic_error);
}
