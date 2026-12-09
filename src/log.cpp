#include <discusy/log.hpp>

#ifdef DISCUSY_LOGGING

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <format>
#include <mutex>
#include <shared_mutex>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace discusy::log {

namespace {

constexpr std::uint8_t default_level_u8 = static_cast<std::uint8_t>(level::info);

std::optional<std::string> get_env_var(const char* name) noexcept {
    if (name == nullptr || *name == '\0') return std::nullopt;
    try {
#ifdef _WIN32
        char* raw = nullptr;
        std::size_t len = 0;
        if (_dupenv_s(&raw, &len, name) != 0 || raw == nullptr) {
            return std::nullopt;
        }
        std::string val{raw};
        std::free(raw);
        return val;
#else
        const char* raw = std::getenv(name);
        if (raw == nullptr) return std::nullopt;
        return std::string{raw};
#endif
    } catch (...) {
        return std::nullopt;
    }
}

bool stderr_is_valid() noexcept {
#ifdef _WIN32
    const int fd = _fileno(stderr);
    if (fd < 0) return false;
    return _get_osfhandle(fd) != -1;
#else
    return stderr != nullptr && fileno(stderr) >= 0;
#endif
}

bool detect_stderr_colors() noexcept {
    if (const auto no_color = get_env_var("NO_COLOR"); no_color && !no_color->empty()) {
        return false;
    }

#ifdef _WIN32
    const int fd = _fileno(stderr);
    if (fd < 0) return false;
    if (_isatty(fd) == 0) return false;

    const auto osf = _get_osfhandle(fd);
    if (osf == -1) return false;

    auto* const h = reinterpret_cast<HANDLE>(osf); // NOLINT(performance-no-int-to-ptr)
    if (h == nullptr || h == INVALID_HANDLE_VALUE) return false;

    DWORD mode = 0;
    if (GetConsoleMode(h, &mode) == 0) return false;

    if (((mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) == 0) &&
        (SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) == 0)) {
        return false;
    }
    return true;
#else
    const int fd = fileno(stderr);
    return fd >= 0 && isatty(fd) != 0;
#endif
}

std::string_view trim(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1);
    }
    return sv;
}

constexpr std::string_view level_padded(const level lvl) noexcept {
    switch (lvl) {
        case level::trace: return "TRACE";
        case level::debug: return "DEBUG";
        case level::info:  return "INFO ";
        case level::warn:  return "WARN ";
        case level::error: return "ERROR";
        case level::off:   return "OFF  ";
    }
    return "?????";
}

constexpr std::string_view level_color(const level lvl) noexcept {
    switch (lvl) {
        case level::trace: return "\x1b[90m";   // bright black / gray
        case level::debug: return "\x1b[36m";   // cyan
        case level::info:  return "\x1b[32m";   // green
        case level::warn:  return "\x1b[33m";   // yellow
        case level::error: return "\x1b[1;31m"; // bold red
        case level::off:   return "";
    }
    return "";
}

struct log_state {
    std::atomic<bool> timestamps{true};
    std::atomic<bool> colors{false};
    bool default_colors{false};

    std::shared_mutex sink_mtx{};
    sink_fn custom_sink{};

    std::mutex stderr_mtx{};
};

log_state& get_state() noexcept {
    static log_state state;
    return state;
}

void write_default_sink(const record& rec) noexcept {
    if (!stderr_is_valid()) return;

    try {
        auto& st = get_state();
        const bool use_timestamps = st.timestamps.load(std::memory_order_relaxed);
        const bool use_colors = st.colors.load(std::memory_order_relaxed);

        std::string line;
        line.reserve(64 + rec.context.size() + rec.message.size());

        if (use_timestamps) {
            const auto ms_since_epoch = std::chrono::duration_cast<std::chrono::milliseconds>(
                rec.timestamp.time_since_epoch()
            ).count();
            const auto secs = static_cast<std::time_t>(ms_since_epoch / 1000);
            int ms = static_cast<int>(ms_since_epoch % 1000);
            if (ms < 0) ms += 1000;

            std::tm local_tm{};
#ifdef _WIN32
            localtime_s(&local_tm, &secs);
#else
            localtime_r(&secs, &local_tm);
#endif
            if (use_colors) line += "\x1b[90m";
            std::format_to(
                std::back_inserter(line),
                "[{:02}:{:02}:{:02}.{:03}] ",
                local_tm.tm_hour, local_tm.tm_min, local_tm.tm_sec, ms
            );
            if (use_colors) line += "\x1b[0m";
        }

        if (use_colors) line += level_color(rec.lvl);
        line += '[';
        line += level_padded(rec.lvl);
        line += "] ";
        if (use_colors) line += "\x1b[0m";

        if (use_colors) line += "\x1b[1m";
        line += '[';
        if (!rec.context.empty()) {
            line += rec.context;
        } else {
            line += category_name(rec.cat);
        }
        line += "] ";
        if (use_colors) line += "\x1b[0m";

        line += rec.message;
        line += '\n';

        const std::scoped_lock lock{st.stderr_mtx};
        (void)std::fwrite(line.data(), 1, line.size(), stderr);
    } catch (...) {} // NOLINT(bugprone-empty-catch)
}

