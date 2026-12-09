#include <catch2/catch_test_macros.hpp>
#include <discusy/helpers.hpp>
#include <discusy/types.hpp>
#include <string_view>
#include <compare>
#include <limits>

TEST_CASE("Snowflake: Discord epoch, bit unpacking, and shard routing", "[snowflake]") {
    // A known snowflake: 175928847299117063ULL
    // Timestamp ms = (175928847299117063 >> 22) + 1420070400000 = 41944705796 + 1420070400000 = 1462015105796
    // Worker ID = (175928847299117063 & 0x3E0000) >> 17
    // Process ID = (175928847299117063 & 0x1F000) >> 12
    // Increment = 175928847299117063 & 0xFFF
    constexpr std::uint64_t raw_val = 175928847299117063ULL;
    constexpr discusy::snowflake sf{raw_val};
    constexpr discusy::snowflake sf2{raw_val};
    constexpr discusy::snowflake sf_smaller{raw_val - 1};
    constexpr std::uint64_t shifted = (raw_val >> 22U);

    SECTION("Bit field deconstruction") {
        CHECK(sf.value == raw_val);
        CHECK(static_cast<std::uint64_t>(sf) == raw_val);
        CHECK(sf.get_timestamp() == 1462015105796ULL);
        CHECK(sf.get_timestamp() == (shifted + discusy::DISCORD_EPOCH));

        auto expected_worker = static_cast<std::uint8_t>((raw_val & 0x3E0000U) >> 17U);
        auto expected_process = static_cast<std::uint8_t>((raw_val & 0x1F000U) >> 12U);
        auto expected_inc = static_cast<std::uint16_t>(raw_val & 0xFFFU);

        CHECK(sf.get_internal_worker_id() == expected_worker);
        CHECK(sf.get_internal_process_id() == expected_process);
        CHECK(sf.get_increment() == expected_inc);
    }

    SECTION("from_unix_time roundtrip") {
        const std::uint64_t epoch_ms = 1609459200000ULL; // 2021-01-01 00:00:00 UTC
        const auto generated = discusy::snowflake::from_unix_time(epoch_ms);

        CHECK(generated.get_timestamp() == epoch_ms);
        CHECK(generated.get_increment() == 0);
    }

    SECTION("Guild shard ID calculation") {
        // (value >> 22) % total_shards
        CHECK(sf.guild_shard_id(1) == 0);
        CHECK(sf.guild_shard_id(10) == (shifted % 10)); // 6
        CHECK(sf.guild_shard_id(16) == (shifted % 16)); // 4
    }

    SECTION("Formatting and mentions") {
        CHECK(sf.str() == "175928847299117063");
        CHECK(sf.mention_user() == "<@175928847299117063>");
        CHECK(sf.mention_channel() == "<#175928847299117063>");
        CHECK(sf.mention_role() == "<@&175928847299117063>");

        constexpr auto const_str = sf.str();
        constexpr auto const_mu = sf.mention_user();
        constexpr auto const_mc = sf.mention_channel();
        constexpr auto const_mr = sf.mention_role();
        static_assert(const_str.view() == "175928847299117063");
        static_assert(const_mu.view() == "<@175928847299117063>");
        static_assert(const_mc.view() == "<#175928847299117063>");
        static_assert(const_mr.view() == "<@&175928847299117063>");

        discusy::snowflake_str stack_s{sf};
        std::string_view sv{stack_s.buf.data(), stack_s.len};
        CHECK(sv == "175928847299117063");

        CHECK(sf.mention_command("airhorn") == "</airhorn:175928847299117063>");
        CHECK(sf.mention_command("airhorn", "play") == "</airhorn play:175928847299117063>");
        CHECK(sf.mention_command("config", "logging", "set") == "</config logging set:175928847299117063>");
    }

    SECTION("Boolean and comparison semantics") {
        discusy::snowflake const empty_sf{};
        CHECK_FALSE(static_cast<bool>(empty_sf));
        CHECK(!empty_sf);

        CHECK(static_cast<bool>(sf));
        CHECK_FALSE(!sf);

        CHECK(sf == sf2);
        CHECK_FALSE(sf != sf2);
        CHECK(sf <= sf2);
        CHECK(sf >= sf2);
        CHECK_FALSE(sf < sf2);
        CHECK_FALSE(sf > sf2);

        CHECK(sf_smaller < sf);
        CHECK(sf > sf_smaller);
        CHECK(std::is_eq(sf <=> sf2));
        CHECK(std::is_lt(sf_smaller <=> sf));
        CHECK(std::is_gt(sf <=> sf_smaller));
    }

    SECTION("snowflake_str comparison semantics") {
        constexpr auto str1 = sf.str();
        constexpr auto str2 = sf2.str();
        constexpr auto str_smaller_val = sf_smaller.str();

        CHECK(str1 == str2);
        CHECK_FALSE(str1 != str2);
        CHECK(str1 <= str2);
        CHECK(str1 >= str2);
        CHECK_FALSE(str1 < str2);
        CHECK_FALSE(str1 > str2);

        CHECK(std::is_eq(str1 <=> str2));
        CHECK(std::is_lt(str_smaller_val <=> str1));
        CHECK(std::is_gt(str1 <=> str_smaller_val));
        CHECK(str_smaller_val < str1);

        static_assert(str1 == str2);
        static_assert(std::is_eq(str1 <=> str2));
        static_assert(std::is_lt(str_smaller_val <=> str1));

        // Comparing snowflake_str constructed at runtime
        discusy::snowflake_str rt1{raw_val};
        discusy::snowflake_str rt2{raw_val};
        CHECK(rt1 == rt2);
        CHECK(std::is_eq(rt1 <=> rt2));
        CHECK_FALSE(rt1 < rt2);
        CHECK_FALSE(rt1 > rt2);
    }

    SECTION("snowflake_mention_str comparison semantics") {
        constexpr auto mu1 = sf.mention_user();
        constexpr auto mu2 = sf2.mention_user();
        CHECK(mu1 == mu2);
        CHECK(std::is_eq(mu1 <=> mu2));
        static_assert(mu1 == mu2);
        static_assert(std::is_eq(mu1 <=> mu2));
    }
}

