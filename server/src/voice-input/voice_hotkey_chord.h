#pragma once

// 语音录音的自定义快捷键（voice_input.hotkey_custom）的解析 / 格式化 / 校验。
//
// 「快捷键」页已有的自定义快捷键（如 toggle_english_candidates = "Ctrl+Shift+KeyE"）由只读契约头
// engine/contracts/key_chord.h 解析，但它只认 Ctrl[+Shift]+Key 这一窄族。语音快捷键要支持
// Ctrl / Alt / Shift / Win 任意组合加一个主键，或者单独的功能键 F1–F24，所以单独写这一份。
//
// 这是个纯模块（只做字符串 <-> 组合键的互转与规则判断，不碰 Windows API、不读配置），便于单元测试；
// 钩子按解析出的虚拟键码与修饰键掩码匹配，设置页按同一份规则校验并显示原因。
//
// 串格式与「快捷键」页一致：各段用 '+' 连接，修饰键在前（固定顺序 Ctrl、Alt、Shift、Win），最后是主键
// 的 code（KeyA / Digit1 / F5 / Period / Space …）。空串表示「未设置」。

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace VoiceHotkeyChord
{

// 修饰键掩码。
inline constexpr unsigned Ctrl = 1u;
inline constexpr unsigned Alt = 2u;
inline constexpr unsigned Shift = 4u;
inline constexpr unsigned Win = 8u;

struct Chord
{
    unsigned vk = 0;        // 主键的 Windows 虚拟键码；0 = 未设置
    unsigned modifiers = 0; // Ctrl / Alt / Shift / Win 的按位或

    bool operator==(const Chord &other) const
    {
        return vk == other.vk && modifiers == other.modifiers;
    }
    bool operator!=(const Chord &other) const
    {
        return !(*this == other);
    }
    bool empty() const
    {
        return vk == 0;
    }
};

// 把存盘的串解析成 {vk, modifiers}。串里任何一段不认识、修饰键重复、没有主键或有不止一个主键，都返回
// nullopt（格式不合法）。空串解析为空组合键 {0,0}（合法的「未设置」）。只做结构解析，不判断是否允许作为
// 快捷键（那是 Validate 的事）。
std::optional<Chord> Parse(std::string_view text);

// 规范化的串形式（修饰键按 Ctrl、Alt、Shift、Win 排列，最后主键 code）。空组合键返回空串。
std::string Format(const Chord &chord);

// 给人看的标签，如「Ctrl + Shift + K」。未设置返回空串。
std::wstring DisplayLabel(const Chord &chord);
std::wstring DisplayLabel(std::string_view text);

// 从「快捷键」页录键控件那边拿到的 code（KeyboardEvent.code 风格）+ 修饰键掩码，拼成组合键。
// code 不认识时返回 nullopt。
std::optional<Chord> FromCode(std::string_view code, unsigned modifiers);

// vk 对应的 code 串（KeyA / Digit1 / F5 / Period / Space …），认不出来返回空串。
std::string CodeOf(unsigned vk);

// 校验结果。
struct Validation
{
    bool ok = false;       // 可以作为语音快捷键
    bool is_empty = false; // 串是空的（未设置）——本身不是错误，由调用方决定怎么提示
    std::wstring reason;   // !ok && !is_empty 时，拒绝的原因（给用户看）
};

// 一条被占用的快捷键：规范化串 + 它属于谁（用于冲突提示）。
using Reserved = std::pair<std::string, std::wstring>;

// 校验一个串能不能作为语音录音快捷键。规则：
//   - 必须是合法的组合键串（否则「无法识别」）。
//   - 至少一个修饰键加一个主键，或者单独的功能键 F1–F24。
//   - 不允许单独的字母 / 数字 / 标点；不允许空格、回车、退格、Tab、Esc 作主键（影响正常打字 / Esc 保留给取消）。
//   - 与 reserved 里任何一条规范化后相同则冲突，reason 指出占用者。
Validation Validate(std::string_view text, const std::vector<Reserved> &reserved);

} // namespace VoiceHotkeyChord
