#include <doctest/doctest.h>

#include <cstdio>
#include <memory>
#include <string>
#include <xkbcommon/xkbcommon.h>

#include "input/input_events.hpp"
#include "platform/linux/shm_pool.hpp"
#include "platform/linux/xkb_input.hpp"
#include "util/raii.hpp"

using namespace gritty::input;
using gritty::platform::wayland::ScrollAccumulator;
using gritty::platform::wayland::ShmBufferPool;
using gritty::platform::wayland::XkbTranslator;

namespace {

// Self-contained so the tests do not depend on xkeyboard-config at runtime.
constexpr const char* kTestKeymap = R"xkb(
xkb_keymap {
    xkb_keycodes "test" {
        minimum = 8;
        maximum = 255;
        <ESC> = 9;
        <AE01> = 10;
        <AE02> = 11;
        <AE03> = 12;
        <AE10> = 19;
        <MINUS> = 20;
        <EQL> = 21;
        <BKSP> = 22;
        <TAB> = 23;
        <AD01> = 24;
        <AD02> = 25;
        <AD03> = 26;
        <RTRN> = 36;
        <LCTL> = 37;
        <AB01> = 38;
        <AB02> = 39;
        <LFSH> = 50;
        <LALT> = 64;
        <SPCE> = 65;
        <CAPS> = 66;
        <FK01> = 67;
        <FK02> = 68;
        <FK03> = 69;
        <FK04> = 70;
        <FK05> = 71;
        <FK06> = 72;
        <FK07> = 73;
        <FK08> = 74;
        <FK09> = 75;
        <FK10> = 76;
        <FK11> = 77;
        <FK12> = 78;
        <HOME> = 110;
        <UP> = 111;
        <PGUP> = 112;
        <LEFT> = 113;
        <RIGHT> = 114;
        <END> = 115;
        <DOWN> = 116;
        <PGDN> = 117;
        <INS> = 118;
        <DELE> = 119;
        <LWIN> = 133;
    };
    xkb_types "test" {
        type "ONE_LEVEL" {
            modifiers = None;
            map[None] = Level1;
            level_name[Level1] = "Any";
        };
        type "ALPHABETIC" {
            modifiers = Shift+Lock;
            map[None] = Level1;
            map[Shift] = Level2;
            map[Lock] = Level2;
            level_name[Level1] = "Base";
            level_name[Level2] = "Caps";
        };
    };
    xkb_compatibility "test" {
    };
    xkb_symbols "test" {
        name[Group1] = "Gritty test";
        key <ESC> { [ Escape ] };
        key <AE01> { type[Group1]="ALPHABETIC", [ 1, exclam ] };
        key <AE02> { type[Group1]="ALPHABETIC", [ 2, at ] };
        key <AE03> { type[Group1]="ALPHABETIC", [ 3, numbersign ] };
        key <AE10> { type[Group1]="ALPHABETIC", [ 0, parenright ] };
        key <MINUS> { type[Group1]="ALPHABETIC", [ minus, underscore ] };
        key <EQL> { type[Group1]="ALPHABETIC", [ equal, plus ] };
        key <BKSP> { [ BackSpace ] };
        key <TAB> { type[Group1]="ALPHABETIC", [ Tab, ISO_Left_Tab ] };
        key <AD01> { type[Group1]="ALPHABETIC", [ a, A ] };
        key <AD02> { type[Group1]="ALPHABETIC", [ s, S ] };
        key <AD03> { type[Group1]="ALPHABETIC", [ c, C ] };
        key <AB01> { type[Group1]="ALPHABETIC", [ z, Z ] };
        key <AB02> { type[Group1]="ALPHABETIC", [ x, X ] };
        key <RTRN> { [ Return ] };
        key <SPCE> { [ space ] };
        key <HOME> { [ Home ] };
        key <UP> { [ Up ] };
        key <PGUP> { [ Prior ] };
        key <LEFT> { [ Left ] };
        key <RIGHT> { [ Right ] };
        key <END> { [ End ] };
        key <DOWN> { [ Down ] };
        key <PGDN> { [ Next ] };
        key <INS> { [ Insert ] };
        key <DELE> { [ Delete ] };
        key <FK01> { [ F1 ] };
        key <FK02> { [ F2 ] };
        key <FK03> { [ F3 ] };
        key <FK04> { [ F4 ] };
        key <FK05> { [ F5 ] };
        key <FK06> { [ F6 ] };
        key <FK07> { [ F7 ] };
        key <FK08> { [ F8 ] };
        key <FK09> { [ F9 ] };
        key <FK10> { [ F10 ] };
        key <FK11> { [ F11 ] };
        key <FK12> { [ F12 ] };
        key <LFSH> { [ Shift_L ] };
        key <LCTL> { [ Control_L ] };
        key <LALT> { [ Alt_L ] };
        key <LWIN> { [ Super_L ] };
        key <CAPS> { [ Caps_Lock ] };
        modifier_map Shift { <LFSH> };
        modifier_map Lock { <CAPS> };
        modifier_map Control { <LCTL> };
        modifier_map Mod1 { <LALT> };
        modifier_map Mod4 { <LWIN> };
    };
};
)xkb";