TEST_CASE("number_str stack formatting and semantics", "[types][number_str]") {
    SECTION("constexpr integer formatting") {
        constexpr discusy::number_str n0{0};
        static_assert(n0.view() == "0");
        static_assert(n0.size() == 1);
        static_assert(!n0.empty());

        constexpr discusy::number_str n42{42};
        static_assert(n42.view() == "42");
        static_assert(n42.size() == 2);

        constexpr discusy::number_str n_neg{-12345};
        static_assert(n_neg.view() == "-12345");
        static_assert(n_neg.size() == 6);

        constexpr discusy::number_str n_u64{1564377313125072916ULL};
        static_assert(n_u64.view() == "1564377313125072916");
    }

    SECTION("runtime integer and boundary formatting") {
        discusy::number_str const min_i64{std::numeric_limits<std::int64_t>::min()};
        CHECK(min_i64.view() == "-9223372036854775808");

        discusy::number_str const max_i64{std::numeric_limits<std::int64_t>::max()};
        CHECK(max_i64.view() == "9223372036854775807");

        discusy::number_str const max_u64{std::numeric_limits<std::uint64_t>::max()};
        CHECK(max_u64.view() == "18446744073709551615");

        discusy::number_str const port{static_cast<std::uint16_t>(54321)};
        CHECK(port.view() == "54321");
        CHECK(std::string{port.c_str()} == "54321");
    }

    SECTION("floating point and enum formatting") {
        discusy::number_str const pi{3.14};
        CHECK(pi.view().starts_with("3.14"));

        enum class test_code : std::uint16_t { ok = 200, not_found = 404 };
        discusy::number_str const code{test_code::ok};
        CHECK(code.view() == "200");
    }

    SECTION("snowflake constructor and string concatenation") {
        discusy::snowflake const sf{1564377313125072916ULL};
        discusy::number_str const ns{sf};
        CHECK(ns.view() == "1564377313125072916");

        auto combined = ulp::str::concat_strings("[shard ", discusy::number_str{0}, "] status: ", discusy::number_str{200});
        CHECK(combined == "[shard 0] status: 200");

        auto formatted = std::format("{}", discusy::number_str{999});
        CHECK(formatted == "999");
    }

    SECTION("comparison operators") {
        discusy::number_str a{100};
        discusy::number_str b{100};
        discusy::number_str c{200};

        CHECK(a == b);
        CHECK(a != c);
        CHECK(a == "100");
        CHECK(c > a);
        CHECK(std::is_eq(a <=> b));
    }
}

