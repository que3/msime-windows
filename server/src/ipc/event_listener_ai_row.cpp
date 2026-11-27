// 候选窗的「AI 行」：AI 联想的结果不进候选列表，单独存成当前组合的一行，画在候选下方。
// 这里是任务线程上的那一半：存、核对、按键与鼠标上屏。纯判定在 ipc/ai_row.h，绘制在 window/。
#include "ipc/event_listener_internal.h"
#include <Windows.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>
#include "ipc.h"
#include "ai/ai_assistant_request.h"
#include "ipc/ai_context_policy.h"
#include "ipc/ai_row.h"
#include "ipc/input_key_policy.h"
#include "conversion/chinese_converter.h"
#include "config/ime_config.h"
#include "global/globals.h"
#include "log/candidate_diag_log.h"
#include "statistics/stats_candidate_capture.h"
#include "utils/common_utils.h"

using namespace event_listener_detail;

namespace
{
FanyImeIpc::AiRow g_ai_row;
// 行的序号从 1 起递增，整个进程里不重复：界面靠它分辨两次输入各自的行。
std::uint64_t g_ai_row_next_serial = 1;

// 当前状态下有没有 AI 行可言。条件与发请求时的一致（见 HandleImeKey 里的 ai_eligible），另外：
// UI-less 宿主自己画候选，看不到这一行；光标在输入串中间时候选只对应光标前的那一段，整串的建议对不上。
bool AiRowAllowedNow()
{
    if (!g_inputSession || IsUiLessMode() || g_english_input_mode || IsCandidateSubPageActive() ||
        GlobalIme::composition.creating_word.active || !GetConfiguredAiAssistant().enabled)
    {
        return false;
    }
    const SchemeType scheme = g_inputSession->current_scheme_type();
    if (scheme != SchemeType::Quanpin && scheme != SchemeType::Shuangpin)
        return false;
    const std::string raw = g_inputSession->get_pinyin_sequence_with_cases();
    if (raw.empty() || IsSpecialModeCompositionActive(raw) || g_inputSession->prefix_end() < raw.size())
        return false;
    return g_inputSession->is_all_complete_pure_pinyin() && !g_inputSession->has_active_helpcode();
}

std::size_t SyllableCount(const std::string &segmentation)
{
    std::size_t count = 0;
    bool in_syllable = false;
    for (const char ch : segmentation)
    {
        const bool separator = ch == '\'' || ch == ' ';
        if (!separator && !in_syllable)
            ++count;
        in_syllable = !separator;
    }
    return count;
}

// 上屏一条 AI 建议时 Server 这边要做的事，不含给 DLL 的那一帧，要在那一帧发出去之后再调。
// 学词沿用旧的 AI 候选上屏规则：整段输入都是完整拼音时，把这条建议按当前切分存成用户词，下次不必再等
// 模型；只学一个音节对一个汉字的建议（FanyImeIpc::ShouldLearnAiRowCommit），其余只上屏。
// 不调频：它不是候选列表里的词，没有名次可挪，本地候选的调频也不受它影响。
void SettleAiRowCommit(const FanyImeIpc::AiRowEntry &entry, const std::string &segmentation, bool complete_pinyin)
{
    // 模型可能回繁体；落库与上下文都按简体底词工作。
    const std::string learned = FanyImeIpc::SimplifiedAiCandidateText(
        entry.base, GetConfiguredCharacterSet(), ChineseConverter::ToSimplified, ChineseConverter::ToTraditional);
    if (complete_pinyin && FanyImeIpc::ShouldLearnAiRowCommit(learned, SyllableCount(segmentation)))
        FanyNamedPipe::EnqueueStoreUserPhraseTask(segmentation, learned, /*pinyin_is_canonical=*/true);
    AppendAiContext(learned);
    // 首词命中率：用户没要本地排第一的那个词，这次上屏记一次未命中（与 AI 候选排在第三位时一样）。
    if (!g_english_input_mode)
        MsimeStats::RecordCandidateSelection(false);
    ClearAiRow();
}

bool AiRowIsPainted(const AiRowView &view)
{
    return view.serial != 0 && Global::rendered_ai_row_serial.load(std::memory_order_acquire) == view.serial &&
           Global::candidate_window_rendered_visible.load(std::memory_order_acquire);
}

// 屏幕上画着的 AI 行是不是 view 这一行：序号与各条文字都对得上。已发布、还没画出来的那一行，或者画出来
// 之后本页候选变了、去重结果与屏幕上不同的那一行，都不算——按键选的必须是用户眼前那一行。
bool AiRowMatchesPaintedPage(const AiRowView &view)
{
    const Global::CandidatePageSnapshotPtr page = Global::LoadCandidatePageSnapshot();
    if (!page || view.serial == 0 || page->ai_row_serial != view.serial ||
        page->ai_row_words.size() != view.entries.size())
    {
        return false;
    }
    for (std::size_t i = 0; i < view.entries.size(); ++i)
    {
        if (page->ai_row_words[i] != string_to_wstring(view.entries[i].text))
            return false;
    }
    return true;
}
} // namespace

