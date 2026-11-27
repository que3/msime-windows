// 语音录音自定义快捷键的解析 / 格式化 / 校验 / 冲突检测（voice-input/voice_hotkey_chord.*）。
// 纯模块，不碰任何系统 API。

#include "voice-input/voice_hotkey_chord.h"

#include "tests/includes/test_framework.h"

#include <string>
#include <vector>

namespace
{
using VoiceHotkeyChord::Chord;
using VoiceHotkeyChord::Reserved;

std::vector<Reserved> NoReserved()
{
    return {};
}

std::vector<Reserved> ImeReserved()
{
    return {{"Ctrl+Shift+KeyE", L"切换英文候选模式"},
            {"Ctrl+F9", L"语音录音（Ctrl+F9）"},
            {"Ctrl+Period", L"中英文标点切换"}};
}
} // namespace

TEST_CASE(chord_parse_round_trips_canonical_forms)
{
    const char *forms[] = {"Ctrl+Shift+KeyK", "Alt+F2", "Win+Period", "F13", "Ctrl+Alt+Shift+Win+KeyA"};
    for (const char *form : forms)
    {
        const auto chord = VoiceHotkeyChord::Parse(form);
        REQUIRE(chord.has_value());
        REQUIRE_EQ(VoiceHotkeyChord::Format(*chord), std::string(form));
    }
}

TEST_CASE(chord_parse_empty_is_unset_not_error)
{
    const auto chord = VoiceHotkeyChord::Parse("");
    REQUIRE(chord.has_value());
    REQUIRE(chord->empty());
    REQUIRE_EQ(VoiceHotkeyChord::Format(*chord), std::string());
}

TEST_CASE(chord_parse_modifiers_map_to_vk_and_mask)
{
    const auto chord = VoiceHotkeyChord::Parse("Ctrl+Shift+KeyK");
    REQUIRE(chord.has_value());
    REQUIRE_EQ(chord->vk, static_cast<unsigned>('K'));
    REQUIRE_EQ(chord->modifiers, VoiceHotkeyChord::Ctrl | VoiceHotkeyChord::Shift);
}

TEST_CASE(chord_parse_function_keys_f1_to_f24)
{
    REQUIRE_EQ(VoiceHotkeyChord::Parse("F1")->vk, 0x70u);
    REQUIRE_EQ(VoiceHotkeyChord::Parse("F12")->vk, 0x7Bu);
    REQUIRE_EQ(VoiceHotkeyChord::Parse("F13")->vk, 0x7Cu);
    REQUIRE_EQ(VoiceHotkeyChord::Parse("F24")->vk, 0x87u);
    REQUIRE(!VoiceHotkeyChord::Parse("F25").has_value());
    REQUIRE(!VoiceHotkeyChord::Parse("F0").has_value());
}

TEST_CASE(chord_parse_rejects_malformed)
{
    const char *bad[] = {"Ctrl+", "++", "Ctrl+Ctrl+KeyA", "KeyA+KeyB", "Ctrl+Nonsense", "Ctrl", "Shift+Alt"};
    for (const char *form : bad)
        REQUIRE(!VoiceHotkeyChord::Parse(form).has_value());
}

TEST_CASE(chord_parse_modifier_after_main_is_rejected)
{
    REQUIRE(!VoiceHotkeyChord::Parse("KeyA+Ctrl").has_value());
}

TEST_CASE(chord_from_code_builds_chord)
{
    const auto chord = VoiceHotkeyChord::FromCode("KeyE", VoiceHotkeyChord::Ctrl | VoiceHotkeyChord::Shift);
    REQUIRE(chord.has_value());
    REQUIRE_EQ(VoiceHotkeyChord::Format(*chord), std::string("Ctrl+Shift+KeyE"));
    REQUIRE(!VoiceHotkeyChord::FromCode("Bogus", 0).has_value());
}

