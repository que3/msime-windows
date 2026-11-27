// 「边说边打字」的增量打字规划（纯函数 VoiceInput::PlanLiveTyping）：追加、中途改口、缩短、代理对、
// CR/LF 的保守放弃，以及退格数永不超过已打入长度。
#include "voice-input/voice_live_typing.h"

#include "tests/includes/test_framework.h"

#include <string>

namespace
{
using VoiceInput::LiveTypingStep;
using VoiceInput::PlanLiveTyping;

// 代理对：U+1F600（😀）= D83D DE00。
const std::wstring kEmoji = L"\xD83D\xDE00";

TEST_CASE(live_typing_pure_append)
{
    const LiveTypingStep step = PlanLiveTyping(L"你好", L"你好世界");
    REQUIRE(step.safe);
    REQUIRE(step.backspaces == 0);
    REQUIRE(step.to_type == L"世界");
}

TEST_CASE(live_typing_from_empty)
{
    const LiveTypingStep step = PlanLiveTyping(L"", L"你好");
    REQUIRE(step.safe);
    REQUIRE(step.backspaces == 0);
    REQUIRE(step.to_type == L"你好");
}

TEST_CASE(live_typing_no_change)
{
    const LiveTypingStep step = PlanLiveTyping(L"你好", L"你好");
    REQUIRE(step.safe);
    REQUIRE(step.backspaces == 0);
    REQUIRE(step.to_type.empty());
}

TEST_CASE(live_typing_revision_in_the_middle)
{
    // 已打「我是中国」，模型改口成「我是中文」：公共前缀「我是中」，退 1 个打「文」。
    const LiveTypingStep step = PlanLiveTyping(L"我是中国", L"我是中文");
    REQUIRE(step.safe);
    REQUIRE(step.backspaces == 1);
    REQUIRE(step.to_type == L"文");
}

TEST_CASE(live_typing_revision_rewrites_tail)
{
    // 整理标点：已打「你好，世界」，改成「你好。世界！」：公共前缀「你好」，退 3（，世界）打「。世界！」。
    const LiveTypingStep step = PlanLiveTyping(L"你好，世界", L"你好。世界！");
    REQUIRE(step.safe);
    REQUIRE(step.backspaces == 3);
    REQUIRE(step.to_type == L"。世界！");
}

TEST_CASE(live_typing_shrink)
{
    // 识别回缩：已打「你好世界」，变成「你好」：退 2，不打。
    const LiveTypingStep step = PlanLiveTyping(L"你好世界", L"你好");
    REQUIRE(step.safe);
    REQUIRE(step.backspaces == 2);
    REQUIRE(step.to_type.empty());
}

TEST_CASE(live_typing_backspaces_never_exceed_typed)
{
    const LiveTypingStep step = PlanLiveTyping(L"abc", L"xyz");
    REQUIRE(step.safe);
    REQUIRE(step.backspaces == 3); // 整段换掉，退 3 = 已打入长度，不多退
    REQUIRE(step.to_type == L"xyz");
}

TEST_CASE(live_typing_append_after_surrogate_is_safe)
{
    // 代理对后面纯追加：不需要删，安全。
    const LiveTypingStep step = PlanLiveTyping(kEmoji, kEmoji + L"!");
    REQUIRE(step.safe);
    REQUIRE(step.backspaces == 0);
    REQUIRE(step.to_type == L"!");
}

TEST_CASE(live_typing_revision_deleting_surrogate_is_declined)
{
    // 改口要删掉的尾部含代理对（BMP 以外）：保守放弃，不退格不打字。
    const LiveTypingStep step = PlanLiveTyping(L"a" + kEmoji, L"ab");
    REQUIRE(!step.safe);
    REQUIRE(step.backspaces == 0);
    REQUIRE(step.to_type.empty());
}

TEST_CASE(live_typing_split_surrogate_pair_is_declined)
{
    // 公共前缀落在代理对中间（高位相同、低位不同）：尾部以孤立代理码元开头，放弃。
    const std::wstring typed = L"\xD83D\xDE00";   // 😀
    const std::wstring desired = L"\xD83D\xDE01"; // 😁，高位相同
    const LiveTypingStep step = PlanLiveTyping(typed, desired);
    REQUIRE(!step.safe);
}

TEST_CASE(live_typing_revision_across_newline_is_declined)
{
    // 要删的尾部含换行：一次退格删一个还是两个码元不确定，放弃。
    const LiveTypingStep step = PlanLiveTyping(L"a\r\nb", L"aX");
    REQUIRE(!step.safe);
    REQUIRE(step.backspaces == 0);
}

TEST_CASE(live_typing_append_including_newline_is_safe)
{
    // 纯追加（含换行）不需要删，安全：换行按 Unicode 注入打出去即可。
    const LiveTypingStep step = PlanLiveTyping(L"a", L"a\nb");
    REQUIRE(step.safe);
    REQUIRE(step.backspaces == 0);
    REQUIRE(step.to_type == L"\nb");
}

// ---- LiveTypist 会话状态机（配假出口，不碰真实 SendInput / 焦点）----

// 记录动作的假出口。target_current 可切换模拟中途目标变化；short_text_after 模拟注入被截断。
struct FakeSink : VoiceInput::LiveTypeSink
{
    bool target_current = true;
    std::size_t total_backspaces = 0;
    std::wstring sunk; // 把动作按「退格删尾、打字加尾」应用到这串，等于输入框最终内容
    std::size_t short_text_at = std::string::npos; // 到第几次 SendText 时只打前半截
    std::size_t send_text_calls = 0;

