#pragma once

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

// 「边说边打字」（commit_mode = "live"）的增量打字规划：纯函数，不碰 Windows，直接单元测试。
//
// 维护「本次录音已经打进输入框的文字」。新的识别结果到来时与它比较公共前缀：只多出后缀就把后缀打进去；
// 前面有改动（模型改口、纠正词生效、标点整理）就先退格删掉不一致的尾部再打新的。退格只删本次录音自己
// 打进去的字符（backspaces 不会超过 typed 的长度）。
//
// 退格的保守规则（务必和报告一致）：假定一次 VK_BACK 删掉正好一个 UTF-16 码元（绝大多数编辑控件里 BMP
// 字符如此）。因此绝不跨越「要删的尾部里含有代理对（BMP 以外的码点）或 CR/LF」去退格——有的控件一次
// 退格会删掉整个代理对，CR/LF 又可能算一个或两个字符，次数对不上就会删错。遇到这种尾部，step.safe = 置
// false、调用方放弃这次改口（已经打进去的文字原样留着；结束时再按同样规则补一次，仍不安全就当普通文字
// 留下，和 Esc 一样）。纯追加（尾部为空、不需要删）永远是安全的。组合字符（基字符 + 组合记号）不特殊
// 处理：当前支持的本地模型不产出这类序列，若真出现则按普通码元计数。
namespace VoiceInput
{

struct LiveTypingStep
{
    std::size_t backspaces = 0; // 先发这么多次 VK_BACK
    std::wstring to_type;       // 退格后再打这段文字
    // false：这次改口要删的尾部跨越了代理对或 CR/LF，退格次数无法可靠对上，调用方应放弃本次改口。
    bool safe = true;
};

inline bool LiveTypingUnitIsSurrogate(wchar_t unit)
{
    return unit >= 0xD800 && unit <= 0xDFFF;
}

inline bool LiveTypingUnitIsHardBreak(wchar_t unit)
{
    return unit == L'\r' || unit == L'\n';
}

// 本次录音选定的上屏通道。开录时按输入目标定一次，录音期间每次动作前再核对，一次插入内不混用两条通道。
//   SendInput：本输入法不是这个框的活动输入法（没有活管道路由）。走 Unicode 注入 + VK_BACK，可退格改口。
//   Tsf：本输入法正通过活管道服务这个框（和 TSF 上屏同一个判据）。走 InsertText worker opcode 直接提交
//        普通文字——绕过 DLL 对注入 VK_PACKET 里 ASCII 字母/数字/空格的重映射（见 windows/src/Key/
//        KeyEventSinkInternal.h 的 VKeyFromVKPacketAndWchar），所以无论中英文状态都原样上屏、没有下划线。
//        这条通道没有「删 N 个字」的 opcode，退格只能靠注入 VK_BACK，而注入队列与管道→DLL 编辑会话两条
//        路径互不排序、DLL 应用 InsertText 后也没有可等的回执；所以这条通道一律不退格（见 LiveTypist 的
//        allow_backspace=false）：只打稳定文字，真要改口就 detach、剩下的交给结果卡片。
enum class LiveTypeChannel
{
    SendInput,
    Tsf,
};

// 有活管道路由（本输入法是这个框的活动输入法）就走 TSF/InsertText，否则走 SendInput。每次录音定一次。
inline LiveTypeChannel ChooseLiveChannel(bool has_live_tsf_route)
{
    return has_live_tsf_route ? LiveTypeChannel::Tsf : LiveTypeChannel::SendInput;
}

inline bool LiveTypingUnitIsAsciiAlnum(wchar_t unit)
{
    return (unit >= L'0' && unit <= L'9') || (unit >= L'A' && unit <= L'Z') || (unit >= L'a' && unit <= L'z');
}

// ASCII 的空格与标点（不含字母数字、不含控制字符）。整理（TidyTranscript）对空格/标点的取舍依赖它两边的
// 字符，纠正词的词边界判定也拿它们当分隔，所以尾部若是这类字符，后文一到就可能变。
inline bool LiveTypingUnitIsAsciiSpaceOrPunct(wchar_t unit)
{
    if (unit == L' ')
    {
        return true;
    }
    return unit >= 0x21 && unit <= 0x7E && !LiveTypingUnitIsAsciiAlnum(unit);
}

inline bool LiveTypingUnitIsHighSurrogate(wchar_t unit)
{
    return unit >= 0xD800 && unit <= 0xDBFF;
}

// ASCII 字母大小写折叠，和 VoiceCorrections::Apply 的匹配口径一致（ASCII 字母不分大小写）。
inline wchar_t LiveTypingAsciiLower(wchar_t unit)
{
    return (unit >= L'A' && unit <= L'Z') ? static_cast<wchar_t>(unit - L'A' + L'a') : unit;
}

// text 的末尾 len 个码元，是不是 candidate 的一个「真前缀」（即 candidate 开头、且比 candidate 短）。
// ASCII 字母不分大小写比较，其余按码元精确比较。
inline bool LiveTypingSuffixIsProperPrefixOf(const std::wstring &text, std::size_t len, const std::wstring &candidate)
{
    if (len == 0 || len >= candidate.size() || len > text.size())
    {
        return false;
    }
    const std::size_t start = text.size() - len;
    for (std::size_t i = 0; i < len; ++i)
    {
        if (LiveTypingAsciiLower(text[start + i]) != LiveTypingAsciiLower(candidate[i]))
        {
            return false;
        }
    }
    return true;
}

// TSF/InsertText 通道专用的「回退不稳定尾部」：返回 desired 里可以安全上屏的稳定前缀。这条通道不能退格，
// 所以只打「后文再到也不会被改写」的部分，把可能还会变的尾部留到更多文字到来、或结束时再补。
// desired 应当是「已套纠正词、已整理」的『已定稿前缀』(local_asr 的 Finalized：断句定稿、不会再改)；本函数
// 只再挡住定稿段拼接处仍可能被改写的尾部：
//   规则 B：尾部一串 ASCII 字母/数字（正在拼的英文词/数字，或会被纠正词的词边界重判的词，如 ai→AI 遇到
//           后面再来个字母就不该再当 ai）。有分隔符（空格/标点/中文/结束）跟在后面才算一个词定下来。
//   规则 A：尾部一串 ASCII 空格/标点（整理对它们的取舍依赖后一个字符）。
//   规则 C：尾部若正好是某条纠正词 from 的真前缀（如已显示「AI模」而 from=「AI模型」），from 配齐时整段会
//           被换成 to，所以先留着不打。
// corrections_from：纠正词表里所有的 from（已转成 UTF-16）。空表时只做 A/B。
inline std::wstring HoldBackUnstableTail(const std::wstring &desired, const std::vector<std::wstring> &corrections_from)
{
    std::size_t cut = desired.size();

    // 规则 A / B：看最后一个码元属于哪一类，回退同类的整串尾巴（两类互斥：尾巴要么是词、要么是空格标点）。
    if (cut > 0)
    {
        const wchar_t last = desired[cut - 1];
        if (LiveTypingUnitIsAsciiAlnum(last))
        {
            while (cut > 0 && LiveTypingUnitIsAsciiAlnum(desired[cut - 1]))
            {
                --cut;
            }
        }
        else if (LiveTypingUnitIsAsciiSpaceOrPunct(last))
        {
            while (cut > 0 && LiveTypingUnitIsAsciiSpaceOrPunct(desired[cut - 1]))
            {
                --cut;
            }
        }
    }

    // 规则 C：在剩下的前缀上，回退「正好是某条 from 真前缀」的最长尾部。只需找一次最长的。
    const std::wstring prefix = desired.substr(0, cut);
    std::size_t longest_prefix = 0;
    for (const std::wstring &from : corrections_from)
    {
        if (from.size() < 2)
        {
            continue; // 单码元的 from 没有真前缀
        }
        const std::size_t limit = (std::min)(cut, from.size() - 1);
        for (std::size_t len = limit; len > longest_prefix; --len)
        {
            if (LiveTypingSuffixIsProperPrefixOf(prefix, len, from))
            {
                longest_prefix = len;
                break;
            }
        }
    }
    cut -= longest_prefix;

    // 别把代理对切两半：稳定前缀若以高位代理码元收尾，连它一起留到下次（那半个字不能单独上屏）。
    if (cut > 0 && LiveTypingUnitIsHighSurrogate(desired[cut - 1]))
    {
        --cut;
    }
    return desired.substr(0, cut);
}

// typed：本次录音已打进输入框的文字；desired：想要输入框最终呈现的全文。
inline LiveTypingStep PlanLiveTyping(const std::wstring &typed, const std::wstring &desired)
{
    std::size_t prefix = 0;
    const std::size_t shared = (std::min)(typed.size(), desired.size());
    while (prefix < shared && typed[prefix] == desired[prefix])
    {
        ++prefix;
    }

    LiveTypingStep step;
    const std::wstring typed_tail = typed.substr(prefix);
    if (typed_tail.empty())
    {
        // 纯追加：公共前缀就是已打入的全部，只需把多出来的后缀打进去。
        step.to_type = desired.substr(prefix);
        step.safe = true;
        return step;
    }

    // 要删掉的尾部里只要有一个代理对码元或 CR/LF，退格次数就靠不住：放弃这次改口。
    for (const wchar_t unit : typed_tail)
    {
        if (LiveTypingUnitIsSurrogate(unit) || LiveTypingUnitIsHardBreak(unit))
        {
            step.safe = false;
            return step;
        }
    }

    step.backspaces = typed_tail.size();
    step.to_type = desired.substr(prefix);
    step.safe = true;
    return step;
}

// 打字/退格/目标核对的出口。真实实现走 SendInput（Unicode 字符 + VK_BACK）与 IsTargetCurrentFast；
// 测试替身记录动作、模拟目标变化与注入被截断。打字和退格走同一条有序通道，保证顺序。
struct LiveTypeSink
{
    virtual ~LiveTypeSink() = default;
    // 目标（焦点窗口/输入框）还是开录时那个吗？
    virtual bool TargetCurrent() = 0;
    // 发 count 次退格，返回成功发出的次数（少于请求 = 注入被截断，如 UIPI）。
    virtual std::size_t SendBackspaces(std::size_t count) = 0;
    // 打入 text，返回成功打入的码元数。
    virtual std::size_t SendText(const std::wstring &text) = 0;
};

// 一次「边说边打字」会话的增量打字状态机。纯逻辑：维护「已打进输入框的文字」，每来一版 desired 就按
// PlanLiveTyping 退格/打字；目标变了、改口不安全、或注入被截断就 detach（停止继续打字，已打入的留着）。
// 退格只删自己打进去的字符（typed_），绝不删别的。
class LiveTypist
{
  public:
    LiveTypist() = default;
    // allow_backspace=false：TSF/InsertText 通道。这条通道不退格，所以一旦某次改口需要退格，就直接 detach
    // （一个退格都不发），已打入的原样留着、剩余交给结果卡片。只有纯追加才会继续打。
    explicit LiveTypist(bool allow_backspace) : allow_backspace_(allow_backspace)
    {
    }