class XkbFixture {
public:
    XkbFixture() {
        context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        if (!context) return;
        keymap = xkb_keymap_new_from_string(
            context, kTestKeymap, XKB_KEYMAP_FORMAT_TEXT_V1,
            XKB_KEYMAP_COMPILE_NO_FLAGS);
        if (!keymap) return;
        state = xkb_state_new(keymap);
        if (!state) return;
        translator = std::make_unique<XkbTranslator>(context, keymap, state, nullptr);
    }

    ~XkbFixture() {
        translator.reset();
        if (state) xkb_state_unref(state);
        if (keymap) xkb_keymap_unref(keymap);
        if (context) xkb_context_unref(context);
    }

    XkbFixture(const XkbFixture&) = delete;
    XkbFixture& operator=(const XkbFixture&) = delete;

    [[nodiscard]] bool valid() const noexcept {
        return context && keymap && state && translator;
    }

    [[nodiscard]] uint32_t key(const char* name) const {
        return xkb_keymap_key_by_name(keymap, name);
    }

    [[nodiscard]] xkb_mod_mask_t mod(const char* name) const {
        const auto index = xkb_keymap_mod_get_index(keymap, name);
        return index == XKB_MOD_INVALID ? 0 : (xkb_mod_mask_t{1} << index);
    }

    void set_mods(xkb_mod_mask_t mask) {
        xkb_state_update_mask(state, mask, 0, 0, 0, 0, 0);
    }

    std::optional<KeyEvent> press(const char* name) {
        return translator->translate_key(key(name), KeyAction::Press);
    }

    xkb_context* context{nullptr};
    xkb_keymap* keymap{nullptr};
    xkb_state* state{nullptr};
    std::unique_ptr<XkbTranslator> translator;
};

} // namespace

TEST_CASE("XkbTranslator maps special keys and function keys") {
    XkbFixture xkb;
    REQUIRE(xkb.valid());

    struct KeyCase {
        const char* name;
        KeyCode expected;
    };
    const KeyCase cases[] = {
        {"ESC", KeyCode::Escape},
        {"RTRN", KeyCode::Return},
        {"TAB", KeyCode::Tab},
        {"BKSP", KeyCode::Backspace},
        {"DELE", KeyCode::Delete},
        {"UP", KeyCode::Up},
        {"DOWN", KeyCode::Down},
        {"LEFT", KeyCode::Left},
        {"RIGHT", KeyCode::Right},
        {"HOME", KeyCode::Home},
        {"END", KeyCode::End},
        {"PGUP", KeyCode::PageUp},
        {"PGDN", KeyCode::PageDown},
        {"INS", KeyCode::Insert},
    };
    for (const auto& item : cases) {
        INFO("key " << item.name);
        const auto event = xkb.press(item.name);
        REQUIRE(event.has_value());
        CHECK(event->key == item.expected);
        CHECK(event->action == KeyAction::Press);
    }

    for (int i = 0; i < 12; ++i) {
        char name[8];
        std::snprintf(name, sizeof(name), "FK%02d", i + 1);
        const auto event = xkb.press(name);
        REQUIRE(event.has_value());
        CHECK(event->key == static_cast<KeyCode>(static_cast<int>(KeyCode::F1) + i));
    }
}

