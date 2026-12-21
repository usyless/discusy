#ifndef DISCUSY_USE_ETF
#define DISCUSY_USE_ETF
#endif
#include <catch2/catch_test_macros.hpp>
#include <discusy/events.hpp>
#include <discusy/json.hpp>
#include <discusy/etf.hpp>
#include <etf/etf.hpp>
#include <string>
#include <vector>
#include <cstdint>

namespace test_component_types {

struct AltIR {
    std::uint8_t component_type{3};
    std::string custom_id{"alt_custom"};
    std::vector<std::string> values{"alpha", "beta"};
};

struct InvalidComp {
    std::uint8_t type{250};
    std::string custom_id{"bad"};
};

} // namespace test_component_types

TEST_CASE("Components: JSON serialization and deserialization", "[components][json]") {
    SECTION("Button inside action_row_component roundtrip") {
        auto btn = discusy::components::Button::create(
            discusy::components::button_style::Primary,
            "Click Me",
            "btn_1"
        );
        const discusy::components::action_row_component arc = btn;

        std::string json_str;
        REQUIRE_FALSE(discusy::json::write(arc, json_str));
        CHECK(json_str.contains("\"type\":2"));
        CHECK(json_str.contains("\"label\":\"Click Me\""));
        CHECK(json_str.contains("\"custom_id\":\"btn_1\""));

        discusy::components::action_row_component decoded_arc;
        REQUIRE_FALSE(discusy::json::parse(decoded_arc, json_str));
        REQUIRE(decoded_arc.is<discusy::components::Button>());

        const auto* decoded_btn = decoded_arc.get_if<discusy::components::Button>();
        REQUIRE(decoded_btn != nullptr);
        CHECK(decoded_btn->style == discusy::components::button_style::Primary);
        CHECK(decoded_btn->label == "Click Me");
        CHECK(decoded_btn->custom_id == "btn_1");
    }

    SECTION("ActionRow inside component with multiple children roundtrip") {
        discusy::components::ActionRow row{};
        row.add_button(discusy::components::Button::create(
            discusy::components::button_style::Success, "OK", "btn_ok"));
        row.add_string_select(discusy::components::StringSelect::create("select_1"));

        const discusy::components::component comp = row;
        std::string json_str;
        REQUIRE_FALSE(discusy::json::write(comp, json_str));

        discusy::components::component comp_decoded;
        REQUIRE_FALSE(discusy::json::parse(comp_decoded, json_str));
        REQUIRE(comp_decoded.is<discusy::components::ActionRow>());

        const auto* decoded_row = comp_decoded.get_if<discusy::components::ActionRow>();
        REQUIRE(decoded_row != nullptr);
        REQUIRE(decoded_row->components.size() == 2);
        CHECK(decoded_row->components[0].is<discusy::components::Button>());
        CHECK(decoded_row->components[1].is<discusy::components::StringSelect>());

        const auto* btn = decoded_row->components[0].get_if<discusy::components::Button>();
        REQUIRE(btn != nullptr);
        CHECK(btn->label == "OK");
        CHECK(btn->custom_id == "btn_ok");

        const auto* sel = decoded_row->components[1].get_if<discusy::components::StringSelect>();
        REQUIRE(sel != nullptr);
        CHECK(sel->custom_id == "select_1");
    }

    SECTION("Parsing raw Discord JSON payload into action_row_component") {
        std::string raw_json = R"({"type":2,"style":1,"label":"Submit","custom_id":"submit_btn"})";

        discusy::components::action_row_component arc;
        REQUIRE_FALSE(discusy::json::parse(arc, raw_json));
        REQUIRE(arc.is<discusy::components::Button>());

        const auto* btn = arc.get_if<discusy::components::Button>();
        REQUIRE(btn != nullptr);
        CHECK(btn->style == discusy::components::button_style::Primary);
        CHECK(btn->label == "Submit");
        CHECK(btn->custom_id == "submit_btn");
    }

    SECTION("Parsing raw Discord JSON ActionRow with mixed buttons and selects") {
        std::string raw_json = R"({"type":1,"components":[{"type":2,"style":2,"label":"Cancel","custom_id":"cancel_btn"},{"type":3,"custom_id":"menu_1","placeholder":"Choose an option"}]})";

        discusy::components::component comp;
        REQUIRE_FALSE(discusy::json::parse(comp, raw_json));
        REQUIRE(comp.is<discusy::components::ActionRow>());

        const auto* row = comp.get_if<discusy::components::ActionRow>();
        REQUIRE(row != nullptr);
        REQUIRE(row->components.size() == 2);
        CHECK(row->components[0].is<discusy::components::Button>());
        CHECK(row->components[1].is<discusy::components::StringSelect>());

        const auto* btn = row->components[0].get_if<discusy::components::Button>();
        REQUIRE(btn != nullptr);
        CHECK(btn->label == "Cancel");
        CHECK(btn->custom_id == "cancel_btn");

        const auto* sel = row->components[1].get_if<discusy::components::StringSelect>();
        REQUIRE(sel != nullptr);
        CHECK(sel->custom_id == "menu_1");
        CHECK(sel->placeholder == "Choose an option");
    }

    SECTION("Component interaction response with type field (JSON)") {
        std::string raw_json = R"({"type":3,"id":1,"custom_id":"my_select","values":["apple","banana"]})";

        discusy::interaction::component_interaction_response cir;
        REQUIRE_FALSE(discusy::json::parse(cir, raw_json));
        REQUIRE(cir.is<discusy::components::StringSelectInteractionResponse>());

        const auto* ir = cir.get_if<discusy::components::StringSelectInteractionResponse>();
        REQUIRE(ir != nullptr);
        CHECK(ir->custom_id == "my_select");
        REQUIRE(ir->values.size() == 2);
        CHECK(ir->values[0] == "apple");
        CHECK(ir->values[1] == "banana");
    }

    SECTION("Component interaction response with component_type fallback (JSON)") {
        std::string raw_json = R"({"component_type":3,"id":2,"custom_id":"alt_select","values":["valA"]})";

        discusy::interaction::component_interaction_response cir;
        REQUIRE_FALSE(discusy::json::parse(cir, raw_json));
        REQUIRE(cir.is<discusy::components::StringSelectInteractionResponse>());

        const auto* ir = cir.get_if<discusy::components::StringSelectInteractionResponse>();
        REQUIRE(ir != nullptr);
        CHECK(ir->custom_id == "alt_select");
        REQUIRE(ir->values.size() == 1);
        CHECK(ir->values[0] == "valA");
    }

    SECTION("Unknown component type returns error (JSON)") {
        std::string raw_json = R"({"type":999,"custom_id":"bad"})";

        discusy::components::action_row_component arc;
        CHECK(discusy::json::parse(arc, raw_json) == true);
    }
}

