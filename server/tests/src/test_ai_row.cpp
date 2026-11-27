#include "tests/includes/test_framework.h"

#include "ai/ai_assistant_settings.h"
#include "ipc/ai_row.h"

#include <string>
#include <vector>

using namespace FanyImeIpc;

namespace
{
constexpr std::uint32_t kTab = 0x09;
constexpr std::uint32_t kReturn = 0x0D;
constexpr std::uint32_t kSpace = 0x20;
constexpr std::uint32_t kShift = 0b001;
constexpr std::uint32_t kCtrl = 0b010;
constexpr std::uint32_t kAlt = 0b100;

AiRowKeyContext Context(AiRowSelectMode mode, std::size_t items, bool painted, bool focused)
{
    AiRowKeyContext context;
    context.mode = mode;
    context.item_count = items;
    context.painted = painted;
    context.focused = focused;
    return context;
}

std::vector<std::string> Texts(const std::vector<AiRowEntry> &entries)
{
    std::vector<std::string> texts;
    for (const AiRowEntry &entry : entries)
        texts.push_back(entry.text);
    return texts;
}
} // namespace

// 一次回复里取前 limit 条：空串、带控制字符的、互相重复的都不算数，顺序不变。
TEST_CASE(ai_row_suggestions_are_limited_deduplicated_and_sanitized)
{
    const std::vector<std::string> reply = {"你好", "", "你好", "拟好", "多行\n文本", "带\t制表", "您好", "泥好"};
    REQUIRE(LimitAiSuggestions(reply, 3) == (std::vector<std::string>{"你好", "拟好", "您好"}));
    REQUIRE(LimitAiSuggestions(reply, 10) == (std::vector<std::string>{"你好", "拟好", "您好", "泥好"}));
    REQUIRE(LimitAiSuggestions(reply, 1) == (std::vector<std::string>{"你好"}));
    REQUIRE(LimitAiSuggestions(reply, 0).empty());
    REQUIRE(LimitAiSuggestions(reply, -1).empty());
    REQUIRE(LimitAiSuggestions({}, 3).empty());
    REQUIRE(LimitAiSuggestions({"", "\n"}, 3).empty());
}

// 当前页上已经有的词不在 AI 行里再出现一遍：显示文字或模型原文命中本页候选的显示文字 / 底词都算重复。
TEST_CASE(ai_row_hides_suggestions_already_on_the_current_page)
{
    const std::vector<AiRowEntry> entries = {{"你好", "你好"}, {"拟好", "拟好"}, {"您好", "您好"}};
    REQUIRE(Texts(VisibleAiRowEntries(entries, {"你好", "尼", "你"})) == (std::vector<std::string>{"拟好", "您好"}));
    REQUIRE(Texts(VisibleAiRowEntries(entries, {})) == (std::vector<std::string>{"你好", "拟好", "您好"}));
    // 一条不剩：返回空，候选窗保持单行。
    REQUIRE(VisibleAiRowEntries(entries, {"您好", "拟好", "你好"}).empty());
    REQUIRE(VisibleAiRowEntries({}, {"你好"}).empty());

    // 繁体字形：候选页上显示「髮型」（底词「发型」）。模型给简体原文或繁体原文，都和它重复。
    const std::vector<std::string> traditional_page = {"发型", "髮型"};
    REQUIRE(VisibleAiRowEntries({{"髮型", "发型"}}, traditional_page).empty());
    REQUIRE(VisibleAiRowEntries({{"髮型", "髮型"}}, traditional_page).empty());
    // 转换后显示成同一种写法的两条建议只留第一条。
    REQUIRE(Texts(VisibleAiRowEntries({{"發現", "发现"}, {"發現", "發現"}, {"發線", "发线"}}, {})) ==
            (std::vector<std::string>{"發現", "發線"}));
    // 显示文字为空的建议不画。
    REQUIRE(Texts(VisibleAiRowEntries({{"", "x"}, {"好", "好"}}, {})) == (std::vector<std::string>{"好"}));
}

