#include <catch2/catch_test_macros.hpp>
#include <discusy/log.hpp>

#include <stdexcept>
#include <string>
#include <vector>

namespace {

struct captured_record {
    discusy::log::level lvl;
    discusy::log::category cat;
    std::string context;
    std::string message;
};

struct log_reset_guard {
    log_reset_guard() noexcept { discusy::log::reset(); }
    ~log_reset_guard() noexcept { discusy::log::reset(); }
};

} // namespace

TEST_CASE("Logging: level and category parsing", "[logging]") {
    using namespace discusy::log;

    CHECK(parse_level("trace") == level::trace);
    CHECK(parse_level("VERBOSE") == level::trace);
    CHECK(parse_level("debug") == level::debug);
    CHECK(parse_level("INFO") == level::info);
    CHECK(parse_level("warn") == level::warn);
    CHECK(parse_level("Warning") == level::warn);
    CHECK(parse_level("error") == level::error);
    CHECK(parse_level("ERR") == level::error);
    CHECK(parse_level("off") == level::off);
    CHECK(parse_level("none") == level::off);
    CHECK_FALSE(parse_level("invalid").has_value());

    CHECK(parse_category("bot") == category::bot);
    CHECK(parse_category("SHARD") == category::shard);
    CHECK(parse_category("gateway") == category::shard);
    CHECK(parse_category("ws") == category::websocket);
    CHECK(parse_category("ratelimit") == category::rate_limit);
    CHECK(parse_category("rate_limit") == category::rate_limit);
    CHECK(parse_category("libdave") == category::dave);
    CHECK(parse_category("voice") == category::voice);
    CHECK(parse_category("udp") == category::udp);
    CHECK_FALSE(parse_category("nonexistent").has_value());
}

TEST_CASE("Logging: filtering, lazy evaluation, and custom sink", "[logging]") {
    using namespace discusy::log;
    log_reset_guard guard;

#ifdef DISCUSY_LOGGING
    SECTION("Default level is info") {
        CHECK(get_level(category::bot) == level::info);
        CHECK(get_level(category::shard) == level::info);
        CHECK_FALSE(should_log(level::debug, category::bot));
        CHECK(should_log(level::info, category::bot));
        CHECK(should_log(level::error, category::bot));
    }

    SECTION("Per-category filter string and overrides") {
        CHECK(apply_filter("warn, shard=debug; voice = trace, http=off"));
        CHECK(get_level(category::bot) == level::warn);
        CHECK(get_level(category::shard) == level::debug);
        CHECK(get_level(category::voice) == level::trace);
        CHECK(get_level(category::http) == level::off);

        CHECK_FALSE(apply_filter("warn,badcat=debug"));
        CHECK(get_level(category::bot) == level::warn);

        disable(category::shard);
        CHECK(get_level(category::shard) == level::off);
        enable(category::shard, level::info);
        CHECK(get_level(category::shard) == level::info);
    }

    SECTION("Custom sink receives records and filtered logs do not evaluate arguments") {
        std::vector<captured_record> records;
        set_sink([&](const record& rec) {
            records.push_back(captured_record{
                .lvl = rec.lvl,
                .cat = rec.cat,
                .context = std::string{rec.context},
                .message = std::string{rec.message},
            });
        });

        set_level(level::warn);
        set_level(category::shard, level::debug);

        int eval_count = 0;
        auto eval_arg = [&]() -> int {
            ++eval_count;
            return 42;
        };

        DISCUSY_LOG(level::info, category::bot, "should be skipped {}", eval_arg());
        CHECK(eval_count == 0);
        CHECK(records.empty());

        DISCUSY_LOG_CTX(level::debug, category::shard, "shard 0", "hello {}", eval_arg());
        CHECK(eval_count == 1);
        REQUIRE(records.size() == 1);
        CHECK(records[0].lvl == level::debug);
        CHECK(records[0].cat == category::shard);
        CHECK(records[0].context == "shard 0");
        CHECK(records[0].message == "hello 42");
    }

    SECTION("Throwing custom sink is safely caught") {
        set_sink([](const record&) {
            throw std::runtime_error("sink failure");
        });
        set_level(level::trace);
        CHECK_NOTHROW([&] { DISCUSY_LOG(level::error, category::bot, "must not throw"); }());
    }
#else
    SECTION("Disabled build is a no-op with zero argument evaluation") {
        set_level(level::trace);
        CHECK_FALSE(should_log(level::error, category::bot));

        int eval_count = 0;
        auto eval_arg = [&]() -> int {
            ++eval_count;
            return 7;
        };
        DISCUSY_LOG(level::error, category::bot, "compiled out {}", eval_arg());
        CHECK(eval_count == 0);
    }
#endif
}
