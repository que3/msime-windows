#include <msime/voice/audio_capture.h>

#include "voice_input_service.h"
#include "voice_input_gesture.h"
#include "ai/chat_completions.h"
#include "ai/ai_service_settings.h"
#include "config/ime_config.h"
#include "local_asr.h"
#include "log/candidate_diag_log.h"
#include "voice_corrections.h"
#include "voice_hotkey_chord.h"
#include "voice_providers.h"
#include "ipc/ipc.h"
#include "system_audio_muter.h"
#include "utils/common_utils.h"
#include "wave_overlay.h"
#include "cue_player.h"
#include "voice_target.h"
#include "voice_result_card.h"
#include "voice_notice_window.h"
#include "voice_commit_policy.h"
#include "voice_control_policy.h"
#include "voice_input_delivery.h"
#include "voice_live_typing.h"

#include <curl/curl.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <functional>
#include <cstdint>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <future>
#include <mutex>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#ifdef MSIME_VOICE_CONTROL_TEST
// 测试接缝：测试进程不装真的全局钩子、也不向系统注入按键，这几样由测试自己提供。
namespace VoiceInput::Detail
{
void ControlQueueCheckpoint(bool idle);
HHOOK InstallLowLevelHook(int id, HOOKPROC procedure);
void RemoveLowLevelHook(HHOOK hook);
void InjectKeyUp(WORD virtual_key);
// 文字/退格注入（模拟键入、边说边打字的 SendInput 通道）：返回成功注入的码元数 / 退格次数。
std::size_t InjectText(const std::wstring &text);
std::size_t InjectBackspaces(std::size_t count);
} // namespace VoiceInput::Detail
#endif

namespace
{
constexpr unsigned kSampleRate = 16000;
// 润色是可选的一步：等不到就上屏识别原文。8 秒够一个本机或内网模型答完一段口述。
constexpr long kPolishTimeoutMs = 8000L;
metasequoia::voice::AudioCapture g_capture;
std::mutex g_mutex;
std::vector<float> g_samples;
// 录音期间边收边识别的会话（能边录边出字的本地模型）；录完才识别的模型为空，音频攒在 g_samples。
std::unique_ptr<StreamingAsr> g_stream_asr;
std::atomic<std::size_t> g_recorded_frames{0};
std::atomic<std::uint64_t> g_voice_session{0};
std::atomic<std::uint64_t> g_dismissed_overlay_session{0};
std::vector<std::future<void>> g_network_tasks;
std::mutex g_send_mutex;
std::atomic<bool> g_stream_inline_this_session{false};
// Inline composition owner route for the current session; guarded by g_send_mutex.
VoiceInput::Target g_inline_owner;
// Session that bound g_inline_owner; guarded by g_send_mutex. It keeps a
// cancellation from reaching a composition another session bound while the
// cancellation's UIA capture ran outside the lock.
std::uint64_t g_inline_owner_session = 0;
std::wstring g_last_inline_preedit;
// 「边说边打字」(commit_mode = "live") 本次录音的状态；守 g_send_mutex。录音期间把识别出的字直接打进
// 光标所在的输入框，不走输入法组合、不润色。**跟着光标走**：录音中光标换到别的输入框，之后说的字就打进
// 新框（已经打进旧框的留在旧框，旧框不再收到任何字）；光标不在任何可输入的框里时先攒着，等光标进到一个框
// 再补上，到结束还没送出去的才进结果卡片。通道每绑定一个框定一次（见 LiveTypeChannel）：本输入法正服务
// 这个框（有活管道路由）就走 TSF/InsertText（绕过 VK_PACKET 重映射，中英文都原样上屏、不退格），否则走
// SendInput（可退格）。
struct LiveTypingState
{
    bool active = false;       // 本次录音是「边说边打字」
    bool bound = false;        // 当前绑着一个可打字的输入框（target 有效）
    bool finalizing = false;   // 已经进入结束补齐：之后迟到的中间结果不再处理
    VoiceInput::Target target; // 当前绑定的输入目标，每批打字前核对它还是不是当前焦点/活路由
    VoiceInput::LiveTypist typist; // 增量打字状态机（纯逻辑：封存/退格/打字，退格只删打进当前框的字）
    std::uint64_t session = 0; // 这份状态属于哪次录音
    VoiceInput::LiveTypeChannel channel = VoiceInput::LiveTypeChannel::SendInput;
    // TSF 通道回退不稳定尾部时要比对的纠正词 from（开录时快照成 UTF-16）。绑到哪条通道录音中会变，所以总是留着。
    std::vector<std::wstring> correction_from;
    // 最近一版识别文本（已套纠正词）：重新绑定输入框之后立刻用它把攒着的字补上。
    std::wstring last_desired;
    // 下一次允许重新取输入目标（跨进程 UIA 查询）的时刻：没有可打字的目标时不必每出一个字都查一次。
    std::chrono::steady_clock::time_point next_capture{};
    // 注入被拦下（如 UIPI：以管理员身份运行的窗口）的那个目标：焦点没换之前不再往它身上试。
    bool has_blocked = false;
    VoiceInput::Target blocked;
};
LiveTypingState g_live;
std::thread g_control_thread;
std::mutex g_control_mutex;
std::condition_variable g_control_cv;
using ControlCommand = VoiceInput::ControlPolicy::Command;
using ControlRequest = VoiceInput::ControlPolicy::Request;
std::deque<ControlRequest> g_control_commands;
// 0 = no lock; an even ticket = Space asked for a lock the control thread has
// not applied yet; ticket | 1 = applied. Tickets are never reused, so a command
// carrying an old ticket cannot touch a newer request.
std::atomic<std::uintptr_t> g_lock_state{0};
std::atomic<std::uintptr_t> g_next_lock_ticket{2};
std::atomic<bool> g_recording{false};
std::atomic<bool> g_starting{false};
// 录音状态通知（工具栏的麦克风按钮点亮用）。监听者在任意线程被回调；本进程只有一个。
std::mutex g_recording_listener_mutex;
std::function<void(bool)> g_recording_listener;
std::atomic<bool> g_recording_notified{false};
// 把当前 g_recording 的值通知出去，只有变化时才回调（幂等，可在各转换点随意调用）。
void NotifyRecordingState()
{
    const bool active = g_recording.load();
    if (g_recording_notified.exchange(active) == active)
    {
        return;
    }
    std::function<void(bool)> listener;
    {
        std::lock_guard<std::mutex> lock(g_recording_listener_mutex);
        listener = g_recording_listener;
    }
    if (listener)
    {
        listener(active);
    }
}
std::atomic<bool> g_abort_start{false};
std::atomic<bool> g_muted_system_audio{false};
std::atomic<bool> g_ime_active{false};
bool g_initialized = false;
WaveOverlay g_overlay;
VoiceResultCard g_result_card;
CuePlayer g_cue_player;
// 两个低级钩子现在装在一条专用的钩子线程上，由它拥有、安装、卸载并泵消息（见下文 HookThreadLoop）。
// 这两个句柄只在钩子线程上读写（安装/卸载/CallNextHookEx 都在那条线程），所以保持普通类型即可。
HHOOK g_keyboard_hook = nullptr;
// 只在两种鼠标中键方式下安装。
HHOOK g_mouse_hook = nullptr;
// 钩子回调现在跑在钩子线程、而消息窗口由 Initialize/Shutdown 在 UI 线程建/销；两边都要读它，用 atomic。
// 设值发生在装钩子之前、清值发生在卸钩子之后（都隔着一次同步的 SendMessage），不会并发访问，
// atomic 只是把这条 happens-before 显式化、并让读写不是数据竞争。
std::atomic<HWND> g_message_window{nullptr};
// 专用钩子线程：只拥有两个低级钩子、安装/卸载它们并泵消息，别的什么都不干。低级钩子的回调由安装它的
// 那条线程的消息循环投递，这条线程一旦被卡住（哪怕 300ms 的 LowLevelHooksTimeout 内），整机每一次按键、
// 每一次鼠标事件都会被 hold 住。以前这两个钩子装在 Server 的 UI 线程上，而 UI 线程还要用 Direct2D 画
// 候选窗/工具栏/AI 行、跑分阶段置顶定时器——焦点切换后那一下重绘就会让「切窗后头一两个字母不进输入法」。
// 搬到这条专用线程后，钩子回调不再和界面重绘抢同一条线程。安装/卸载通过同步的 SendMessage 投到这条
// 线程做，调用方（Initialize/RefreshInputHooks/Shutdown）拿到的仍是同步更新后的状态。
std::thread g_hook_thread;
std::atomic<HWND> g_hook_command_window{nullptr};
std::atomic<DWORD> g_hook_thread_id{0};
HANDLE g_hook_ready_event = nullptr;
constexpr UINT kHookInstallMessage = WM_APP + 190;
constexpr UINT kHookRemoveMessage = WM_APP + 191;
constexpr UINT kHookExitMessage = WM_APP + 192;
constexpr wchar_t kHookCommandWindowClass[] = L"MetasequoiaImeVoiceHookThreadWindow";
// 当前的录音触发方式。两个低级钩子对系统里每一次按键、每一次鼠标事件都会被调用，所以方式放在
// atomic 里由 ApplyHotkeyMode 更新，钩子里不去取配置锁。
std::atomic<VoiceInput::HotkeyMode> g_hotkey_mode{VoiceInput::HotkeyMode::RAlt};
std::atomic<bool> g_ralt_pressed{false};
std::atomic<bool> g_lmenu_pressed{false};
std::atomic<bool> g_lctrl_pressed{false};
std::atomic<bool> g_rctrl_pressed{false};
std::atomic<bool> g_lshift_pressed{false};
std::atomic<bool> g_rshift_pressed{false};
std::atomic<bool> g_lwin_pressed{false};
std::atomic<bool> g_rwin_pressed{false};
std::atomic<bool> g_f9_pressed{false};
std::atomic<bool> g_ctrl_f9_consumed{false};
std::atomic<bool> g_suppress_ralt_until_up{false};
std::atomic<bool> g_suppress_win_until_up{false};
// 自定义快捷键（custom_toggle / custom_hold）：ApplyHotkeyMode 解析 hotkey_custom 后放进这两个 atomic，
// 钩子里直接拿来和事件比对，不进配置锁。g_custom_vk == 0 表示没设或解析不出来，这时自定义方式什么都不做。
std::atomic<unsigned> g_custom_vk{0};
std::atomic<unsigned> g_custom_mods{0};
// 吞掉了一次自定义主键的按下：同一次按下的自动重复和对应的抬起也要吞掉（成对，不吞半个）。
std::atomic<bool> g_custom_key_swallowed{false};
// 自定义主键当前是否按着（custom_hold 判断是否还按住）。
std::atomic<bool> g_custom_key_pressed{false};
// 吞掉了一次 Esc 按下（用来取消录音）：同一次按下的自动重复和对应的抬起也要吞掉。
std::atomic<bool> g_esc_swallowed{false};
// 会议纪要快捷键（meeting_minutes.hotkey）：和语音快捷键共用这一个钩子，但与 hotkey_mode 无关。
// SetMeetingHotkey 解析组合键后放进这两个 atomic；vk == 0 表示未设置，钩子据此什么都不做。
std::atomic<unsigned> g_meeting_vk{0};
std::atomic<unsigned> g_meeting_mods{0};
// 吞掉了一次会议纪要主键的按下：同一次按下的自动重复和对应的抬起也要吞掉（成对）。
std::atomic<bool> g_meeting_key_swallowed{false};
// 「按下即触发」要调的函数（生产接 MeetingMinutes::Toggle）；为空时纪要快捷键不动作。用函数指针而不是
// 直接调会议纪要模块，避免本组件反向依赖它、也让语音控制测试目标不必链接整条纪要管线。
std::atomic<void (*)()> g_meeting_toggle{nullptr};
// 听写「录音时静音其他应用」是否要跳过（纪要录制 / 整理期间）：生产接 MeetingMinutes::ShouldSkipDictationMute。
std::atomic<bool (*)()> g_meeting_mute_skip{nullptr};
// 吞掉了一次鼠标中键按下：对应的抬起也要吞掉。按下和抬起必须成对——放行了按下就不能吞抬起，
// 吞了按下就不能把抬起漏给应用，否则应用会看到一个卡住的中键。
std::atomic<bool> g_mbutton_swallowed{false};
enum class HoldShortcut
{
    None,
    RAlt,
    CtrlWin,
    RCtrlRAlt,
    MouseMiddle,
    Custom
};
std::atomic<HoldShortcut> g_active_hold_shortcut{HoldShortcut::None};
constexpr UINT kStartRecordingMessage = WM_APP + 181;
constexpr UINT kStopRecordingMessage = WM_APP + 182;
constexpr UINT kToggleRecordingMessage = WM_APP + 183;
constexpr UINT kLockRecordingMessage = WM_APP + 184;
constexpr UINT kCancelRecordingMessage = WM_APP + 185;
constexpr wchar_t kMessageWindowClass[] = L"MetasequoiaImeVoiceInputMessageWindow";

std::wstring ResolveCuePath(const wchar_t *filename)
{
    const std::wstring ime_data = CommonUtils::get_ime_data_path_w();
    if (!ime_data.empty())
    {
        const std::wstring installed = ime_data + L"\\assets\\audios\\" + filename;
        if (GetFileAttributesW(installed.c_str()) != INVALID_FILE_ATTRIBUTES)
            return installed;
    }
    wchar_t executable[MAX_PATH]{};
    const DWORD executable_size = GetModuleFileNameW(nullptr, executable, MAX_PATH);
    if (!executable_size || executable_size >= MAX_PATH)
        return {};
    std::wstring directory(executable, executable_size);
    const size_t slash = directory.find_last_of(L"\\/");
    if (slash != std::wstring::npos)
        directory.resize(slash);
    return directory + L"\\assets\\audios\\" + filename;
}

bool StartRecording();
void StopRecording(std::uint64_t voice_session, std::uintptr_t lock_ticket);
void CancelRecording(std::uintptr_t lock_ticket);
void CancelRecordingForSession(std::uint64_t session_cookie, std::uintptr_t lock_ticket);
void DiscardRecording(const VoiceInputConfig &config);
void ShowVoiceNotice(std::wstring message, VoiceNoticeKind kind = VoiceNoticeKind::Error);

void MuteSystemAudioIfEnabled(const VoiceInputConfig &config)
{
    if (!config.mute_system_audio)
        return;
    // 会议纪要正在录制 / 整理时跳过：否则会把会议对方的声音也掐掉（SPEC3 §3.1 第 2 条）。
    if (const auto skip = g_meeting_mute_skip.load(std::memory_order_acquire); skip && skip())
        return;
    VoiceInput::MuteOtherSystemAudio();
    g_muted_system_audio = true;
}

void RestoreSystemAudioIfMuted()
{
    if (!g_muted_system_audio.exchange(false))
        return;
    VoiceInput::RestoreOtherSystemAudio();
}

std::uintptr_t LockTicketOf(std::uintptr_t state)
{
    return state & ~std::uintptr_t{1};
}

std::uintptr_t CurrentLockTicket()
{
    return LockTicketOf(g_lock_state.load(std::memory_order_acquire));
}

// Clear the pending or applied lock only when it belongs to the request the
// command was created for. A newer Space request always has a newer ticket.
void ClearLockForRequest(std::uintptr_t lock_ticket)
{
    if (lock_ticket == 0)
        return;
    std::uintptr_t state = g_lock_state.load(std::memory_order_acquire);
    while (LockTicketOf(state) == lock_ticket)
    {
        if (g_lock_state.compare_exchange_weak(state, 0, std::memory_order_acq_rel, std::memory_order_acquire))
            return;
    }
}

// A Stop/Cancel executes on the control thread, so an applied lock present at
// its entry belongs to the recording it is ending. Clear that applied lock, or
// the pending request carrying this command's ticket; a newer pending request
// must stay for its own Lock command.
void ClearRecordingLock(std::uintptr_t lock_ticket)
{
    std::uintptr_t state = g_lock_state.load(std::memory_order_acquire);
    while (state != 0 && ((state & std::uintptr_t{1}) != 0 || LockTicketOf(state) == lock_ticket))
    {
        if (g_lock_state.compare_exchange_weak(state, 0, std::memory_order_acq_rel, std::memory_order_acquire))
            return;
    }
}

void EnqueueControlCommand(ControlCommand command, std::uintptr_t lock_ticket = 0, std::uint64_t posted_session = 0)
{
    bool notify = false;
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        // Recording-time window messages retain their original session. Check
        // before queue policy can remove Starts or abort a newer startup. Use
        // the same lock order as UI cancellation, fencing recording changes too.
        std::unique_lock<std::mutex> send_lock(g_send_mutex, std::defer_lock);
        if (posted_session != 0)
        {
            send_lock.lock();
            if (!g_recording || g_voice_session != posted_session)
            {
                ClearLockForRequest(lock_ticket);
                return;
            }
        }
        if ((command == ControlCommand::Stop || command == ControlCommand::Cancel) && !g_recording && !g_starting)
        {
            // Retire queued starts and this ticket while preserving a finished ASR.
            VoiceInput::ControlPolicy::Enqueue(g_control_commands, ControlRequest{ControlCommand::Stop, 0, lock_ticket},
                                               false, false);
            ClearLockForRequest(lock_ticket);
            g_abort_start = false;
            return;
        }
        // Bind a stop (including a stop-type Toggle) before a UI cancel can
        // advance the session. UI cancellation queues under this same lock.
        const std::uint64_t session_cookie =
            posted_session != 0 ? posted_session
            : command == ControlCommand::Stop || (command == ControlCommand::Toggle && g_recording.load())
                ? g_voice_session.load()
                : 0;
        const auto result =
            VoiceInput::ControlPolicy::Enqueue(g_control_commands, ControlRequest{command, session_cookie, lock_ticket},
                                               g_recording.load(), g_starting.load());
        if (result.abort_start)
            g_abort_start = true;
        notify = result.enqueued;
    }
    if (notify)
        g_control_cv.notify_one();
}

