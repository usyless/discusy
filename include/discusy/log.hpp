#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#ifdef DISCUSY_LOGGING
#include <format>
#endif

#ifndef DISCUSY_LOG_MIN_LEVEL
#ifdef DISCUSY_LOGGING
#define DISCUSY_LOG_MIN_LEVEL 0
#else
#define DISCUSY_LOG_MIN_LEVEL 5
#endif
#endif

namespace discusy::log {

enum class level : std::uint8_t {
    trace = 0,
    debug = 1,
    info  = 2,
    warn  = 3,
    error = 4,
    off   = 5,
};

enum class category : std::uint8_t {
    bot        = 0,
    shard      = 1,
    http       = 2,
    rate_limit = 3,
    websocket  = 4,
    json       = 5,
    etf        = 6,
    voice      = 7,
    udp        = 8,
    dave       = 9,
    timers     = 10,
    callbacks  = 11,
    io         = 12,
    count_     = 13,
};

inline constexpr std::size_t category_count = static_cast<std::size_t>(category::count_);

[[nodiscard]] constexpr std::string_view level_name(const level lvl) noexcept {
    switch (lvl) {
        case level::trace: return "TRACE";
        case level::debug: return "DEBUG";
        case level::info:  return "INFO";
        case level::warn:  return "WARN";
        case level::error: return "ERROR";
        case level::off:   return "OFF";
    }
    return "UNKNOWN";
}

[[nodiscard]] constexpr std::string_view category_name(const category cat) noexcept {
    switch (cat) {
        case category::bot:        return "bot";
        case category::shard:      return "shard";
        case category::http:       return "http";
        case category::rate_limit: return "rate_limit";
        case category::websocket:  return "websocket";
        case category::json:       return "json";
        case category::etf:        return "etf";
        case category::voice:      return "voice";
        case category::udp:        return "udp";
        case category::dave:       return "dave";
        case category::timers:     return "timers";
        case category::callbacks:  return "callbacks";
        case category::io:         return "io";
        case category::count_:     break;
    }
    return "unknown";
}

namespace detail {

[[nodiscard]] constexpr bool iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        auto ca = static_cast<unsigned char>(a[i]);
        auto cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb + ('a' - 'A'));
        if (ca != cb) return false;
    }
    return true;
}

} // namespace detail

[[nodiscard]] constexpr std::optional<level> parse_level(const std::string_view s) noexcept {
    if (detail::iequals(s, "trace") || detail::iequals(s, "verbose")) return level::trace;
    if (detail::iequals(s, "debug") || detail::iequals(s, "dbg"))     return level::debug;
    if (detail::iequals(s, "info"))                                    return level::info;
    if (detail::iequals(s, "warn") || detail::iequals(s, "warning"))  return level::warn;
    if (detail::iequals(s, "error") || detail::iequals(s, "err"))     return level::error;
    if (detail::iequals(s, "off") || detail::iequals(s, "none"))      return level::off;
    return std::nullopt;
}

[[nodiscard]] constexpr std::optional<category> parse_category(const std::string_view s) noexcept {
    if (detail::iequals(s, "bot"))                                             return category::bot;
    if (detail::iequals(s, "shard") || detail::iequals(s, "gateway"))          return category::shard;
    if (detail::iequals(s, "http"))                                            return category::http;
    if (detail::iequals(s, "rate_limit") || detail::iequals(s, "ratelimit"))   return category::rate_limit;
    if (detail::iequals(s, "websocket") || detail::iequals(s, "ws"))           return category::websocket;
    if (detail::iequals(s, "json"))                                            return category::json;
    if (detail::iequals(s, "etf"))                                             return category::etf;
    if (detail::iequals(s, "voice"))                                           return category::voice;
    if (detail::iequals(s, "udp"))                                             return category::udp;
    if (detail::iequals(s, "dave") || detail::iequals(s, "libdave"))           return category::dave;
    if (detail::iequals(s, "timers") || detail::iequals(s, "timer"))           return category::timers;
    if (detail::iequals(s, "callbacks") || detail::iequals(s, "callback"))     return category::callbacks;
    if (detail::iequals(s, "io") || detail::iequals(s, "io_context"))          return category::io;
    return std::nullopt;
}

struct record {
    level lvl{level::info};
    category cat{category::bot};
    std::string_view context{};
    std::string_view message{};
    std::chrono::system_clock::time_point timestamp{};
};

using sink_fn = std::function<void(const record&)>;

struct options {
    std::optional<level> default_level{};
    std::optional<std::string> filter{};
    std::optional<bool> timestamps{};
    std::optional<bool> colors{};
    sink_fn sink{};
};

#ifdef DISCUSY_LOGGING

namespace detail {
    [[nodiscard]] std::array<std::atomic<std::uint8_t>, category_count>& category_levels() noexcept;
    void emit_formatted(level lvl, category cat, std::string_view context, std::string_view message) noexcept;
} // namespace detail

[[nodiscard]] inline bool should_log(const level lvl, const category cat) noexcept {
    if (lvl == level::off) return false;
    const auto idx = static_cast<std::size_t>(cat);
    if (idx >= category_count) return false;
    return static_cast<std::uint8_t>(lvl) >= detail::category_levels()[idx].load(std::memory_order_relaxed);
}

void set_level(level lvl) noexcept;
void set_level(category cat, level lvl) noexcept;
[[nodiscard]] level get_level(category cat) noexcept;
void enable(category cat, level lvl = level::info) noexcept;
void disable(category cat) noexcept;

// Parses comma/semicolon-separated rules like "info,shard=debug,voice=trace,http=off".
// Returns true if all non-empty tokens were valid.
bool apply_filter(std::string_view filter) noexcept;

