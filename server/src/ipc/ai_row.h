#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "input_key_policy.h"

// 候选窗的「AI 行」：AI 联想的结果不进候选列表，候选的位置不会因为它晚到而变化；它单独画在候选下方，
// 用 Tab 切焦点后按数字 / 空格选，或用 Ctrl+Enter / Ctrl+数字选，鼠标点击任何时候都能选。
// 这里只放纯数据和纯判定，任务线程上的状态与上屏在 event_listener_ai_row.cpp。
namespace FanyImeIpc
{
// 一行最多放几条：数字键只有 1–9，再多的用键盘选不到。
inline constexpr int kMaxAiRowItems = 9;

// AI 行里的一条建议。
struct AiRowEntry
{
    // 显示和上屏的文字（繁体字形下已转成繁体）。
    std::string text;
    // 模型给的原文，落库与上下文按它换算。
    std::string base;
};

// 任务线程保存的 AI 行。它只属于算出它的那次组合：identity 是请求时的拼音切分，input 是结果到达时的
// 原始输入串，两者有一个和当前会话对不上就作废。
struct AiRow
{
    std::string identity;
    std::string input;
    // 模型原文，已去空去重并截到 candidate_limit 条。
    std::vector<std::string> suggestions;
    // tab 方式下焦点是否在 AI 行。
    bool focused = false;
    // 每存入一份新结果加一。界面拿它认「是不是同一行」：同一行重画不重播展开动画，
    // 按键侧拿它核对用户眼前画出来的是不是这一行。0 表示没有行。
    std::uint64_t serial = 0;