void ApplyLockRequest(std::uintptr_t lock_ticket)
{
    if (lock_ticket == 0)
        return;
    std::uintptr_t expected = lock_ticket;
    if (g_recording)
    {
        if (g_lock_state.compare_exchange_strong(expected, lock_ticket | std::uintptr_t{1}, std::memory_order_acq_rel,
                                                 std::memory_order_acquire))
            g_overlay.set_actions_visible(true);
    }
    else
    {
        g_lock_state.compare_exchange_strong(expected, 0, std::memory_order_acq_rel, std::memory_order_acquire);
    }
}

void ControlLoop()
{
    for (;;)
    {
#ifdef MSIME_VOICE_CONTROL_TEST
        // The test gate runs outside the queue mutex so hook messages and
        // Stop/Cancel can enqueue while the worker is parked before dequeue.
        bool idle;
        {
            std::lock_guard<std::mutex> lock(g_control_mutex);
            idle = g_control_commands.empty();
        }
        VoiceInput::Detail::ControlQueueCheckpoint(idle);
#endif
        ControlRequest request;
        bool starts_recording = false;
        {
            std::unique_lock<std::mutex> lock(g_control_mutex);
            g_control_cv.wait(lock, [] { return !g_control_commands.empty(); });
            request = g_control_commands.front();
            g_control_commands.pop_front();
            // Mark startup in the same critical section that removes the
            // request. A Stop/Cancel arriving while GetConfig or the provider
            // prep still runs must see g_starting instead of an idle gap.
            if ((request.command == ControlCommand::Start ||
                 (request.command == ControlCommand::Toggle && request.session_cookie == 0)) &&
                !g_recording)
            {
                starts_recording = true;
                g_starting = true;
            }
        }
        if (request.command == ControlCommand::Exit)
        {
            g_cue_player.shutdown();
            return;
        }
        if (request.command == ControlCommand::Start)
            StartRecording();
        else if (request.command == ControlCommand::Stop)
            StopRecording(request.session_cookie, request.lock_ticket);
        else if (request.command == ControlCommand::Toggle)
        {
            // The decision was already made when the request was dequeued;
            // only this thread changes g_recording between the two points.
            if (starts_recording)
                StartRecording();
            else
                StopRecording(request.session_cookie != 0 ? request.session_cookie : g_voice_session.load(),
                              request.lock_ticket);
        }
        else if (request.command == ControlCommand::Lock)
            ApplyLockRequest(request.lock_ticket);
        else if (request.command == ControlCommand::Cancel)
        {
            if (request.session_cookie != 0)
                CancelRecordingForSession(request.session_cookie, request.lock_ticket);
            else
                CancelRecording(request.lock_ticket);
        }
        if (starts_recording)
        {
            // Every StartRecording return path lands here. A late Stop/Cancel
            // may have set g_abort_start; that request is queued and will
            // handle the recording, but the flag must not poison the next start.
            std::lock_guard<std::mutex> lock(g_control_mutex);
            g_starting = false;
            g_abort_start = false;
        }
    }
}

bool IsCtrlPressed()
{
    return g_lctrl_pressed || g_rctrl_pressed;
}
bool IsWinPressed()
{
    return g_lwin_pressed || g_rwin_pressed;
}

// 开着语音输入就要键盘钩子：除了当前方式的快捷键，录音中的 Esc 取消和空格锁定在任何方式下都靠它。
// 另外，设了会议纪要快捷键时也要装键盘钩子——纪要快捷键独立于语音输入总开关（SPEC3 §6.1）。
bool ShouldInstallKeyboardHook(const VoiceInputConfig &config)
{
    return config.enabled || g_meeting_vk.load(std::memory_order_acquire) != 0;
}

// 解析并保存会议纪要快捷键串（不重装钩子；重装由 SetMeetingHotkey 在 UI 线程上做）。
void StoreMeetingChord(const std::string &chord)
{
    unsigned vk = 0;
    unsigned mods = 0;
    if (!chord.empty())
    {
        if (const std::optional<VoiceHotkeyChord::Chord> parsed = VoiceHotkeyChord::Parse(chord))
        {
            vk = parsed->vk;
            mods = parsed->modifiers;
        }
    }
    g_meeting_vk.store(vk, std::memory_order_release);
    g_meeting_mods.store(mods, std::memory_order_release);
}

bool ShouldInstallMouseHook(const VoiceInputConfig &config)
{
    return config.enabled && VoiceInput::IsMouseHotkeyMode(VoiceInput::ParseHotkeyMode(config.hotkey_mode));
}

void ApplyHotkeyMode(const VoiceInputConfig &config)
{
    const VoiceInput::HotkeyMode mode = VoiceInput::ParseHotkeyMode(config.hotkey_mode);
    // 自定义方式：解析快捷键串到 vk + 修饰键掩码。解析不出来（或不是自定义方式）时清零，钩子据此不动作。
    unsigned vk = 0;
    unsigned mods = 0;
    if (VoiceInput::IsCustomHotkeyMode(mode))
    {
        if (const std::optional<VoiceHotkeyChord::Chord> chord = VoiceHotkeyChord::Parse(config.hotkey_custom))
        {
            vk = chord->vk;
            mods = chord->modifiers;
        }
    }
    g_custom_vk.store(vk, std::memory_order_release);
    g_custom_mods.store(mods, std::memory_order_release);
    g_hotkey_mode.store(mode, std::memory_order_release);
}

// 当前按着的修饰键掩码（VoiceHotkeyChord 的 Ctrl/Alt/Shift/Win），全部从钩子维护的 atomic 读，这样
// 在用合成事件驱动的测试里也成立（合成事件不更新真实的 GetAsyncKeyState）。
unsigned CurrentModifierMask()
{
    unsigned mask = 0;
    if (g_lctrl_pressed || g_rctrl_pressed)
        mask |= VoiceHotkeyChord::Ctrl;
    if (g_lmenu_pressed || g_ralt_pressed)
        mask |= VoiceHotkeyChord::Alt;
    if (g_lshift_pressed || g_rshift_pressed)
        mask |= VoiceHotkeyChord::Shift;
    if (g_lwin_pressed || g_rwin_pressed)
        mask |= VoiceHotkeyChord::Win;
    return mask;
}

// up 的这个键是不是自定义快捷键里某个「必需的修饰键」？是的话 custom_hold 要据此结束。
bool IsRequiredModifierUp(unsigned vk, unsigned mods)
{
    if ((mods & VoiceHotkeyChord::Ctrl) && (vk == VK_LCONTROL || vk == VK_RCONTROL))
        return true;
    if ((mods & VoiceHotkeyChord::Alt) && (vk == VK_LMENU || vk == VK_RMENU))
        return true;
    if ((mods & VoiceHotkeyChord::Shift) && (vk == VK_LSHIFT || vk == VK_RSHIFT))
        return true;
    if ((mods & VoiceHotkeyChord::Win) && (vk == VK_LWIN || vk == VK_RWIN))
        return true;
    return false;
}

HHOOK InstallLowLevelHook(int id, HOOKPROC procedure)
{
#ifdef MSIME_VOICE_CONTROL_TEST
    return VoiceInput::Detail::InstallLowLevelHook(id, procedure);
#else
    return SetWindowsHookExW(id, procedure, GetModuleHandleW(nullptr), 0);
#endif
}

void RemoveLowLevelHook(HHOOK &hook)
{
    if (!hook)
        return;
#ifdef MSIME_VOICE_CONTROL_TEST
    VoiceInput::Detail::RemoveLowLevelHook(hook);
#else
    UnhookWindowsHookEx(hook);
#endif
    hook = nullptr;
}

void ResetKeyboardShortcutState()
{
    g_ralt_pressed = false;
    g_lmenu_pressed = false;
    g_lctrl_pressed = false;
    g_rctrl_pressed = false;
    g_lshift_pressed = false;
    g_rshift_pressed = false;
    g_lwin_pressed = false;
    g_rwin_pressed = false;
    g_f9_pressed = false;
    g_ctrl_f9_consumed = false;
    g_suppress_ralt_until_up = false;
    g_suppress_win_until_up = false;
    g_esc_swallowed = false;
    // 钩子卸掉之后不会再有「该吞的抬起」：标记不清的话，下次装回钩子时会吞掉一个按下已经放行的抬起。
    g_mbutton_swallowed = false;
    g_custom_key_swallowed = false;
    g_custom_key_pressed = false;
    g_meeting_key_swallowed = false;
    g_active_hold_shortcut = HoldShortcut::None;
    g_lock_state = 0;
}

bool IsHoldShortcutPressed(HoldShortcut shortcut)
{
    switch (shortcut)
    {
    case HoldShortcut::RAlt:
        return g_ralt_pressed;
    case HoldShortcut::CtrlWin:
        return IsCtrlPressed() && IsWinPressed();
    case HoldShortcut::RCtrlRAlt:
        return g_rctrl_pressed && g_ralt_pressed;
    case HoldShortcut::MouseMiddle:
        // 中键的按下和抬起由鼠标钩子自己配对，键盘上的任何抬起都不结束它。
        return true;
    case HoldShortcut::Custom:
        // 自定义长按的结束（主键或必需修饰键松开）在专门的分支里判定，不走这条通用的「抬起即结束」。
        return true;
    default:
        return false;
    }
}

// Keep the full 64-bit cookie on both x86 and x64. Startup/idle messages keep
// their existing queue semantics; only an already recording session is bound.
void PostRecordingControlMessage(UINT message, std::uintptr_t lock_ticket)
{
    const std::uint64_t session = g_voice_session.load();
    auto posted_session = std::make_unique<std::uint64_t>(g_recording.load() ? session : 0);
    if (PostMessageW(g_message_window.load(), message, lock_ticket, reinterpret_cast<LPARAM>(posted_session.get())))
        posted_session.release();
}

void ActivateHoldShortcut(HoldShortcut shortcut)
{
    g_active_hold_shortcut = shortcut;
    if (shortcut == HoldShortcut::RAlt || shortcut == HoldShortcut::RCtrlRAlt)
        g_suppress_ralt_until_up = true;
    else if (shortcut == HoldShortcut::CtrlWin)
        g_suppress_win_until_up = true;
    const std::uintptr_t lock_state = g_lock_state.load(std::memory_order_acquire);
    if (lock_state != 0)
        PostRecordingControlMessage(kStopRecordingMessage, LockTicketOf(lock_state));
    else
        PostMessageW(g_message_window.load(), kStartRecordingMessage, 0, 0);
}

void RequestLock()
{
    if (g_lock_state.load(std::memory_order_acquire) != 0)
        return;
    const std::uintptr_t lock_ticket = g_next_lock_ticket.fetch_add(2, std::memory_order_relaxed);
    std::uintptr_t expected = 0;
    if (!g_lock_state.compare_exchange_strong(expected, lock_ticket, std::memory_order_acq_rel,
                                              std::memory_order_acquire))
        return;
    if (!PostMessageW(g_message_window.load(), kLockRecordingMessage, lock_ticket, 0))
        ClearLockForRequest(lock_ticket);
}

void ReleaseHoldShortcut()
{
    // Do not cancel a pending lock here; its Lock command decides whether the
    // recording exists to apply it to. Only a truly unlocked hold stops now.
    if (g_lock_state.load(std::memory_order_acquire) == 0)
        PostRecordingControlMessage(kStopRecordingMessage, 0);
}

void ForceReleaseRAlt()
{
#ifdef MSIME_VOICE_CONTROL_TEST
    VoiceInput::Detail::InjectKeyUp(VK_RMENU);
#else
    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = VK_RMENU;
    input.ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(1, &input, sizeof(input));
#endif
}

LRESULT CALLBACK VoiceMessageWindowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
    switch (message)
    {
    case kStartRecordingMessage:
        EnqueueControlCommand(ControlCommand::Start);
        return 0;
    case kStopRecordingMessage:
    case kToggleRecordingMessage: {
        // Posted recording cookies are owned by this handler. A sender that
        // posts without one still gets ordinary queue semantics (session 0).
        const std::unique_ptr<std::uint64_t> posted_session(reinterpret_cast<std::uint64_t *>(lparam));
        const std::uint64_t session = posted_session ? *posted_session : 0;
        EnqueueControlCommand(message == kStopRecordingMessage ? ControlCommand::Stop : ControlCommand::Toggle,
                              static_cast<std::uintptr_t>(wparam), session);
        return 0;
    }
    case kLockRecordingMessage:
        EnqueueControlCommand(ControlCommand::Lock, static_cast<std::uintptr_t>(wparam));
        return 0;
    case kCancelRecordingMessage:
        EnqueueControlCommand(ControlCommand::Cancel, static_cast<std::uintptr_t>(wparam));
        return 0;
    case WM_NCDESTROY: {
        // Undispatched messages still own their cookie when the window closes.
        MSG pending{};
        while (PeekMessageW(&pending, hwnd, kStopRecordingMessage, kToggleRecordingMessage, PM_REMOVE))
            delete reinterpret_cast<std::uint64_t *>(pending.lParam);
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }
    default:
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }
}