// 行只属于算出它的那次组合：拼音切分或原始输入串有一个变了就作废；空行不属于任何组合。
TEST_CASE(ai_row_goes_stale_when_the_composition_changes)
{
    AiRow row;
    row.identity = "ni'hao";
    row.input = "nihao";
    row.suggestions = {"你好", "拟好"};
    row.serial = 7;
    REQUIRE(AiRowBelongsTo(row, "ni'hao", "nihao"));
    REQUIRE(!AiRowBelongsTo(row, "ni'hao'a", "nihaoa")); // 多打了一个字母
    REQUIRE(!AiRowBelongsTo(row, "ni'ha", "niha"));      // 退格
    REQUIRE(!AiRowBelongsTo(row, "ni'hao", "niHao"));    // 同样的切分，原始串不同
    REQUIRE(!AiRowBelongsTo(row, "nih'ao", "nihao"));    // 同样的原始串，切分不同
    REQUIRE(!AiRowBelongsTo(row, "", ""));

    // 同一份结果再次送达（缓存命中重发）要认得出来；换了内容、换了输入都不是同一份。
    REQUIRE(IsSameAiRowResult(row, "ni'hao", "nihao", {"你好", "拟好"}));
    REQUIRE(!IsSameAiRowResult(row, "ni'hao", "nihao", {"你好"}));
    REQUIRE(!IsSameAiRowResult(row, "ni'hao", "nihao", {"拟好", "你好"}));
    REQUIRE(!IsSameAiRowResult(row, "ni'hao'a", "nihaoa", {"你好", "拟好"}));

    const AiRow empty;
    REQUIRE(empty.empty());
    REQUIRE(!AiRowBelongsTo(empty, "", ""));
    REQUIRE(!AiRowBelongsTo(empty, "ni'hao", "nihao"));
    // 没有身份的行（不该出现）不能匹配上「没有输入」。
    AiRow anonymous;
    anonymous.suggestions = {"你好"};
    REQUIRE(!AiRowBelongsTo(anonymous, "", ""));
}

TEST_CASE(ai_row_select_mode_and_hint_follow_the_setting)
{
    REQUIRE(AiRowSelectModeFrom("tab") == AiRowSelectMode::Tab);
    REQUIRE(AiRowSelectModeFrom("ctrl") == AiRowSelectMode::Ctrl);
    // 认不出的值按默认的 tab 处理，与配置层的归一一致。
    REQUIRE(AiRowSelectModeFrom("") == AiRowSelectMode::Tab);
    REQUIRE(AiRowSelectModeFrom("CTRL") == AiRowSelectMode::Tab);
    REQUIRE_EQ(AiAssistant::NormalizeRowSelectMode("CTRL"), std::string("tab"));
    REQUIRE_EQ(AiAssistant::NormalizeRowSelectMode("ctrl"), std::string("ctrl"));
    REQUIRE(AiAssistant::IsValidRowSelectMode("tab"));
    REQUIRE(!AiAssistant::IsValidRowSelectMode("mouse"));
    REQUIRE_EQ(std::string(AiRowHint(AiRowSelectMode::Tab)), std::string("Tab"));
    REQUIRE_EQ(std::string(AiRowHint(AiRowSelectMode::Ctrl)), std::string("Ctrl+数字"));
}

// tab 方式：Tab 只在 AI 行看得见时切焦点，否则它还是翻页键。
TEST_CASE(ai_row_tab_toggles_focus_only_while_the_row_is_visible)
{
    // 行已经画出来了：Tab 切过去。
    REQUIRE(DecideAiRowKey(Context(AiRowSelectMode::Tab, 3, true, false), kTab, 0).action ==
            AiRowKeyAction::ToggleFocus);
    // 焦点在 AI 行：Tab 切回来。
    REQUIRE(DecideAiRowKey(Context(AiRowSelectMode::Tab, 3, true, true), kTab, 0).action ==
            AiRowKeyAction::ToggleFocus);
    // 没有行：Tab 不归 AI 行，继续翻页。
    REQUIRE(DecideAiRowKey(Context(AiRowSelectMode::Tab, 0, false, false), kTab, 0).action ==
            AiRowKeyAction::PassThrough);
    // 结果刚到、还没画到屏幕上：用户按 Tab 时看到的是单行候选，那一下是翻页。
    REQUIRE(DecideAiRowKey(Context(AiRowSelectMode::Tab, 3, false, false), kTab, 0).action ==
            AiRowKeyAction::PassThrough);
    // Shift+Tab 始终是原来的上一页；Ctrl / Alt 组合不是输入法的键。
    for (const bool focused : {false, true})
    {
        REQUIRE(DecideAiRowKey(Context(AiRowSelectMode::Tab, 3, true, focused), kTab, kShift).action ==
                AiRowKeyAction::PassThrough);
        REQUIRE(DecideAiRowKey(Context(AiRowSelectMode::Tab, 3, true, focused), kTab, kCtrl).action ==
                AiRowKeyAction::PassThrough);
        REQUIRE(DecideAiRowKey(Context(AiRowSelectMode::Tab, 3, true, focused), kTab, kAlt).action ==
                AiRowKeyAction::PassThrough);
    }
    // ctrl 方式下 Tab 不切焦点。
    REQUIRE(DecideAiRowKey(Context(AiRowSelectMode::Ctrl, 3, true, false), kTab, 0).action ==
            AiRowKeyAction::PassThrough);
}