TEST_CASE("Components: ETF serialization and deserialization", "[components][etf]") {
    SECTION("Button inside action_row_component roundtrip") {
        auto btn = discusy::components::Button::create(
            discusy::components::button_style::Primary,
            "Click Me",
            "btn_1"
        );
        const discusy::components::action_row_component arc = btn;

        std::string encoded;
        REQUIRE_FALSE(glz::write_etf(arc, encoded));
        REQUIRE(encoded.size() > 5);

        discusy::components::action_row_component decoded_arc;
        REQUIRE_FALSE(glz::read_etf(decoded_arc, encoded));
        REQUIRE(decoded_arc.is<discusy::components::Button>());

        const auto* decoded_btn = decoded_arc.get_if<discusy::components::Button>();
        REQUIRE(decoded_btn != nullptr);
        CHECK(decoded_btn->style == discusy::components::button_style::Primary);
        CHECK(decoded_btn->label == "Click Me");
        CHECK(decoded_btn->custom_id == "btn_1");
    }

    SECTION("ActionRow inside component with multiple children roundtrip") {
        discusy::components::ActionRow row{};
        row.add_button(discusy::components::Button::create(
            discusy::components::button_style::Success, "OK", "btn_ok"));
        row.add_string_select(discusy::components::StringSelect::create("select_1"));

        const discusy::components::component comp = row;
        std::string comp_encoded;
        REQUIRE_FALSE(glz::write_etf(comp, comp_encoded));

        discusy::components::component comp_decoded;
        REQUIRE_FALSE(glz::read_etf(comp_decoded, comp_encoded));
        REQUIRE(comp_decoded.is<discusy::components::ActionRow>());

        const auto* decoded_row = comp_decoded.get_if<discusy::components::ActionRow>();
        REQUIRE(decoded_row != nullptr);
        REQUIRE(decoded_row->components.size() == 2);
        CHECK(decoded_row->components[0].is<discusy::components::Button>());
        CHECK(decoded_row->components[1].is<discusy::components::StringSelect>());

        const auto* btn = decoded_row->components[0].get_if<discusy::components::Button>();
        REQUIRE(btn != nullptr);
        CHECK(btn->label == "OK");
        CHECK(btn->custom_id == "btn_ok");

        const auto* sel = decoded_row->components[1].get_if<discusy::components::StringSelect>();
        REQUIRE(sel != nullptr);
        CHECK(sel->custom_id == "select_1");
    }

    SECTION("Component interaction response with type field (ETF)") {
        auto ir = discusy::components::StringSelectInteractionResponse::create(
            1, "my_select", discusy::make_vector<std::string>("val1", "val2"));
        const discusy::interaction::component_interaction_response cir = ir;

        std::string cir_encoded;
        REQUIRE_FALSE(glz::write_etf(cir, cir_encoded));

        discusy::interaction::component_interaction_response cir_decoded;
        REQUIRE_FALSE(glz::read_etf(cir_decoded, cir_encoded));
        REQUIRE(cir_decoded.is<discusy::components::StringSelectInteractionResponse>());

        const auto* decoded_ir = cir_decoded.get_if<discusy::components::StringSelectInteractionResponse>();
        REQUIRE(decoded_ir != nullptr);
        CHECK(decoded_ir->custom_id == "my_select");
        REQUIRE(decoded_ir->values.size() == 2);
        CHECK(decoded_ir->values[0] == "val1");
        CHECK(decoded_ir->values[1] == "val2");
    }

    SECTION("Component interaction response with component_type fallback (ETF)") {
        test_component_types::AltIR alt{};
        std::string alt_encoded;
        REQUIRE_FALSE(glz::write_etf(alt, alt_encoded));

        discusy::interaction::component_interaction_response alt_decoded;
        REQUIRE_FALSE(glz::read_etf(alt_decoded, alt_encoded));
        REQUIRE(alt_decoded.is<discusy::components::StringSelectInteractionResponse>());

        const auto* alt_ir = alt_decoded.get_if<discusy::components::StringSelectInteractionResponse>();
        REQUIRE(alt_ir != nullptr);
        CHECK(alt_ir->custom_id == "alt_custom");
        REQUIRE(alt_ir->values.size() == 2);
        CHECK(alt_ir->values[0] == "alpha");
        CHECK(alt_ir->values[1] == "beta");
    }

    SECTION("Unknown component type returns error (ETF)") {
        test_component_types::InvalidComp inv{};
        std::string inv_encoded;
        REQUIRE_FALSE(glz::write_etf(inv, inv_encoded));

        discusy::components::action_row_component bad_arc;
        const auto ec = glz::read_etf(bad_arc, inv_encoded);
        CHECK(bool(ec));
    }

    SECTION("Thread-local scratch buffer serialization") {
        const auto btn = discusy::components::Button::create(
            discusy::components::button_style::Secondary,
            "Scratch Test",
            "btn_scratch"
        );

        // Test write_json copies into target string
        std::string json_out;
        REQUIRE_FALSE(discusy::json::write_json(btn, json_out));
        CHECK(json_out.contains("\"label\":\"Scratch Test\""));

        // Verify thread-local scratch buffer contains the written data
        CHECK(discusy::detail::tls_scratch.buffer == json_out);

        // Test write_scratch_json returns view into scratch buffer
        auto view = discusy::json::write_scratch(btn);
        REQUIRE(view.has_value());
        CHECK(*view == json_out);
        CHECK(view->data() == discusy::detail::tls_scratch.buffer.data());

        // Test writing directly into scratch.buffer (in-place, no extra copy)
        auto& scratch = discusy::detail::tls_scratch;
        REQUIRE_FALSE(discusy::json::write_json(btn, scratch.buffer));
        CHECK(scratch.buffer.contains("\"label\":\"Scratch Test\""));

        // Test write_etf using thread-local scratch
        std::string etf_out;
        REQUIRE_FALSE(discusy::etf::write_etf(btn, etf_out));
        CHECK_FALSE(etf_out.empty());
        CHECK(discusy::detail::tls_scratch.buffer == etf_out);

        auto etf_view = discusy::etf::write_scratch(btn);
        REQUIRE(etf_view.has_value());
        CHECK(*etf_view == etf_out);
    }
}

