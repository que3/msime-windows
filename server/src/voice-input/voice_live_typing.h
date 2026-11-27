#pragma once

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

// 「边说边打字」（commit_mode = "live"）的增量打字规划：纯函数，不碰 Windows，直接单元测试。
//
// 维护「本次录音已经打进当前输入框的文字」。新的识别结果到来时与它比较公共前缀：只多出后缀就把后缀打
// 进去；前面有改动（模型改口、纠正词生效、标点整理）就先退格删掉不一致的尾部再打新的。退格只删本次录音
// 自己打进当前输入框的字符（backspaces 不会超过 typed 的长度）。文字跟着光标走：录音中光标换到别的输入框，
// 之后说的字就打进新框（见文件后半的 LiveTypist）。
//
// 退格的保守规则（务必和报告一致）：假定一次 VK_BACK 删掉正好一个 UTF-16 码元（绝大多数编辑控件里 BMP
// 字符如此）。因此绝不跨越「要删的尾部里含有代理对（BMP 以外的码点）或 CR/LF」去退格——有的控件一次
// 退格会删掉整个代理对，CR/LF 又可能算一个或两个字符，次数对不上就会删错。遇到这种尾部，step.safe = 置
// false、调用方放弃这次改口（已经打进去的文字原样留着，新字接着往后打，见 LiveTypist）。纯追加（尾部
// 为空、不需要删）永远是安全的。组合字符（基字符 + 组合记号）不特殊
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

// 当前绑定的输入框用哪条上屏通道。每绑定一个输入框（开录时、以及录音中光标换到别的框时）定一次，
// 每次动作前再核对，一次插入内不混用两条通道。
//   SendInput：本输入法不是这个框的活动输入法（没有活管道路由）。走 Unicode 注入 + VK_BACK，可退格改口。
//   Tsf：本输入法正通过活管道服务这个框（和 TSF 上屏同一个判据）。走 InsertText worker opcode 直接提交
//        普通文字——绕过 DLL 对注入 VK_PACKET 里 ASCII 字母/数字/空格的重映射（见 windows/src/Key/
//        KeyEventSinkInternal.h 的 VKeyFromVKPacketAndWchar），所以无论中英文状态都原样上屏、没有下划线。
//        这条通道没有「删 N 个字」的 opcode，退格只能靠注入 VK_BACK，而注入队列与管道→DLL 编辑会话两条
//        路径互不排序、DLL 应用 InsertText 后也没有可等的回执；所以这条通道一律不退格（见 LiveTypist 的
//        allow_backspace=false）：只打稳定文字，真遇到要改口就把已打入的原样留下、新字接着往后打。
enum class LiveTypeChannel
{
    SendInput,
    Tsf,
};

// 有活管道路由（本输入法是这个框的活动输入法）就走 TSF/InsertText，否则走 SendInput。每绑定一个输入框定一次。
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

// 打字/退格/目标核对的出口。真实实现走 SendInput（Unicode 字符 + VK_BACK）与 IsTargetCurrentFast，或
// TSF 的 InsertText；测试替身记录动作、模拟目标变化与注入被截断。打字和退格走同一条有序通道，保证顺序。
struct LiveTypeSink
{
    virtual ~LiveTypeSink() = default;
    // 绑定的目标（焦点窗口/输入框）此刻还是当前焦点吗？
    virtual bool TargetCurrent() = 0;
    // 发 count 次退格，返回成功发出的次数（少于请求 = 注入被截断，如 UIPI）。
    virtual std::size_t SendBackspaces(std::size_t count) = 0;
    // 打入 text，返回成功打入的码元数。
    virtual std::size_t SendText(const std::wstring &text) = 0;
};

// LiveTypist::Update 的结果，调用方据此决定要不要解绑、重新取目标。
enum class LiveTypeOutcome
{
    Idle,       // 没有要打的（或只是文字变短而这条通道删不了，先放着）
    Typed,      // 往当前目标打了字 / 退了格
    Unbound,    // 当前没有绑定目标：文字先攒着，等光标进到一个输入框再打
    TargetLost, // 绑定的目标已经不是当前焦点：一个字都没动，调用方应 Unbind 并重新取目标
    Blocked, // 注入被截断（如 UIPI 拦下）：已打入的按实际计数，调用方应 Unbind 并避开这个目标
};