LRESULT CALLBACK HandleKeyboardHook(int code, WPARAM wparam, LPARAM lparam)
{
    if (code != HC_ACTION)
        return CallNextHookEx(g_keyboard_hook, code, wparam, lparam);
    const auto *key = reinterpret_cast<KBDLLHOOKSTRUCT *>(lparam);
    if (!key)
        return CallNextHookEx(g_keyboard_hook, code, wparam, lparam);
    const bool down = wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN;
    const bool up = wparam == WM_KEYUP || wparam == WM_SYSKEYUP;

    // 触发方式是单选：只响应当前这一种，其余几种的按键原样放行。
    const VoiceInput::HotkeyMode mode = g_hotkey_mode.load(std::memory_order_acquire);
    const HoldShortcut active_before = g_active_hold_shortcut.load();

    // 修饰键按下 / 抬起的实时状态。自定义快捷键要用到全部四种修饰键，所以左右 Ctrl / Alt / Shift / Win
    // 都跟踪（旧的几种触发方式只用到其中一部分）。
    {
        std::atomic<bool> *state = nullptr;
        switch (key->vkCode)
        {
        case VK_LCONTROL:
            state = &g_lctrl_pressed;
            break;
        case VK_RCONTROL:
            state = &g_rctrl_pressed;
            break;
        case VK_LWIN:
            state = &g_lwin_pressed;
            break;
        case VK_RWIN:
            state = &g_rwin_pressed;
            break;
        case VK_RMENU:
            state = &g_ralt_pressed;
            break;
        case VK_LMENU:
            state = &g_lmenu_pressed;
            break;
        case VK_LSHIFT:
            state = &g_lshift_pressed;
            break;
        case VK_RSHIFT:
            state = &g_rshift_pressed;
            break;
        default:
            break;
        }
        if (state)
        {
            if (down)
                state->store(true);
            else if (up)
                state->store(false);
        }
    }

    // 会议纪要快捷键：与 hotkey_mode 无关，语音输入关掉、输入法失活时也要能用（它不碰录音状态）。按下
    // （不含自动重复）即触发并吞掉；对应的抬起也吞掉（成对）。整理期间再按一次也走同一个 Toggle（内部只弹
    // 进度气泡、不改状态）。放在 !g_ime_active 判定与各触发方式分支之前。
    {
        const unsigned meeting_vk = g_meeting_vk.load(std::memory_order_acquire);
        if (meeting_vk != 0 && key->vkCode == meeting_vk)
        {
            const unsigned required = g_meeting_mods.load(std::memory_order_acquire);
            if (down)
            {
                // 吞过的自动重复继续吞；修饰键不齐的误触放行给应用。
                if (g_meeting_key_swallowed.load())
                    return 1;
                if (CurrentModifierMask() != required)
                    return CallNextHookEx(g_keyboard_hook, code, wparam, lparam);
                g_meeting_key_swallowed = true;
                if (const auto toggle = g_meeting_toggle.load(std::memory_order_acquire))
                    toggle();
                return 1;
            }
            if (up)
            {
                // 吞过按下才吞对应的抬起；没吞过的抬起放行给应用。
                if (g_meeting_key_swallowed.exchange(false))
                    return 1;
            }
        }
    }

    // 录音期间即使 TIP 已经失去激活，也必须还能用 Esc 收掉这次录音。提示条是
    // HWND_TOPMOST 的独立窗口，不随输入法激活状态消失；而长按快捷键的松手事件在
    // 切走输入法时就收不到了（下面的 !g_ime_active 分支会把它直接放行），
    // 这时 Esc 是唯一的兜底。六种触发方式下都一样。
    if (key->vkCode == VK_ESCAPE)
    {
        if (down && g_recording.load())
        {
            g_esc_swallowed = true;
            PostMessageW(g_message_window.load(), kCancelRecordingMessage, CurrentLockTicket(), 0);
            return 1;
        }
        // 取消几乎立刻生效，而按住不放的 Esc 还在自动重复：同一次按下的后续事件不能漏给应用，
        // 否则应用会在录音取消之后又收到一次 Esc（关掉对话框之类）。
        if (down && g_esc_swallowed.load())
            return 1;
        if (up && g_esc_swallowed.exchange(false))
            return 1;
    }

    // 自定义快捷键（custom_toggle / custom_hold）。放在 !g_ime_active 判定之前：开始录音只在输入法激活时，
    // 而「再按一下结束 / 松开结束」在输入法失活之后也要能收掉正在进行的录音（与 Esc 同一道理）。
    if (mode == VoiceInput::HotkeyMode::CustomToggle || mode == VoiceInput::HotkeyMode::CustomHold)
    {
        const unsigned main_vk = g_custom_vk.load(std::memory_order_acquire);
        const unsigned required = g_custom_mods.load(std::memory_order_acquire);
        if (main_vk != 0 && key->vkCode == main_vk)
        {
            if (down)
            {
                // 同一次按下的自动重复：吞过就继续吞；没吞过（修饰键不齐的误触）就放行。
                if (g_custom_key_swallowed.load())
                    return 1;
                if (CurrentModifierMask() != required)
                    return CallNextHookEx(g_keyboard_hook, code, wparam, lparam);
                const bool ime_active = g_ime_active.load();
                const bool recording = g_recording.load();
                // 输入法没激活、也没有录音要收：这次按下不属于我们，原样放行。
                if (!ime_active && !recording)
                    return CallNextHookEx(g_keyboard_hook, code, wparam, lparam);
                g_custom_key_swallowed = true;
                g_custom_key_pressed = true;
                if (mode == VoiceInput::HotkeyMode::CustomToggle)
                {
                    // 录音中这条 Toggle 绑定当前会话，只会结束这一次；空闲时由控制线程决定开始。
                    PostRecordingControlMessage(kToggleRecordingMessage, CurrentLockTicket());
                }
                else if (!ime_active)
                {
                    // 按住说话但输入法已失活：这次按下只负责结束正在进行的那次录音，不开新的。
                    PostRecordingControlMessage(kStopRecordingMessage, CurrentLockTicket());
                }
                else if (g_active_hold_shortcut.load() == HoldShortcut::None)
                {
                    ActivateHoldShortcut(HoldShortcut::Custom);
                }
                return 1;
            }
            if (up)
            {
                g_custom_key_pressed = false;
                const bool swallowed = g_custom_key_swallowed.exchange(false);
                if (mode == VoiceInput::HotkeyMode::CustomHold && g_active_hold_shortcut.load() == HoldShortcut::Custom)
                {
                    g_active_hold_shortcut = HoldShortcut::None;
                    ReleaseHoldShortcut();
                }
                // 吞过按下才吞对应的抬起；没吞过的抬起放行给应用。
                if (swallowed)
                    return 1;
            }
        }
        else if (mode == VoiceInput::HotkeyMode::CustomHold && up &&
                 g_active_hold_shortcut.load() == HoldShortcut::Custom && IsRequiredModifierUp(key->vkCode, required))
        {
            // 任一必需修饰键松开即结束长按。修饰键的抬起本身放行给应用（不吞），只是不再有录音在等它。
            g_active_hold_shortcut = HoldShortcut::None;
            ReleaseHoldShortcut();
        }
    }

    if (!g_ime_active)
    {
        // A shortcut key-down already consumed while this TIP was active must
        // keep its matching key-up consumed, even if the user switches IMEs.
        const bool suppress_ralt = key->vkCode == VK_RMENU && g_suppress_ralt_until_up;
        const bool suppress_win = (key->vkCode == VK_LWIN || key->vkCode == VK_RWIN) && g_suppress_win_until_up;
        if (up && key->vkCode == VK_RMENU)
            g_suppress_ralt_until_up = false;
        if (up && (key->vkCode == VK_LWIN || key->vkCode == VK_RWIN))
            g_suppress_win_until_up = false;
        if (suppress_ralt || suppress_win)
            return 1;
        return CallNextHookEx(g_keyboard_hook, code, wparam, lparam);
    }

    if (mode == VoiceInput::HotkeyMode::CtrlF9)
    {
        if (key->vkCode == VK_F9)
        {
            if (down && !g_f9_pressed.exchange(true) && IsCtrlPressed())
            {
                g_ctrl_f9_consumed = true;
                PostRecordingControlMessage(kToggleRecordingMessage, CurrentLockTicket());
                return 1;
            }
            if (up)
            {
                g_f9_pressed = false;
                if (g_ctrl_f9_consumed.exchange(false))
                    return 1;
            }
        }
    }
    else if (active_before == HoldShortcut::None && down)
    {
        if (mode == VoiceInput::HotkeyMode::RCtrlRAlt && key->vkCode == VK_RMENU && g_rctrl_pressed)
            ActivateHoldShortcut(HoldShortcut::RCtrlRAlt);
        else if (mode == VoiceInput::HotkeyMode::CtrlWin && (key->vkCode == VK_LWIN || key->vkCode == VK_RWIN) &&
                 IsCtrlPressed())
            ActivateHoldShortcut(HoldShortcut::CtrlWin);
        else if (mode == VoiceInput::HotkeyMode::RAlt && key->vkCode == VK_RMENU)
            ActivateHoldShortcut(HoldShortcut::RAlt);
    }
    else if (active_before != HoldShortcut::None && up && !IsHoldShortcutPressed(active_before))
    {
        g_active_hold_shortcut = HoldShortcut::None;
        ReleaseHoldShortcut();
    }

    // 长按类方式（含按住鼠标中键）录音时按空格锁定。只有在长按进行中碰到空格才去读一次配置，
    // 平时的按键不经过配置锁。
    const HoldShortcut active_now = g_active_hold_shortcut.load();
    if (key->vkCode == VK_SPACE && active_now != HoldShortcut::None && GetConfiguredVoiceInput().hotkey_hold_space_lock)
    {
        if (down)
            RequestLock();
        return 1;
    }

    // 组合键按书写顺序触发（先 Ctrl，后 Win/RAlt），只屏蔽第二个键的完整
    // 按下/抬起周期。这样既不会打开开始菜单或触发 Alt 行为，也不会制造粘键。
    const bool suppress_ralt = key->vkCode == VK_RMENU && g_suppress_ralt_until_up;
    const bool suppress_win = (key->vkCode == VK_LWIN || key->vkCode == VK_RWIN) && g_suppress_win_until_up;
    if (up && key->vkCode == VK_RMENU)
        g_suppress_ralt_until_up = false;
    if (up && (key->vkCode == VK_LWIN || key->vkCode == VK_RWIN))
        g_suppress_win_until_up = false;
    if (suppress_ralt || suppress_win)
        return 1;
    return CallNextHookEx(g_keyboard_hook, code, wparam, lparam);
}

// 两种鼠标中键方式的低级鼠标钩子。系统里每一次鼠标移动都会先经过这里，所以除了中键的按下和抬起
// 之外什么都不看，判定只读几个 atomic，要做的事一律 PostMessage 给控制线程。
LRESULT CALLBACK HandleMouseHook(int code, WPARAM wparam, LPARAM lparam)
{
    if (code != HC_ACTION || (wparam != WM_MBUTTONDOWN && wparam != WM_MBUTTONUP))
        return CallNextHookEx(g_mouse_hook, code, wparam, lparam);
    const auto *mouse = reinterpret_cast<const MSLLHOOKSTRUCT *>(lparam);
    // 别的程序注入的中键事件（手势软件、远程控制）不是用户在按鼠标，原样放行，也不动配对标记。
    if (!mouse || (mouse->flags & (LLMHF_INJECTED | LLMHF_LOWER_IL_INJECTED)) != 0)
        return CallNextHookEx(g_mouse_hook, code, wparam, lparam);

    const VoiceInput::HotkeyMode mode = g_hotkey_mode.load(std::memory_order_acquire);
    if (wparam == WM_MBUTTONUP)
    {
        // 只吞自己吞过按下的那一次抬起；按下已经放行的抬起必须跟着放行。
        if (!g_mbutton_swallowed.exchange(false))
            return CallNextHookEx(g_mouse_hook, code, wparam, lparam);
        if (g_active_hold_shortcut.load() == HoldShortcut::MouseMiddle)
        {
            // 松开中键结束录音；已经用空格锁定的话 ReleaseHoldShortcut 什么都不做，等下一次按中键。
            g_active_hold_shortcut = HoldShortcut::None;
            ReleaseHoldShortcut();
        }
        return 1;
    }

    // WM_MBUTTONDOWN
    const bool recording = g_recording.load();
    const bool ime_active = g_ime_active.load();
    const bool mouse_mode = VoiceInput::IsMouseHotkeyMode(mode);
    // 输入法没激活、也没有录音要收：中键是别的程序的，原样放行。正在录音时即使输入法已经失活，
    // 中键也要能把这次录音结束掉。
    if (!mouse_mode || (!ime_active && !recording))
    {
        g_mbutton_swallowed = false;
        return CallNextHookEx(g_mouse_hook, code, wparam, lparam);
    }
    g_mbutton_swallowed = true;
    if (mode == VoiceInput::HotkeyMode::MouseMiddleToggle)
    {
        // 录音中这条 Toggle 绑定当前会话，只会结束这一次录音；空闲时由控制线程决定开始。
        PostRecordingControlMessage(kToggleRecordingMessage, CurrentLockTicket());
    }
    else if (!ime_active)
    {
        // 按住说话，但输入法已经失活：不能再开始新的录音，这次按下只负责结束正在进行的那次。
        PostRecordingControlMessage(kStopRecordingMessage, CurrentLockTicket());
    }
    else
    {
        // 与长按键盘快捷键同一套逻辑：没有锁定就开始，已经锁定就结束。
        ActivateHoldShortcut(HoldShortcut::MouseMiddle);
    }
    return 1;
}

struct RecognitionResult
{
    std::string text;
    std::string error;
};

// 录完才识别的模型（Fun-ASR-Nano）走这里；能边录边出字的模型在录音时就开了 StreamingSession。
// 识别只在本机做，没有任何云端识别。
RecognitionResult Recognize(const std::vector<float> &samples, const VoiceInputConfig &config)
{
    local_asr::RecognitionResult local = local_asr::Recognize(samples, config.local_asr_model, config.language);
    return {std::move(local.text), std::move(local.error)};
}

// 用户的纠正词表（识别成 A 时自动改成 B）。出字的三个位置都经过这里：识别中的文字、识别最终文本、
// 润色结果。
std::string ApplyCorrections(const std::string &text)
{
    return VoiceCorrections::ApplyCurrent(text);
}

bool ShouldPolish(const std::string &text, const VoiceInputConfig &config, const AiServiceConfig &ai_service)
{
    // 开关开着，且 [ai_service] 当前服务商的地址（规范化之后）和模型都填了才润色：没有任何内置地址可退回去用。
    return config.polish_text && !text.empty() && AiService::Resolve(ai_service).Usable();
}

