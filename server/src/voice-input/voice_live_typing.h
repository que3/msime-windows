#pragma once

#include <algorithm>
#include <cstddef>
#include <string>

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
};

} // namespace VoiceInput