// tab 方式：数字和空格选哪一行，只看焦点在哪。
TEST_CASE(ai_row_digits_and_space_follow_the_focused_row)
{
    const AiRowKeyContext candidates = Context(AiRowSelectMode::Tab, 3, true, false);
    const AiRowKeyContext focused = Context(AiRowSelectMode::Tab, 3, true, true);

    // 焦点在候选行：数字、空格照常选候选，AI 行在不在都一样。
    for (std::uint32_t key = '1'; key <= '9'; ++key)
        REQUIRE(DecideAiRowKey(candidates, key, 0).action == AiRowKeyAction::PassThrough);
    REQUIRE(DecideAiRowKey(candidates, kSpace, 0).action == AiRowKeyAction::PassThrough);

    // 焦点在 AI 行：数字选第 N 条，空格选当前项（第一条），回的是选词结算那种帧。
    for (std::uint32_t key = '1'; key <= '3'; ++key)
    {
        const AiRowKeyDecision decision = DecideAiRowKey(focused, key, 0);
        REQUIRE(decision.action == AiRowKeyAction::Commit);
        REQUIRE_EQ(decision.index, static_cast<std::size_t>(key - '1'));
        REQUIRE(decision.reply == AiRowCommitReply::SelectionKey);
    }
    const AiRowKeyDecision space = DecideAiRowKey(focused, kSpace, 0);
    REQUIRE(space.action == AiRowKeyAction::Commit);
    REQUIRE_EQ(space.index, std::size_t{0});
    REQUIRE(space.reply == AiRowCommitReply::SelectionKey);
    // 数字超出这一行的条数：什么都不选，更不能落到候选行去选第 N 个候选。
    for (std::uint32_t key = '4'; key <= '9'; ++key)
        REQUIRE(DecideAiRowKey(focused, key, 0).action == AiRowKeyAction::OutOfRange);
    // Shift+数字、Shift+空格不归 AI 行（Shift+数字在不少模式里是别的键）。
    REQUIRE(DecideAiRowKey(focused, '1', kShift).action == AiRowKeyAction::PassThrough);
    REQUIRE(DecideAiRowKey(focused, kSpace, kShift).action == AiRowKeyAction::PassThrough);
    // 其余按键一律照旧：字母、退格、回车、Esc、翻页键、方向键。
    for (const std::uint32_t key :
         {std::uint32_t{'A'}, std::uint32_t{0x08}, kReturn, std::uint32_t{0x1B}, std::uint32_t{0x21},
          std::uint32_t{0x22}, std::uint32_t{0x25}, std::uint32_t{0x28}, std::uint32_t{0xBD}, std::uint32_t{0xBC}})
    {
        REQUIRE(DecideAiRowKey(focused, key, 0).action == AiRowKeyAction::PassThrough);
        REQUIRE(DecideAiRowKey(candidates, key, 0).action == AiRowKeyAction::PassThrough);
    }
    // ctrl 方式没有「焦点在 AI 行」这回事：不带 Ctrl 的数字、空格永远选候选。
    const AiRowKeyContext ctrl_mode = Context(AiRowSelectMode::Ctrl, 3, true, true);
    REQUIRE(DecideAiRowKey(ctrl_mode, '1', 0).action == AiRowKeyAction::PassThrough);
    REQUIRE(DecideAiRowKey(ctrl_mode, kSpace, 0).action == AiRowKeyAction::PassThrough);
}

