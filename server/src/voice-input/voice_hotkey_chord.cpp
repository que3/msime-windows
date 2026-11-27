#include "voice_hotkey_chord.h"

#include <array>

namespace VoiceHotkeyChord
{
namespace
{
// 主键的分类：供语法规则（哪些允许单独、哪些要带修饰键）与 code/label 互转使用。
enum class KeyClass
{
    Letter,      // A–Z
    Digit,       // 0–9
    Function,    // F1–F24
    Punctuation, // 标点 OEM 键
    Forbidden, // 空格 / Enter / Backspace / Tab / Esc：从不作主键（影响正常打字 / Esc 保留给取消）
};

struct KeyInfo
{
    unsigned vk;
    KeyClass cls;
    const char *code; // KeyboardEvent.code 风格
    const wchar_t *label;
};

// 标点 / 特殊键表。字母、数字、功能键由规律生成，不入表。
const std::array<KeyInfo, 18> &NamedKeys()
{
    static const std::array<KeyInfo, 18> kKeys = {{
        {0x20, KeyClass::Forbidden, "Space", L"Space"},
        {0xBA, KeyClass::Punctuation, "Semicolon", L";"},
        {0xBB, KeyClass::Punctuation, "Equal", L"="},
        {0xBC, KeyClass::Punctuation, "Comma", L","},
        {0xBD, KeyClass::Punctuation, "Minus", L"-"},
        {0xBE, KeyClass::Punctuation, "Period", L"."},
        {0xBF, KeyClass::Punctuation, "Slash", L"/"},
        {0xC0, KeyClass::Punctuation, "Backquote", L"`"},
        {0xDB, KeyClass::Punctuation, "BracketLeft", L"["},
        {0xDC, KeyClass::Punctuation, "Backslash", L"\\"},
        {0xDD, KeyClass::Punctuation, "BracketRight", L"]"},
        {0xDE, KeyClass::Punctuation, "Quote", L"'"},
        // 下面几个永远不能作主键，但要能从 code/vk 认出来，好在校验时给出准确原因。
        {0x0D, KeyClass::Forbidden, "Enter", L"Enter"},
        {0x08, KeyClass::Forbidden, "Backspace", L"Backspace"},
        {0x09, KeyClass::Forbidden, "Tab", L"Tab"},
        {0x1B, KeyClass::Forbidden, "Escape", L"Esc"},
        // 兼容「快捷键」页录键控件可能发来的 Enter 写法。
        {0x0D, KeyClass::Forbidden, "Return", L"Enter"},
        {0x1B, KeyClass::Forbidden, "Esc", L"Esc"},
    }};
    return kKeys;
}

struct ParsedKey
{
    unsigned vk = 0;
    KeyClass cls = KeyClass::Forbidden;
    bool recognized = false;
};

ParsedKey KeyFromCode(std::string_view code)
{
    ParsedKey key;
    if (code.size() == 4 && code.substr(0, 3) == "Key" && code[3] >= 'A' && code[3] <= 'Z')
    {
        key = {static_cast<unsigned>(code[3]), KeyClass::Letter, true};
        return key;
    }
    if (code.size() == 6 && code.substr(0, 5) == "Digit" && code[5] >= '0' && code[5] <= '9')
    {
        key = {static_cast<unsigned>(code[5]), KeyClass::Digit, true};
        return key;
    }
    if (code.size() >= 2 && code.size() <= 3 && code[0] == 'F')
    {
        int number = 0;
        bool digits = true;
        for (std::size_t i = 1; i < code.size(); ++i)
        {
            if (code[i] < '0' || code[i] > '9')
            {
                digits = false;
                break;
            }
            number = number * 10 + (code[i] - '0');
        }
        if (digits && number >= 1 && number <= 24)
        {
            key = {static_cast<unsigned>(0x70 + number - 1), KeyClass::Function, true};
            return key;
        }
    }
    for (const KeyInfo &info : NamedKeys())
    {
        if (code == info.code)
        {
            key = {info.vk, info.cls, true};
            return key;
        }
    }
    return key;
}

ParsedKey KeyFromVk(unsigned vk)
{
    ParsedKey key;
    if (vk >= 'A' && vk <= 'Z')
        return {vk, KeyClass::Letter, true};
    if (vk >= '0' && vk <= '9')
        return {vk, KeyClass::Digit, true};
    if (vk >= 0x70 && vk <= 0x87) // F1–F24
        return {vk, KeyClass::Function, true};
    for (const KeyInfo &info : NamedKeys())
    {
        if (vk == info.vk)
            return {info.vk, info.cls, true};
    }
    return key;
}

std::string CodeFromVk(unsigned vk)
{
    if (vk >= 'A' && vk <= 'Z')
        return std::string("Key") + static_cast<char>(vk);
    if (vk >= '0' && vk <= '9')
        return std::string("Digit") + static_cast<char>(vk);
    if (vk >= 0x70 && vk <= 0x87)
        return "F" + std::to_string(vk - 0x70 + 1);
    for (const KeyInfo &info : NamedKeys())
    {
        if (vk == info.vk)
            return info.code;
    }
    return {};
}

std::wstring LabelFromVk(unsigned vk)
{
    if (vk >= 'A' && vk <= 'Z')
        return std::wstring(1, static_cast<wchar_t>(vk));
    if (vk >= '0' && vk <= '9')
        return std::wstring(1, static_cast<wchar_t>(vk));
    if (vk >= 0x70 && vk <= 0x87)
        return L"F" + std::to_wstring(vk - 0x70 + 1);
    for (const KeyInfo &info : NamedKeys())
    {
        if (vk == info.vk)
            return info.label;
    }
    return {};
}

// 把串按 '+' 切成各段。不丢空段，这样「Ctrl+」「++」之类畸形串会被后面的解析拒掉。
std::vector<std::string> Split(std::string_view text)
{
    std::vector<std::string> parts;
    std::string current;
    for (char ch : text)
    {
        if (ch == '+')
        {
            parts.push_back(current);
            current.clear();
        }
        else
        {
            current.push_back(ch);
        }
    }
    parts.push_back(current);
    return parts;
}

unsigned ModifierBit(std::string_view token)
{
    if (token == "Ctrl" || token == "Control")
        return Ctrl;
    if (token == "Alt")
        return Alt;
    if (token == "Shift")
        return Shift;
    if (token == "Win" || token == "Meta" || token == "Super")
        return Win;
    return 0;
}
} // namespace

std::optional<Chord> Parse(std::string_view text)
{
    Chord chord;
    if (text.empty())
        return chord; // 未设置：合法的空组合键

    const std::vector<std::string> parts = Split(text);
    bool have_main = false;
    for (const std::string &part : parts)
    {
        if (part.empty())
            return std::nullopt; // 「Ctrl+」「++」等畸形
        if (const unsigned bit = ModifierBit(part); bit != 0)
        {
            if (chord.modifiers & bit)
                return std::nullopt; // 修饰键重复
            if (have_main)
                return std::nullopt; // 修饰键排在主键之后
            chord.modifiers |= bit;
            continue;
        }
        const ParsedKey key = KeyFromCode(part);
        if (!key.recognized)
            return std::nullopt; // 这一段既不是修饰键也不是已知主键
        if (have_main)
            return std::nullopt; // 不止一个主键
        chord.vk = key.vk;
        have_main = true;
    }
    if (!have_main)
        return std::nullopt; // 只有修饰键，没有主键
    return chord;
}

std::string Format(const Chord &chord)
{
    if (chord.vk == 0)
        return {};
    std::string result;
    const auto add = [&result](const char *token) {
        if (!result.empty())
            result.push_back('+');
        result += token;
    };
    if (chord.modifiers & Ctrl)
        add("Ctrl");
    if (chord.modifiers & Alt)
        add("Alt");
    if (chord.modifiers & Shift)
        add("Shift");
    if (chord.modifiers & Win)
        add("Win");
    const std::string code = CodeFromVk(chord.vk);
    if (code.empty())
        return {};
    add(code.c_str());
    return result;
}

std::wstring DisplayLabel(const Chord &chord)
{
    if (chord.vk == 0)
        return {};
    std::wstring result;
    const auto add = [&result](const wchar_t *token) {
        if (!result.empty())
            result += L" + ";
        result += token;
    };
    if (chord.modifiers & Ctrl)
        add(L"Ctrl");
    if (chord.modifiers & Alt)
        add(L"Alt");
    if (chord.modifiers & Shift)
        add(L"Shift");
    if (chord.modifiers & Win)
        add(L"Win");
    const std::wstring label = LabelFromVk(chord.vk);
    if (label.empty())
        return {};
    add(label.c_str());
    return result;
}

std::wstring DisplayLabel(std::string_view text)
{
    const std::optional<Chord> chord = Parse(text);
    return chord ? DisplayLabel(*chord) : std::wstring();
}

std::optional<Chord> FromCode(std::string_view code, unsigned modifiers)
{
    const ParsedKey key = KeyFromCode(code);
    if (!key.recognized)
        return std::nullopt;
    Chord chord;
    chord.vk = key.vk;
    chord.modifiers = modifiers & (Ctrl | Alt | Shift | Win);
    return chord;
}

std::string CodeOf(unsigned vk)
{
    return CodeFromVk(vk);
}

Validation Validate(std::string_view text, const std::vector<Reserved> &reserved)
{
    Validation result;
    if (text.empty())
    {
        result.is_empty = true;
        return result;
    }
    const std::optional<Chord> parsed = Parse(text);
    if (!parsed || parsed->vk == 0)
    {
        result.reason = L"无法识别这个快捷键，请重新录入。";
        return result;
    }
    const Chord &chord = *parsed;
    const ParsedKey key = KeyFromVk(chord.vk);
    if (!key.recognized || key.cls == KeyClass::Forbidden)
    {
        result.reason = L"空格、回车、退格、Tab、Esc 不能作为语音快捷键，请换一个键（Esc 用来取消录音）。";
        return result;
    }
    const bool lone = chord.modifiers == 0;
    if (lone && key.cls != KeyClass::Function)
    {
        result.reason = L"单独的字母、数字或标点会影响正常打字，请加上 Ctrl / Alt / Shift / Win，或改用 F1–F24。";
        return result;
    }

    // 冲突检测：按规范化串比对。
    const std::string canonical = Format(chord);
    for (const Reserved &item : reserved)
    {
        if (item.first == canonical)
        {
            result.reason = DisplayLabel(chord) + L" 已被「" + item.second + L"」占用，请换一个。";
            return result;
        }
    }
    result.ok = true;
    return result;
}

} // namespace VoiceHotkeyChord