    bool empty() const
    {
        return suggestions.empty();
    }
};

// 模型的回复不可信：带控制字符（换行、制表符……）的建议不显示也不上屏。换行会让 DLL 走多行上屏，
// 制表符是 DLL 几种帧的字段分隔符。
inline bool HasControlCharacter(std::string_view text)
{
    return std::any_of(text.begin(), text.end(), [](unsigned char ch) { return ch < 0x20 || ch == 0x7F; });
}

// 从一次回复里取最多 limit 条：去掉空串、带控制字符的和互相重复的，顺序不变。
inline std::vector<std::string> LimitAiSuggestions(const std::vector<std::string> &candidates, int limit)
{
    std::vector<std::string> result;
    if (limit <= 0)
        return result;
    for (const std::string &candidate : candidates)
    {
        if (candidate.empty() || HasControlCharacter(candidate) ||
            std::find(result.begin(), result.end(), candidate) != result.end())
            continue;
        result.push_back(candidate);
        if (result.size() >= static_cast<std::size_t>(limit))
            break;
    }
    return result;
}

// 当前页上该画出来的建议：显示文字或原文与本页某个候选相同的不画（page_texts 是本页候选的显示文字与
// 底词），显示文字彼此相同的只留第一条。一条不剩时返回空，候选窗保持单行。
inline std::vector<AiRowEntry> VisibleAiRowEntries(const std::vector<AiRowEntry> &entries,
                                                   const std::vector<std::string> &page_texts)
{
    std::vector<AiRowEntry> visible;
    const auto on_page = [&page_texts](const std::string &text) {
        return std::find(page_texts.begin(), page_texts.end(), text) != page_texts.end();
    };
    for (const AiRowEntry &entry : entries)
    {
        if (entry.text.empty() || on_page(entry.text) || on_page(entry.base))
            continue;
        if (std::any_of(visible.begin(), visible.end(),
                        [&entry](const AiRowEntry &shown) { return shown.text == entry.text; }))
            continue;
        visible.push_back(entry);
    }
    return visible;
}

// 行是否仍属于当前组合。身份（拼音切分）或原始输入串有一个变了，就是另一次输入。
inline bool AiRowBelongsTo(const AiRow &row, std::string_view identity, std::string_view input)
{
    return !row.empty() && !row.identity.empty() && row.identity == identity && row.input == input;
}

// 同一份结果再次送达（缓存命中后重发）：不换行、不重播动画、不动焦点。
inline bool IsSameAiRowResult(const AiRow &row, std::string_view identity, std::string_view input,
                              const std::vector<std::string> &suggestions)
{
    return AiRowBelongsTo(row, identity, input) && row.suggestions == suggestions;
}

// 用户选中的 AI 建议要不要学成用户词（键是这次输入的拼音切分）。沿用旧的 AI 候选上屏规则——选了就学，
// 下次不必再等模型——但只学「一个音节对一个汉字」的建议：text 全是汉字，字数等于 syllables。
// 英文、带标点或数字的句子、字数对不上的建议照样上屏，只是不进用户词库；用户词库的校验本来也会拒收，
// 这里先挡一道，不让它们去排一次注定失败的写入。
inline bool ShouldLearnAiRowCommit(std::string_view text, std::size_t syllables)
{
    if (syllables == 0)
        return false;
    std::size_t characters = 0;
    for (std::size_t i = 0; i < text.size();)
    {
        const unsigned char lead = static_cast<unsigned char>(text[i]);
        const std::size_t length = lead < 0x80 ? 1 : (lead >> 5) == 0x6 ? 2 : (lead >> 4) == 0xE ? 3 : 4;
        if (lead < 0x80 || (lead & 0xC0) == 0x80 || i + length > text.size())
            return false;
        std::uint32_t code_point = lead & (0xFFu >> (length + 1));
        for (std::size_t k = 1; k < length; ++k)
        {
            const unsigned char trail = static_cast<unsigned char>(text[i + k]);
            if ((trail & 0xC0) != 0x80)
                return false;
            code_point = (code_point << 6) | (trail & 0x3Fu);
        }
        // CJK 统一表意文字及扩展 A、兼容表意文字、扩展 B 及以后（第 2、3 平面）。
        const bool han =
            (code_point >= 0x4E00 && code_point <= 0x9FFF) || (code_point >= 0x3400 && code_point <= 0x4DBF) ||
            (code_point >= 0xF900 && code_point <= 0xFAFF) || (code_point >= 0x20000 && code_point <= 0x3FFFF);
        if (!han)
            return false;
        ++characters;
        i += length;
    }
    return characters == syllables;
}

enum class AiRowSelectMode
{
    Tab,
    Ctrl,
};

inline AiRowSelectMode AiRowSelectModeFrom(std::string_view configured)
{
    return configured == "ctrl" ? AiRowSelectMode::Ctrl : AiRowSelectMode::Tab;
}

// 行尾的提示：告诉用户这一行怎么选。
inline const char *AiRowHint(AiRowSelectMode mode)
{
    return mode == AiRowSelectMode::Ctrl ? "Ctrl+\xE6\x95\xB0\xE5\xAD\x97" : "Tab"; // Ctrl+数字
}

enum class AiRowKeyAction
{
    // 不是 AI 行的键，按原来的规则处理。
    PassThrough,
    // tab 方式：焦点在候选行与 AI 行之间切换。
    ToggleFocus,
    // 上屏 AI 行第 index 条。
    Commit,
    // tab 方式、焦点在 AI 行：数字超出了这一行的条数，什么都不选。
    OutOfRange,
    // Ctrl+Enter / Ctrl+数字被 DLL 吃掉发来了，但没有可上屏的 AI 建议：回一条既不上屏也不补标点的回复。
    IgnoreChord,
};

// 上屏这一条时该回 DLL 哪种帧。空格与数字键在 DLL 那边走选词结算，只有 Normal 会把文字写进组合并结束它；
// Ctrl+Enter / Ctrl+数字走候选键通道，那里按 CommitExactText 原样上屏。
enum class AiRowCommitReply
{
    SelectionKey,
    Chord,
};

struct AiRowKeyDecision
{
    AiRowKeyAction action = AiRowKeyAction::PassThrough;
    std::size_t index = 0;
    AiRowCommitReply reply = AiRowCommitReply::SelectionKey;
};

struct AiRowKeyContext
{
    AiRowSelectMode mode = AiRowSelectMode::Tab;
    // 当前组合有一行可画的 AI 建议（已对当前页去重），item_count 是条数。
    std::size_t item_count = 0;
    // 这一行已经画到屏幕上了。Tab 只在用户看得见 AI 行时才切焦点，否则它还是翻页键。
    bool painted = false;
    bool focused = false;
};

// keycode 已把小键盘数字归一成主键盘数字；modifiers 只看 Shift / Ctrl / Alt。
// - Ctrl+Enter / Ctrl+数字：ctrl 方式且有行时上屏（Enter 取第一条）；其余情况 IgnoreChord——DLL 只在
//   [general] candidate_translations 为 true 时才发来，发来了就在等回复，不能落进普通选词。
// - Tab（不带修饰键）：tab 方式下 AI 行看得见时切焦点；焦点已在 AI 行时总能切回来。
// - 数字、空格（不带修饰键）：tab 方式且焦点在 AI 行时选 AI 行，空格取当前项（第一条）。
// - 其余按键，以及带 Shift 的 Tab，都不归 AI 行。
inline AiRowKeyDecision DecideAiRowKey(const AiRowKeyContext &context, std::uint32_t keycode, std::uint32_t modifiers)
{
    constexpr std::uint32_t kTab = 0x09;
    constexpr std::uint32_t kReturn = 0x0D;
    constexpr std::uint32_t kSpace = 0x20;
    const bool digit = keycode >= static_cast<std::uint32_t>('1') && keycode <= static_cast<std::uint32_t>('9');
    const std::size_t digit_index = digit ? static_cast<std::size_t>(keycode - '1') : 0;
    const bool has_row = context.item_count > 0;
    AiRowKeyDecision decision;

    if (IsCandidateRowCommitChord(keycode, modifiers))
    {
        decision.action = AiRowKeyAction::IgnoreChord;
        decision.reply = AiRowCommitReply::Chord;
        if (context.mode == AiRowSelectMode::Ctrl && has_row)
        {
            const std::size_t index = keycode == kReturn ? 0 : digit_index;
            if (index < context.item_count)
            {
                decision.action = AiRowKeyAction::Commit;
                decision.index = index;
            }
        }
        return decision;
    }
    if ((modifiers & kKeyModifierMask) != 0 || context.mode != AiRowSelectMode::Tab || !has_row)
        return decision;

    if (keycode == kTab)
    {
        if (context.focused || context.painted)
            decision.action = AiRowKeyAction::ToggleFocus;
        return decision;
    }
    if (!context.focused)
        return decision;
    if (keycode == kSpace)
    {
        decision.action = AiRowKeyAction::Commit;
        decision.index = 0;
        return decision;
    }
    if (digit)
    {
        decision.action = digit_index < context.item_count ? AiRowKeyAction::Commit : AiRowKeyAction::OutOfRange;
        decision.index = digit_index;
    }
    return decision;
}

// 一行 AI 建议的身份，进候选帧签名：内容、焦点或序号变了都要重画。
inline std::string AiRowSignature(const std::vector<std::string> &texts, bool focused, std::uint64_t serial)
{
    std::string signature = std::to_string(serial);
    signature += focused ? "F" : "f";
    for (const std::string &text : texts)
    {
        signature += std::to_string(text.size());
        signature += ':';
        signature += text;
    }
    return signature;
}
} // namespace FanyImeIpc