TEST_CASE("Timestamp and guild navigation formatting helpers", "[helpers][formatting]") {
    using namespace discusy::helpers;

    SECTION("Unix timestamps and styles") {
        constexpr std::int64_t ts = 1618953630;
        constexpr auto plain = format_timestamp(ts);
        static_assert(plain.view() == "<t:1618953630>");
        CHECK(plain == "<t:1618953630>");

        static_assert(format_timestamp(ts, timestamp_style::short_time).view() == "<t:1618953630:t>");
        static_assert(format_timestamp(ts, timestamp_style::medium_time).view() == "<t:1618953630:T>");
        static_assert(format_timestamp(ts, timestamp_style::short_date).view() == "<t:1618953630:d>");
        static_assert(format_timestamp(ts, timestamp_style::long_date).view() == "<t:1618953630:D>");
        static_assert(format_timestamp(ts, timestamp_style::long_date_short_time).view() == "<t:1618953630:f>");
        static_assert(format_timestamp(ts, timestamp_style::full_date_short_time).view() == "<t:1618953630:F>");
        static_assert(format_timestamp(ts, timestamp_style::short_date_short_time).view() == "<t:1618953630:s>");
        static_assert(format_timestamp(ts, timestamp_style::short_date_medium_time).view() == "<t:1618953630:S>");
        static_assert(format_timestamp(ts, timestamp_style::relative).view() == "<t:1618953630:R>");

        CHECK(format_timestamp(std::chrono::seconds{ts}) == "<t:1618953630>");
        CHECK(format_timestamp(std::chrono::seconds{ts}, timestamp_style::relative) == "<t:1618953630:R>");

        constexpr discusy::timestamp tp{std::chrono::seconds{ts}};
        static_assert(format_timestamp(tp).view() == "<t:1618953630>");
        static_assert(format_timestamp(tp, timestamp_style::short_date).view() == "<t:1618953630:d>");

        constexpr discusy::snowflake sf{175928847299117063ULL}; // 1462015105796 ms -> 1462015105 s
        static_assert(format_timestamp(sf).view() == "<t:1462015105>");
        static_assert(format_timestamp(sf, timestamp_style::relative).view() == "<t:1462015105:R>");

        // Negative unix timestamp (before 1970)
        static_assert(format_timestamp(-60, timestamp_style::short_time).view() == "<t:-60:t>");
    }

    SECTION("Guild navigation") {
        static_assert(guild_nav(guild_navigation::customize) == "<id:customize>");
        static_assert(guild_nav(guild_navigation::browse) == "<id:browse>");
        static_assert(guild_nav(guild_navigation::guide) == "<id:guide>");
        static_assert(guild_nav(guild_navigation::linked_roles) == "<id:linked-roles>");

        static_assert(guild_nav_customize() == "<id:customize>");
        static_assert(guild_nav_browse() == "<id:browse>");
        static_assert(guild_nav_guide() == "<id:guide>");
        static_assert(guild_nav_linked_roles() == "<id:linked-roles>");

        constexpr discusy::snowflake role_id{165511591545143296ULL};
        constexpr auto linked = guild_nav_linked_role(role_id);
        static_assert(linked.view() == "<id:linked-roles:165511591545143296>");
        CHECK(linked == "<id:linked-roles:165511591545143296>");

        discusy::permissions::role r{};
        r.id = role_id;
        CHECK(guild_nav_linked_role(r) == "<id:linked-roles:165511591545143296>");
    }
}
