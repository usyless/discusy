#pragma once

#include <type_traits>
#include <utility>

#include <boost/asio.hpp>

namespace discusy::asio {

template <typename Token, typename... Args>
concept ctf = boost::asio::completion_token_for<Token, void(boost::system::error_code, Args...)>;

template <typename Token, typename... Args>
concept chf = boost::asio::completion_handler_for<Token, void(boost::system::error_code, Args...)>;

using ec_t = const boost::system::error_code;

template <typename Executor>
inline constexpr bool can_post_v =
    (boost::asio::execution::is_executor<std::remove_cvref_t<Executor>>::value &&
     boost::asio::can_require<std::remove_cvref_t<Executor>, boost::asio::execution::blocking_t::never_t>::value) ||
    boost::asio::is_executor<std::remove_cvref_t<Executor>>::value;

template <typename Executor, typename FallbackExecutor, typename Allocator, typename Fn>
void post_to_handler(
    const Executor& ex,
    [[maybe_unused]] const FallbackExecutor& fallback_io_exec,
    const Allocator& alloc,
    Fn&& fn
) {
    if constexpr (can_post_v<Executor>) {
        boost::asio::post(
            ex,
            boost::asio::bind_allocator(alloc, std::forward<Fn>(fn))
        );
    } else {
        boost::asio::post(
            fallback_io_exec,
            boost::asio::bind_allocator(alloc, [ex, alloc, fn = std::forward<Fn>(fn)]() mutable {
                boost::asio::dispatch(
                    ex,
                    boost::asio::bind_allocator(alloc, std::move(fn))
                );
            })
        );
    }
}

}