namespace event_listener_detail
{
void ClearAiRow()
{
    g_ai_row = {};
}

bool AiRowMayAppearInSession()
{
    if (!g_inputSession || IsUiLessMode() || g_english_input_mode)
        return false;
    const SchemeType scheme = g_inputSession->current_scheme_type();
    return (scheme == SchemeType::Quanpin || scheme == SchemeType::Shuangpin) &&
           AiAssistant::detail::IsReady(GetConfiguredAiAssistant());
}

AiRowView CurrentAiRowView()
{
    AiRowView view;
    if (g_ai_row.empty())
        return view;
    if (!AiRowAllowedNow() || !FanyImeIpc::AiRowBelongsTo(g_ai_row, g_inputSession->get_pinyin_segmentation(),
                                                          g_inputSession->get_pinyin_sequence_with_cases()))
    {
        ClearAiRow();
        return view;
    }
    const auto &ui = Global::candidate_ui;
    const int start = ui.current_page_start();
    const int count = ui.current_page_count();
    // 展开面板占着候选下方的位置；没有候选时候选窗本身不显示。两种情况都只是这一页不画。
    if (Global::candidate_expand_panel_open.load(std::memory_order_acquire) || count <= 0 || start < 0 ||
        static_cast<std::size_t>(start + count) > ui.items.size())
    {
        g_ai_row.focused = false;
        return view;
    }
    std::vector<std::string> page_texts;
    page_texts.reserve(static_cast<std::size_t>(count) * 2);
    for (int i = 0; i < count; ++i)
    {
        const WordItem &item = ui.items[static_cast<std::size_t>(start + i)];
        page_texts.push_back(item.word);
        page_texts.push_back(CandidateOutputText(item));
    }
    std::vector<FanyImeIpc::AiRowEntry> entries;
    entries.reserve(g_ai_row.suggestions.size());
    for (const std::string &suggestion : g_ai_row.suggestions)
        entries.push_back({CandidateTextForOutput(suggestion), suggestion});
    view.entries = FanyImeIpc::VisibleAiRowEntries(entries, page_texts);
    if (view.entries.empty())
    {
        // 这一页上全是重复的：不画，焦点也没有可停的地方。
        g_ai_row.focused = false;
        return view;
    }
    view.focused = g_ai_row.focused;
    view.serial = g_ai_row.serial;
    return view;
}
} // namespace event_listener_detail