// 诊断日志里只留失败的类别，以及不可能带着口述内容的那部分细节：连不上、超时这类本地错误原样记，
// 服务端拒绝只记状态码（错误说明里可能回显请求），形状不对的回复整个不记（那就是模型输出）。
std::wstring DescribePolishFailure(const ChatCompletions::Result &reply)
{
    switch (reply.failure)
    {
    case ChatCompletions::Failure::Request:
        return L"request: " + string_to_wstring(reply.detail);
    case ChatCompletions::Failure::Network:
        return L"network: " + string_to_wstring(reply.detail);
    case ChatCompletions::Failure::Timeout:
        return L"timeout";
    case ChatCompletions::Failure::Cancelled:
        return L"cancelled";
    case ChatCompletions::Failure::TooLarge:
        return L"response too large";
    case ChatCompletions::Failure::Status: {
        // FetchContent 把它写成「HTTP 401：服务端的说明」，只留冒号前面的状态码。
        const std::string separator = "：";
        return L"status: " + string_to_wstring(reply.detail.substr(0, reply.detail.find(separator)));
    }
    case ChatCompletions::Failure::InvalidJson:
        return L"reply is not json";
    case ChatCompletions::Failure::NoContent:
        return L"reply has no content";
    case ChatCompletions::Failure::EmptyContent:
        return L"reply is empty";
    case ChatCompletions::Failure::None:
        break;
    }
    return L"unknown";
}

// 润色失败（连不上、超时、被拒绝、回复为空或全是思考）一律回退原文。voice_session 用来在用户
// 取消这次语音之后尽早放弃请求。
std::string Polish(const std::string &text, const VoiceInputConfig &config, const AiServiceConfig &ai_service,
                   std::uint64_t voice_session)
{
    if (!ShouldPolish(text, config, ai_service))
        return text;
    const AiService::Resolved resolved = AiService::Resolve(ai_service);
    const std::string endpoint = ChatProtocol::NormalizeEndpoint(resolved.kind, resolved.endpoint);
    const std::wstring provider_name = string_to_wstring(ChatProtocol::ProviderOfKind(resolved.kind));
    std::string payload;
    try
    {
        payload = VoiceInput::BuildPolishRequestBody(resolved.kind, resolved.model, config, text);
    }
    catch (const std::exception &)
    {
        DIAG_LOGF(L"voice: polish failed (request body), committing original asr text");
        return text;
    }
    const ChatCompletions::Result reply = ChatCompletions::FetchContent(
        resolved.kind, endpoint, resolved.token, payload, kPolishTimeoutMs,
        [voice_session] { return g_voice_session.load() != voice_session; }, resolved.force_direct);
    if (!reply.content)
    {
        DIAG_LOGF(L"voice: polish failed ({}), provider={}, committing original asr text", DescribePolishFailure(reply),
                  provider_name);
        return text;
    }
    std::string polished = ChatProtocol::StripReasoning(*reply.content);
    const auto is_space = [](char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; };
    while (!polished.empty() && is_space(polished.back()))
        polished.pop_back();
    std::size_t leading = 0;
    while (leading < polished.size() && is_space(polished[leading]))
        ++leading;
    polished.erase(0, leading);
    if (polished.empty())
    {
        // 整段都是思考（剥完为空）或只有空白：按失败处理。
        DIAG_LOGF(L"voice: polish failed (reply is empty after stripping reasoning), provider={}, committing "
                  L"original asr text",
                  provider_name);
        return text;
    }
    return polished;
}

// Returns the number of characters whose Unicode down/up pair was accepted by
// SendInput. A zero or short count stops injection immediately; callers must
// not replay the text automatically because a prefix may already be in the
// field.
std::size_t SendTextViaSendInput(const std::wstring &text)
{
#ifdef MSIME_VOICE_CONTROL_TEST
    return VoiceInput::Detail::InjectText(text);
#else
    return VoiceInput::SendUnicodeTextWith(text, [](wchar_t ch) -> UINT {
        INPUT input[2]{};
        input[0].type = INPUT_KEYBOARD;
        input[0].ki.wScan = ch;
        input[0].ki.dwFlags = KEYEVENTF_UNICODE;
        input[1] = input[0];
        input[1].ki.dwFlags |= KEYEVENTF_KEYUP;
        return SendInput(2, input, sizeof(INPUT));
    });
#endif
}

// 发 count 次退格（VK_BACK 的按下/抬起对），返回成功发出的次数。和打字走同一条 SendInput 通道，次数
// 对不上（UIPI 把注入截断）就让调用方停手。退格键不是 Unicode 注入，不会被本输入法的 VK_PACKET 重映射
// 碰到；本输入法在没有组合时也不吃退格（见 windows/src/.../CompositionProcessorEngine_KeyClassify.cpp），
// 边说边打字时输入框里是已上屏的普通文字、没有组合，所以退格就删普通文字。
std::size_t SendBackspaces(std::size_t count)
{
#ifdef MSIME_VOICE_CONTROL_TEST
    return VoiceInput::Detail::InjectBackspaces(count);
#else
    std::size_t sent = 0;
    for (std::size_t i = 0; i < count; ++i)
    {
        INPUT input[2]{};
        input[0].type = INPUT_KEYBOARD;
        input[0].ki.wVk = VK_BACK;
        input[1] = input[0];
        input[1].ki.dwFlags = KEYEVENTF_KEYUP;
        if (SendInput(2, input, sizeof(INPUT)) != 2)
        {
            break;
        }
        ++sent;
    }
    return sent;
#endif
}

bool IsLiveCommitMode(const VoiceInputConfig &config)
{
    return config.commit_mode == "live";
}

// 真实出口：走 SendInput（Unicode + VK_BACK）打字/退格，目标核对走 IsTargetCurrentFast。
struct SendInputLiveSink : VoiceInput::LiveTypeSink
{
    explicit SendInputLiveSink(const VoiceInput::Target &target) : target_(target)
    {
    }
    bool TargetCurrent() override
    {
        return VoiceInput::IsTargetCurrentFast(target_);
    }
    std::size_t SendBackspaces(std::size_t count) override
    {
        return ::SendBackspaces(count);
    }
    std::size_t SendText(const std::wstring &text) override
    {
        return SendTextViaSendInput(text);
    }
    const VoiceInput::Target &target_;
};

bool CopyUnicodeTextToClipboard(const std::wstring &text)
{
    const SIZE_T bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!memory)
    {
        return false;
    }
    void *destination = GlobalLock(memory);
    if (!destination)
    {
        GlobalFree(memory);
        return false;
    }
    memcpy(destination, text.c_str(), bytes);
    GlobalUnlock(memory);

    // Allocate and fill before touching the shared clipboard. Open/Empty can
    // still fail, but no previous clipboard content is cleared merely because
    // allocation or locking failed.
    if (!OpenClipboard(nullptr))
    {
        GlobalFree(memory);
        return false;
    }
    if (!EmptyClipboard())
    {
        CloseClipboard();
        GlobalFree(memory);
        return false;
    }
    if (!SetClipboardData(CF_UNICODETEXT, memory))
    {
        GlobalFree(memory);
        CloseClipboard();
        return false;
    }
    CloseClipboard();
    return true;
}

// Immediate, no-COM route check used inside the send lock right before
// delivery: the captured client/epoch/focus token must still be the current
// active pipe route. The full UIA capture already ran outside the lock.
bool IsPipeRouteCurrent(const VoiceInput::Target &target)
{
    if (target.client == 0 || target.epoch == 0)
    {
        return false;
    }
    const PipeClientActivation active = GetActivePipeClient();
    if (active.client_id != target.client || active.epoch != target.epoch || active.focus_token != target.focus_token)
    {
        return false;
    }
    // An attested target is the field TSF reported; it stays current only
    // while that client still reports the same, still editable, field.
    return !target.tsf_attested ||
           (active.focus_field_known && active.focus_field_editable && active.focus_field_serial == target.tsf_field);
}

// SendInput fallback guarded by a final no-COM re-validation. On failure the
// caller routes the text to the card; nothing is auto-copied here.
bool FastVerifiedSendInput(const std::wstring &text, const VoiceInput::Target &target)
{
    // Same gate as every other delivery path: a bound route must still be the
    // active client/epoch/focus-token route, not just the same focused control.
    if (!VoiceInput::IsTargetCurrentFast(target) || (VoiceInput::HasBoundRoute(target) && !IsPipeRouteCurrent(target)))
    {
        return false;
    }
    const std::size_t delivered = SendTextViaSendInput(text);
    return !text.empty() && delivered == text.size();
}

// Ctrl+V delivery. The re-verification wait happens before the clipboard is
// touched so a focus change observed during the wait routes to the card without
// ever mutating the clipboard. After the wait, session/target (and the bound
// route when present) are re-verified, then copy and immediately paste; a
// failed copy falls back to the original SendInput delivery, itself re-verified
// before sending. There remains an unavoidably short window between the check
// and the paste where the foreground can change - neither of these is an atomic
// cross-process transaction - so absolute delivery into the exact field cannot
// be guaranteed; in that race the text may be pasted into the newly focused
// field instead of withheld.
// A short SendInput for Ctrl+V leaves only a prefix of the four events in the
// input stream. Release the keys that are still down in reverse order. This is
// best-effort cleanup only; it never turns a failed paste into success.
void ReleasePartiallyInjectedCtrlV(const VoiceInput::CtrlVInjectionOutcome &outcome)
{
    INPUT cleanup[2]{};
    UINT count = 0;
    if (outcome.v_key_down)
    {
        cleanup[count].type = INPUT_KEYBOARD;
        cleanup[count].ki.wVk = 'V';
        cleanup[count].ki.dwFlags = KEYEVENTF_KEYUP;
        ++count;
    }
    if (outcome.ctrl_key_down)
    {
        cleanup[count].type = INPUT_KEYBOARD;
        cleanup[count].ki.wVk = VK_CONTROL;
        cleanup[count].ki.dwFlags = KEYEVENTF_KEYUP;
        ++count;
    }
    if (count != 0)
    {
        SendInput(count, cleanup, sizeof(INPUT));
    }
}

bool CommitCtrlVViaClipboard(const std::wstring &text, const VoiceInput::Target &target, std::uint64_t voice_session)
{
    if (!VoiceInput::IsTargetCurrentFast(target))
    {
        return false;
    }
    // Let the focused app settle, then re-verify before any clipboard mutation.
    Sleep(30);
    const bool target_ok = g_voice_session == voice_session && VoiceInput::IsTargetCurrentFast(target) &&
                           (!VoiceInput::HasBoundRoute(target) || IsPipeRouteCurrent(target));
    if (!target_ok)
    {
        return false;
    }
    if (!CopyUnicodeTextToClipboard(text))
    {
        return FastVerifiedSendInput(text, target);
    }
    INPUT inputs[4]{};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = VK_CONTROL;
    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = 'V';
    inputs[2].type = INPUT_KEYBOARD;
    inputs[2].ki.wVk = 'V';
    inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;
    inputs[3].type = INPUT_KEYBOARD;
    inputs[3].ki.wVk = VK_CONTROL;
    inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;
    const UINT injected = SendInput(4, inputs, sizeof(INPUT));
    const VoiceInput::CtrlVInjectionOutcome outcome = VoiceInput::ClassifyCtrlVInjection(injected);
    if (outcome.delivered)
    {
        return true;
    }
    ReleasePartiallyInjectedCtrlV(outcome);
    return false;
}

// 录音期间就能出字的识别：流式模型，以及 VAD 断句的伪流式模型。
bool UsesStreamingAsr(const VoiceInputConfig &config)
{
    return local_asr::SupportsStreaming(config.local_asr_model);
}

bool ShouldStreamInlinePreedit(const VoiceInputConfig &config)
{
    return config.stream_inline_preedit && UsesStreamingAsr(config) && config.commit_mode == "tsf";
}

// The TSF client id is a PID<<32|TID of the IME thread inside either the
// foreground host process or the process that owns the focused child window.
// A cross-process embedded Edit is valid: its focus PID/TID may differ from the
// foreground host, but the pair must match exactly. Re-query the live
// foreground and focus identity here so a stale snapshot cannot bind a route;
// a background or foreign TIP stays unbound and the result goes to the card.
bool IsForegroundPipeClient(const VoiceInput::Target &target, std::uint64_t client_id)
{
    if (client_id == 0 || target.process == 0 || target.focus_process == 0 || target.thread == 0 ||
        target.foreground == 0 || target.focus == 0)
    {
        return false;
    }
    const HWND foreground = GetForegroundWindow();
    if (!foreground || foreground != reinterpret_cast<HWND>(target.foreground))
    {
        return false;
    }
    DWORD foreground_process = 0;
    const DWORD foreground_thread = GetWindowThreadProcessId(foreground, &foreground_process);
    if (!foreground_thread || foreground_process == 0)
    {
        return false;
    }
    const HWND focus = reinterpret_cast<HWND>(target.focus);
    if (!IsWindow(focus) || GetAncestor(focus, GA_ROOT) != foreground)
    {
        return false;
    }
    DWORD focus_process = 0;
    const DWORD focus_thread = GetWindowThreadProcessId(focus, &focus_process);
    if (!focus_thread || focus_process == 0 || foreground_process != target.process ||
        focus_process != target.focus_process || focus_thread != target.thread)
    {
        return false;
    }
    // Ask the focus window's own thread. For a cross-process embedded Edit the
    // foreground host thread does not own that focus; the live foreground
    // window and the root-ancestor check above still tie this focus to it.
    GUITHREADINFO info{sizeof(info)};
    if (!GetGUIThreadInfo(focus_thread, &info) || info.hwndFocus != focus)
    {
        return false;
    }
    const std::uint32_t client_pid = static_cast<std::uint32_t>(client_id >> 32);
    const DWORD client_thread = static_cast<DWORD>(client_id & 0xFFFFFFFFull);
    return VoiceInput::PipeClientMatchesForeground(target, client_pid, client_thread, foreground_thread);
}

// Capture a value-only target snapshot and bind the current TSF pipe
// client/epoch/focus token when that client belongs to the captured foreground
// host or the focused child route. The COM/UIA work happens in the platform
// adapter and must always run outside g_send_mutex.
//
// When that bound client reported an editable focused document for this focus
// token, TSF decides: the target is editable and the TSF field serial is its
// identity. This is the document the voice preview and commit are written into,
// so UIA's view of the host (an empty tree under WebView2 visual hosting, a
// UIA element in another process than the focused HWND, a Chromium tree that is
// still being built) no longer decides it. A missing or read-only TSF report
// leaves the UIA verdict in place, exactly as before attestation existed.
VoiceInput::Target CaptureVoiceTarget()
{
    VoiceInput::Target target = VoiceInput::CaptureTarget();
    const PipeClientActivation active = GetActivePipeClient();
    if (active.client_id != 0 && active.epoch != 0 && IsForegroundPipeClient(target, active.client_id))
    {
        target.client = active.client_id;
        target.epoch = active.epoch;
        target.focus_token = active.focus_token;
        if (active.focus_field_known && active.focus_field_editable)
        {
            target.editable = true;
            target.tsf_attested = true;
            target.tsf_field = active.focus_field_serial;
        }
    }
    return target;
}

VoiceInput::CommitMode NormalizeCommitMode(const std::string &mode)
{
    if (mode == "sendinput")
    {
        return VoiceInput::CommitMode::SendInput;
    }
    if (mode == "ctrl_v")
    {
        return VoiceInput::CommitMode::CtrlV;
    }
    return VoiceInput::CommitMode::Tsf;
}