// ctrl 方式：Ctrl+Enter 上屏第一条，Ctrl+数字上屏第 N 条，回的是候选键通道的原样上屏帧。
TEST_CASE(ai_row_ctrl_chords_commit_in_ctrl_mode)
{
    const AiRowKeyContext row = Context(AiRowSelectMode::Ctrl, 3, false, false);
    const AiRowKeyDecision enter = DecideAiRowKey(row, kReturn, kCtrl);
    REQUIRE(enter.action == AiRowKeyAction::Commit);
    REQUIRE_EQ(enter.index, std::size_t{0});
    REQUIRE(enter.reply == AiRowCommitReply::Chord);
    for (std::uint32_t key = '1'; key <= '3'; ++key)
    {
        const AiRowKeyDecision decision = DecideAiRowKey(row, key, kCtrl);
        REQUIRE(decision.action == AiRowKeyAction::Commit);
        REQUIRE_EQ(decision.index, static_cast<std::size_t>(key - '1'));
        REQUIRE(decision.reply == AiRowCommitReply::Chord);
    }
    // 超出条数的 Ctrl+数字：DLL 已经吃掉了这颗键，回一条什么都不做的帧。
    REQUIRE(DecideAiRowKey(row, '4', kCtrl).action == AiRowKeyAction::IgnoreChord);
    REQUIRE(DecideAiRowKey(row, '9', kCtrl).action == AiRowKeyAction::IgnoreChord);
    // 带 Shift / Alt 的不是这组 chord。
    REQUIRE(DecideAiRowKey(row, kReturn, kCtrl | kShift).action == AiRowKeyAction::PassThrough);
    REQUIRE(DecideAiRowKey(row, '1', kCtrl | kAlt).action == AiRowKeyAction::PassThrough);
    // UI-less 标志位在修饰键掩码之外，不影响判定。
    REQUIRE(DecideAiRowKey(row, kReturn, kCtrl | kModifierUiLess).action == AiRowKeyAction::Commit);
}

// 没有 AI 行时，被 DLL 吃掉发来的 chord 也必须有一条不上屏的回复，不能落进普通选词（Ctrl+1 会上屏第一个候选）。
// tab 方式下 DLL 本来不发这两组键（内部开关是 false）；配置缓存没刷新的那一瞬发来了，同样不上屏。
TEST_CASE(ai_row_chords_never_fall_through_to_candidate_selection)
{
    for (const AiRowSelectMode mode : {AiRowSelectMode::Tab, AiRowSelectMode::Ctrl})
    {
        for (const bool focused : {false, true})
        {
            const AiRowKeyContext no_row = Context(mode, 0, false, focused);
            REQUIRE(DecideAiRowKey(no_row, kReturn, kCtrl).action == AiRowKeyAction::IgnoreChord);
            for (std::uint32_t key = '1'; key <= '9'; ++key)
                REQUIRE(DecideAiRowKey(no_row, key, kCtrl).action == AiRowKeyAction::IgnoreChord);
        }
    }
    // tab 方式、有行：chord 不上屏 AI 建议（这两组键在 tab 方式下不归输入法），也不选候选。
    const AiRowKeyContext tab_row = Context(AiRowSelectMode::Tab, 3, true, true);
    REQUIRE(DecideAiRowKey(tab_row, kReturn, kCtrl).action == AiRowKeyAction::IgnoreChord);
    REQUIRE(DecideAiRowKey(tab_row, '2', kCtrl).action == AiRowKeyAction::IgnoreChord);
}

// 没有 AI 行时，Tab、数字、空格全部照旧。
TEST_CASE(ai_row_keys_fall_through_when_there_is_no_row)
{
    for (const AiRowSelectMode mode : {AiRowSelectMode::Tab, AiRowSelectMode::Ctrl})
    {
        const AiRowKeyContext no_row = Context(mode, 0, false, false);
        REQUIRE(DecideAiRowKey(no_row, kTab, 0).action == AiRowKeyAction::PassThrough);
        REQUIRE(DecideAiRowKey(no_row, kTab, kShift).action == AiRowKeyAction::PassThrough);
        REQUIRE(DecideAiRowKey(no_row, kSpace, 0).action == AiRowKeyAction::PassThrough);
        REQUIRE(DecideAiRowKey(no_row, kReturn, 0).action == AiRowKeyAction::PassThrough);
        for (std::uint32_t key = '1'; key <= '9'; ++key)
            REQUIRE(DecideAiRowKey(no_row, key, 0).action == AiRowKeyAction::PassThrough);
    }
    // 状态不一致（记着焦点，行却没了）时也照旧：焦点没有可停的行。
    const AiRowKeyContext stale_focus = Context(AiRowSelectMode::Tab, 0, false, true);
    REQUIRE(DecideAiRowKey(stale_focus, '1', 0).action == AiRowKeyAction::PassThrough);
    REQUIRE(DecideAiRowKey(stale_focus, kSpace, 0).action == AiRowKeyAction::PassThrough);
    REQUIRE(DecideAiRowKey(stale_focus, kTab, 0).action == AiRowKeyAction::PassThrough);
}