    bool TargetCurrent() override
    {
        return target_current;
    }
    std::size_t SendBackspaces(std::size_t count) override
    {
        total_backspaces += count;
        for (std::size_t i = 0; i < count && !sunk.empty(); ++i)
            sunk.pop_back();
        return count;
    }
    std::size_t SendText(const std::wstring &text) override
    {
        const bool truncate = send_text_calls == short_text_at;
        ++send_text_calls;
        const std::size_t n = truncate ? text.size() / 2 : text.size();
        sunk.append(text, 0, n);
        return n;
    }
};

TEST_CASE(live_typist_streams_and_revises)
{
    VoiceInput::LiveTypist typist;
    FakeSink sink;
    typist.Update(L"我是", sink);
    typist.Update(L"我是中", sink);
    typist.Update(L"我是中国", sink);
    typist.Update(L"我是中文", sink); // 改口
    REQUIRE(!typist.detached());
    REQUIRE(typist.typed() == L"我是中文");
    REQUIRE(sink.sunk == L"我是中文"); // 输入框里确实是这四个字
    REQUIRE(sink.total_backspaces == 1);
}

TEST_CASE(live_typist_target_change_mid_session_detaches)
{
    VoiceInput::LiveTypist typist;
    FakeSink sink;
    typist.Update(L"你好", sink);
    REQUIRE(sink.sunk == L"你好");
    sink.target_current = false; // 焦点切走
    typist.Update(L"你好世界", sink);
    REQUIRE(typist.detached());
    REQUIRE(sink.sunk == L"你好"); // 目标变了之后一个字都不再打
    // detach 后即使目标回来也不再打字（本次会话已停）。
    sink.target_current = true;
    typist.Update(L"你好世界再见", sink);
    REQUIRE(sink.sunk == L"你好");
}

TEST_CASE(live_typist_stop_flush_completes_tail)
{
    VoiceInput::LiveTypist typist;
    FakeSink sink;
    typist.Update(L"今天天气", sink); // 录音期间
    typist.Update(L"今天天气真", sink);
    typist.Update(L"今天天气真好", sink); // 结束时的最终文本（stop flush）
    REQUIRE(!typist.detached());
    REQUIRE(sink.sunk == L"今天天气真好");
}

TEST_CASE(live_typist_short_injection_detaches)
{
    VoiceInput::LiveTypist typist;
    FakeSink sink;
    sink.short_text_at = 0; // 第一次打字就被截断（UIPI）
    typist.Update(L"abcd", sink);
    REQUIRE(typist.detached());
    // 已打入的记为实际打进去的那半截，退格绝不会删超过它。
    REQUIRE(typist.typed() == L"ab");
    REQUIRE(sink.sunk == L"ab");
}

TEST_CASE(live_typist_never_backspaces_more_than_typed)
{
    VoiceInput::LiveTypist typist;
    FakeSink sink;
    typist.Update(L"xy", sink);
    typist.Update(L"z", sink); // 整段换：退 2（=已打入），打 z
    REQUIRE(sink.total_backspaces == 2);
    REQUIRE(sink.sunk == L"z");
    REQUIRE(typist.typed() == L"z");
}
} // namespace