// In-lock, no-COM re-validation of a bound route: the owner target must still be
// the current editable focus and its client/epoch/focus token must still be the
// active pipe route. When either fails the composition must not be messaged --
// a stale client/epoch pair could forward the message to a field the user
// clicked into after recording started.
bool OwnerRouteValid(const VoiceInput::Target &owner)
{
    return VoiceInput::IsTargetCurrentFast(owner) && IsPipeRouteCurrent(owner);
}

// Voice-composition messages only ever go to the bound owner route after a
// final fast+route re-check, so a stale owner is never deliberately addressed.
// The check and the pipe write are not one cross-process transaction; a focus
// change in that window can still race the delivery.
bool SendVoiceCompositionToOwner(const VoiceInput::Target &owner, UINT msg_type, const std::wstring &text)
{
    if (owner.client == 0 || owner.epoch == 0 || !OwnerRouteValid(owner))
    {
        return false;
    }
    if (msg_type == Global::DataFromServerMsgTypeToTsfWorkerThread::CancelVoiceComposition)
    {
        return SendToTsfWorkerThreadClientViaNamedpipe(owner.client, owner.epoch, msg_type, L"");
    }
    return SendVoiceCompositionToTsfWorker(owner.client, owner.epoch, msg_type, text);
}

void PushInlinePreedit(const std::wstring &text)
{
    if (!g_stream_inline_this_session.load() || !g_recording.load())
    {
        return;
    }
    if (text.empty() || text == g_last_inline_preedit)
    {
        return;
    }
    // Updates only go to the original composition owner once it still is the
    // current editable focus with a live route; otherwise the stream stops and
    // a new field the user clicked into is never targeted. Keep the owner when
    // the check fails: a Win+. round-trip advances only the generation while
    // the DLL retains the composition, so the owner is still the only route
    // that can cancel it later. Update/Commit stay strictly re-verified.
    if (!OwnerRouteValid(g_inline_owner))
    {
        return;
    }
    if (SendVoiceCompositionToOwner(g_inline_owner,
                                    Global::DataFromServerMsgTypeToTsfWorkerThread::UpdateVoiceComposition, text))
    {
        g_last_inline_preedit = text;
    }
    else
    {
        // The route refused this update. Leave teardown to the cancellation or
        // commit path, which reconciles the captured identity outside the lock.
        g_last_inline_preedit.clear();
    }
}

// Retry budget for binding the inline owner after recording has started. Only
// the recognition callback thread of one session touches it.
struct InlineLateBind
{
    int attempts = 0;
    ULONGLONG last_attempt = 0;
};

// Start binds the inline owner once. If that capture found no bound route yet
// (the client was still activating, or its focus state had not arrived), retry
// from the first few recognition results instead of showing the whole session
// on the overlay. The capture runs outside g_send_mutex like every other one;
// the bind is re-validated under it and only while this session still records.
void TryLateBindInlineOwner(std::uint64_t voice_session, InlineLateBind &state)
{
    constexpr int kMaxAttempts = 5;
    constexpr ULONGLONG kRetryIntervalMs = 300;
    if (g_stream_inline_this_session.load() || !g_recording.load() || state.attempts >= kMaxAttempts)
    {
        return;
    }
    const ULONGLONG now = GetTickCount64();
    if (state.attempts != 0 && now - state.last_attempt < kRetryIntervalMs)
    {
        return;
    }
    ++state.attempts;
    state.last_attempt = now;
    const VoiceInput::Target owner = CaptureVoiceTarget();
    std::lock_guard<std::mutex> send_lock(g_send_mutex);
    if (g_voice_session != voice_session || !g_recording.load() || g_stream_inline_this_session.load() ||
        owner.client == 0 || owner.epoch == 0 || !OwnerRouteValid(owner))
    {
        return;
    }
    g_inline_owner = owner;
    g_inline_owner_session = voice_session;
    g_last_inline_preedit.clear();
    g_stream_inline_this_session.store(true);
    // From here the text goes into the field; the overlay keeps only the level.
    g_overlay.set_show_transcript(false);
    g_overlay.set_transcript(L"");
}

// Shared teardown of the inline preedit state. Must be called under g_send_mutex.
void ResetInlinePreeditState()
{
    g_inline_owner = VoiceInput::Target{};
    g_inline_owner_session = 0;
    g_last_inline_preedit.clear();
    g_stream_inline_this_session.store(false);
}

// Cancellation-only reconciliation. `current` was captured outside
// g_send_mutex. The focus generation is deliberately ignored here: a Win+.
// round-trip bumps it while the DLL keeps the composition and pipe epoch. Every
// other SameTarget field, including the UIA runtime ID and the full client /
// epoch / focus-token route, must still match, and the captured target must
// still pass the no-COM fast window check with the old route still active.
// Must be called under g_send_mutex. The local owner is cleared on both a sent
// cancel and an identity mismatch, so it can never be reused for a new field.
void CancelInlinePreeditFor(const VoiceInput::Target &current)
{
    if (g_inline_owner.client != 0 && g_inline_owner.epoch != 0 &&
        VoiceInput::SameCompositionOwner(g_inline_owner, current) && VoiceInput::IsTargetCurrentFast(current) &&
        IsPipeRouteCurrent(g_inline_owner))
    {
        SendToTsfWorkerThreadClientViaNamedpipe(g_inline_owner.client, g_inline_owner.epoch,
                                                Global::DataFromServerMsgTypeToTsfWorkerThread::CancelVoiceComposition,
                                                L"");
    }
    ResetInlinePreeditState();
}

// Control-thread cancellation: take one current target outside the lock, then
// re-identify the owner under the lock before messaging its old route.
// `expected_session` == 0 is the explicit cancel path, which owns the current
// composition even after the UI has already advanced the session. A non-zero
// value is the generic invalidation guard. The owner snapshot prevents a newer
// composition bound during the UIA capture from receiving this cancel.
bool CancelInlinePreeditOnControlThread(std::uint64_t expected_session)
{
    VoiceInput::Target owner;
    std::uint64_t owner_session = 0;
    {
        std::lock_guard<std::mutex> lock(g_send_mutex);
        owner = g_inline_owner;
        owner_session = g_inline_owner_session;
    }
    if (owner.client == 0 || owner.epoch == 0)
    {
        return false;
    }
    if (expected_session != 0 && (owner_session != expected_session || g_voice_session != expected_session))
    {
        return false;
    }
    const VoiceInput::Target current = CaptureVoiceTarget();
    std::lock_guard<std::mutex> lock(g_send_mutex);
    if ((expected_session != 0 && g_voice_session != expected_session) || g_inline_owner_session != owner_session ||
        !VoiceInput::SameCompositionOwner(owner, g_inline_owner))
    {
        return false;
    }
    CancelInlinePreeditFor(current);
    return true;
}

// Delivers through the captured commit route, never a freshly picked active
// client: the destination was decided when the target snapshot was taken.
// Returns the number of UTF-16 units successfully delivered. Each chunk starts
// only after the route is re-verified (fast focus + live pipe); when delivery
// stops, everything up to the returned offset is already in the field. The
// caller shows the full original on the card and never replays any part,
// because automatic replay would duplicate the delivered prefix.
// Must be called under g_send_mutex.
std::size_t SendTextViaTsf(const std::wstring &text, const VoiceInput::Target &route)
{
    if (text.empty() || route.client == 0 || route.epoch == 0)
    {
        return 0;
    }
    constexpr size_t maxCharsPerPacket =
        (sizeof(((FanyImeNamedpipeDataToTsfWorkerThread *)nullptr)->data) / sizeof(wchar_t)) - 1;
    size_t offset = 0;
    while (offset < text.size())
    {
        if (!OwnerRouteValid(route))
        {
            break;
        }
        const size_t chunkLen = (std::min)(maxCharsPerPacket, text.size() - offset);
        if (!SendToTsfWorkerThreadClientViaNamedpipe(route.client, route.epoch,
                                                     Global::DataFromServerMsgTypeToTsfWorkerThread::InsertText,
                                                     text.substr(offset, chunkLen)))
        {
            break;
        }
        offset += chunkLen;
    }
    return offset;
}

// TSF/InsertText 出口：把稳定文字经 worker 的 InsertText opcode 直接提交进输入框（绕过 DLL 对注入
// VK_PACKET 的重映射，中英文都原样上屏、没有下划线）。这条通道一个退格都不发——LiveTypist 用
// allow_backspace=false 构造，真要改口就 detach；SendBackspaces 永远返回 0 只是兜底，正常到不了。
// 目标核对走 OwnerRouteValid（当前焦点 + 活管道路由），路由中途丢了就让 LiveTypist detach，剩余走卡片。
struct TsfLiveSink : VoiceInput::LiveTypeSink
{
    explicit TsfLiveSink(const VoiceInput::Target &route) : route_(route)
    {
    }
    bool TargetCurrent() override
    {
        return OwnerRouteValid(route_);
    }
    std::size_t SendBackspaces(std::size_t /*count*/) override
    {
        return 0; // TSF 通道不退格；allow_backspace=false 的 LiveTypist 不会调用它。
    }
    std::size_t SendText(const std::wstring &text) override
    {
        return SendTextViaTsf(text, route_);
    }
    const VoiceInput::Target &route_;
};

// 没有可打字的目标时，两次重新取目标之间至少隔这么久。
constexpr auto kLiveRecaptureInterval = std::chrono::milliseconds(250);

bool LiveSessionCurrentLocked(std::uint64_t voice_session)
{
    return g_live.active && g_live.session == voice_session && g_voice_session == voice_session;
}

// 把刚采集到的目标绑定为「边说边打字」当前的输入框。必须在 g_send_mutex 下调用。目标不可编辑、已经不是
// 当前焦点、或正是刚被拦下注入的那个，就不绑（返回 false）。通道在这里定：本输入法正通过活管道服务这个框
// （和 TSF 上屏同一个判据：client/epoch/焦点 token 仍是当前活动路由）就走 TSF/InsertText，否则走 SendInput。
bool LiveBindTargetLocked(const VoiceInput::Target &target)
{
    if (!VoiceInput::IsTargetCurrentFast(target))
    {
        return false;
    }
    if (g_live.has_blocked && VoiceInput::SameTarget(g_live.blocked, target))
    {
        return false;
    }
    const bool has_live_route = target.client != 0 && target.epoch != 0 && IsPipeRouteCurrent(target);
    g_live.channel = VoiceInput::ChooseLiveChannel(has_live_route);
    g_live.target = target;
    g_live.bound = true;
    g_live.has_blocked = false;
    // TSF 通道不退格（allow_backspace=false）；SendInput 通道可退格改口。之前打进别的框的字在这里封存。
    g_live.typist.Bind(g_live.channel != VoiceInput::LiveTypeChannel::Tsf);
    return true;
}

void LiveUnbindLocked()
{
    g_live.typist.Unbind();
    g_live.bound = false;
}

// 把 desired 增量地打进当前绑定的输入框。必须在 g_send_mutex 下调用。封存/退格/打字的规划都在 LiveTypist
// 里，这里按当前通道接上真实出口。final=true（结束补齐）时 TSF 通道不再回退不稳定尾部——录音已结束、文字
// 已定稿，要把之前留着的尾巴补上。
// 返回 false = 现在没有可打字的目标（没绑着，或绑着的已经不是光标所在的框），调用方到锁外重新取目标再试。
bool LiveTypeLocked(const std::wstring &desired, bool is_final)
{
    if (!g_live.bound)
    {
        return false;
    }
    const bool tsf = g_live.channel == VoiceInput::LiveTypeChannel::Tsf;
    // 先核对目标：光标已经离开这个框就解绑（哪怕这一版没有新字要打），之后说的字不再往它身上打。
    if (!(tsf ? OwnerRouteValid(g_live.target) : VoiceInput::IsTargetCurrentFast(g_live.target)))
    {
        LiveUnbindLocked();
        return false;
    }
    VoiceInput::LiveTypeOutcome outcome = VoiceInput::LiveTypeOutcome::Idle;
    if (tsf)
    {
        // TSF 通道不退格：录音期间只打「回退掉不稳定尾部后」的稳定前缀；结束补齐时打全文。
        const std::wstring stable =
            is_final ? desired : VoiceInput::HoldBackUnstableTail(desired, g_live.correction_from);
        TsfLiveSink sink(g_live.target);
        outcome = g_live.typist.Update(stable, sink);
    }
    else
    {
        SendInputLiveSink sink(g_live.target);
        outcome = g_live.typist.Update(desired, sink);
    }
    if (g_live.typist.TakeRevisionDropped())
    {
        // 诊断：识别文本改了已经打进去的字，而这条通道改不了口（TSF 不退格；或要删的尾部跨了代理对/换行）。
        // 已打入的原样留下、新字接着往后打。只记长度，绝不记转写内容。
        DIAG_LOGF(L"voice: live typing kept an unrevisable span and continued after it (channel={}, sealed={} "
                  L"units, desired={} units)",
                  tsf ? L"tsf" : L"sendinput", g_live.typist.sealed(), desired.size());
    }
    switch (outcome)
    {
    case VoiceInput::LiveTypeOutcome::TargetLost:
        LiveUnbindLocked();
        return false;
    case VoiceInput::LiveTypeOutcome::Blocked:
        if (!tsf)
        {
            // 注入被系统拦下（多半是 UIPI）：这个目标打不进去，焦点换走之前别再试。
            g_live.blocked = g_live.target;
            g_live.has_blocked = true;
        }
        LiveUnbindLocked();
        return false;
    default:
        return true;
    }
}