    bool detached() const
    {
        return detached_;
    }
    const std::wstring &typed() const
    {
        return typed_;
    }

    void Update(const std::wstring &desired, LiveTypeSink &sink)
    {
        if (detached_)
        {
            return;
        }
        const LiveTypingStep step = PlanLiveTyping(typed_, desired);
        if (!step.safe)
        {
            return; // 改口跨代理对/换行：保守放弃，已打入的留着
        }
        if (step.backspaces == 0 && step.to_type.empty())
        {
            return;
        }
        if (!allow_backspace_ && step.backspaces != 0)
        {
            // TSF 通道要改口（退格），但这条通道不退格：detach，已打入的留着，剩余走卡片。绝不发退格。
            detached_ = true;
            return;
        }
        if (!sink.TargetCurrent())
        {
            detached_ = true;
            return;
        }
        if (step.backspaces != 0)
        {
            const std::size_t deleted = sink.SendBackspaces(step.backspaces);
            typed_.resize(typed_.size() - (deleted <= typed_.size() ? deleted : typed_.size()));
            if (deleted != step.backspaces)
            {
                detached_ = true;
                return;
            }
        }
        if (!step.to_type.empty())
        {
            const std::size_t typed = sink.SendText(step.to_type);
            typed_.append(step.to_type, 0, typed);
            if (typed != step.to_type.size())
            {
                detached_ = true;
            }
        }
    }

  private:
    std::wstring typed_;
    bool detached_ = false;
    bool allow_backspace_ = true;
};

} // namespace VoiceInput