// 一次「边说边打字」会话的增量打字状态机，**跟着光标走**。纯逻辑，不碰 Windows。
//
// desired 是本次录音到目前为止的全部识别文本（TSF 通道传的是回退掉不稳定尾部后的稳定前缀）。状态机把它
// 看成一条时间线，按位置分三段：
//   [0, sealed_)                 已经打进「之前的」输入框（或因改不了口而原样留下）的部分，封存，不再动；
//   [sealed_, sealed_ + typed_)  打进「当前绑定的」输入框的部分，只有这一段可以退格改口；
//   其后                          还没打出去的部分。
// 光标换到另一个输入框时调用方 Bind 一次：当前这段并入封存，新框从「还没打出去的部分」接着打——每个字只
// 出现在说出它时光标所在的那个框里，离开的框不再收到任何字，回到原来的框也只接着打新说的。光标不在任何
// 可输入的框里时（Unbind 之后）什么都不打，文字攒着，等下一次 Bind 再补到那个框里；到结束还没送出去的
// 部分由 Undelivered 交给结果卡片。
//
// 封存按「位置」对齐：之后若识别文本在已封存的部分改了口而且改变了长度（少见：纠正词或标点整理正好跨在
// 换框的接缝上），接缝处可能多出或少掉一两个字；这比整段停止打字好。
// 退格只删打进当前目标的字符（typed_），绝不删别的框里的，也绝不超过 typed_ 的长度。
class LiveTypist
{
  public:
    LiveTypist() = default;

    // 绑定到（新的）当前目标。allow_backspace=false 是 TSF/InsertText 通道：这条通道不退格，只追加。
    void Bind(bool allow_backspace)
    {
        Seal();
        bound_ = true;
        allow_backspace_ = allow_backspace;
    }
    // 目标没了（光标不在可输入的框里，或注入被拦）：已打入的并入封存，之后的文字先攒着。
    void Unbind()
    {
        Seal();
        bound_ = false;
    }
    bool bound() const
    {
        return bound_;
    }
    // 打进当前目标的文字。
    const std::wstring &typed() const
    {
        return typed_;
    }
    // 已封存的码元数。
    std::size_t sealed() const
    {
        return sealed_;
    }
    // 上一次 Update 是否放弃了一次改口（改不了口，把已打入的原样封存后接着往后打）。读一次清一次，给诊断日志用。
    bool TakeRevisionDropped()
    {
        const bool dropped = revision_dropped_;
        revision_dropped_ = false;
        return dropped;
    }

    LiveTypeOutcome Update(const std::wstring &desired, LiveTypeSink &sink)
    {
        if (!bound_)
        {
            return LiveTypeOutcome::Unbound;
        }
        std::wstring rest = Rest(desired, sealed_);
        LiveTypingStep step = PlanLiveTyping(typed_, rest);
        if (!step.safe || (step.backspaces != 0 && !allow_backspace_))
        {
            // 改不了口：TSF 通道不退格；或要删的尾部跨了代理对/换行，退格次数对不上。
            if (rest.size() <= typed_.size() && typed_.compare(0, rest.size(), rest) == 0)
            {
                return LiveTypeOutcome::Idle; // 只是文字变短了：删不了就先放着，等它再长回来
            }
            // 后面有新字却改不了前面：已打进去的原样留下并封存，新字接着往后打。绝不发退格。
            Seal();
            revision_dropped_ = true;
            rest = Rest(desired, sealed_);
            step = PlanLiveTyping(typed_, rest);
        }
        if (step.backspaces == 0 && step.to_type.empty())
        {
            return LiveTypeOutcome::Idle;
        }
        if (!sink.TargetCurrent())
        {
            return LiveTypeOutcome::TargetLost;
        }
        if (step.backspaces != 0)
        {
            const std::size_t deleted = sink.SendBackspaces(step.backspaces);
            typed_.resize(typed_.size() - (deleted <= typed_.size() ? deleted : typed_.size()));
            if (deleted != step.backspaces)
            {
                return LiveTypeOutcome::Blocked;
            }
        }
        if (!step.to_type.empty())
        {
            const std::size_t typed = sink.SendText(step.to_type);
            typed_.append(step.to_type, 0, typed);
            if (typed != step.to_type.size())
            {
                return LiveTypeOutcome::Blocked;
            }
        }
        return LiveTypeOutcome::Typed;
    }

    // desired 里还没送进任何输入框的部分（结束时交给结果卡片）。
    std::wstring Undelivered(const std::wstring &desired) const
    {
        return Rest(desired, sealed_ + typed_.size());
    }

  private:
    void Seal()
    {
        sealed_ += typed_.size();
        typed_.clear();
    }
    // desired 从第 from 个码元起的部分；不从代理对的后半个码元起头。
    static std::wstring Rest(const std::wstring &desired, std::size_t from)
    {
        if (from >= desired.size())
        {
            return {};
        }
        if (from > 0 && LiveTypingUnitIsSurrogate(desired[from]) && !LiveTypingUnitIsHighSurrogate(desired[from]) &&
            LiveTypingUnitIsHighSurrogate(desired[from - 1]))
        {
            ++from;
        }
        return desired.substr(from);
    }

    std::size_t sealed_ = 0;
    std::wstring typed_;
    bool bound_ = false;
    bool allow_backspace_ = true;
    bool revision_dropped_ = false;
};

} // namespace VoiceInput