// 「边说边打字」每来一版识别文本、以及结束补齐时调用，把还没打出去的字打进**光标此刻所在**的输入框。
// 不持 g_send_mutex 调用：绑着的框已经不是光标所在的框时，要到锁外重新取目标（跨进程 UIA 查询，慢），取到
// 可输入的框就绑上并把攒着的字补进去；取不到（光标不在任何可输入的框里）就先攒着。录音期间重新取目标有
// 节流，结束补齐时不节流、必定再取一次。
void LiveTypeFollow(std::uint64_t voice_session, const std::wstring &desired, bool is_final)
{
    {
        std::lock_guard<std::mutex> send_lock(g_send_mutex);
        if (!LiveSessionCurrentLocked(voice_session) || (g_live.finalizing && !is_final))
        {
            return;
        }
        g_live.last_desired = desired;
        g_live.finalizing = g_live.finalizing || is_final;
        if (LiveTypeLocked(desired, is_final))
        {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (!is_final && now < g_live.next_capture)
        {
            return;
        }
        g_live.next_capture = now + kLiveRecaptureInterval;
    }
    // The capture performs the cross-process UIA query and must run outside the send lock.
    const VoiceInput::Target target = CaptureVoiceTarget();
    std::lock_guard<std::mutex> send_lock(g_send_mutex);
    if (!LiveSessionCurrentLocked(voice_session))
    {
        return;
    }
    if (!g_live.bound && !LiveBindTargetLocked(target))
    {
        return;
    }
    LiveTypeLocked(g_live.last_desired, g_live.finalizing);
}

bool IsBlankText(const std::wstring &text)
{
    return std::all_of(text.begin(), text.end(), [](wchar_t unit) {
        return unit == L' ' || unit == L'\t' || unit == L'\r' || unit == L'\n' || unit == 0x3000;
    });
}

// 「边说边打字」结束时的收尾：把最后一段文字补到光标所在的输入框里（和录音期间同一套增量规则），然后收起
// 提示条。到结束都没能送进任何输入框的部分（光标一直不在可输入的框里，或注入被系统拦下）交给结果卡片——
// 文字不丢；已经打进输入框的不再在卡片里重复。这个方式不润色、不出现「处理中」。
void FlushLiveTyping(const std::string &utf8, std::uint64_t voice_session)
{
    const std::wstring text = string_to_wstring(utf8);
    LiveTypeFollow(voice_session, text, /*is_final=*/true);
    std::lock_guard<std::mutex> send_lock(g_send_mutex);
    if (g_voice_session != voice_session)
    {
        return;
    }
    const std::wstring undelivered =
        g_live.active && g_live.session == voice_session ? g_live.typist.Undelivered(text) : text;
    g_overlay.set_compact_status(WaveOverlay::CompactStatus::None);
    g_overlay.set_actions_visible(false);
    g_overlay.hide();
    g_overlay.set_transcript(L"");
    if (!IsBlankText(undelivered))
    {
        g_result_card.show(voice_session, undelivered);
    }
}

void CommitRecognizedText(const std::string &utf8, const VoiceInputConfig &config, bool stream_inline,
                          const VoiceInput::Target &stop_target, std::uint64_t voice_session)
{
    const std::wstring text = string_to_wstring(utf8);
    if (text.empty())
    {
        return;
    }
    if (g_voice_session.load() != voice_session)
    {
        return; // Cheap pre-check; the authoritative one runs inside the lock.
    }
    // The final target must be captured outside the send lock: the UIA
    // cross-process query is slow and the lock stays lean (no COM under it).
    const VoiceInput::Target final_target = CaptureVoiceTarget();

    std::lock_guard<std::mutex> send_lock(g_send_mutex);
    if (g_voice_session != voice_session)
    {
        return;
    }

    VoiceInput::VoiceCommitContext ctx;
    ctx.same_target = VoiceInput::CanCommitToTarget(stop_target, final_target);
    // Last in-lock, no-COM gate: the final target must still be the current
    // editable focus and its bound route (when present) still the active pipe
    // route. A target that moved while the UIA capture ran keeps the card.
    ctx.fast_valid = VoiceInput::IsTargetCurrentFast(final_target) &&
                     (!VoiceInput::HasBoundRoute(final_target) || IsPipeRouteCurrent(final_target));
    ctx.stream_inline_this_session = stream_inline;
    // 用 SameCompositionOwner 而不是严格的 SameTarget：录音开始绑定 inline 预编辑的那一刻起，到识别出
    // 最终文字（流式 Finish 补 1.2 秒静音 + 解码，开了润色再加一次往返）往往要两三秒，这期间焦点代
    // （generation）很容易被碰一下就变——尤其 Chromium/Electron 宿主（如聊天对话框）在我们每次跨进程
    // UIA 查询目标时就会把窗口内的焦点事件计数加一（“accessibility warm-up”，见 voice_target 注释）。
    // 严格 SameTarget 会因为这个与 TSF 组合是否仍在、路由是否仍活毫无关系的计数变化而判不相等，于是最
    // 终文字不走“替换已有组合”的 CommitComposition，而落到 CommitTsf：先 CancelVoiceComposition 把预览
    // 删掉（用户看到字消失），再 InsertText 重新插入（两三秒后又出现）——这正是用户报告的“结束后文字先
    // 消失、等两三秒再显示”。DLL 在焦点代变化时刻意保留语音组合与管道纪元（见 windows/src 的
    // _HandleCommitVoiceComposition 与 SameCompositionOwner 注释），所以只要仍是同一个组合宿主（窗口/
    // 路由/UIA runtime id 一致，忽略焦点代），就应当原地替换预览、不闪。真正切了目标仍会落到卡片兜底：
    // 下面统一的 fast_valid + 活路由（has_bound_route）再把关一次，忽略焦点代不放松安全性。
    ctx.inline_owner_matches = stream_inline && VoiceInput::SameCompositionOwner(g_inline_owner, final_target);
    ctx.has_bound_route = IsPipeRouteCurrent(final_target);
    ctx.mode = NormalizeCommitMode(config.commit_mode);

    const auto show_card = [&](const std::wstring &card_text) {
        if (stream_inline)
        {
            CancelInlinePreeditFor(final_target);
        }
        // Both windows share this recording's bottom anchor. Hide the status
        // before showing the card so its entrance never overlaps the old bar.
        g_overlay.hide();
        g_result_card.show(voice_session, card_text);
    };

    switch (VoiceInput::DecideVoiceCommit(ctx))
    {
    case VoiceInput::VoiceCommitAction::ShowCard:
        show_card(text);
        return;
    case VoiceInput::VoiceCommitAction::CommitComposition:
        // Only reached when the final target is still the bound inline owner
        // with a current route; commit through that owner.
        if (SendVoiceCompositionToOwner(g_inline_owner,
                                        Global::DataFromServerMsgTypeToTsfWorkerThread::CommitVoiceComposition, text))
        {
            ResetInlinePreeditState();
            return;
        }
        // The prefix was already streamed into the old field; replaying the
        // full text would duplicate it, so the full result stays in the card.
        // Never SendInput from scratch here.
        show_card(text);
        return;
    case VoiceInput::VoiceCommitAction::CommitTsf:
        // Plain insert on the captured route: cancel any local preedit first
        // (owner mismatch or no streaming); never pick a newer active client.
        if (stream_inline)
        {
            CancelInlinePreeditFor(final_target);
        }
        // This action requires a live captured route. A failed chunk leaves
        // any delivered prefix in the field; keep the full original on the
        // Copy surface without replaying it through another delivery method.
        if (SendTextViaTsf(text, final_target) == text.size())
        {
            return;
        }
        show_card(text);
        return;
    case VoiceInput::VoiceCommitAction::CommitSendInput:
        if (stream_inline)
        {
            CancelInlinePreeditFor(final_target);
        }
        if (FastVerifiedSendInput(text, final_target))
        {
            return;
        }
        show_card(text);
        return;
    case VoiceInput::VoiceCommitAction::CommitCtrlV:
        if (CommitCtrlVViaClipboard(text, final_target, voice_session))
        {
            return;
        }
        show_card(text);
        return;
    }
}

void AudioCallback(const float *samples, std::size_t frames)
{
    if (!samples || !g_recording)
        return;
    double sum = 0.0;
    // Widen before squaring. float * float is evaluated at float precision and only then converted,
    // which throws away the accuracy the double accumulator exists to keep.
    for (std::size_t i = 0; i < frames; ++i)
        sum += static_cast<double>(samples[i]) * static_cast<double>(samples[i]);
    const float rms = frames ? static_cast<float>(std::sqrt(sum / frames)) : 0.0f;
    // Compress the visual dynamic range so quiet speech still produces a clear waveform,
    // while keeping low-level room/microphone noise close to rest.
    constexpr float noise_floor = 0.004f;
    const float speech_level = (std::max)(0.0f, rms - noise_floor);
    const float normalized = (std::min)(1.0f, speech_level * 14.0f);
    g_overlay.set_input_level(std::pow(normalized, 0.55f));
    g_recorded_frames += frames;
    if (g_stream_asr)
    {
        g_stream_asr->PushFloatSamples(samples, frames);
        return;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    g_samples.insert(g_samples.end(), samples, samples + frames);
}

// Every session invalidation path (cancel, short audio, start failure, overlay
// cancel, discard) funnels through here: the session advances and the per-era
// card is reset under the send lock, so a late recognition callback can never
// re-show a card or commit into a newer session.
void InvalidateVoiceSession()
{
    const std::uint64_t session = g_voice_session.load();
    // Capture outside the send lock; the helper re-checks the owner snapshot,
    // its session and the live route after re-taking the lock.
    CancelInlinePreeditOnControlThread(session);
    std::lock_guard<std::mutex> send_lock(g_send_mutex);
    if (g_voice_session != session)
    {
        // Another invalidation or a new recording already advanced the
        // session while the cancellation capture ran. Never disturb it.
        return;
    }
    ++g_voice_session;
    g_result_card.reset(g_voice_session);
    g_last_inline_preedit.clear();
    g_stream_inline_this_session.store(false);
}

// UI-thread cancellation can only touch atomics/lock-protected state. It
// invalidates the session immediately so a late recognition callback cannot
// show a card or commit, but leaves the inline owner for the queued
// control-thread cleanup that performs the one UIA capture.
void EnqueueCancelFromUi()
{
    {
        // Keep invalidation and queue insertion atomic with Stop's session
        // snapshot. A Stop queued earlier must never adopt this new cookie.
        std::lock_guard<std::mutex> control_lock(g_control_mutex);
        std::lock_guard<std::mutex> send_lock(g_send_mutex);
        const std::uint64_t session_cookie = ++g_voice_session;
        if (g_starting.load())
            g_abort_start = true;
        g_result_card.reset(g_voice_session);
        g_last_inline_preedit.clear();
        g_stream_inline_this_session.store(false);
        VoiceInput::ControlPolicy::Enqueue(g_control_commands,
                                           ControlRequest{ControlCommand::Cancel, session_cookie, CurrentLockTicket()},
                                           g_recording.load(), g_starting.load());
    }
    g_control_cv.notify_one();
}

void AbortPendingStart(const char *reason)
{
    (void)reason;
    // The control loop owns the startup/completion flags.
    InvalidateVoiceSession();
    if (g_stream_asr)
    {
        g_stream_asr->Cancel();
        g_stream_asr.reset();
    }
}

// 配置类错误仍要告知用户，但绝不能在控制线程上模态等待——弹窗挂着的期间，
// 下一次语音的指令队列整个被卡住（提示条卡死的元凶之一）。提示框在自己的线程上显示，
// 队列照常运转；连点几次也只留最新的一个。
void ShowVoiceNotice(std::wstring message, VoiceNoticeKind kind)
{
    ShowVoiceNoticeWindow(kind, std::move(message));
}

// 所选录音设备不可用、已自动改用系统默认设备时提示一次。同一个设备在同一次 Server 运行里只提示一次，
// 否则每次开麦都弹。device_name 为空（没记住名字）时用省略的说法。
void NotifyVoiceDeviceFallbackOnce(const std::string &device_id, const std::string &device_name)
{
    static std::mutex notified_mutex;
    static std::set<std::string> notified_devices;
    {
        std::lock_guard<std::mutex> lock(notified_mutex);
        if (!notified_devices.insert(device_id).second)
            return;
    }
    const std::wstring name = string_to_wstring(device_name);
    std::wstring message = name.empty() ? L"所选录音设备不可用，已改用系统默认设备。"
                                        : L"所选录音设备「" + name + L"」不可用，已改用系统默认设备。";
    ShowVoiceNotice(std::move(message), VoiceNoticeKind::Error);
}

bool StartRecording()
{
    if (g_recording)
        return true;
    if (!g_ime_active)
        return false;
    if (g_abort_start.exchange(false))
        return false;
    const VoiceInputConfig config = GetConfiguredVoiceInput();
    // Deactivation or a queued Cancel may arrive while this Start waits for
    // configuration; it must not begin a capture after that point.
    const bool aborted_after_config = g_abort_start.exchange(false);
    if (!g_ime_active || aborted_after_config)
        return false;
    if (!config.enabled)
        return false;
    // 语音识别只在本机做。模型与运行库要先下载；缺了就在开麦之前告诉用户去设置页，而不是录完才静默失败。
    if (const std::string error = local_asr::ReadinessError(config.local_asr_model); !error.empty())
    {
        ShowVoiceNotice(string_to_wstring(error) + L"。", VoiceNoticeKind::SettingsNeeded);
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_samples.clear();
    }
    g_recorded_frames = 0;
    const bool use_streaming = UsesStreamingAsr(config);
    const bool want_inline = ShouldStreamInlinePreedit(config);
    const bool live = IsLiveCommitMode(config);
    // 真流式逐字打；整句模型（VAD 伪流式）只打已定稿的句子，草稿不打。
    const bool true_streaming = local_asr::IsTrueStreaming(config.local_asr_model);
    const VoiceOverlayAnchor overlay_anchor = CaptureVoiceOverlayAnchor();
    std::uint64_t voice_session = 0;
    // Clear the previous session's inline composition before the new session
    // starts. A UI cancel has already advanced the cookie, so snapshot cleanup
    // deliberately does not require that cookie to equal the old owner session.
    CancelInlinePreeditOnControlThread(0);
    {
        std::lock_guard<std::mutex> send_lock(g_send_mutex);
        voice_session = ++g_voice_session;
        g_dismissed_overlay_session = 0;
        g_result_card.reset(voice_session);
        g_overlay.hide();
        g_overlay.set_anchor(overlay_anchor);
        g_result_card.set_anchor(overlay_anchor);
    }
    if (want_inline)
    {
        // Pin the inline composition owner to the input target captured at the
        // start of the session; only an editable target with a live, matching
        // TSF route may stream preedit into it. The owner is re-verified under
        // the lock (still current focus + live route) after the capture, and
        // only bound when this session is still the one that captured it.
        const VoiceInput::Target owner = CaptureVoiceTarget();
        std::lock_guard<std::mutex> send_lock(g_send_mutex);
        if (owner.client != 0 && owner.epoch != 0 && g_voice_session == voice_session && OwnerRouteValid(owner))
        {
            g_inline_owner = owner;
            g_inline_owner_session = voice_session;
            g_stream_inline_this_session.store(true);
        }
    }
    if (live)
    {
        // 「边说边打字」：先绑定开录时光标所在的输入框；录音中光标换到别的框，LiveTypeFollow 会跟过去。
        // 这一刻光标不在可输入的框里（不可编辑、未知）也照常录，等光标进到一个框再把攒着的字补上，到结束
        // 都没有才把剩下的交给结果卡片。用 CaptureVoiceTarget 取，TSF 可认证的目标后续按窗口代校验，能扛住
        // Chromium 的焦点抖动。
        const VoiceInput::Target target = CaptureVoiceTarget();
        // 纠正词 from 的快照放在锁外取（读磁盘），再在锁内装进会话状态。
        std::vector<std::wstring> correction_from;
        for (const VoiceCorrections::Entry &entry : VoiceCorrections::Load())
        {
            correction_from.push_back(string_to_wstring(entry.from));
        }
        std::lock_guard<std::mutex> send_lock(g_send_mutex);
        g_live = LiveTypingState{};
        g_live.session = voice_session;
        if (g_voice_session == voice_session)
        {
            g_live.active = true;
            g_live.correction_from = std::move(correction_from);
            LiveBindTargetLocked(target);
        }
    }
    // 边说边打字只显示录音状态，不在提示条上重复显示文字（字已经直接打进输入框了）。
    g_overlay.set_show_transcript(!g_stream_inline_this_session.load() && !live);
    g_overlay.set_compact_status(WaveOverlay::CompactStatus::None);
    // 录音中就把取消/确认按钮亮出来。长按 RAlt 时松手事件可能因为切换输入法、
    // Alt-Tab 或别的低级键盘钩子而丢失，而提示条是 HWND_TOPMOST 的独立窗口，
    // 没有按钮就等于没有任何办法把它关掉。
    g_overlay.set_actions_visible(true);
    g_overlay.set_transcript(L"");
    if (use_streaming)
    {
        // 识别中的文字：inline 时写进光标处的预编辑，否则显示在提示条上。
        // 开录那一刻没绑上 inline（路由还在激活、焦点状态还没报上来）时，前几次出字再各试一次。
        auto late_bind = std::make_shared<InlineLateBind>();
        auto on_partial = [voice_session, want_inline, live, true_streaming, late_bind](const std::string &full,
                                                                                        const std::string &finalized) {
            if (g_voice_session != voice_session)
                return;
            if (live)
            {
                // 边说边打字：真流式逐字/逐词出，打 full（已定稿前缀 + 正在识别的这一段），不等断句，所说即所
                // 得。真流式用贪心解码（local_asr.cpp 的 decoding_method = "greedy_search"），已吐出的 token 不
                // 回改、英文词只会由 BPE 子词往后拼长，所以 full 只增不改；TSF 通道据此逐字上屏，HoldBack-
                // UnstableTail 只挡住拼接处仍会被改写的尾部（正在拼的词、尾部 ASCII 空格/标点、纠正词 from 的
                // 真前缀）。整句/伪流式（VAD）模型的草稿每半秒大改，只打已定稿的 finalized。纠正词先套用在识别
                // 文本上，再做增量。两条通道同源，区别只在 TSF 通道回退尾部且从不退格（见 LiveTypeLocked）。
                // 字打进光标此刻所在的输入框：光标换了框就跟过去（LiveTypeFollow 自己取锁，这里不能持锁）。
                LiveTypeFollow(voice_session, string_to_wstring(ApplyCorrections(true_streaming ? full : finalized)),
                               /*is_final=*/false);
                return;
            }
            // 纠正词在显示和写进 inline 预编辑之前套用：用户看到的、最后留在输入框里的都是改过的字。
            const std::wstring wide = string_to_wstring(ApplyCorrections(full));
            if (want_inline)
                TryLateBindInlineOwner(voice_session, *late_bind);
            std::lock_guard<std::mutex> send_lock(g_send_mutex);
            if (g_voice_session != voice_session)
                return;
            if (!g_stream_inline_this_session.load())
                g_overlay.set_transcript(wide);
            PushInlinePreedit(wide);
        };
        g_stream_asr = std::make_unique<local_asr::StreamingSession>(config.local_asr_model, config.language,
                                                                     std::move(on_partial));
        if (!g_stream_asr->Start())
        {
            AbortPendingStart("asr start failed");
            ShowVoiceNotice(L"无法启动本地流式语音识别，请在设置的“语音输入”里检查本地模型。");
            return false;
        }
    }
    if (!g_ime_active || g_abort_start.exchange(false))
    {
        AbortPendingStart("aborted before capture");
        return false;
    }
    metasequoia::voice::AudioCaptureOptions capture_options;
    capture_options.source = metasequoia::voice::AudioSource::Microphone;
    capture_options.device_id = config.input_device_id;
    bool capture_started = g_capture.start(capture_options, AudioCallback);
    if (!capture_started && !config.input_device_id.empty())
    {
        // 所选设备不在 / 打不开：别让用户这次白说，自动改用系统默认设备；同一设备同一次运行只提示一次。
        NotifyVoiceDeviceFallbackOnce(config.input_device_id, config.input_device_name);
        capture_options.device_id.clear();
        capture_started = g_capture.start(capture_options, AudioCallback);
    }
    if (!capture_started)
    {
        AbortPendingStart("capture start failed");
        ShowVoiceNotice(L"无法启动麦克风。");
        return false;
    }
    bool aborted_after_capture = false;
    {
        std::lock_guard<std::mutex> send_lock(g_send_mutex);
        if (!g_ime_active || g_abort_start.exchange(false))
        {
            aborted_after_capture = true;
        }
        else
        {
            g_recording = true;
        }
    }
    if (aborted_after_capture)
    {
        g_capture.stop();
        AbortPendingStart("aborted after capture start");
        return false;
    }
    g_overlay.set_input_level(0.0f);
    g_overlay.set_listening(true);
    g_overlay.show();
    if (config.start_sound)
        g_cue_player.play_start();
    MuteSystemAudioIfEnabled(config);
    NotifyRecordingState();
    return true;
}

void StopRecording(std::uint64_t voice_session, std::uintptr_t lock_ticket)
{
    bool stream_inline = false;
    {
        std::lock_guard<std::mutex> send_lock(g_send_mutex);
        if (!g_recording || g_voice_session != voice_session)
        {
            ClearLockForRequest(lock_ticket);
            return;
        }
        ClearRecordingLock(lock_ticket);
        g_recording = false;
        stream_inline = g_stream_inline_this_session.load();
    }
    NotifyRecordingState();
    const VoiceInputConfig config = GetConfiguredVoiceInput();
    // 润色的接口配置在 [ai_service]（与会议纪要总结共用），和语音配置一起快照下来，交给下面的异步任务。
    const AiServiceConfig ai_service = GetConfiguredAiService();
    // Stop the visible recording state before any blocking capture: the UIA
    // query can take RPC time, and the overlay must not keep showing live input
    // while the recording is already over.
    g_overlay.set_listening(false);
    g_overlay.set_input_level(0.0f);
    // 先收掉提示条再关设备：WASAPI 的 stop() 可能阻塞（设备被独占或驱动挂住），
    // 阻塞时不能让置顶的录音条留在屏幕上。正常路径下 stop 只需几毫秒，这一次
    // hide 不会被看见，下面的识别态会立刻把它重新显示出来。
    g_overlay.hide();
    // Decision snapshot pinned to the input target that owns focus when the
    // recording ends; taken before the capture teardown and transcription so a
    // later focus change never moves the destination. The session is already
    // pinned and the recording flag is already off, so no further preedit is
    // pushed while this query runs. This still happens before capture.stop().
    const VoiceInput::Target stop_target = CaptureVoiceTarget();
    g_capture.stop();
    if (g_capture.callback_failed())
    {
        DiscardRecording(config);
        ShowVoiceNotice(L"录音中断，请重试。");
        return;
    }
    RestoreSystemAudioIfMuted();
    if (config.end_sound)
        g_cue_player.play_end();
    auto stream_asr = std::move(g_stream_asr);
    const bool batch_recognition = !stream_asr;
    const bool live = IsLiveCommitMode(config);
    if (live)
    {
        // 边说边打字：字已经直接打进输入框，结束时不再在提示条上显示识别文字。流式已逐字打完，提示条收起；
        // 整句/批量模型结束后还要补识别最后一段，期间保留状态圈作反馈。
        g_overlay.set_show_transcript(false);
        g_overlay.set_transcript(L"");
        g_overlay.set_compact_status(batch_recognition ? WaveOverlay::CompactStatus::Recognizing
                                                       : WaveOverlay::CompactStatus::None);
        g_overlay.set_actions_visible(false);
        if (batch_recognition)
            g_overlay.show();
        else
            g_overlay.hide();
    }
    else if (!stream_inline)
    {
        g_overlay.set_compact_status(batch_recognition ? WaveOverlay::CompactStatus::Recognizing
                                                       : WaveOverlay::CompactStatus::None);
        g_overlay.set_show_transcript(true);
        g_overlay.set_transcript(batch_recognition ? L"" : L"正在识别…");
        g_overlay.set_actions_visible(batch_recognition);
        g_overlay.show();
    }
    else
    {
        g_overlay.set_compact_status(WaveOverlay::CompactStatus::Recognizing);
        g_overlay.set_actions_visible(true);
        g_overlay.show();
    }
    const std::size_t recorded_frames = g_recorded_frames;
    std::vector<float> samples;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        samples.swap(g_samples);
    }
    if (recorded_frames < kSampleRate / 4)
    {
        DIAG_LOGF(L"voice: recording shorter than 0.25s ({} frames), treating as no speech", recorded_frames);
        InvalidateVoiceSession();
        g_overlay.hide();
        g_overlay.set_actions_visible(false);
        g_overlay.set_transcript(L"");
        if (stream_asr)
        {
            g_network_tasks.emplace_back(
                std::async(std::launch::async, [client = std::move(stream_asr)]() mutable { client->Cancel(); }));
        }
        return;
    }
    g_network_tasks.erase(std::remove_if(g_network_tasks.begin(), g_network_tasks.end(),
                                         [](std::future<void> &task) {
                                             return task.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
                                         }),
                          g_network_tasks.end());
    g_network_tasks.emplace_back(std::async(
        std::launch::async, [samples = std::move(samples), client = std::move(stream_asr), config, ai_service,
                             batch_recognition, stream_inline, live, voice_session, stop_target]() mutable {
            // 边说边打字不润色、不出现「处理中」。模拟键入 / 粘贴这两种「上屏到输入框」的方式不该在提示条上
            // 把识别文字闪一下（Ctrl+V 方式用户看到的「瞬间弹出一个屏幕又瞬间消失」就是这个）。
            const bool field_commit = config.commit_mode == "sendinput" || config.commit_mode == "ctrl_v";
            RecognitionResult recognition;
            if (client)
            {
                recognition.text = client->Finish();
                recognition.error = client->LastError();
            }
            else
                recognition = Recognize(samples, config);
            // 本地识别不会因为「没说话」报错（那只是空文本）；出错都是运行库或模型载不进来，属于配置问题，
            // 静默吞掉用户就只看到每次都没字，所以照配置类错误的做法提示。
            if (!recognition.error.empty())
                ShowVoiceNotice(string_to_wstring(recognition.error) + L"。");
            else
                recognition.text = ApplyCorrections(recognition.text); // 纠正词：识别最终文本，润色之前
            const bool polishing =
                recognition.error.empty() && !live && ShouldPolish(recognition.text, config, ai_service);
            {
                // Session changes and overlay updates share the send lock, so
                // an old callback cannot repaint or hide a newer recording.
                std::lock_guard<std::mutex> send_lock(g_send_mutex);
                if (g_voice_session != voice_session)
                    return;
                if (!batch_recognition && !stream_inline && !live && !field_commit)
                {
                    if (!recognition.error.empty())
                        g_overlay.set_transcript(string_to_wstring(recognition.error));
                    else if (!recognition.text.empty())
                        g_overlay.set_transcript(string_to_wstring(recognition.text));
                }
                if (polishing)
                {
                    g_overlay.set_compact_status(WaveOverlay::CompactStatus::Processing);
                    g_overlay.set_actions_visible(true);
                    if (g_dismissed_overlay_session != voice_session)
                        g_overlay.show();
                }
            }
            // 识别失败时不提交，提示条照常收起。原因要进诊断日志——部署在别的机器上排查时，这是唯一的
            // 证据；只记模型 id 和错误文案，绝不记语音内容或转写文本。
            if (!recognition.error.empty())
            {
                DIAG_LOGF(L"voice: local asr failed, model={}, error={}", string_to_wstring(config.local_asr_model),
                          string_to_wstring(recognition.error));
            }
            std::string text;
            if (recognition.error.empty())
            {
                // 润色会改写文字，结果上屏之前再过一遍纠正词；没润色的文本上面已经改过了。
                text = polishing ? ApplyCorrections(Polish(recognition.text, config, ai_service, voice_session))
                                 : recognition.text;
            }
            {
                std::lock_guard<std::mutex> send_lock(g_send_mutex);
                if (g_voice_session != voice_session)
                    return;
                if (!batch_recognition && !polishing && !stream_inline && !live && !field_commit && !text.empty())
                    g_overlay.set_transcript(string_to_wstring(text));
            }
            if (!text.empty() && g_voice_session == voice_session)
            {
                if (live)
                    FlushLiveTyping(text, voice_session);
                else
                    CommitRecognizedText(text, config, stream_inline, stop_target, voice_session);
            }
            {
                std::lock_guard<std::mutex> send_lock(g_send_mutex);
                if (g_voice_session != voice_session)
                    return;
                if (batch_recognition || stream_inline || polishing || live)
                {
                    g_overlay.set_compact_status(WaveOverlay::CompactStatus::None);
                    g_overlay.set_actions_visible(false);
                    g_overlay.hide();
                    if (polishing)
                        g_overlay.set_transcript(L"");
                }
            }
            if (text.empty() && stream_inline)
            {
                // The session is re-checked inside the lock: a cancel that
                // advanced the session during recognition must not tear down a
                // newer session's composition.
                const VoiceInput::Target current = CaptureVoiceTarget();
                std::lock_guard<std::mutex> send_lock(g_send_mutex);
                if (g_voice_session == voice_session)
                {
                    CancelInlinePreeditFor(current);
                }
            }
            // Keep the finalized result visible briefly without delaying the commit.
            Sleep(recognition.error.empty() ? 160 : 1200);
            std::lock_guard<std::mutex> send_lock(g_send_mutex);
            if (g_voice_session == voice_session && !g_recording)
            {
                g_overlay.set_compact_status(WaveOverlay::CompactStatus::None);
                g_overlay.set_actions_visible(false);
                g_overlay.hide();
                g_overlay.set_transcript(L"");
            }
        }));
}

void CancelRecordingForSession(std::uint64_t session_cookie, std::uintptr_t lock_ticket)
{
    if (g_voice_session != session_cookie)
    {
        ClearLockForRequest(lock_ticket);
        return;
    }
    ClearRecordingLock(lock_ticket);
    if (g_recording)
    {
        // This cookie still names the live recording, so the normal cancel
        // owns capture teardown. A stale cookie never reaches this branch.
        CancelRecording(lock_ticket);
        return;
    }

    VoiceInput::Target owner;
    std::uint64_t owner_session = 0;
    {
        std::lock_guard<std::mutex> send_lock(g_send_mutex);
        if (g_voice_session != session_cookie)
            return;
        owner = g_inline_owner;
        owner_session = g_inline_owner_session;
    }

    if (owner.client != 0 && owner.epoch != 0)
    {
        const VoiceInput::Target current = CaptureVoiceTarget();
        std::lock_guard<std::mutex> send_lock(g_send_mutex);
        if (g_voice_session != session_cookie)
            return;
        if (g_inline_owner_session == owner_session && VoiceInput::SameCompositionOwner(owner, g_inline_owner))
        {
            // Reuse the owner/route check; it also clears a stale local owner.
            CancelInlinePreeditFor(current);
        }
    }

    if (g_voice_session != session_cookie)
        return;
    g_overlay.set_compact_status(WaveOverlay::CompactStatus::None);
    g_overlay.set_actions_visible(false);
    g_overlay.hide();
    g_overlay.set_transcript(L"");
}

void CancelRecording(std::uintptr_t lock_ticket)
{
    // Cancel terminates the request it was created for, including one whose
    // Lock message has not reached the control thread yet. Applied locks are
    // always part of the recording being cancelled.
    ClearRecordingLock(lock_ticket);
    if (!g_recording)
    {
        // Explicit cancel owns the current composition even if the UI already
        // advanced the session. Capture once here, on the control thread.
        CancelInlinePreeditOnControlThread(0);
        InvalidateVoiceSession();
        g_overlay.set_compact_status(WaveOverlay::CompactStatus::None);
        g_overlay.set_actions_visible(false);
        g_overlay.hide();
        g_overlay.set_transcript(L"");
        return;
    }
    const VoiceInputConfig config = GetConfiguredVoiceInput();
    g_recording = false;
    NotifyRecordingState();
    DiscardRecording(config);
}

// g_recording 已经置为 false 之后的取消收尾。StopRecording 在录音回调失败时也走这里：
// 那时 g_recording 已清掉，再调 CancelRecording 只会进上面的早退分支，系统静音和识别会话都收不掉。
void DiscardRecording(const VoiceInputConfig &config)
{
    // Explicit cancellation/abort: reconcile the composition before advancing
    // the session. The capture runs here, never under g_send_mutex.
    CancelInlinePreeditOnControlThread(0);
    InvalidateVoiceSession();
    g_overlay.set_listening(false);
    g_overlay.set_input_level(0.0f);
    g_overlay.set_compact_status(WaveOverlay::CompactStatus::None);
    g_overlay.set_actions_visible(false);
    // 取消是最后一道退出通道，必须先让提示条消失再关设备：g_capture.stop()
    // 一旦阻塞，置顶的窗口就会一直留在屏幕上，而且它没有标题栏、没有任务栏项、
    // 也不接受焦点，用户拿它没有任何办法。
    g_overlay.hide();
    g_overlay.set_transcript(L"");
    g_capture.stop();
    RestoreSystemAudioIfMuted();
    if (config.end_sound)
        g_cue_player.play_end();
    auto stream_asr = std::move(g_stream_asr);
    std::lock_guard<std::mutex> lock(g_mutex);
    g_samples.clear();
    if (stream_asr)
    {
        g_network_tasks.emplace_back(
            std::async(std::launch::async, [client = std::move(stream_asr)]() mutable { client->Cancel(); }));
    }
}
} // namespace

