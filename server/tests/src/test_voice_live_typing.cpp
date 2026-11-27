// 「边说边打字」的增量打字规划（纯函数 VoiceInput::PlanLiveTyping）：追加、中途改口、缩短、代理对、
// CR/LF 的保守放弃，以及退格数永不超过已打入长度。再加 TSF/InsertText 通道专用的通道选择、回退不稳定
// 尾部（HoldBackUnstableTail）与「不退格」状态机（LiveTypist(false)）。
#include "voice-input/voice_live_typing.h"

#include "tests/includes/test_framework.h"

#include <string>
#include <vector>

namespace
{
using VoiceInput::HoldBackUnstableTail;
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

// ---- 通道选择 ----

TEST_CASE(live_channel_follows_route)
{
    // 有活管道路由就走 TSF/InsertText，否则走 SendInput。
    REQUIRE(VoiceInput::ChooseLiveChannel(true) == VoiceInput::LiveTypeChannel::Tsf);
    REQUIRE(VoiceInput::ChooseLiveChannel(false) == VoiceInput::LiveTypeChannel::SendInput);
}

// ---- 回退不稳定尾部 HoldBackUnstableTail（TSF 通道专用）----

TEST_CASE(holdback_pure_chinese_is_fully_stable)
{
    // 纯中文定稿：一个字都不用留，全打。
    REQUIRE(HoldBackUnstableTail(L"你好世界", {}) == L"你好世界");
    REQUIRE(HoldBackUnstableTail(L"", {}).empty());
}

TEST_CASE(holdback_rule_b_trailing_word_held)
{
    // 规则 B 正例：尾部正在拼的英文词/数字留住。
    REQUIRE(HoldBackUnstableTail(L"我用github", {}) == L"我用");
    REQUIRE(HoldBackUnstableTail(L"价格是100", {}) == L"价格是");
    REQUIRE(HoldBackUnstableTail(L"hello", {}).empty());
}

TEST_CASE(holdback_rule_b_delimited_word_is_stable)
{
    // 规则 B 反例：英文词/数字后面已经跟了分隔符（中文），这个词定了，全打。
    REQUIRE(HoldBackUnstableTail(L"我用github搜", {}) == L"我用github搜");
    REQUIRE(HoldBackUnstableTail(L"价格是100元", {}) == L"价格是100元");
    REQUIRE(HoldBackUnstableTail(L"hello 世界", {}) == L"hello 世界");
}

TEST_CASE(holdback_rule_a_trailing_ascii_punct_held)
{
    // 规则 A 正例：尾部 ASCII 空格/标点留住（整理对它们的取舍依赖后一个字符）。
    REQUIRE(HoldBackUnstableTail(L"hello,", {}) == L"hello");
    REQUIRE(HoldBackUnstableTail(L"ok. ", {}) == L"ok");
}

TEST_CASE(holdback_rule_a_fullwidth_punct_is_stable)
{
    // 规则 A 反例：中文后的全角标点是整理按前一个字符当场定的，稳定，不留。
    REQUIRE(HoldBackUnstableTail(L"你好，", {}) == L"你好，");
    REQUIRE(HoldBackUnstableTail(L"hello, 世", {}) == L"hello, 世");
}

TEST_CASE(holdback_rule_c_correction_prefix_held)
{
    // 规则 C 正例：尾部正好是某条纠正词 from 的真前缀，留住等 from 配齐。
    const std::vector<std::wstring> froms = {L"水杉输入法", L"AI模型"};
    REQUIRE(HoldBackUnstableTail(L"我用水杉输", froms) == L"我用");
    REQUIRE(HoldBackUnstableTail(L"这是AI模", froms) == L"这是");
}

TEST_CASE(holdback_rule_c_complete_from_not_held)
{
    // 规则 C 反例：from 已配齐（会被 Apply 换成 to，不再是真前缀），不留。单字的 from 没有真前缀。
    const std::vector<std::wstring> froms = {L"水杉输入法", L"好"};
    REQUIRE(HoldBackUnstableTail(L"我用水杉输入法了", froms) == L"我用水杉输入法了");
    REQUIRE(HoldBackUnstableTail(L"你好", froms) == L"你好");
}

TEST_CASE(holdback_lone_high_surrogate_held)
{
    // 稳定前缀不以半个代理对收尾：孤立高位代理码元留到下次。
    const std::wstring typed = L"a\xD83D"; // 'a' + 高位代理
    REQUIRE(HoldBackUnstableTail(typed, {}) == L"a");
}

// ---- LiveTypist(false)：TSF/InsertText 通道，不退格 ----

TEST_CASE(tsf_typist_streams_without_backspacing)
{
    // 配合 HoldBack 模拟 TSF 通道：定稿前缀每批来，录音期间留不稳定尾部，结束补全文；全程零退格、不重复。
    VoiceInput::LiveTypist typist(/*allow_backspace=*/false);
    FakeSink sink;
    const std::vector<std::wstring> froms;
    const auto push = [&](const std::wstring &finalized, bool final) {
        typist.Update(final ? finalized : HoldBackUnstableTail(finalized, froms), sink);
    };
    push(L"我用github", false); // "github" 正在拼，留住
    REQUIRE(sink.sunk == L"我用");
    push(L"我用github搜", false); // 后面来了中文，"github" 定了，补上
    REQUIRE(sink.sunk == L"我用github搜");
    push(L"我用github搜索", true); // 结束补齐
    REQUIRE(sink.sunk == L"我用github搜索");
    REQUIRE(!typist.detached());
    REQUIRE(sink.total_backspaces == 0); // TSF 通道从不退格
}

TEST_CASE(tsf_typist_completes_correction_without_backspacing)
{
    // 纠正词 from 正在配齐：留住真前缀，等 Apply 换好后原样追加，不退格。
    VoiceInput::LiveTypist typist(/*allow_backspace=*/false);
    FakeSink sink;
    const std::vector<std::wstring> froms = {L"AI模型"};
    typist.Update(HoldBackUnstableTail(L"用AI模", froms), sink); // → "用"
    REQUIRE(sink.sunk == L"用");
    // Apply 把定稿 "用AI模型" 换成 "用AI Model"；结束补齐打全文。
    typist.Update(L"用AI Model", sink);
    REQUIRE(sink.sunk == L"用AI Model");
    REQUIRE(sink.total_backspaces == 0);
    REQUIRE(!typist.detached());
}

TEST_CASE(tsf_typist_revision_detaches_without_backspacing)
{
    // TSF 通道真遇到要改口（退格）：一个退格都不发，直接 detach，已打入的留着，剩余交给卡片。
    VoiceInput::LiveTypist typist(/*allow_backspace=*/false);
    FakeSink sink;
    typist.Update(L"我是中国", sink);
    REQUIRE(sink.sunk == L"我是中国");
    typist.Update(L"我是中文", sink); // 需要退格
    REQUIRE(typist.detached());
    REQUIRE(sink.total_backspaces == 0);
    REQUIRE(sink.sunk == L"我是中国"); // 原样留着，不删
}

TEST_CASE(tsf_typist_route_lost_mid_session_detaches)
{
    // TSF 通道中途路由丢失（TargetCurrent 变 false）：安全 detach，不退格，已打入的留着。
    VoiceInput::LiveTypist typist(/*allow_backspace=*/false);
    FakeSink sink;
    typist.Update(L"你好", sink);
    REQUIRE(sink.sunk == L"你好");
    sink.target_current = false;
    typist.Update(L"你好世界", sink);
    REQUIRE(typist.detached());
    REQUIRE(sink.sunk == L"你好");
    REQUIRE(sink.total_backspaces == 0);
}

TEST_CASE(tsf_typist_stop_flush_no_duplicate)
{
    // 结束补齐只追加 delta，不重复已打入的部分。
    VoiceInput::LiveTypist typist(/*allow_backspace=*/false);
    FakeSink sink;
    const std::vector<std::wstring> froms;
    typist.Update(HoldBackUnstableTail(L"今天天气", froms), sink); // 纯中文 → "今天天气"
    REQUIRE(sink.sunk == L"今天天气");
    typist.Update(L"今天天气真好", sink); // 结束补齐
    REQUIRE(sink.sunk == L"今天天气真好");
    REQUIRE(sink.send_text_calls == 2); // 两次各追加一段，没有重打
    REQUIRE(sink.total_backspaces == 0);
}
} // namespace