// Reads the given environment variable (default: DISCUSY_LOG) and applies it as a filter.
// Returns true if the variable was set, non-empty, and all tokens were valid.
bool apply_env(const char* env_var = "DISCUSY_LOG") noexcept;

void set_timestamps(bool enabled) noexcept;
[[nodiscard]] bool get_timestamps() noexcept;

void set_colors(bool enabled) noexcept;
[[nodiscard]] bool get_colors() noexcept;

// Passing an empty sink_fn (or nullptr) restores the default stderr sink.
void set_sink(sink_fn sink);

void apply_options(const options& opts);

// Resets all category levels to info, timestamps to true, colors to auto-detected, and restores the default sink.
void reset() noexcept;

template <typename... Args>
inline void emit(const level lvl, const category cat, const std::string_view context,
                 std::format_string<Args...> fmt, Args&&... args) noexcept {
    try {
        const std::string msg = std::format(fmt, std::forward<Args>(args)...);
        detail::emit_formatted(lvl, cat, context, msg);
    } catch (...) {} // NOLINT(bugprone-empty-catch)
}

inline void emit_raw(const level lvl, const category cat, const std::string_view context,
                     const std::string_view message) noexcept {
    detail::emit_formatted(lvl, cat, context, message);
}

#else

[[nodiscard]] inline constexpr bool should_log(level, category) noexcept { return false; }
inline void set_level(level) noexcept {}
inline void set_level(category, level) noexcept {}
[[nodiscard]] inline constexpr level get_level(category) noexcept { return level::off; }
inline void enable(category, level = level::info) noexcept {}
inline void disable(category) noexcept {}
inline bool apply_filter(std::string_view) noexcept { return true; }
inline bool apply_env(const char* = "DISCUSY_LOG") noexcept { return false; }
inline void set_timestamps(bool) noexcept {}
[[nodiscard]] inline constexpr bool get_timestamps() noexcept { return false; }
inline void set_colors(bool) noexcept {}
[[nodiscard]] inline constexpr bool get_colors() noexcept { return false; }
inline void set_sink(sink_fn) noexcept {}
inline void apply_options(const options&) noexcept {}
inline void reset() noexcept {}

#endif

template <typename T>
struct SelfLogger {
    #ifdef DISCUSY_LOGGING
    T& self;
    template <typename... Args>
    void operator()(const level lvl, const category cat, std::format_string<Args...> fmt, Args&&... args) const noexcept {
        if (should_log(lvl, cat)) [[unlikely]] {
            self.log_cat(lvl, cat, fmt, std::forward<Args>(args)...);
        }
    }
    template <typename... Args>
    void operator()(std::format_string<Args...> fmt, Args&&... args) const noexcept {
        (*this)(level::warn, category::json, fmt, std::forward<Args>(args)...);
    }
    #endif
};

struct Logger {
    #ifdef DISCUSY_LOGGING
    template <typename... Args>
    void operator()(const level lvl, const category cat, std::format_string<Args...> fmt, Args&&... args) const noexcept {
        if (should_log(lvl, cat)) [[unlikely]] {
            emit(lvl, cat, {}, fmt, std::forward<Args>(args)...);
        }
    }
    template <typename... Args>
    void operator()(std::format_string<Args...> fmt, Args&&... args) const noexcept {
        (*this)(level::warn, category::json, fmt, std::forward<Args>(args)...);
    }
    #endif
};

template <typename T>
struct is_self_logger : std::false_type {};

template <typename T>
struct is_self_logger<SelfLogger<T>> : std::true_type {};

template <typename F>
concept IsLogger = std::is_same_v<std::decay_t<F>, Logger> || is_self_logger<std::decay_t<F>>::value;

} // namespace discusy::log

#ifdef DISCUSY_LOGGING
    #define DISCUSY_LOG_CTX(LVL, CAT, CTX, FMT, ...)                                              \
        do {                                                                                      \
            if constexpr (static_cast<std::uint8_t>(LVL) >= static_cast<std::uint8_t>(DISCUSY_LOG_MIN_LEVEL)) { \
                if (::discusy::log::should_log((LVL), (CAT))) [[unlikely]] {                      \
                    ::discusy::log::emit((LVL), (CAT), (CTX), (FMT) __VA_OPT__(,) __VA_ARGS__);   \
                }                                                                                 \
            }                                                                                     \
        } while (false)

    #define DISCUSY_LOG(LVL, CAT, FMT, ...) \
        DISCUSY_LOG_CTX((LVL), (CAT), ::std::string_view{}, (FMT) __VA_OPT__(,) __VA_ARGS__)

    #define DISCUSY_LOG_LOGGER(LOGGER, LVL, CAT, FMT, ...)                                        \
        do {                                                                                      \
            if constexpr (static_cast<std::uint8_t>(LVL) >= static_cast<std::uint8_t>(DISCUSY_LOG_MIN_LEVEL)) { \
                if (::discusy::log::should_log((LVL), (CAT))) [[unlikely]] {                      \
                    (LOGGER)((LVL), (CAT), (FMT) __VA_OPT__(,) __VA_ARGS__);                      \
                }                                                                                 \
            }                                                                                     \
        } while (false)
#else
    #define DISCUSY_LOG_CTX(LVL, CAT, CTX, FMT, ...)        ((void)0)
    #define DISCUSY_LOG(LVL, CAT, FMT, ...)                 ((void)0)
    #define DISCUSY_LOG_LOGGER(LOGGER, LVL, CAT, FMT, ...)  ((void)0)
#endif