namespace VoiceInput::Detail
{
LRESULT CALLBACK KeyboardHookProc(int code, WPARAM wparam, LPARAM lparam)
{
    return HandleKeyboardHook(code, wparam, lparam);
}

LRESULT CALLBACK MouseHookProc(int code, WPARAM wparam, LPARAM lparam)
{
    return HandleMouseHook(code, wparam, lparam);
}

// 测试接缝：只设置会议纪要快捷键的组合键（不重装系统钩子，便于用合成事件驱动 KeyboardHookProc）。
void SetMeetingHotkeyChord(const std::string &chord)
{
    StoreMeetingChord(chord);
}
} // namespace VoiceInput::Detail

namespace
{
// 按配置装上需要的钩子，并把触发方式同步给钩子。只在钩子线程上调用（经 kHookInstallMessage）：低级钩子
// 的回调投递到安装它的那条线程，所以安装必须发生在那条线程、它的回调才会在那条线程跑。键盘钩子装不上
// 算失败；鼠标钩子装不上只记日志——Esc、托盘和提示条上的按钮仍然可用，不该因此连语音输入都起不来。
bool InstallInputHooks(const VoiceInputConfig &config)
{
    ApplyHotkeyMode(config);
    if (ShouldInstallKeyboardHook(config))
    {
        g_keyboard_hook = InstallLowLevelHook(WH_KEYBOARD_LL, VoiceInput::Detail::KeyboardHookProc);
        if (!g_keyboard_hook)
            return false;
    }
    if (ShouldInstallMouseHook(config))
    {
        g_mouse_hook = InstallLowLevelHook(WH_MOUSE_LL, VoiceInput::Detail::MouseHookProc);
        if (!g_mouse_hook)
            DIAG_LOGF(L"[voice] mouse hook installation failed; the middle-button hotkey is unavailable");
    }
    return true;
}

// 卸掉两个钩子。只在钩子线程上调用。
void RemoveInputHooks()
{
    RemoveLowLevelHook(g_mouse_hook);
    RemoveLowLevelHook(g_keyboard_hook);
}

// 钩子线程的命令窗口过程：收到安装/卸载/退出请求，在这条线程上执行。安装/卸载是同步 SendMessage 送来的，
// 处理完才返回，调用方据此拿到同步状态。
LRESULT CALLBACK HookCommandWindowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
    switch (message)
    {
    case kHookInstallMessage: {
        const auto *config = reinterpret_cast<const VoiceInputConfig *>(lparam);
        return config && InstallInputHooks(*config) ? 1 : 0;
    }
    case kHookRemoveMessage:
        RemoveInputHooks();
        return 0;
    case kHookExitMessage:
        RemoveInputHooks();
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }
}