namespace FanyNamedPipe
{
void ApplyAiRow(const std::vector<std::string> &candidates, const std::string &identity, uint64_t generation,
                const std::optional<metasequoia::OnlineQuery> &engine_query)
{
    // 请求已被更新的输入顶掉，或发请求时引擎就判定这次输入不该联想。
    if (!engine_query || FindAiRequestOrigin(identity, generation).client_id == 0)
        return;
    // 过期判定交给引擎：query 仍属于本会话的当前组合才算数（OnlineRequestGuard）。
    if (!g_inputSession || !AiRowAllowedNow() || !g_inputSession->online_query_is_current(*engine_query) ||
        g_inputSession->get_pinyin_segmentation() != identity)
    {
        return;
    }
    // 一行最多九条：数字键只有 1–9，第十条用键盘选不到。
    std::vector<std::string> suggestions = FanyImeIpc::LimitAiSuggestions(
        candidates, (std::min)(GetConfiguredAiAssistant().candidate_limit, FanyImeIpc::kMaxAiRowItems));
    if (suggestions.empty())
        return;
    const std::string input = g_inputSession->get_pinyin_sequence_with_cases();
    // 同一次输入的同一份结果（缓存命中后重发）：行已经在了，不重画、不重播动画、焦点留在原处。
    if (FanyImeIpc::IsSameAiRowResult(g_ai_row, identity, input, suggestions))
        return;
    g_ai_row.identity = identity;
    g_ai_row.input = input;
    g_ai_row.suggestions = std::move(suggestions);
    g_ai_row.focused = false;
    g_ai_row.serial = g_ai_row_next_serial++;
    // 候选列表原样不动。这一页上没有可画的建议（全与候选重复、没有候选）时什么都不发布，
    // 候选窗保持单行；行留着，翻到别的页时再按那一页核对。
    if (CurrentAiRowView().entries.empty())
        return;
    CAND_DIAG_LOGF(L"ai-row stored serial={} suggestions={}", g_ai_row.serial, g_ai_row.suggestions.size());
    RefreshCandidatePageUiForAiRow();
}

bool HandleAiRowKey(uint64_t client_id, uint64_t activation_epoch, uint64_t request_id)
{
    const UINT keycode = Global::Keycode;
    const bool digit = keycode >= '1' && keycode <= '9';
    // 只有这几个键可能归 AI 行，其余按键不必为它核对一遍行还在不在。
    if (keycode != VK_TAB && keycode != VK_SPACE && keycode != VK_RETURN && !digit)
        return false;

    const auto decide = [keycode](const AiRowView &row) {
        FanyImeIpc::AiRowKeyContext context;
        context.mode = FanyImeIpc::AiRowSelectModeFrom(GetConfiguredAiAssistant().row_select_mode);
        context.item_count = row.entries.size();
        context.focused = row.focused;
        context.painted = AiRowIsPainted(row);
        return FanyImeIpc::DecideAiRowKey(context, keycode, static_cast<std::uint32_t>(Global::ModifiersDown));
    };
    AiRowView view = CurrentAiRowView();
    FanyImeIpc::AiRowKeyDecision decision = decide(view);
    if (decision.action == FanyImeIpc::AiRowKeyAction::Commit)
    {
        // 与数字 / 空格选候选一样，先等画面追上已发布的那一页，再按用户眼前那一行选；对不上（这一行还没画
        // 出来，或本页候选刚变、去重后的行与屏幕上的不同）就不上屏，免得选到用户没看见的那一条。
        WaitForCandidateRenderSync(keycode);
        view = CurrentAiRowView();
        decision = decide(view);
        if (decision.action == FanyImeIpc::AiRowKeyAction::Commit && !AiRowMatchesPaintedPage(view))
        {
            decision.action = decision.reply == FanyImeIpc::AiRowCommitReply::Chord
                                  ? FanyImeIpc::AiRowKeyAction::IgnoreChord
                                  : FanyImeIpc::AiRowKeyAction::OutOfRange;
        }
    }
    switch (decision.action)
    {
    case FanyImeIpc::AiRowKeyAction::PassThrough:
        return false;
    case FanyImeIpc::AiRowKeyAction::ToggleFocus:
        // Tab 在 DLL 那边是纯导航键：它只等一个应答，不拿应答做任何事。先应答再重画，按键不等绘制。
        g_ai_row.focused = !g_ai_row.focused;
        Global::MsgTypeToTsf = Global::DataFromServerMsgType::NavigationIgnored;
        SendCurrentDataToClient(client_id, activation_epoch, request_id);
        RefreshCandidatePageUi(true);
        return true;
    case FanyImeIpc::AiRowKeyAction::IgnoreChord:
        // DLL 已经把这颗键吃掉并在等回复：既不上屏也不给 wch 补标点，组合和候选页原样留着。
        Global::MsgTypeToTsf = Global::DataFromServerMsgType::NavigationIgnored;
        SendCurrentDataToClient(client_id, activation_epoch, request_id);
        return true;
    case FanyImeIpc::AiRowKeyAction::OutOfRange:
        // 与候选行按了超出条数的数字一样：DLL 收到 OutofRange 什么都不做。
        Global::candidate_ui.selected_text = L"OutofRange";
        Global::MsgTypeToTsf = Global::DataFromServerMsgType::OutofRange;
        SendCurrentDataToClient(client_id, activation_epoch, request_id);
        return true;
    case FanyImeIpc::AiRowKeyAction::Commit:
        break;
    }
    const FanyImeIpc::AiRowEntry entry = view.entries[decision.index];
    const std::string segmentation = g_inputSession->get_pinyin_segmentation();
    const bool complete_pinyin = g_inputSession->is_all_complete_pure_pinyin();
    Global::candidate_ui.selected_text = string_to_wstring(entry.text);
    // 空格、数字在 DLL 那边走选词结算（_HandleCandidateFinalize）：Normal 把文字写进组合并结束它，与选中普通
    // 候选整串上屏相同。Ctrl+Enter / Ctrl+数字走候选键通道（WM_AsyncServerCandidateKey）：那里 Normal 要么不
    // 上屏、要么补上按键自己的字符，只有 CommitExactText 原样上屏。两种帧发出去之后 SendCurrentDataToClient
    // 都会 ClearState（组合、候选窗、AI 行一起收掉）。
    Global::MsgTypeToTsf = decision.reply == FanyImeIpc::AiRowCommitReply::Chord
                               ? Global::DataFromServerMsgType::CommitExactText
                               : Global::DataFromServerMsgType::Normal;
    if (SendCurrentDataToClient(client_id, activation_epoch, request_id))
        SettleAiRowCommit(entry, segmentation, complete_pinyin);
    return true;
}

void CommitAiRowItemFromUi(int index, const std::wstring &expected_text, uint64_t client_id, uint64_t activation_epoch)
{
    const AiRowView view = CurrentAiRowView();
    // 点击落在一行已经换掉或作废的 AI 行上：什么都不做，不能把别的文字上屏。
    if (index < 0 || static_cast<std::size_t>(index) >= view.entries.size() ||
        string_to_wstring(view.entries[static_cast<std::size_t>(index)].text) != expected_text)
    {
        return;
    }
    const FanyImeIpc::AiRowEntry entry = view.entries[static_cast<std::size_t>(index)];
    const std::string segmentation = g_inputSession->get_pinyin_segmentation();
    const bool complete_pinyin = g_inputSession->is_all_complete_pure_pinyin();
    // 与鼠标点普通候选相同：工作管道这一帧就是完整的上屏，DLL 在自己的 edit session 里写入并结束组合，
    // 发出去之后 Server 这边收尾。发不出去时组合还在 DLL 那边，Server 这边也原样留着。
    if (!SendToTsfWorkerThreadClientViaNamedpipe(client_id, activation_epoch,
                                                 Global::DataFromServerMsgTypeToTsfWorkerThread::CommitCandidate,
                                                 expected_text))
    {
        return;
    }
    SettleAiRowCommit(entry, segmentation, complete_pinyin);
    ClearState();
}
} // namespace FanyNamedPipe