// 选中的 AI 建议只在「一个音节对一个汉字」时学成用户词，别的照样上屏但不进词库。
TEST_CASE(ai_row_commits_are_learned_only_when_they_match_the_pinyin)
{
    REQUIRE(ShouldLearnAiRowCommit("你好", 2));
    REQUIRE(ShouldLearnAiRowCommit("今天天气不错", 6));
    REQUIRE(ShouldLearnAiRowCommit("𠮷野家", 3)); // 扩展 B 的字也是汉字
    // 字数与音节数对不上。
    REQUIRE(!ShouldLearnAiRowCommit("你好", 3));
    REQUIRE(!ShouldLearnAiRowCommit("你好吗", 2));
    // 英文、数字、标点、空格、假名、emoji 都不是可学的词。
    REQUIRE(!ShouldLearnAiRowCommit("OK", 2));
    REQUIRE(!ShouldLearnAiRowCommit("GPT模型", 5));
    REQUIRE(!ShouldLearnAiRowCommit("你好，", 3));
    REQUIRE(!ShouldLearnAiRowCommit("你 好", 3));
    REQUIRE(!ShouldLearnAiRowCommit("3天", 2));
    REQUIRE(!ShouldLearnAiRowCommit("こんにちは", 5));
    REQUIRE(!ShouldLearnAiRowCommit("好😀", 2));
    // 空串、没有音节、坏掉的 UTF-8。
    REQUIRE(!ShouldLearnAiRowCommit("", 0));
    REQUIRE(!ShouldLearnAiRowCommit("", 1));
    REQUIRE(!ShouldLearnAiRowCommit("你", 0));
    REQUIRE(!ShouldLearnAiRowCommit("\xE4\xBD", 1));
    REQUIRE(!ShouldLearnAiRowCommit("\xA0\xA0\xA0", 1));
}

// 帧签名里的那一段：内容、焦点、序号任何一个变了都得重画；什么都没变就不重画。
TEST_CASE(ai_row_signature_changes_with_content_focus_and_serial)
{
    const std::string base = AiRowSignature({"你好", "拟好"}, false, 3);
    REQUIRE_EQ(AiRowSignature({"你好", "拟好"}, false, 3), base);
    REQUIRE(AiRowSignature({"你好", "拟好"}, true, 3) != base);
    REQUIRE(AiRowSignature({"你好", "拟好"}, false, 4) != base);
    REQUIRE(AiRowSignature({"你好"}, false, 3) != base);
    REQUIRE(AiRowSignature({"拟好", "你好"}, false, 3) != base);
    // 长度前缀：["ab","c"] 与 ["a","bc"] 不是同一行。
    REQUIRE(AiRowSignature({"ab", "c"}, false, 1) != AiRowSignature({"a", "bc"}, false, 1));
}

// DLL 读的那个内部开关：只有联想可用且选择方式是 ctrl 时才让它吃掉 Ctrl+Enter / Ctrl+数字。
TEST_CASE(ai_row_commit_chords_are_wanted_only_when_usable_and_in_ctrl_mode)
{
    const char *endpoint = "http://192.168.1.10:8000/v1";
    REQUIRE(AiAssistant::IsUsable(true, "openai", endpoint, "model"));
    REQUIRE(AiAssistant::IsUsable(true, "claude", endpoint, "model"));
    REQUIRE(!AiAssistant::IsUsable(false, "openai", endpoint, "model"));
    REQUIRE(!AiAssistant::IsUsable(true, "openai", "", "model"));
    REQUIRE(!AiAssistant::IsUsable(true, "openai", "ftp://host/v1", "model"));
    REQUIRE(!AiAssistant::IsUsable(true, "openai", endpoint, ""));

    REQUIRE(AiAssistant::WantsRowCommitChords(true, "ctrl"));
    REQUIRE(!AiAssistant::WantsRowCommitChords(true, "tab"));
    REQUIRE(!AiAssistant::WantsRowCommitChords(true, ""));
    REQUIRE(!AiAssistant::WantsRowCommitChords(false, "ctrl"));
    REQUIRE(!AiAssistant::WantsRowCommitChords(false, "tab"));
}