// 钩子线程主体：建一个 message-only 命令窗口，然后只泵消息。钩子的回调就在这个泵里投递过来，所以这条
// 线程除了安装/卸载和泵消息之外什么都不做，不会被界面重绘拖住。
void HookThreadLoop()
{
    // 这条线程持有全机范围的低级钩子，被饿着会让每一次按键最多延后 LowLevelHooksTimeout（默认 300ms）。
    // 它平时空转、只在真有键鼠事件时跑一下极轻的回调，略微抬高优先级保证它能及时泵消息，代价可忽略。
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    g_hook_thread_id.store(GetCurrentThreadId(), std::memory_order_release);
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSW window_class{};
    window_class.lpfnWndProc = HookCommandWindowProc;
    window_class.hInstance = instance;
    window_class.lpszClassName = kHookCommandWindowClass;
    if (!RegisterClassW(&window_class) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
    {
        if (g_hook_ready_event)
            SetEvent(g_hook_ready_event);
        return;
    }
    const HWND window =
        CreateWindowExW(0, kHookCommandWindowClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, nullptr);
    g_hook_command_window.store(window, std::memory_order_release);
    if (g_hook_ready_event)
        SetEvent(g_hook_ready_event);
    if (!window)
        return;
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    // 退出前再保险卸一次（kHookExitMessage 已卸过），别把钩子留在系统里。
    RemoveInputHooks();
    g_hook_command_window.store(nullptr, std::memory_order_release);
    DestroyWindow(window);
}

// 把安装/卸载请求同步投到钩子线程。返回前请求已处理完，状态同步可见。
bool RequestInstallHooks(const VoiceInputConfig &config)
{
    const HWND window = g_hook_command_window.load(std::memory_order_acquire);
    if (!window)
        return false;
    return SendMessageW(window, kHookInstallMessage, 0, reinterpret_cast<LPARAM>(&config)) != 0;
}

void RequestRemoveHooks()
{
    const HWND window = g_hook_command_window.load(std::memory_order_acquire);
    if (window)
        SendMessageW(window, kHookRemoveMessage, 0, 0);
}

// 起钩子线程并等它的命令窗口建好；失败返回 false。
bool StartHookThread()
{
    if (g_hook_thread.joinable())
        return g_hook_command_window.load(std::memory_order_acquire) != nullptr;
    g_hook_ready_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_hook_ready_event)
        return false;
    g_hook_thread = std::thread(HookThreadLoop);
    WaitForSingleObject(g_hook_ready_event, INFINITE);
    CloseHandle(g_hook_ready_event);
    g_hook_ready_event = nullptr;
    return g_hook_command_window.load(std::memory_order_acquire) != nullptr;
}

// 卸钩子、让钩子线程退出并 join；幂等，可在未起线程时调用。
void StopHookThread()
{
    const HWND window = g_hook_command_window.load(std::memory_order_acquire);
    if (window)
        SendMessageW(window, kHookExitMessage, 0, 0);
    else if (const DWORD id = g_hook_thread_id.load(std::memory_order_acquire))
        PostThreadMessageW(id, WM_QUIT, 0, 0); // 命令窗口没建起来时的兜底
    if (g_hook_thread.joinable())
        g_hook_thread.join();
    g_hook_thread_id.store(0, std::memory_order_release);
}
} // namespace

bool VoiceInput::Initialize()
{
    if (g_initialized)
        return true;
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
        return false;

    // Failure cleanup for this function only. It never queues Exit unless the
    // control thread actually exists; Shutdown cannot be reused here because it
    // unconditionally enqueues Exit.
    const auto cleanup_failed_init = [&]() {
        if (g_control_thread.joinable())
        {
            EnqueueControlCommand(ControlCommand::Exit);
            g_control_thread.join();
        }
        StopHookThread(); // 卸钩子并让钩子线程退出、join；未起线程时是空操作。
        ResetKeyboardShortcutState();
        if (const HWND window = g_message_window.load())
        {
            DestroyWindow(window);
            g_message_window.store(nullptr);
        }
        g_cue_player.shutdown();
        g_result_card.shutdown();
        g_overlay.shutdown();
        VoiceInput::ShutdownTargetTracking();
        curl_global_cleanup();
        g_initialized = false;
    };

    const HINSTANCE instance = GetModuleHandleW(nullptr);
    if (!g_overlay.init(instance, [](WaveOverlay::Action action) {
            if (action == WaveOverlay::Action::Cancel)
            {
                // Fence the session now, then queue cleanup directly with the
                // new cookie. This bypasses the message window and the generic
                // Start/Stop filters, so a recognition-state cancel still runs.
                EnqueueCancelFromUi();
                return;
            }
            if (g_recording)
            {
                if (g_message_window.load())
                    PostRecordingControlMessage(kStopRecordingMessage, CurrentLockTicket());
                return;
            }
            g_dismissed_overlay_session = g_voice_session.load();
            g_overlay.set_actions_visible(false);
            g_overlay.hide();
        }))
    {
        cleanup_failed_init();
        return false;
    }
    // The result card is optional: failure must not disable existing voice
    // delivery to editable targets. Its model still retains unsent results.
    if (!g_result_card.init(instance))
    {
        g_result_card.shutdown();
        DIAG_LOGF(L"[voice] result card initialization failed; normal delivery remains available");
    }
    // Focus tracking hooks are installed on the pumping UI thread. A failed
    // install fails closed: captures report non-editable and results go to the
    // card, so live voice input still works without tracking.
    VoiceInput::InitializeTargetTracking();
    // 开着语音输入时和原先一样立刻打开，第一次录音的提示音不晚到；关着时推迟到第一次播放。
    g_cue_player.init(ResolveCuePath(L"start.mp3"), ResolveCuePath(L"end.mp3"), GetConfiguredVoiceInput().enabled);
    RestoreOtherSystemAudio();

    WNDCLASSW window_class{};
    window_class.lpfnWndProc = VoiceMessageWindowProc;
    window_class.hInstance = instance;
    window_class.lpszClassName = kMessageWindowClass;
    if (!RegisterClassW(&window_class) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
    {
        cleanup_failed_init();
        return false;
    }
    g_message_window.store(
        CreateWindowExW(0, kMessageWindowClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, nullptr));
    if (!g_message_window.load())
    {
        cleanup_failed_init();
        return false;
    }
    g_control_thread = std::thread(ControlLoop);
    // 先把钩子线程起来（它建好命令窗口才能收装钩请求），再在那条线程上装钩子。
    if (!StartHookThread() || !RequestInstallHooks(GetConfiguredVoiceInput()))
    {
        cleanup_failed_init();
        return false;
    }
    g_initialized = true;
    return true;
}

void VoiceInput::RefreshInputHooks()
{
    if (!g_initialized)
        return;

    const VoiceInputConfig config = GetConfiguredVoiceInput();
    const bool release_ralt = g_suppress_ralt_until_up;
    const bool stop_recording = g_active_hold_shortcut != HoldShortcut::None || (!config.enabled && g_recording);

    // 先卸再装：触发方式换了、或语音输入关了，旧方式的钩子连同它攥着的按键状态一起放掉。卸/装都投到钩子
    // 线程同步做；卸完再改共享状态，钩子线程上已没有回调在跑（卸钩和回调同在那条单线程，不会并发）。
    RequestRemoveHooks();
    if (!config.enabled && !g_recording)
    {
        // Cancel covers a Start that is still queued or already marked as
        // starting. The control queue filters it when only an ASR result
        // remains, so disabling voice input keeps a finished recognition.
        EnqueueControlCommand(ControlCommand::Cancel);
    }
    else if (stop_recording)
    {
        EnqueueControlCommand(ControlCommand::Stop, CurrentLockTicket());
    }
    // 清掉所有「等对应的抬起来了再吞」的标记，中键和 Esc 不会留在被吞的状态里。
    ResetKeyboardShortcutState();
    if (release_ralt)
        ForceReleaseRAlt();

    RequestInstallHooks(config);
}

void VoiceInput::SetImeActive(bool active)
{
    const bool was_active = g_ime_active.exchange(active);
    if (active || !was_active)
        return;

    g_active_hold_shortcut = HoldShortcut::None;
    g_lock_state = 0;
    // Cancel covers a queued or starting capture. The control queue filters it
    // when only an ASR result remains, preserving the finished transcript.
    EnqueueControlCommand(ControlCommand::Cancel);
}

void VoiceInput::ToggleRecording()
{
    EnqueueControlCommand(ControlCommand::Toggle, CurrentLockTicket());
}

void VoiceInput::SetMeetingHotkey(const std::string &chord)
{
    StoreMeetingChord(chord);
    // 装钩子的条件可能变了（之前没有键盘钩子、现在设了纪要快捷键，反之亦然）：按需重装。
    if (g_initialized)
        VoiceInput::RefreshInputHooks();
}

void VoiceInput::SetMeetingToggleHandler(void (*handler)())
{
    g_meeting_toggle.store(handler, std::memory_order_release);
}

void VoiceInput::SetMeetingMuteSkipPredicate(bool (*predicate)())
{
    g_meeting_mute_skip.store(predicate, std::memory_order_release);
}

void VoiceInput::StartRecording()
{
    EnqueueControlCommand(ControlCommand::Start);
}

void VoiceInput::StopRecording()
{
    EnqueueControlCommand(ControlCommand::Stop, CurrentLockTicket());
}

void VoiceInput::CancelRecording()
{
    EnqueueControlCommand(ControlCommand::Cancel, CurrentLockTicket());
}

bool VoiceInput::IsRecording()
{
    return g_recording;
}

void VoiceInput::SetRecordingStateListener(std::function<void(bool)> listener)
{
    {
        std::lock_guard<std::mutex> lock(g_recording_listener_mutex);
        g_recording_listener = std::move(listener);
    }
    // 注册时立即同步一次当前状态，避免错过已经开始的录音。
    const bool active = g_recording.load();
    g_recording_notified.store(active);
    std::function<void(bool)> cb;
    {
        std::lock_guard<std::mutex> lock(g_recording_listener_mutex);
        cb = g_recording_listener;
    }
    if (cb)
    {
        cb(active);
    }
}

void VoiceInput::Shutdown()
{
    const bool release_ralt = g_suppress_ralt_until_up;
    // 先把钩子卸掉：之后没有钩子回调再往消息窗口投东西。钩子线程本身留到后面干净地退出 + join。
    RequestRemoveHooks();
    if (g_recording)
        EnqueueControlCommand(ControlCommand::Stop, CurrentLockTicket());
    EnqueueControlCommand(ControlCommand::Exit);
    if (g_control_thread.joinable())
        g_control_thread.join();
    // After the control thread has stopped no new session can start; invalidate
    // before waiting on the network tasks so a late recognition callback can
    // neither show a card nor commit into a stale session during shutdown.
    InvalidateVoiceSession();
    RestoreOtherSystemAudio();
    g_muted_system_audio = false;
    for (auto &task : g_network_tasks)
        task.wait();
    g_network_tasks.clear();
    // 钩子已卸、控制线程已停，让钩子线程退出并 join，不留悬空线程或已装的钩子。
    StopHookThread();
    if (const HWND window = g_message_window.load())
    {
        DestroyWindow(window);
        g_message_window.store(nullptr);
    }
    g_cue_player.shutdown();
    g_overlay.shutdown();
    g_result_card.shutdown();
    VoiceInput::ShutdownTargetTracking();
    ResetKeyboardShortcutState();
    if (release_ralt)
        ForceReleaseRAlt();
    if (g_initialized)
        curl_global_cleanup();
    g_initialized = false;
}