TEST_CASE(chord_display_label_is_human_readable)
{
    REQUIRE_EQ(VoiceHotkeyChord::DisplayLabel("Ctrl+Shift+KeyK"), std::wstring(L"Ctrl + Shift + K"));
    REQUIRE_EQ(VoiceHotkeyChord::DisplayLabel("Alt+Period"), std::wstring(L"Alt + ."));
    REQUIRE_EQ(VoiceHotkeyChord::DisplayLabel("F13"), std::wstring(L"F13"));
    REQUIRE_EQ(VoiceHotkeyChord::DisplayLabel(""), std::wstring());
}

TEST_CASE(chord_validate_allows_modifier_plus_main)
{
    const auto result = VoiceHotkeyChord::Validate("Ctrl+Shift+KeyK", NoReserved());
    REQUIRE(result.ok);
    REQUIRE(!result.is_empty);
}

TEST_CASE(chord_validate_allows_lone_function_key)
{
    REQUIRE(VoiceHotkeyChord::Validate("F13", NoReserved()).ok);
    REQUIRE(VoiceHotkeyChord::Validate("F2", NoReserved()).ok);
}

TEST_CASE(chord_validate_empty_is_marked_empty_not_ok)
{
    const auto result = VoiceHotkeyChord::Validate("", NoReserved());
    REQUIRE(!result.ok);
    REQUIRE(result.is_empty);
}

TEST_CASE(chord_validate_rejects_lone_letter_digit_punct)
{
    for (const char *form : {"KeyA", "Digit1", "Period", "Space"})
    {
        const auto result = VoiceHotkeyChord::Validate(form, NoReserved());
        REQUIRE(!result.ok);
        REQUIRE(!result.is_empty);
        REQUIRE(!result.reason.empty());
    }
}

TEST_CASE(chord_validate_rejects_forbidden_main_keys)
{
    // 即便带修饰键，空格 / 回车 / 退格 / Tab / Esc 也不能作主键。
    for (const char *form : {"Ctrl+Space", "Ctrl+Enter", "Ctrl+Backspace", "Ctrl+Tab", "Ctrl+Escape"})
    {
        const auto result = VoiceHotkeyChord::Validate(form, NoReserved());
        REQUIRE(!result.ok);
        REQUIRE(!result.reason.empty());
    }
}

TEST_CASE(chord_validate_rejects_unrecognized)
{
    const auto result = VoiceHotkeyChord::Validate("Ctrl+Bogus", NoReserved());
    REQUIRE(!result.ok);
    REQUIRE(!result.is_empty);
    REQUIRE(!result.reason.empty());
}

TEST_CASE(chord_validate_detects_conflict_with_ime_shortcuts)
{
    const auto conflict = VoiceHotkeyChord::Validate("Ctrl+Shift+KeyE", ImeReserved());
    REQUIRE(!conflict.ok);
    REQUIRE(conflict.reason.find(L"切换英文候选模式") != std::wstring::npos);

    const auto preset = VoiceHotkeyChord::Validate("Ctrl+F9", ImeReserved());
    REQUIRE(!preset.ok);

    // 没冲突的组合仍然通过。
    REQUIRE(VoiceHotkeyChord::Validate("Ctrl+Shift+KeyJ", ImeReserved()).ok);
}

TEST_CASE(chord_conflict_matches_regardless_of_modifier_spelling_order)
{
    // reserved 用规范化串；录入时无论先按 Shift 还是先按 Ctrl，Format 都排成 Ctrl+Shift+…。
    std::vector<Reserved> reserved = {{"Ctrl+Shift+KeyK", L"某功能"}};
    const auto fromShiftFirst = VoiceHotkeyChord::FromCode("KeyK", VoiceHotkeyChord::Shift | VoiceHotkeyChord::Ctrl);
    REQUIRE(fromShiftFirst.has_value());
    const auto result = VoiceHotkeyChord::Validate(VoiceHotkeyChord::Format(*fromShiftFirst), reserved);
    REQUIRE(!result.ok);
}