TEST_CASE("Embed: audio type and embed_audio JSON/ETF roundtrip", "[embed][json][etf]") {
    std::string raw_json = R"({"type":"audio","url":"https://example.com/track.mp3","audio":{"url":"https://example.com/track.mp3","proxy_url":"https://media.discordapp.net/external/abc/https/example.com/track.mp3","content_type":"audio/mpeg","description":"Sample audio clip"}})";

    discusy::message::embed parsed{};
    REQUIRE_FALSE(discusy::json::parse(parsed, raw_json));
    REQUIRE(parsed.type.has_value());
    CHECK(*parsed.type == discusy::message::embed_type::audio);
    CHECK(parsed.url == "https://example.com/track.mp3");
    REQUIRE(parsed.audio.has_value());
    CHECK(parsed.audio->url == "https://example.com/track.mp3");
    CHECK(parsed.audio->proxy_url == "https://media.discordapp.net/external/abc/https/example.com/track.mp3");
    CHECK(parsed.audio->content_type == "audio/mpeg");
    CHECK(parsed.audio->description == "Sample audio clip");

    std::string json_out;
    REQUIRE_FALSE(discusy::json::write(parsed, json_out));
    CHECK(json_out.contains("\"type\":\"audio\""));
    CHECK(json_out.contains("\"content_type\":\"audio/mpeg\""));

    std::string etf_out;
    REQUIRE_FALSE(glz::write_etf(parsed, etf_out));
    discusy::message::embed etf_parsed{};
    REQUIRE_FALSE(glz::read_etf(etf_parsed, etf_out));
    REQUIRE(etf_parsed.type.has_value());
    CHECK(*etf_parsed.type == discusy::message::embed_type::audio);
    REQUIRE(etf_parsed.audio.has_value());
    CHECK(etf_parsed.audio->url == "https://example.com/track.mp3");
    CHECK(etf_parsed.audio->proxy_url == "https://media.discordapp.net/external/abc/https/example.com/track.mp3");
    CHECK(etf_parsed.audio->content_type == "audio/mpeg");
    CHECK(etf_parsed.audio->description == "Sample audio clip");
}

