#pragma once

#include <functional>
#include <shared_mutex>
#include <string>
#include <stop_token>
#include <atomic>
#include <version>
#include <memory>

#include <boost/asio/ssl.hpp>

#include "http_client.hpp"
#include "timers.hpp"
#include "gateway_events.hpp"
#include "callback.hpp"
#include "atomic_shared_ptr.hpp"
#include "types.hpp"

namespace discusy {

class bot;

struct gateway_callbacks {
    discusy::ctx::io_context& io_ctx_;
    std::atomic<discusy::bot*> bot_ptr_{nullptr};

    explicit gateway_callbacks(discusy::ctx::io_context& ctx) noexcept : io_ctx_{ctx} {}

    void set_bot(bot* b) noexcept {
        bot_ptr_.store(b, std::memory_order_release);
#define DISCUSY_X(UPPER, LOWER) on_##LOWER.set_bot(b);
        DISCORD_GATEWAY_EVENTS
#undef DISCUSY_X
    }

    [[nodiscard]] bot* get_bot() const noexcept {
        return bot_ptr_.load(std::memory_order_acquire);
    }

    void abort_all_waiters() noexcept {
#define DISCUSY_X(UPPER, LOWER) on_##LOWER.abort_waiters();
        DISCORD_GATEWAY_EVENTS
#undef DISCUSY_X
    }

#define DISCUSY_X(UPPER, LOWER) Callback<discusy::recieve_event::LOWER> on_##LOWER{io_ctx_};
    DISCORD_GATEWAY_EVENTS
#undef DISCUSY_X
};

struct state {
    boost::asio::ssl::context& ssl_ctx;

    discusy::bot* bot_ptr{nullptr};
    discusy::http_client client;
    discusy::Timers timers;
    discusy::gateway_callbacks gateway_callbacks;

    Callback<discusy::user::user> shards_ready;

    Callback<std::uint32_t> shard_session_invalidated;

    opt<CounterCallback<std::uint32_t>> shards_ready_counter{std::nullopt};

    std::string gateway_url{};
    std::string application_id{};
    discusy::user::user me{};
    opt<std::once_flag> ready_flag{std::nullopt};
    std::shared_mutex details_mtx{};

    atomic_shared_ptr<const discusy::send_event::update_presence> presence{nullptr};

    opt<std::stop_source> sharding_required{std::nullopt};
    opt<std::stop_callback<
    #if defined(__cpp_lib_move_only_function) && __cpp_lib_move_only_function >= 202110L
        std::move_only_function<void()>
    #else
        std::function<void()>
    #endif
    >> sharding_required_cb{std::nullopt};

    opt<std::stop_source> fatal_error{std::nullopt};
    opt<std::stop_callback<
    #if defined(__cpp_lib_move_only_function) && __cpp_lib_move_only_function >= 202110L
        std::move_only_function<void()>
    #else
        std::function<void()>
    #endif
    >> fatal_error_cb{std::nullopt};
};

}