TEST_CASE("XkbTranslator maps shifted Tab, printable text and modifiers") {
    XkbFixture xkb;
    REQUIRE(xkb.valid());

    xkb.set_mods(0);
    auto event = xkb.press("AD01");
    REQUIRE(event.has_value());
    CHECK(event->key == KeyCode::Unknown);
    CHECK(event->codepoint == U'a');
    CHECK(event->base_codepoint == U'a');
    CHECK(event->text == "a");

    xkb.set_mods(xkb.mod("Shift"));
    event = xkb.press("AD01");
    REQUIRE(event.has_value());
    CHECK(event->codepoint == U'A');
    CHECK(event->base_codepoint == U'a');
    CHECK(event->text == "A");
    CHECK(event->mods.shift);

    event = xkb.press("TAB");
    REQUIRE(event.has_value());
    CHECK(event->key == KeyCode::Tab);
    CHECK(event->mods.shift);

    xkb.set_mods(xkb.mod("Control"));
    event = xkb.press("AD03");
    REQUIRE(event.has_value());
    CHECK(event->mods.ctrl);
    CHECK(event->codepoint == U'c');
    CHECK(event->base_codepoint == U'c');
    CHECK(event->text == "c");

    xkb.set_mods(xkb.mod("Mod1"));
    event = xkb.press("AB02");
    REQUIRE(event.has_value());
    CHECK(event->mods.alt);
    CHECK(event->codepoint == U'x');
    CHECK(event->base_codepoint == U'x');

    xkb.set_mods(xkb.mod("Mod4"));
    event = xkb.press("AD01");
    REQUIRE(event.has_value());
    CHECK(event->mods.meta);
    CHECK(event->codepoint == U'a');
}

TEST_CASE("XkbTranslator suppresses pure modifier keys") {
    XkbFixture xkb;
    REQUIRE(xkb.valid());
    xkb.set_mods(0);

    for (const char* name : {"LFSH", "LCTL", "LALT", "LWIN", "CAPS"}) {
        INFO("modifier " << name);
        CHECK_FALSE(xkb.press(name).has_value());
    }
}

TEST_CASE("ScrollAccumulator emits discrete wheel steps and keeps remainders") {
    ScrollAccumulator scroll;

    CHECK(scroll.add_value120(60).empty());
    CHECK(scroll.value120_remainder() == 60);
    auto steps = scroll.add_value120(60);
    REQUIRE(steps.size() == 1);
    CHECK(steps[0] == MouseButton::WheelDown);
    CHECK(scroll.value120_remainder() == 0);

    steps = scroll.add_value120(-120);
    REQUIRE(steps.size() == 1);
    CHECK(steps[0] == MouseButton::WheelUp);

    steps = scroll.add_value120(240);
    REQUIRE(steps.size() == 2);
    CHECK(steps[0] == MouseButton::WheelDown);
    CHECK(steps[1] == MouseButton::WheelDown);

    CHECK(scroll.add_value120(-60).empty());
    CHECK(scroll.value120_remainder() == -60);
    steps = scroll.add_value120(-60);
    REQUIRE(steps.size() == 1);
    CHECK(steps[0] == MouseButton::WheelUp);

    steps = scroll.add_discrete(1);
    REQUIRE(steps.size() == 1);
    CHECK(steps[0] == MouseButton::WheelDown);

    CHECK(scroll.add_continuous(5.0).empty());
    steps = scroll.add_continuous(5.0);
    REQUIRE(steps.size() == 1);
    CHECK(steps[0] == MouseButton::WheelDown);
    scroll.reset();
    CHECK(scroll.value120_remainder() == 0);
    CHECK(scroll.pixel_remainder() == doctest::Approx(0.0));
}

TEST_CASE("ShmBufferPool release callback fires on release and is lifetime safe") {
    ShmBufferPool pool;
    int fired = 0;
    pool.set_release_callback([&] { ++fired; });
    pool.resize(32, 32);
    REQUIRE(pool.get_back_buffer() != nullptr);
    pool.prepare_present();
    pool.did_present();
    pool.release_all_for_test();
    CHECK(fired == 1);

    // Nothing is busy anymore; a second synthetic release is not a wakeup.
    pool.release_all_for_test();
    CHECK(fired == 1);
    pool.on_buffer_release(nullptr);
    CHECK(fired == 1);

    gritty::util::PixmanImage retained;
    {
        ShmBufferPool nested;
        nested.set_release_callback([&] { ++fired; });
        nested.resize(16, 16);
        auto* image = nested.get_back_buffer();
        REQUIRE(image != nullptr);
        retained.reset(pixman_image_ref(image));
        nested.prepare_present();
        nested.did_present();
        nested.release_all_for_test();
        CHECK(fired == 2);
    }
    // Storage outlives the pool through the retained Pixman reference; the
    // release hook must not retain a dangling pool/surface pointer.
    CHECK(retained.data()[0] == 0);
    retained.reset();
}