TEST_CASE("Components: Thumbnail size, Collapsible, OverflowMenu, MenuActionItem, ColorPicker", "[components][json][etf]") {
    SECTION("Thumbnail with size JSON and ETF roundtrip") {
        std::string raw_json = R"({"type":11,"size":1,"media":{"url":"https://example.com/preview.webp"}})";

        discusy::components::section_accessory acc;
        REQUIRE_FALSE(discusy::json::parse(acc, raw_json));
        REQUIRE(acc.is<discusy::components::Thumbnail>());
        const auto* thumb = acc.get_if<discusy::components::Thumbnail>();
        REQUIRE(thumb != nullptr);
        REQUIRE(thumb->size.has_value());
        CHECK(*thumb->size == discusy::components::thumbnail_size::Large);
        CHECK(thumb->media.url == "https://example.com/preview.webp");

        std::string etf_out;
        REQUIRE_FALSE(glz::write_etf(acc, etf_out));
        discusy::components::section_accessory etf_acc;
        REQUIRE_FALSE(glz::read_etf(etf_acc, etf_out));
        REQUIRE(etf_acc.is<discusy::components::Thumbnail>());
        CHECK(etf_acc.get_if<discusy::components::Thumbnail>()->size == discusy::components::thumbnail_size::Large);
    }

    SECTION("Collapsible at top-level and inside Container JSON and ETF roundtrip") {
        auto item1 = discusy::components::collapsible_item::create("New Content")
            .set_description("Highlights")
            .set_expanded(true)
            .add_text("Hello world");
        auto col = discusy::components::Collapsible::create().add_item(std::move(item1));
        auto container = discusy::components::Container::create().add_collapsible(col);

        const discusy::components::component comp = container;
        std::string json_out;
        REQUIRE_FALSE(discusy::json::write(comp, json_out));
        CHECK(json_out.contains("\"type\":24"));
        CHECK(json_out.contains("\"label\":\"New Content\""));
        CHECK(json_out.contains("\"expanded\":true"));

        discusy::components::component decoded;
        REQUIRE_FALSE(discusy::json::parse(decoded, json_out));
        REQUIRE(decoded.is<discusy::components::Container>());
        const auto* dec_container = decoded.get_if<discusy::components::Container>();
        REQUIRE(dec_container->components.size() == 1);
        REQUIRE(dec_container->components[0].is<discusy::components::Collapsible>());
        const auto* dec_col = dec_container->components[0].get_if<discusy::components::Collapsible>();
        REQUIRE(dec_col->items.size() == 1);
        CHECK(dec_col->items[0].label == "New Content");
        CHECK(dec_col->items[0].description == "Highlights");
        CHECK(dec_col->items[0].expanded == true);
        REQUIRE(dec_col->items[0].components.size() == 1);
        REQUIRE(dec_col->items[0].components[0].is<discusy::components::TextDisplay>());
        CHECK(dec_col->items[0].components[0].get_if<discusy::components::TextDisplay>()->content == "Hello world");

        std::string etf_out;
        REQUIRE_FALSE(glz::write_etf(comp, etf_out));
        discusy::components::component etf_decoded;
        REQUIRE_FALSE(glz::read_etf(etf_decoded, etf_out));
        REQUIRE(etf_decoded.is<discusy::components::Container>());
        const auto* etf_col = etf_decoded.get_if<discusy::components::Container>()->components[0].get_if<discusy::components::Collapsible>();
        REQUIRE(etf_col != nullptr);
        REQUIRE(etf_col->items.size() == 1);
        CHECK(etf_col->items[0].label == "New Content");
    }

    SECTION("OverflowMenu and MenuActionItem inside ActionRow and Section accessory") {
        auto grp1 = discusy::components::overflow_menu_group::create()
            .set_label("Additional Actions")
            .add_item(discusy::components::MenuActionItem::create("Kick", "kick", discusy::components::menu_action_item_style::Default))
            .add_item(discusy::components::MenuActionItem::create("Ban", "ban", discusy::components::menu_action_item_style::Danger));
        auto grp2 = discusy::components::overflow_menu_group::create()
            .add_item(discusy::components::MenuActionItem::create("View History")
                .set_style(discusy::components::menu_action_item_style::Link)
                .set_url("https://discord.com/developers/docs"));
        auto menu = discusy::components::OverflowMenu::create()
            .add_group(std::move(grp1))
            .add_group(std::move(grp2));

        auto row = discusy::components::ActionRow::create()
            .add_button(discusy::components::Button::create(discusy::components::button_style::Primary, "Mute", "mute"))
            .add_overflow_menu(menu);

        const discusy::components::component row_comp = row;
        std::string json_out;
        REQUIRE_FALSE(discusy::json::write(row_comp, json_out));
        CHECK(json_out.contains("\"type\":25"));
        CHECK(json_out.contains("\"type\":26"));

        discusy::components::component decoded_row_comp;
        REQUIRE_FALSE(discusy::json::parse(decoded_row_comp, json_out));
        REQUIRE(decoded_row_comp.is<discusy::components::ActionRow>());
        const auto* dec_row = decoded_row_comp.get_if<discusy::components::ActionRow>();
        REQUIRE(dec_row->components.size() == 2);
        REQUIRE(dec_row->components[1].is<discusy::components::OverflowMenu>());
        const auto* dec_menu = dec_row->components[1].get_if<discusy::components::OverflowMenu>();
        REQUIRE(dec_menu->groups.size() == 2);
        CHECK(dec_menu->groups[0].label == "Additional Actions");
        REQUIRE(dec_menu->groups[0].components.size() == 2);
        CHECK(dec_menu->groups[0].components[1].style == discusy::components::menu_action_item_style::Danger);
        CHECK(dec_menu->groups[1].components[0].style == discusy::components::menu_action_item_style::Link);
        CHECK(dec_menu->groups[1].components[0].url == "https://discord.com/developers/docs");

        // Also test as Section accessory via ETF
        auto sec = discusy::components::Section::create()
            .add_text("Section with overflow menu")
            .set_overflow_menu_accessory(std::move(menu));
        const discusy::components::component sec_comp = sec;
        std::string etf_out;
        REQUIRE_FALSE(glz::write_etf(sec_comp, etf_out));
        discusy::components::component etf_sec_comp;
        REQUIRE_FALSE(glz::read_etf(etf_sec_comp, etf_out));
        REQUIRE(etf_sec_comp.is<discusy::components::Section>());
        CHECK(etf_sec_comp.get_if<discusy::components::Section>()->accessory.is<discusy::components::OverflowMenu>());
    }

    SECTION("ColorPicker inside Label and LabelInteractionResponse modal submit") {
        auto label = discusy::components::Label::create("Accent color")
            .set_description("Used on your team's cards.")
            .set_color_picker(discusy::components::ColorPicker::create("accent_color", true, 5793266));

        const discusy::components::component comp = label;
        std::string json_out;
        REQUIRE_FALSE(discusy::json::write(comp, json_out));
        CHECK(json_out.contains("\"type\":28"));
        CHECK(json_out.contains("\"default\":5793266"));

        discusy::components::component dec_comp;
        REQUIRE_FALSE(discusy::json::parse(dec_comp, json_out));
        REQUIRE(dec_comp.is<discusy::components::Label>());
        const auto* dec_cp = dec_comp.get_if<discusy::components::Label>()->component.get_if<discusy::components::ColorPicker>();
        REQUIRE(dec_cp != nullptr);
        CHECK(dec_cp->custom_id == "accent_color");
        CHECK(dec_cp->required == true);
        CHECK(dec_cp->default_ == 5793266);

        // Modal submit interaction data with Label wrapping ColorPicker (set and null)
        std::string submit_json = R"({"custom_id":"team_setup","components":[{"type":18,"id":1,"component":{"type":28,"id":2,"custom_id":"accent_color","value":5763719}},{"type":18,"id":3,"component":{"type":28,"id":4,"custom_id":"banner_color","value":null}}]})";

        discusy::interaction::modal_component_data modal{};
        REQUIRE_FALSE(discusy::json::parse(modal, submit_json));
        REQUIRE(modal.components.size() == 2);
        REQUIRE(modal.components[0].is<discusy::components::LabelInteractionResponse>());
        const auto* lbl0 = modal.components[0].get_if<discusy::components::LabelInteractionResponse>();
        REQUIRE(lbl0->component.is<discusy::components::ColorPickerInteractionResponse>());
        CHECK(lbl0->component.get_if<discusy::components::ColorPickerInteractionResponse>()->value == 5763719);

        const auto* lbl1 = modal.components[1].get_if<discusy::components::LabelInteractionResponse>();
        REQUIRE(lbl1->component.is<discusy::components::ColorPickerInteractionResponse>());
        CHECK_FALSE(lbl1->component.get_if<discusy::components::ColorPickerInteractionResponse>()->value.has_value());

        // ETF roundtrip of modal_component_data with LabelInteractionResponse
        std::string etf_out;
        REQUIRE_FALSE(glz::write_etf(modal, etf_out));
        discusy::interaction::modal_component_data etf_modal{};
        REQUIRE_FALSE(glz::read_etf(etf_modal, etf_out));
        REQUIRE(etf_modal.components.size() == 2);
        const auto* etf_lbl0 = etf_modal.components[0].get_if<discusy::components::LabelInteractionResponse>();
        REQUIRE(etf_lbl0 != nullptr);
        REQUIRE(etf_lbl0->component.is<discusy::components::ColorPickerInteractionResponse>());
        CHECK(etf_lbl0->component.get_if<discusy::components::ColorPickerInteractionResponse>()->value == 5763719);
    }

    SECTION("Glaze key renames (default / inline) and optional GenericSelect id") {
        std::string out;

        auto ef = discusy::message::embed_field::create("k", "v", true);
        REQUIRE_FALSE(discusy::json::write(ef, out));
        CHECK(out.contains("\"inline\":true"));
        CHECK_FALSE(out.contains("\"inline_\""));

        auto cb = discusy::components::Checkbox::create("cb_1", true);
        REQUIRE_FALSE(discusy::json::write(cb, out));
        CHECK(out.contains("\"default\":true"));
        CHECK_FALSE(out.contains("\"default_\""));

        auto cgo = discusy::components::checkbox_group_option::create("v1", "L1", std::nullopt, true);
        REQUIRE_FALSE(discusy::json::write(cgo, out));
        CHECK(out.contains("\"default\":true"));
        CHECK_FALSE(out.contains("\"default_\""));

        auto rgo = discusy::components::radio_group_options::create("v1", "L1", std::nullopt, true);
        REQUIRE_FALSE(discusy::json::write(rgo, out));
        CHECK(out.contains("\"default\":true"));
        CHECK_FALSE(out.contains("\"default_\""));

        auto so = discusy::components::select_option::create("L1", "v1", std::nullopt, std::nullopt, true);
        REQUIRE_FALSE(discusy::json::write(so, out));
        CHECK(out.contains("\"default\":true"));
        CHECK_FALSE(out.contains("\"default_\""));

        auto us = discusy::components::UserSelect::create("user_sel");
        REQUIRE_FALSE(discusy::json::write(us, out));
        CHECK_FALSE(out.contains("\"id\""));
    }
}