struct startup_initializer {
    startup_initializer() noexcept {
        auto& st = get_state();
        st.default_colors = detect_stderr_colors();
        st.colors.store(st.default_colors, std::memory_order_relaxed);
        (void)apply_env("DISCUSY_LOG");
    }
};

// Runs once during static initialization before main().
const startup_initializer startup_init{};

} // namespace

namespace detail {

std::array<std::atomic<std::uint8_t>, category_count>& category_levels() noexcept {
    static std::array<std::atomic<std::uint8_t>, category_count> levels = {
        default_level_u8, default_level_u8, default_level_u8, default_level_u8,
        default_level_u8, default_level_u8, default_level_u8, default_level_u8,
        default_level_u8, default_level_u8, default_level_u8, default_level_u8,
        default_level_u8
    };
    return levels;
}

void emit_formatted(const level lvl, const category cat,
                    const std::string_view context, const std::string_view message) noexcept {
    try {
        const record rec{
            .lvl = lvl,
            .cat = cat,
            .context = context,
            .message = message,
            .timestamp = std::chrono::system_clock::now(),
        };

        auto& st = get_state();
        sink_fn sink_copy;
        {
            const std::shared_lock lock{st.sink_mtx};
            if (st.custom_sink) {
                sink_copy = st.custom_sink;
            }
        }

        if (sink_copy) {
            sink_copy(rec);
        } else {
            write_default_sink(rec);
        }
    } catch (...) {} // NOLINT(bugprone-empty-catch)
}

} // namespace detail

void set_level(const level lvl) noexcept {
    const auto raw = static_cast<std::uint8_t>(lvl);
    for (auto& slot : detail::category_levels()) {
        slot.store(raw, std::memory_order_relaxed);
    }
}

void set_level(const category cat, const level lvl) noexcept {
    const auto idx = static_cast<std::size_t>(cat);
    if (idx < category_count) {
        detail::category_levels()[idx].store(static_cast<std::uint8_t>(lvl), std::memory_order_relaxed);
    }
}

level get_level(const category cat) noexcept {
    const auto idx = static_cast<std::size_t>(cat);
    if (idx >= category_count) return level::off;
    return static_cast<level>(detail::category_levels()[idx].load(std::memory_order_relaxed));
}

void enable(const category cat, const level lvl) noexcept {
    set_level(cat, lvl);
}

void disable(const category cat) noexcept {
    set_level(cat, level::off);
}

bool apply_filter(std::string_view filter) noexcept {
    bool all_ok = true;
    std::size_t pos = 0;

    while (pos <= filter.size()) {
        std::size_t next = filter.find_first_of(",;", pos);
        const std::string_view raw_token = (next == std::string_view::npos)
            ? filter.substr(pos)
            : filter.substr(pos, next - pos);
        const std::string_view token = trim(raw_token);

        if (!token.empty()) {
            if (const auto eq = token.find('='); eq != std::string_view::npos) {
                const std::string_view key = trim(token.substr(0, eq));
                const std::string_view val = trim(token.substr(eq + 1));
                if (const auto lvl = parse_level(val)) {
                    if (key == "*" || detail::iequals(key, "all")) {
                        set_level(*lvl);
                    } else if (const auto cat = parse_category(key)) {
                        set_level(*cat, *lvl);
                    } else {
                        all_ok = false;
                    }
                } else {
                    all_ok = false;
                }
            } else {
                if (const auto lvl = parse_level(token)) {
                    set_level(*lvl);
                } else {
                    all_ok = false;
                }
            }
        }

        if (next == std::string_view::npos) break;
        pos = next + 1;
    }

    return all_ok;
}

bool apply_env(const char* env_var) noexcept {
    const auto val = get_env_var(env_var);
    if (!val || trim(*val).empty()) return false;
    return apply_filter(*val);
}

void set_timestamps(const bool enabled) noexcept {
    get_state().timestamps.store(enabled, std::memory_order_relaxed);
}

bool get_timestamps() noexcept {
    return get_state().timestamps.load(std::memory_order_relaxed);
}

void set_colors(const bool enabled) noexcept {
    get_state().colors.store(enabled, std::memory_order_relaxed);
}

bool get_colors() noexcept {
    return get_state().colors.load(std::memory_order_relaxed);
}

void set_sink(sink_fn sink) {
    auto& st = get_state();
    const std::unique_lock lock{st.sink_mtx};
    st.custom_sink = std::move(sink);
}

void apply_options(const options& opts) {
    if (opts.default_level) {
        set_level(*opts.default_level);
    }
    if (opts.filter && !opts.filter->empty()) {
        (void)apply_filter(*opts.filter);
    }
    if (opts.timestamps) {
        set_timestamps(*opts.timestamps);
    }
    if (opts.colors) {
        set_colors(*opts.colors);
    }
    if (opts.sink) {
        set_sink(opts.sink);
    }
}

void reset() noexcept {
    set_level(level::info);
    auto& st = get_state();
    st.timestamps.store(true, std::memory_order_relaxed);
    st.colors.store(st.default_colors, std::memory_order_relaxed);
    try {
        const std::unique_lock lock{st.sink_mtx};
        st.custom_sink = {};
    } catch (...) {} // NOLINT(bugprone-empty-catch)
}

} // namespace discusy::log

#endif // DISCUSY_LOGGING
