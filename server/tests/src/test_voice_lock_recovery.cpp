// Exercises the real voice_input_service.cpp control queue and its keyboard /
// mouse hook entries. Only external effects are substituted: microphone,
// overlay, cue player, the local recognizer, the chat transport used for
// polishing, IPC, config reads, OS hook installation and logging. No model is
// loaded, no microphone is opened and no request leaves the process.

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <msime/voice/audio_capture.h>
#include <nlohmann/json.hpp>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "ai/chat_completions.h"
#include "config/ime_config.h"
#include "ipc/ipc.h"
#include "log/candidate_diag_log.h"
#include "tests/includes/test_framework.h"
#include "utils/common_utils.h"
#include "voice-input/cue_player.h"
#include "voice-input/local_asr.h"
#include "voice-input/voice_corrections.h"
#include "voice-input/voice_input_gesture.h"
#include "voice-input/voice_input_service.h"
#include "voice-input/voice_notice_window.h"
#include "voice-input/voice_providers.h"
#include "voice-input/voice_result_card.h"
#include "voice-input/voice_target.h"
#include "voice-input/wave_overlay.h"

namespace
{
using std::chrono::milliseconds;

// Only the control thread's config read may take a test gate. Hook calls and
// RefreshInputHooks run on this thread and must keep working while the
// control thread is parked.
std::thread::id g_test_thread_id;

// A test-only checkpoint in the real control loop parks the worker before it
// takes a request. Idle epochs also prove the whole queue has been processed,
// without a sleep or changing the enabled configuration to mask a stale Start.
std::mutex g_queue_gate_mutex;
std::condition_variable g_queue_gate_cv;
bool g_pause_queue = false;
bool g_queue_paused = false;
unsigned g_queue_idle_epoch = 0;

void PauseNextIdleQueue()
{
    std::lock_guard<std::mutex> lock(g_queue_gate_mutex);
    g_pause_queue = true;
}

bool WaitQueuePaused()
{
    std::unique_lock<std::mutex> lock(g_queue_gate_mutex);
    return g_queue_gate_cv.wait_for(lock, std::chrono::seconds(5), [] { return g_queue_paused; });
}

void ReleaseQueue()
{
    {
        std::lock_guard<std::mutex> lock(g_queue_gate_mutex);
        g_pause_queue = false;
    }
    g_queue_gate_cv.notify_all();
}

bool ReleaseQueueAndWaitIdle()
{
    std::unique_lock<std::mutex> lock(g_queue_gate_mutex);
    const unsigned previous = g_queue_idle_epoch;
    g_pause_queue = false;
    g_queue_gate_cv.notify_all();
    return g_queue_gate_cv.wait_for(lock, std::chrono::seconds(5),
                                    [previous] { return g_queue_idle_epoch > previous; });
}

std::mutex g_effect_mutex;
std::condition_variable g_effect_cv;
std::atomic<bool> g_actions_visible{false};
std::atomic<int> g_actions_true_count{0};
std::atomic<int> g_hide_count{0};

void NotifyEffects()
{
    g_effect_cv.notify_all();
}

void ResetObservations()
{
    std::lock_guard<std::mutex> lock(g_effect_mutex);
    g_actions_visible = false;
    g_actions_true_count = 0;
    g_hide_count = 0;
}

void PumpMessages()
{
    MSG message{};
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
    {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

template <typename Predicate> bool WaitFor(Predicate predicate, milliseconds timeout = milliseconds(5000))
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline)
    {
        PumpMessages();
        std::unique_lock<std::mutex> lock(g_effect_mutex);
        if (g_effect_cv.wait_for(lock, milliseconds(5), predicate))
            return true;
    }
    PumpMessages();
    return predicate();
}

template <typename Predicate> bool WaitWithoutPumping(Predicate predicate)
{
    const auto deadline = std::chrono::steady_clock::now() + milliseconds(5000);
    std::unique_lock<std::mutex> lock(g_effect_mutex);
    while (!predicate() && std::chrono::steady_clock::now() < deadline)
        g_effect_cv.wait_for(lock, milliseconds(5));
    return predicate();
}

constexpr wchar_t kFixedAsrText[] = L"asr-fixed-result";

std::mutex g_commit_mutex;
std::wstring g_inserted_text;
std::atomic<int> g_insert_text_count{0};

// 「边说边打字」用的假焦点与假注入。假想桌面上有几个输入框（编号 1、2……），g_focused_field 是光标此刻
// 所在的那个，0 表示光标不在任何可输入的框里（其余用例都是这个默认值：取到的目标不可编辑，结果进卡片）。
// 服务取目标得到的是当前这个框的快照，注入的字记在当前这个框名下。每次换框把焦点代加一，和真实的 WinEvent
// 焦点代一样：离开再回到同一个框，旧快照也不再是「当前」。
std::mutex g_focus_mutex;
int g_focused_field = 0;
std::uint64_t g_fake_focus_generation = 1;
std::map<int, std::wstring> g_field_text;

void FocusField(int field)
{
    std::lock_guard<std::mutex> lock(g_focus_mutex);
    g_focused_field = field;
    ++g_fake_focus_generation;
}

std::wstring FieldText(int field)
{
    std::lock_guard<std::mutex> lock(g_focus_mutex);
    const auto found = g_field_text.find(field);
    return found == g_field_text.end() ? std::wstring() : found->second;
}

// Call with g_focus_mutex held.
VoiceInput::Target FocusedFieldTargetLocked()
{
    VoiceInput::Target target;
    if (g_focused_field == 0)
        return target;
    target.editable = true;
    target.foreground = 0x1000;
    target.focus = 0x2000 + static_cast<std::uintptr_t>(g_focused_field);
    target.process = 4321;
    target.focus_process = 4321;
    target.thread = 8765;
    target.generation = g_fake_focus_generation;
    target.window_generation = 1;
    target.runtime_id = {g_focused_field};
    return target;
}

void ResetCommit()
{
    {
        std::lock_guard<std::mutex> lock(g_commit_mutex);
        g_inserted_text.clear();
    }
    g_insert_text_count = 0;
    std::lock_guard<std::mutex> lock(g_focus_mutex);
    g_focused_field = 0;
    g_fake_focus_generation = 1;
    g_field_text.clear();
}

int ResultCount()
{
    return g_insert_text_count.load();
}

std::wstring DeliveredText()
{
    std::lock_guard<std::mutex> lock(g_commit_mutex);
    return g_inserted_text;
}

bool WaitForResult()
{
    return WaitFor([] { return g_insert_text_count.load() > 0; }, milliseconds(3000));
}

std::mutex g_asr_mutex;
std::condition_variable g_asr_cv;
// What the fake recognizer answers. Guarded by g_asr_mutex.
std::string g_asr_text = "asr-fixed-result";
bool g_asr_finish_entered = false;
bool g_asr_finish_release = false;

void ResetAsr()
{
    std::lock_guard<std::mutex> lock(g_asr_mutex);
    g_asr_finish_entered = false;
    g_asr_finish_release = false;
    g_asr_text = "asr-fixed-result";
}

bool AsrFinishEntered()
{
    std::lock_guard<std::mutex> lock(g_asr_mutex);
    return g_asr_finish_entered;
}

bool WaitAsrFinishEntered()
{
    return WaitFor([] {
        std::lock_guard<std::mutex> lock(g_asr_mutex);
        return g_asr_finish_entered;
    });
}

void ReleaseAsrFinish()
{
    {
        std::lock_guard<std::mutex> lock(g_asr_mutex);
        g_asr_finish_release = true;
    }
    g_asr_cv.notify_all();
    NotifyEffects();
}

std::mutex g_overlay_mutex;
std::function<void(WaveOverlay::Action)> g_overlay_action_handler;
std::wstring g_overlay_transcript; // guarded by g_overlay_mutex

std::wstring OverlayTranscript()
{
    std::lock_guard<std::mutex> lock(g_overlay_mutex);
    return g_overlay_transcript;
}

// The partial-result callback of the streaming session that is currently alive.
// Guarded by g_asr_mutex.
std::function<void(const std::string &, const std::string &)> g_partial_callback;
const void *g_partial_owner = nullptr;

void SetAsrText(const std::string &text)
{
    std::lock_guard<std::mutex> lock(g_asr_mutex);
    g_asr_text = text;
}

std::string AsrText()
{
    std::lock_guard<std::mutex> lock(g_asr_mutex);
    return g_asr_text;
}

// Delivers one "text recognized so far" update exactly as the recognizer's
// worker thread would.
bool EmitPartial(const std::string &text)
{
    std::function<void(const std::string &, const std::string &)> callback;
    {
        std::lock_guard<std::mutex> lock(g_asr_mutex);
        callback = g_partial_callback;
    }
    if (!callback)
        return false;
    // 测试替身里把「整段」和「已定稿」当作同一串：这些用例不验证增量打字，只验证会话与锁的时序。
    callback(text, text);
    return true;
}

// OS hook bookkeeping. The service asks the test seam instead of calling
// SetWindowsHookEx, so no global hook is ever installed by this binary.
std::atomic<int> g_keyboard_hooks{0};
std::atomic<int> g_mouse_hooks{0};
// 钩子现在装在专用钩子线程上：记下替身被调用时所在的线程 id，用来证明安装没跑在主线程上。
std::atomic<DWORD> g_hook_install_thread{0};
std::atomic<int> g_injected_key_ups{0};

// Notices the service raised (missing model and the like).
std::mutex g_notice_mutex;
int g_notice_count = 0;
VoiceNoticeKind g_last_notice_kind = VoiceNoticeKind::Error;

int NoticeCount()
{
    std::lock_guard<std::mutex> lock(g_notice_mutex);
    return g_notice_count;
}

VoiceNoticeKind LastNoticeKind()
{
    std::lock_guard<std::mutex> lock(g_notice_mutex);
    return g_last_notice_kind;
}

// The chat transport double: records every polish request and answers with a
// canned result. Guarded by g_polish_mutex.
struct PolishCall
{
    ChatProtocol::Kind kind = ChatProtocol::Kind::OpenAi;
    std::string endpoint;
    std::string token;
    std::string payload;
    long timeout_ms = 0;
    bool force_direct = false;
};
std::mutex g_polish_mutex;
std::vector<PolishCall> g_polish_calls;
ChatCompletions::Result g_polish_reply;

void SetPolishReply(const std::string &content)
{
    std::lock_guard<std::mutex> lock(g_polish_mutex);
    g_polish_reply = {};
    g_polish_reply.content = content;
}

void SetPolishFailure(ChatCompletions::Failure failure)
{
    std::lock_guard<std::mutex> lock(g_polish_mutex);
    g_polish_reply = {};
    g_polish_reply.failure = failure;
    g_polish_reply.detail = "HTTP 500：upstream said no";
}

std::vector<PolishCall> PolishCalls()
{
    std::lock_guard<std::mutex> lock(g_polish_mutex);
    return g_polish_calls;
}

void ResetPolish()
{
    std::lock_guard<std::mutex> lock(g_polish_mutex);
    g_polish_calls.clear();
    g_polish_reply = {};
    g_polish_reply.failure = ChatCompletions::Failure::Network;
}

bool InvokeOverlayCancel()
{
    std::function<void(WaveOverlay::Action)> handler;
    {
        std::lock_guard<std::mutex> lock(g_overlay_mutex);
        handler = g_overlay_action_handler;
    }
    if (!handler)
        return false;
    handler(WaveOverlay::Action::Cancel);
    return true;
}

std::mutex g_capture_mutex;
std::condition_variable g_capture_cv;
bool g_capture_entered = false;
bool g_capture_release = false;
int g_capture_stop_count = 0;
metasequoia::voice::AudioCapture::AudioCallback g_audio_callback;

void ResetCapture()
{
    std::lock_guard<std::mutex> lock(g_capture_mutex);
    g_capture_entered = false;
    g_capture_release = false;
    g_audio_callback = {};
}

bool CaptureEntered()
{
    std::lock_guard<std::mutex> lock(g_capture_mutex);
    return g_capture_entered;
}

bool InjectAudioFrames(std::size_t frames)
{
    metasequoia::voice::AudioCapture::AudioCallback callback;
    {
        std::lock_guard<std::mutex> lock(g_capture_mutex);
        callback = g_audio_callback;
    }
    if (!callback)
        return false;
    const std::vector<float> samples(frames, 0.2f);
    callback(samples.data(), samples.size());
    return true;
}

bool WaitCaptureEntered()
{
    return WaitFor([] {
        std::lock_guard<std::mutex> lock(g_capture_mutex);
        return g_capture_entered;
    });
}

void AllowCaptureStart()
{
    {
        std::lock_guard<std::mutex> lock(g_capture_mutex);
        g_capture_release = true;
    }
    g_capture_cv.notify_all();
    NotifyEffects();
}

int CaptureStopCount()
{
    std::lock_guard<std::mutex> lock(g_capture_mutex);
    return g_capture_stop_count;
}

std::mutex g_config_mutex;
std::condition_variable g_config_cv;
VoiceInputConfig g_config;
// 润色的接口配置在 [ai_service]（与 g_config 同一把锁）。SetConfig 不动它，润色用例经 UseConfig 单独设。
AiServiceConfig g_ai_config;
bool g_block_next_config_read = false;
bool g_config_read_entered = false;
bool g_config_read_release = false;
bool g_config_read_waiting = false;
std::atomic<int> g_config_read_count{0};

void SetConfig(const VoiceInputConfig &config)
{
    std::lock_guard<std::mutex> lock(g_config_mutex);
    g_config = config;
}

void SetAiServiceConfig(const AiServiceConfig &config)
{
    std::lock_guard<std::mutex> lock(g_config_mutex);
    g_ai_config = config;
}

void BlockNextConfigRead()
{
    std::unique_lock<std::mutex> lock(g_config_mutex);
    // ReleaseConfigRead only notifies; the old waiter may not have reacquired
    // the mutex yet. Wait for it to leave its gate before resetting release,
    // otherwise the old read would be trapped by the new gate. The bound turns
    // a missed release into a test failure instead of a harness hang.
    const bool exited = g_config_cv.wait_for(lock, milliseconds(5000), [] { return !g_config_read_waiting; });
    REQUIRE(exited);
    g_block_next_config_read = true;
    g_config_read_entered = false;
    g_config_read_release = false;
}

bool WaitConfigReadEntered(milliseconds timeout = milliseconds(5000))
{
    std::unique_lock<std::mutex> lock(g_config_mutex);
    return g_config_cv.wait_for(lock, timeout, [] { return g_config_read_entered; });
}

void ReleaseConfigRead()
{
    std::lock_guard<std::mutex> lock(g_config_mutex);
    g_config_read_release = true;
    g_config_cv.notify_all();
}

bool WaitConfigReadAfter(int previous)
{
    return WaitFor([previous] { return g_config_read_count.load() > previous; });
}

// The recognizer is a double keyed by model id: "fake-batch" recognizes after
// the recording ends (local_asr::Recognize), "fake-streaming" is a streaming
// session, and "fake-missing" is a model that has not been downloaded.
VoiceInputConfig TestConfig(bool enabled, const char *mode = "ralt")
{
    VoiceInputConfig config;
    config.enabled = enabled;
    config.hotkey_mode = mode;
    config.hotkey_hold_space_lock = true;
    config.local_asr_model = "fake-batch";
    config.start_sound = false;
    config.end_sound = false;
    config.mute_system_audio = false;
    config.polish_text = false;
    config.commit_mode = "tsf";
    return config;
}

// The streaming session is the only recognizer whose result comes out of
// Finish, which is what lets a test park the ASR phase. TSF commit mode keeps
// the commit on the fake IPC path instead of SendInput or the clipboard;
// polishing stays off.
VoiceInputConfig TestStreamingConfig(bool enabled, const char *mode = "ralt")
{
    VoiceInputConfig config = TestConfig(enabled, mode);
    config.local_asr_model = "fake-streaming";
    return config;
}

// Polishing through a user-typed endpoint. Nothing listens there: the chat
// transport is a double. 润色开关在 [voice_input]，接口配置在 [ai_service]。
struct PolishScenario
{
    VoiceInputConfig voice;
    AiServiceConfig ai;
};

PolishScenario TestPolishConfig(const char *provider, const char *endpoint)
{
    PolishScenario scenario;
    scenario.voice = TestConfig(true);
    scenario.voice.polish_text = true;
    scenario.ai.provider = provider;
    scenario.ai.endpoints[provider] = endpoint;
    scenario.ai.models[provider] = "test-model";
    scenario.ai.tokens[provider] = "sk-test";
    return scenario;
}

// Publishes a configuration the way a config reload does: the hooks follow the
// enabled switch and the hotkey mode only after RefreshInputHooks.
void UseConfig(const VoiceInputConfig &config)
{
    SetConfig(config);
    SetAiServiceConfig({});
    VoiceInput::RefreshInputHooks();
}

void UseConfig(const PolishScenario &scenario)
{
    SetConfig(scenario.voice);
    SetAiServiceConfig(scenario.ai);
    VoiceInput::RefreshInputHooks();
}

bool WaitRecording()
{
    return WaitFor([] { return VoiceInput::IsRecording(); });
}

bool WaitNormalStop(int stop_before, int hides_before)
{
    return WaitFor([stop_before, hides_before] {
        return CaptureStopCount() > stop_before && g_hide_count.load() >= hides_before + 2 && !g_actions_visible.load();
    });
}

LRESULT SendKey(UINT vk, bool down, bool system_key = false)
{
    KBDLLHOOKSTRUCT key{};
    key.vkCode = vk;
    const WPARAM message = down ? (system_key ? WM_SYSKEYDOWN : WM_KEYDOWN) : (system_key ? WM_SYSKEYUP : WM_KEYUP);
    return VoiceInput::Detail::KeyboardHookProc(HC_ACTION, message, reinterpret_cast<LPARAM>(&key));
}

void KeyDown(UINT vk, bool system_key = false)
{
    SendKey(vk, true, system_key);
}

void KeyUp(UINT vk, bool system_key = false)
{
    SendKey(vk, false, system_key);
}

void PressSpace()
{
    KeyDown(VK_SPACE);
    KeyUp(VK_SPACE);
}

void PressCtrlF9()
{
    KeyDown(VK_LCONTROL);
    KeyDown(VK_F9);
    KeyUp(VK_F9);
    KeyUp(VK_LCONTROL);
}

// 自定义快捷键测试统一用 "Ctrl+Shift+KeyK"。主键是 'K'（0x4B）。
constexpr UINT kCustomMainVk = 'K';

// 按下 Ctrl + Shift，再按主键；返回主键按下这一下的钩子结果（非 0 表示被吞）。
LRESULT PressCustomChordDown()
{
    KeyDown(VK_LCONTROL);
    KeyDown(VK_LSHIFT);
    return SendKey(kCustomMainVk, true);
}

LRESULT ReleaseCustomMain()
{
    return SendKey(kCustomMainVk, false);
}

void ReleaseCustomModifiers()
{
    KeyUp(VK_LSHIFT);
    KeyUp(VK_LCONTROL);
}

VoiceInputConfig TestCustomConfig(const char *mode, const char *chord)
{
    VoiceInputConfig config = TestConfig(true, mode);
    config.hotkey_custom = chord;
    return config;
}

// One middle-button event through the real mouse-hook entry. A non-zero result
// means the hook swallowed the event.
LRESULT SendMiddle(bool down, DWORD flags = 0)
{
    MSLLHOOKSTRUCT mouse{};
    mouse.flags = flags;
    return VoiceInput::Detail::MouseHookProc(HC_ACTION, down ? WM_MBUTTONDOWN : WM_MBUTTONUP,
                                             reinterpret_cast<LPARAM>(&mouse));
}

enum class Gesture
{
    RAlt,
    CtrlWin,
    RCtrlRAlt
};

void BeginGesture(Gesture gesture)
{
    switch (gesture)
    {
    case Gesture::RAlt:
        KeyDown(VK_RMENU, true);
        break;
    case Gesture::CtrlWin:
        KeyDown(VK_LCONTROL);
        KeyDown(VK_LWIN);
        break;
    case Gesture::RCtrlRAlt:
        KeyDown(VK_RCONTROL);
        KeyDown(VK_RMENU, true);
        break;
    }
}

void EndGesture(Gesture gesture)
{
    switch (gesture)
    {
    case Gesture::RAlt:
        KeyUp(VK_RMENU, true);
        break;
    case Gesture::CtrlWin:
        KeyUp(VK_LWIN);
        KeyUp(VK_LCONTROL);
        break;
    case Gesture::RCtrlRAlt:
        KeyUp(VK_RMENU, true);
        KeyUp(VK_RCONTROL);
        break;
    }
}

void StartGesture(Gesture gesture)
{
    ResetCapture();
    BeginGesture(gesture);
    PumpMessages();
    REQUIRE(WaitCaptureEntered());
}

void ReleaseTestKeys()
{
    KeyUp(VK_RMENU, true);
    KeyUp(VK_LCONTROL);
    KeyUp(VK_RCONTROL);
    KeyUp(VK_LWIN);
    KeyUp(VK_RWIN);
    KeyUp(VK_F9);
    KeyUp(VK_ESCAPE);
    SendMiddle(false);
}

// A Start sent while no recording exists parks in the disabled config read.
// Reaching that read proves the control thread crossed every earlier command,
// including the action whose effect the test is about.
bool QueueDisabledStartBarrier()
{
    SetConfig(TestConfig(false));
    BlockNextConfigRead();
    VoiceInput::StartRecording();
    return WaitConfigReadEntered(milliseconds(2000));
}

// Toggle reaches the config read whether the control thread is idle (Start) or
// a build without the startup marker has already committed a recording (Stop),
// so the config-gate tests can report the capture flag instead of hanging on
// the capture gate. Releasing the capture gate only runs after the barrier
// times out, which is already a failure.
bool QueueToggleBarrierAllowingBrokenCapture()
{
    SetConfig(TestConfig(false));
    BlockNextConfigRead();
    VoiceInput::ToggleRecording();
    bool reached = WaitConfigReadEntered(milliseconds(2000));
    if (!reached)
    {
        AllowCaptureStart();
        reached = WaitConfigReadEntered();
    }
    return reached;
}

void VerifyNextHoldStartsAndStops()
{
    UseConfig(TestConfig(true));
    StartGesture(Gesture::RAlt);
    AllowCaptureStart();
    REQUIRE(WaitRecording());
    const int stop_before = CaptureStopCount();
    const int hides_before = g_hide_count.load();
    EndGesture(Gesture::RAlt);
    REQUIRE(WaitNormalStop(stop_before, hides_before));
    REQUIRE(!VoiceInput::IsRecording());
}

void PreparePendingAsr()
{
    UseConfig(TestStreamingConfig(true));
    StartGesture(Gesture::RAlt);
    AllowCaptureStart();
    REQUIRE(WaitRecording());
    REQUIRE(InjectAudioFrames(4800)); // 0.3 s at 16 kHz: more than 0.25 s
    VoiceInput::StopRecording();
    REQUIRE(WaitAsrFinishEntered());
    REQUIRE(!VoiceInput::IsRecording());
    // Release the physical key only after recording ended: this posts an idle
    // Stop (filtered by the entry rules) and clears the hook suppression state,
    // so a following Refresh cannot fall back to SendInput.
    EndGesture(Gesture::RAlt);
    PumpMessages();
}

void ExpectPendingAsrCommit()
{
    const bool barriered = QueueDisabledStartBarrier();
    ReleaseConfigRead();
    ReleaseAsrFinish();
    REQUIRE(barriered);
    REQUIRE(WaitForResult());
    REQUIRE_EQ(DeliveredText(), std::wstring(kFixedAsrText));
}

// Public Start, no physical hold: Refresh must not find a synthetic RAlt to
// release, and a disabled config means it installs no OS hook. Only the real
// control queue and capture.start gate are involved.
void PrepareCapturingAudio()
{
    SetConfig(TestStreamingConfig(true));
    ResetCapture();
    VoiceInput::StartRecording();
    REQUIRE(WaitCaptureEntered());
    AllowCaptureStart();
    REQUIRE(WaitRecording());
    REQUIRE(InjectAudioFrames(4800));
}

struct ServiceFixture
{
    // The teardown Cancel covers a start still parked in the config or capture
    // gate. Negative lifecycle tests below disable it so a teardown Cancel
    // cannot supply the stop/finish they assert absent; cleanup still releases
    // every gate and Shutdown waits for all recognition futures.
    explicit ServiceFixture(bool cancel_on_teardown = true, const char *mode = "ralt")
        : cancel_on_teardown_(cancel_on_teardown)
    {
        SetConfig(TestConfig(true, mode));
        ResetCapture();
        ResetObservations();
        ResetCommit();
        ResetAsr();
        ResetPolish();
        // An empty table: tests that want corrections write their own.
        std::error_code error;
        std::filesystem::remove(VoiceCorrections::FilePath(), error);
        if (!VoiceInput::Initialize())
            throw std::runtime_error("VoiceInput::Initialize failed");
        VoiceInput::SetImeActive(true);
    }

    ~ServiceFixture()
    {
        // Release every gate before Shutdown: an assertion can fail while the
        // control thread is in the config or capture gate and while the ASR
        // worker is parked in Finish.
        ReleaseQueue();
        {
            std::lock_guard<std::mutex> lock(g_config_mutex);
            g_block_next_config_read = false;
            g_config_read_release = true;
        }
        g_config_cv.notify_all();
        {
            std::lock_guard<std::mutex> lock(g_asr_mutex);
            g_asr_finish_release = true;
        }
        g_asr_cv.notify_all();
        {
            std::lock_guard<std::mutex> lock(g_capture_mutex);
            g_capture_release = true;
        }
        g_capture_cv.notify_all();
        NotifyEffects();
        // The real handlers clear the physical-key and middle-button state.
        ReleaseTestKeys();
        if (cancel_on_teardown_)
            VoiceInput::CancelRecording();
        // Shutdown waits for every recognition future, so leaving the fixture
        // scope is a real "the future finished" barrier.
        VoiceInput::Shutdown();
    }

    ServiceFixture(const ServiceFixture &) = delete;
    ServiceFixture &operator=(const ServiceFixture &) = delete;

  private:
    bool cancel_on_teardown_ = true;
};

enum class QueuedStartEnd
{
    Stop,
    Cancel,
    ImeReactivation
};

void VerifyQueuedLockedStartIsRetired(QueuedStartEnd action)
{
    ServiceFixture fixture;
    PreparePendingAsr();

    // Park on the next idle checkpoint after a disabled sentinel Start. The
    // earlier ASR stays blocked in Finish throughout the queued-start race.
    REQUIRE(QueueDisabledStartBarrier());
    PauseNextIdleQueue();
    ReleaseConfigRead();
    REQUIRE(WaitQueuePaused());
    SetConfig(TestStreamingConfig(true));
    ResetCapture();
    AllowCaptureStart(); // A broken build must report an attempt, not hang.

    BeginGesture(Gesture::RAlt);
    PressSpace();
    EndGesture(Gesture::RAlt); // Pending lock suppresses a hold-release Stop.
    PumpMessages();            // Start -> Lock, both still waiting for the control thread.
    switch (action)
    {
    case QueuedStartEnd::Stop:
        VoiceInput::StopRecording();
        break;
    case QueuedStartEnd::Cancel:
        VoiceInput::CancelRecording();
        break;
    case QueuedStartEnd::ImeReactivation:
        VoiceInput::SetImeActive(false);
        VoiceInput::SetImeActive(true);
        break;
    }

    REQUIRE(ReleaseQueueAndWaitIdle());
    REQUIRE(!CaptureEntered());
    REQUIRE(!VoiceInput::IsRecording());
    ReleaseAsrFinish();
    REQUIRE(WaitForResult());
    REQUIRE_EQ(DeliveredText(), std::wstring(kFixedAsrText));
    VerifyNextHoldStartsAndStops();
}

void VerifyDelayedRecordingMessage(bool toggle, bool during_startup)
{
    // The hotkey is a single choice now: the toggle variant runs entirely in
    // ctrl_f9 mode, the hold variant in ralt mode.
    ServiceFixture fixture(true, toggle ? "ctrl_f9" : "ralt");
    if (toggle)
    {
        ResetCapture();
        PressCtrlF9();
        PumpMessages();
        REQUIRE(WaitCaptureEntered());
    }
    else
        StartGesture(Gesture::RAlt);
    AllowCaptureStart();
    REQUIRE(WaitRecording());
    const int before_cancel = CaptureStopCount();
    if (toggle)
        PressCtrlF9();
    else
        EndGesture(Gesture::RAlt);
    // Leave A's window message pending while direct API calls cancel A and
    // start B. None of the waits below dispatch that message early.
    VoiceInput::CancelRecording();
    REQUIRE(WaitWithoutPumping(
        [before_cancel] { return CaptureStopCount() > before_cancel && !VoiceInput::IsRecording(); }));
    ResetCapture();
    VoiceInput::StartRecording();
    REQUIRE(WaitWithoutPumping(CaptureEntered));
    const int before_delivery = CaptureStopCount();
    if (!during_startup)
    {
        PauseNextIdleQueue();
        AllowCaptureStart();
        REQUIRE(WaitQueuePaused());
    }

    PumpMessages();
    // A harmless Start supplies a queue checkpoint even when the stale
    // message is rejected without waking the control thread.
    VoiceInput::StartRecording();
    if (during_startup)
    {
        PauseNextIdleQueue();
        AllowCaptureStart();
        REQUIRE(WaitQueuePaused());
    }
    else
        REQUIRE(ReleaseQueueAndWaitIdle());
    REQUIRE(VoiceInput::IsRecording());
    REQUIRE_EQ(CaptureStopCount(), before_delivery);
    ReleaseQueue();
}
} // namespace

TEST_CASE(delayed_stop_message_does_not_stop_new_recording)
{
    VerifyDelayedRecordingMessage(false, false);
}

TEST_CASE(delayed_toggle_message_does_not_stop_new_recording)
{
    VerifyDelayedRecordingMessage(true, false);
}

TEST_CASE(delayed_stop_message_does_not_abort_new_start)
{
    VerifyDelayedRecordingMessage(false, true);
}

TEST_CASE(delayed_toggle_message_does_not_abort_new_start)
{
    VerifyDelayedRecordingMessage(true, true);
}

TEST_CASE(queued_start_lock_stop_retires_start_and_preserves_asr)
{
    VerifyQueuedLockedStartIsRetired(QueuedStartEnd::Stop);
}

TEST_CASE(queued_start_lock_cancel_retires_start_and_preserves_asr)
{
    VerifyQueuedLockedStartIsRetired(QueuedStartEnd::Cancel);
}

TEST_CASE(queued_start_lock_ime_reactivation_retires_start_and_preserves_asr)
{
    VerifyQueuedLockedStartIsRetired(QueuedStartEnd::ImeReactivation);
}

// Start is still initializing when Space requests the lock and the hold
// shortcut is released. The start must commit, and the next hold must choose
// Stop rather than leaving a lock with no recording.
TEST_CASE(space_during_startup_locks_and_next_gesture_stops)
{
    ServiceFixture fixture;
    StartGesture(Gesture::RAlt);

    PressSpace();
    PressSpace();
    PumpMessages();
    EndGesture(Gesture::RAlt);
    PumpMessages();

    AllowCaptureStart();
    REQUIRE(WaitRecording());
    REQUIRE(WaitFor([] { return g_actions_true_count.load() >= 2; }));
    REQUIRE(g_actions_visible.load());

    const int stop_before = CaptureStopCount();
    const int hides_before = g_hide_count.load();
    BeginGesture(Gesture::RAlt);
    PumpMessages();
    EndGesture(Gesture::RAlt);
    REQUIRE(WaitNormalStop(stop_before, hides_before));
    REQUIRE(!VoiceInput::IsRecording());
    // Start + one Lock + Stop's batch-recognition state.
    REQUIRE_EQ(g_actions_true_count.load(), 3);

    // A fresh hold starts and its release stops: no stale lock remains.
    ResetObservations();
    StartGesture(Gesture::RAlt);
    AllowCaptureStart();
    REQUIRE(WaitRecording());
    const int second_stop = CaptureStopCount();
    const int second_hides = g_hide_count.load();
    EndGesture(Gesture::RAlt);
    REQUIRE(WaitNormalStop(second_stop, second_hides));
    REQUIRE(!VoiceInput::IsRecording());
}

// A Start that fails before touching the microphone must not leave a queued
// Lock that makes the next hold choose Stop.
TEST_CASE(failed_start_with_queued_lock_does_not_lock_next_gesture)
{
    ServiceFixture fixture;
    SetConfig(TestConfig(false));
    BlockNextConfigRead();

    // The public Start (not a hook call) takes the config gate.
    VoiceInput::StartRecording();
    REQUIRE(WaitConfigReadEntered());

    ResetCapture();
    BeginGesture(Gesture::RAlt); // queues a second, disabled Start
    PumpMessages();
    PressSpace(); // pending ticket
    PumpMessages();
    const int before_release = g_config_read_count.load();
    ReleaseConfigRead();
    // The queued Start reads the disabled config first; the Lock follows it.
    REQUIRE(WaitConfigReadAfter(before_release));

    // A Start queued after the Lock reaches the same read only after the Lock
    // has run, so this wait crosses the queue execution point in order.
    const int before_sentinel = g_config_read_count.load();
    VoiceInput::StartRecording();
    REQUIRE(WaitConfigReadAfter(before_sentinel));
    EndGesture(Gesture::RAlt);
    SetConfig(TestConfig(true));

    for (int i = 0; i < 3; ++i)
    {
        StartGesture(Gesture::RAlt);
        AllowCaptureStart();
        REQUIRE(WaitRecording());
        const int stop_before = CaptureStopCount();
        const int hides_before = g_hide_count.load();
        EndGesture(Gesture::RAlt);
        REQUIRE(WaitNormalStop(stop_before, hides_before));
        REQUIRE(!VoiceInput::IsRecording());
    }
}

// Cancelling a starting capture must invalidate its own queued Lock before a
// new Start exists. The stale Lock arriving after that Start must not lock the
// new recording, and the next hold must start rather than post Stop.
TEST_CASE(external_cancel_with_queued_lock_does_not_lock_next_gesture)
{
    ServiceFixture fixture;
    StartGesture(Gesture::RAlt);

    PressSpace();                  // pending ticket; Lock message not dispatched
    VoiceInput::CancelRecording(); // carries that ticket
    VoiceInput::StartRecording();  // new Start before the old Lock is dispatched
    PumpMessages();                // dispatch the old Lock behind the new Start
    const int stop_before = CaptureStopCount();
    AllowCaptureStart(); // abort first Start, cancel, then start again
    REQUIRE(WaitRecording());

    const int hides_before = g_hide_count.load();
    EndGesture(Gesture::RAlt); // the stale Lock must not keep this locked
    REQUIRE(WaitNormalStop(stop_before, hides_before));
    REQUIRE(!VoiceInput::IsRecording());

    for (int i = 0; i < 2; ++i)
    {
        StartGesture(Gesture::RAlt);
        AllowCaptureStart();
        REQUIRE(WaitRecording());
        const int loop_stop = CaptureStopCount();
        const int loop_hides = g_hide_count.load();
        EndGesture(Gesture::RAlt);
        REQUIRE(WaitNormalStop(loop_stop, loop_hides));
        REQUIRE(!VoiceInput::IsRecording());
    }
}

// Without Space, releasing the hold shortcut still aborts a starting capture
// and stops a committed recording.
TEST_CASE(plain_hold_release_aborts_startup_and_stops_recording)
{
    ServiceFixture fixture;
    StartGesture(Gesture::RAlt);

    const int abort_stop = CaptureStopCount();
    EndGesture(Gesture::RAlt);
    // Deliver Stop while capture.start() is still gated, so this is the abort
    // path rather than a race with a just-committed recording.
    PumpMessages();
    AllowCaptureStart();
    REQUIRE(WaitFor([abort_stop] { return CaptureStopCount() > abort_stop; }));
    REQUIRE(!VoiceInput::IsRecording());

    StartGesture(Gesture::RAlt);
    AllowCaptureStart();
    REQUIRE(WaitRecording());
    const int stop_before = CaptureStopCount();
    const int hides_before = g_hide_count.load();
    EndGesture(Gesture::RAlt);
    REQUIRE(WaitNormalStop(stop_before, hides_before));
    REQUIRE(!VoiceInput::IsRecording());
}

// Ctrl+F9 toggles through the same hook and control queue.
TEST_CASE(ctrl_f9_toggle_starts_and_stops)
{
    ServiceFixture fixture(true, "ctrl_f9");
    ResetCapture();
    PressCtrlF9();
    PumpMessages();
    REQUIRE(WaitCaptureEntered());
    AllowCaptureStart();
    REQUIRE(WaitRecording());

    const int stop_before = CaptureStopCount();
    const int hides_before = g_hide_count.load();
    PressCtrlF9();
    PumpMessages();
    REQUIRE(WaitNormalStop(stop_before, hides_before));
    REQUIRE(!VoiceInput::IsRecording());
}

// 自定义 toggle 方式：按一下 Ctrl+Shift+K 开始，再按一下结束；主键的按下和抬起成对被吞。
TEST_CASE(custom_toggle_starts_and_stops)
{
    ServiceFixture fixture;
    UseConfig(TestCustomConfig("custom_toggle", "Ctrl+Shift+KeyK"));
    ResetCapture();
    REQUIRE(PressCustomChordDown() != 0); // 主键按下被吞
    REQUIRE(ReleaseCustomMain() != 0);    // 对应的抬起也被吞（成对）
    ReleaseCustomModifiers();
    PumpMessages();
    REQUIRE(WaitCaptureEntered());
    AllowCaptureStart();
    REQUIRE(WaitRecording());

    const int stop_before = CaptureStopCount();
    const int hides_before = g_hide_count.load();
    REQUIRE(PressCustomChordDown() != 0);
    REQUIRE(ReleaseCustomMain() != 0);
    ReleaseCustomModifiers();
    PumpMessages();
    REQUIRE(WaitNormalStop(stop_before, hides_before));
    REQUIRE(!VoiceInput::IsRecording());
}

// 自定义 hold 方式：按住 Ctrl+Shift+K 录音，松开主键结束。
TEST_CASE(custom_hold_starts_and_stops_on_release)
{
    ServiceFixture fixture;
    UseConfig(TestCustomConfig("custom_hold", "Ctrl+Shift+KeyK"));
    ResetCapture();
    REQUIRE(PressCustomChordDown() != 0);
    PumpMessages();
    REQUIRE(WaitCaptureEntered());
    AllowCaptureStart();
    REQUIRE(WaitRecording());

    const int stop_before = CaptureStopCount();
    const int hides_before = g_hide_count.load();
    REQUIRE(ReleaseCustomMain() != 0); // 松开主键结束，并吞掉这次抬起
    ReleaseCustomModifiers();
    PumpMessages();
    REQUIRE(WaitNormalStop(stop_before, hides_before));
    REQUIRE(!VoiceInput::IsRecording());
}

// 自定义 hold：任一必需修饰键先松开也结束（主键还按着）。
TEST_CASE(custom_hold_ends_when_modifier_released_first)
{
    ServiceFixture fixture;
    UseConfig(TestCustomConfig("custom_hold", "Ctrl+Shift+KeyK"));
    ResetCapture();
    REQUIRE(PressCustomChordDown() != 0);
    PumpMessages();
    REQUIRE(WaitCaptureEntered());
    AllowCaptureStart();
    REQUIRE(WaitRecording());

    const int stop_before = CaptureStopCount();
    const int hides_before = g_hide_count.load();
    KeyUp(VK_LCONTROL); // 松开一个必需修饰键
    PumpMessages();
    REQUIRE(WaitNormalStop(stop_before, hides_before));
    REQUIRE(!VoiceInput::IsRecording());
    ReleaseCustomMain();
    KeyUp(VK_LSHIFT);
}

// 自定义方式下，录音中按 Esc 取消。
TEST_CASE(custom_toggle_esc_cancels)
{
    ServiceFixture fixture;
    UseConfig(TestCustomConfig("custom_toggle", "Ctrl+Shift+KeyK"));
    ResetCapture();
    REQUIRE(PressCustomChordDown() != 0);
    ReleaseCustomMain();
    ReleaseCustomModifiers();
    PumpMessages();
    REQUIRE(WaitCaptureEntered());
    AllowCaptureStart();
    REQUIRE(WaitRecording());

    const int stop_before = CaptureStopCount();
    REQUIRE(SendKey(VK_ESCAPE, true) != 0); // Esc 被吞并取消
    SendKey(VK_ESCAPE, false);
    PumpMessages();
    REQUIRE(WaitFor([stop_before] { return CaptureStopCount() > stop_before && !VoiceInput::IsRecording(); }));
}

// 自定义 hold 的空格锁定：锁定后松开主键不停止，再按一次才结束。
TEST_CASE(custom_hold_space_lock_keeps_recording)
{
    ServiceFixture fixture;
    UseConfig(TestCustomConfig("custom_hold", "Ctrl+Shift+KeyK"));
    ResetCapture();
    REQUIRE(PressCustomChordDown() != 0);
    PumpMessages();
    REQUIRE(WaitCaptureEntered());
    AllowCaptureStart();
    REQUIRE(WaitRecording());

    PressSpace(); // 锁定
    PumpMessages();
    REQUIRE(WaitFor([] { return g_actions_true_count.load() >= 1; }));
    const int stop_before = CaptureStopCount();
    ReleaseCustomMain(); // 已锁定：松开主键不结束
    ReleaseCustomModifiers();
    PumpMessages();
    REQUIRE(VoiceInput::IsRecording());
    REQUIRE_EQ(CaptureStopCount(), stop_before);

    // 再按一次自定义快捷键结束。
    const int hides_before = g_hide_count.load();
    REQUIRE(PressCustomChordDown() != 0);
    ReleaseCustomMain();
    ReleaseCustomModifiers();
    PumpMessages();
    REQUIRE(WaitNormalStop(stop_before, hides_before));
    REQUIRE(!VoiceInput::IsRecording());
}

// 没录快捷键（hotkey_custom 为空）时，自定义方式不监听、不吞键、不开始录音。
TEST_CASE(custom_unset_chord_does_nothing)
{
    ServiceFixture fixture;
    UseConfig(TestCustomConfig("custom_toggle", ""));
    ResetCapture();
    REQUIRE(PressCustomChordDown() == 0); // 不吞
    ReleaseCustomMain();
    ReleaseCustomModifiers();
    PumpMessages();
    REQUIRE(!VoiceInput::IsRecording());
}

// 修饰键不齐时不触发（防误触），主键原样放行。
TEST_CASE(custom_toggle_ignores_wrong_modifiers)
{
    ServiceFixture fixture;
    UseConfig(TestCustomConfig("custom_toggle", "Ctrl+Shift+KeyK"));
    ResetCapture();
    KeyDown(VK_LCONTROL); // 只有 Ctrl，少了 Shift
    REQUIRE(SendKey(kCustomMainVk, true) == 0);
    SendKey(kCustomMainVk, false);
    KeyUp(VK_LCONTROL);
    PumpMessages();
    REQUIRE(!VoiceInput::IsRecording());
}

// 换触发方式后，自定义长按的状态被 RefreshInputHooks 释放，不会把录音留在后台。
TEST_CASE(custom_mode_switch_releases_recording)
{
    ServiceFixture fixture;
    UseConfig(TestCustomConfig("custom_hold", "Ctrl+Shift+KeyK"));
    ResetCapture();
    REQUIRE(PressCustomChordDown() != 0);
    PumpMessages();
    REQUIRE(WaitCaptureEntered());
    AllowCaptureStart();
    REQUIRE(WaitRecording());

    const int stop_before = CaptureStopCount();
    UseConfig(TestConfig(true, "mouse_middle_toggle")); // 换方式：应停掉正在进行的长按录音
    PumpMessages();
    REQUIRE(WaitFor([stop_before] { return CaptureStopCount() > stop_before && !VoiceInput::IsRecording(); }));
    ReleaseCustomMain();
    ReleaseCustomModifiers();
}

// ---- 会议纪要快捷键接进共用键盘钩子（SPEC3 §6.1）----
// 测试接缝：只设置会议纪要组合键，不重装系统钩子（钩子在测试里是桩）。
namespace VoiceInput::Detail
{
void SetMeetingHotkeyChord(const std::string &chord);
}
namespace
{
std::atomic<int> g_meeting_toggle_count{0};
void MeetingToggleCounter()
{
    g_meeting_toggle_count.fetch_add(1);
}
} // namespace

// 与语音触发方式无关、语音输入整体关闭时也要能用；按下（不含自动重复）即触发并吞键，抬起成对吞。
TEST_CASE(meeting_hotkey_toggles_when_voice_disabled)
{
    ServiceFixture fixture;
    UseConfig(TestConfig(false, "ralt")); // 语音输入关闭
    VoiceInput::SetImeActive(false);      // 输入法未激活
    g_meeting_toggle_count = 0;
    VoiceInput::SetMeetingToggleHandler(&MeetingToggleCounter);
    VoiceInput::Detail::SetMeetingHotkeyChord("Ctrl+Shift+KeyM");

    KeyDown(VK_LCONTROL);
    KeyDown(VK_LSHIFT);
    REQUIRE(SendKey('M', true) == 1); // 按下即触发并吞
    REQUIRE(g_meeting_toggle_count.load() == 1);
    REQUIRE(SendKey('M', true) == 1); // 自动重复：仍吞，不再触发
    REQUIRE(g_meeting_toggle_count.load() == 1);
    REQUIRE(SendKey('M', false) == 1); // 抬起成对吞
    KeyUp(VK_LSHIFT);
    KeyUp(VK_LCONTROL);

    // 修饰键不齐（只按 M）：放行、不触发。
    REQUIRE(SendKey('M', true) != 1);
    REQUIRE(g_meeting_toggle_count.load() == 1);
    SendKey('M', false);

    VoiceInput::Detail::SetMeetingHotkeyChord("");
    VoiceInput::SetMeetingToggleHandler(nullptr);
}

// All three supported hold shortcuts share the hook's gesture lifecycle.
TEST_CASE(hold_shortcuts_share_gesture_lifecycle)
{
    ServiceFixture fixture;
    for (const Gesture gesture : {Gesture::RAlt, Gesture::CtrlWin, Gesture::RCtrlRAlt})
    {
        UseConfig(TestConfig(true, gesture == Gesture::RAlt      ? "ralt"
                                   : gesture == Gesture::CtrlWin ? "ctrl_win"
                                                                 : "rctrl_ralt"));
        StartGesture(gesture);
        AllowCaptureStart();
        REQUIRE(WaitRecording());
        const int stop_before = CaptureStopCount();
        const int hides_before = g_hide_count.load();
        EndGesture(gesture);
        REQUIRE(WaitNormalStop(stop_before, hides_before));
        REQUIRE(!VoiceInput::IsRecording());
    }
}

// A Lock still waiting in the message queue is a real request: the next hold
// must end that recording instead of starting another one.
TEST_CASE(pending_lock_makes_next_hold_stop)
{
    ServiceFixture fixture;
    StartGesture(Gesture::RAlt);
    AllowCaptureStart();
    REQUIRE(WaitRecording());

    PressSpace();              // pending; do not dispatch the Lock yet
    EndGesture(Gesture::RAlt); // pending must not be cancelled on release
    const int stop_before = CaptureStopCount();
    const int hides_before = g_hide_count.load();

    BeginGesture(Gesture::RAlt); // pending -> Stop, not Start
    PumpMessages();              // Lock then Stop
    REQUIRE(WaitNormalStop(stop_before, hides_before));
    REQUIRE(!VoiceInput::IsRecording());
    EndGesture(Gesture::RAlt);

    // A fresh hold starts and stops normally.
    StartGesture(Gesture::RAlt);
    AllowCaptureStart();
    REQUIRE(WaitRecording());
    const int next_stop = CaptureStopCount();
    const int next_hides = g_hide_count.load();
    EndGesture(Gesture::RAlt);
    REQUIRE(WaitNormalStop(next_stop, next_hides));
    REQUIRE(!VoiceInput::IsRecording());
}

// A Stop created for an older request must not clear a newer pending Space
// request when it is finally executed before that request's Lock.
TEST_CASE(stale_stop_does_not_clear_next_space_request)
{
    ServiceFixture fixture;
    StartGesture(Gesture::RAlt); // first Start is gated in capture.start()

    PressSpace();                    // pending T1
    PumpMessages();                  // Lock T1 queued behind the blocked Start
    VoiceInput::StopRecording();     // Stop T1, still queued behind the Start
    VoiceInput::SetImeActive(false); // resets all lock state; queues Cancel 0
    VoiceInput::SetImeActive(true);
    ResetObservations();

    BeginGesture(Gesture::RAlt); // state 0 -> Start
    PressSpace();                // pending T2
    PumpMessages();              // dispatch Start and Lock T2
    AllowCaptureStart();         // abort first Start, then Cancel, Start, Lock

    REQUIRE(WaitRecording());
    REQUIRE(WaitFor([] { return g_actions_true_count.load() >= 2; }));
    REQUIRE(g_actions_visible.load());

    const int stop_before = CaptureStopCount();
    const int hides_before = g_hide_count.load();
    EndGesture(Gesture::RAlt); // applied lock: release must not stop

    // The lock is still applied, so the next hold ends the recording instead
    // of starting another one; its stop completion is the evidence.
    BeginGesture(Gesture::RAlt);
    PumpMessages();
    REQUIRE(WaitNormalStop(stop_before, hides_before));
    REQUIRE(!VoiceInput::IsRecording());
    EndGesture(Gesture::RAlt);

    StartGesture(Gesture::RAlt);
    AllowCaptureStart();
    REQUIRE(WaitRecording());
    const int next_stop = CaptureStopCount();
    const int next_hides = g_hide_count.load();
    EndGesture(Gesture::RAlt);
    REQUIRE(WaitNormalStop(next_stop, next_hides));
    REQUIRE(!VoiceInput::IsRecording());
}

// Switching IMEs while a Space-locked start is still initializing must abort
// that start instead of committing the recording after deactivation.
TEST_CASE(ime_deactivation_cancels_pending_space_locked_start)
{
    ServiceFixture fixture;
    StartGesture(Gesture::RAlt);

    PressSpace();
    PumpMessages();
    EndGesture(Gesture::RAlt);
    PumpMessages();
    const int stop_before = CaptureStopCount();
    VoiceInput::SetImeActive(false);
    AllowCaptureStart();
    REQUIRE(WaitFor([stop_before] { return CaptureStopCount() > stop_before; }));
    REQUIRE(!VoiceInput::IsRecording());
}

// Disabling voice input while a Space-locked start is still initializing must
// abort that start, and the next hold must work after re-enabling it.
TEST_CASE(refresh_disabled_aborts_starting_space_locked_capture)
{
    ServiceFixture fixture;
    StartGesture(Gesture::RAlt);

    PressSpace();
    PumpMessages();
    EndGesture(Gesture::RAlt); // pending lock: release posts no Stop

    SetConfig(TestConfig(false));
    const int stop_before = CaptureStopCount();
    VoiceInput::RefreshInputHooks();
    AllowCaptureStart();
    REQUIRE(WaitFor([stop_before] { return CaptureStopCount() > stop_before; }));
    REQUIRE(!VoiceInput::IsRecording());

    UseConfig(TestConfig(true));
    StartGesture(Gesture::RAlt);
    AllowCaptureStart();
    REQUIRE(WaitRecording());
    const int next_stop = CaptureStopCount();
    const int next_hides = g_hide_count.load();
    EndGesture(Gesture::RAlt);
    REQUIRE(WaitNormalStop(next_stop, next_hides));
    REQUIRE(!VoiceInput::IsRecording());
}

// A Stop arriving after recording ended but while Finish still blocks the ASR
// worker was filtered by the legacy idle rule; the recognized text must commit.
TEST_CASE(stop_during_pending_asr_finish_commits_result)
{
    ServiceFixture fixture;
    PreparePendingAsr();
    VoiceInput::StopRecording();
    ExpectPendingAsrCommit();
}

// Same phase for the public Cancel entry: the legacy idle entry filter dropped
// it, so the already-finished audio still produced the fixed text.
TEST_CASE(cancel_during_pending_asr_finish_commits_result)
{
    ServiceFixture fixture;
    PreparePendingAsr();
    VoiceInput::CancelRecording();
    ExpectPendingAsrCommit();
}

// Switching IMEs while Finish is pending must not invalidate the ASR result.
TEST_CASE(ime_deactivation_during_pending_asr_finish_commits_result)
{
    ServiceFixture fixture;
    PreparePendingAsr();
    VoiceInput::SetImeActive(false);
    // Reactivate so the config-read sentinel can run; the deactivation's Cancel
    // is already enqueued ahead of it.
    VoiceInput::SetImeActive(true);
    ExpectPendingAsrCommit();
}

// Disabling voice input through Refresh while Finish is pending must not
// invalidate the ASR result.
TEST_CASE(disabled_refresh_during_pending_asr_finish_commits_result)
{
    ServiceFixture fixture;
    PreparePendingAsr();
    SetConfig(TestConfig(false));
    VoiceInput::RefreshInputHooks();
    ExpectPendingAsrCommit();
}

// The overlay's own Cancel is the one legacy path that intentionally invalidated
// a pending result: its callback bumps g_voice_session before the command runs.
TEST_CASE(overlay_cancel_during_pending_asr_finish_discards_result)
{
    // No teardown Cancel: leaving the fixture scope is the only event after the
    // release, and its Shutdown waits for the recognition future to finish. The
    // commit decision therefore cannot be masked by an idle teardown Cancel that
    // bumps g_voice_session. The pending ASR has no capture/start to cancel.
    {
        ServiceFixture fixture(false);
        PreparePendingAsr();
        REQUIRE(InvokeOverlayCancel());
        PumpMessages(); // dispatch the callback's Cancel before the sentinel Start

        const bool barriered = QueueDisabledStartBarrier();
        ReleaseConfigRead();
        ReleaseAsrFinish();
        REQUIRE(barriered);
    }
    REQUIRE_EQ(ResultCount(), 0);
}

// Cancel while capture is already running stops the device and discards the
// buffered audio; it must never move on to Finish/recognition.
TEST_CASE(cancel_during_capturing_stops_without_finish_or_commit)
{
    int stop_before = 0;
    {
        // Without the teardown Cancel, only the action's own command can stop
        // this capture; a filtered Cancel leaves the recording for Shutdown's
        // Stop, which would enter Finish and fail the negative assertions.
        ServiceFixture fixture(false);
        PrepareCapturingAudio();
        stop_before = CaptureStopCount();
        VoiceInput::CancelRecording();
    }
    REQUIRE(CaptureStopCount() > stop_before);
    REQUIRE(!VoiceInput::IsRecording());
    REQUIRE(!AsrFinishEntered());
    REQUIRE_EQ(ResultCount(), 0);
}

// IME deactivation while capture is running discards that recording, exactly
// like an explicit Cancel, and never starts recognition.
TEST_CASE(ime_deactivation_during_capturing_discards_without_finish_or_commit)
{
    int stop_before = 0;
    {
        ServiceFixture fixture(false);
        PrepareCapturingAudio();
        stop_before = CaptureStopCount();
        VoiceInput::SetImeActive(false);
    }
    REQUIRE(CaptureStopCount() > stop_before);
    REQUIRE(!VoiceInput::IsRecording());
    REQUIRE(!AsrFinishEntered());
    REQUIRE_EQ(ResultCount(), 0);
}

// Disabling voice input while capturing is the legacy "Stop" path: the
// recording is finalized, Finish is entered, and the recognized text commits.
TEST_CASE(disabled_refresh_during_capturing_stops_and_commits_result)
{
    ServiceFixture fixture;
    PrepareCapturingAudio();
    SetConfig(TestStreamingConfig(false));
    VoiceInput::RefreshInputHooks();
    REQUIRE(WaitAsrFinishEntered());
    REQUIRE(!VoiceInput::IsRecording());
    ReleaseAsrFinish();
    REQUIRE(WaitForResult());
    REQUIRE_EQ(DeliveredText(), std::wstring(kFixedAsrText));
}

// Releasing the hold shortcut while Start is still inside GetConfig must abort
// that start: it may neither begin recording nor touch capture.start().
TEST_CASE(hold_release_during_config_read_does_not_start_capture)
{
    ServiceFixture fixture;
    ResetCapture();
    BlockNextConfigRead();
    BeginGesture(Gesture::RAlt);
    PumpMessages();
    REQUIRE(WaitConfigReadEntered());

    EndGesture(Gesture::RAlt);
    PumpMessages();
    ReleaseConfigRead();

    const bool barriered = QueueToggleBarrierAllowingBrokenCapture();
    const bool capture_started = CaptureEntered();
    ReleaseConfigRead();
    REQUIRE(barriered);
    REQUIRE(!capture_started);
    REQUIRE(!VoiceInput::IsRecording());
    VerifyNextHoldStartsAndStops();
}

// A Cancel issued while Start is still inside GetConfig must not let that start
// reach capture.start().
TEST_CASE(cancel_during_config_read_does_not_start_capture)
{
    ServiceFixture fixture;
    ResetCapture();
    BlockNextConfigRead();
    BeginGesture(Gesture::RAlt);
    PumpMessages();
    REQUIRE(WaitConfigReadEntered());

    VoiceInput::CancelRecording();
    EndGesture(Gesture::RAlt);
    PumpMessages();
    ReleaseConfigRead();

    const bool barriered = QueueToggleBarrierAllowingBrokenCapture();
    const bool capture_started = CaptureEntered();
    ReleaseConfigRead();
    REQUIRE(barriered);
    REQUIRE(!capture_started);
    REQUIRE(!VoiceInput::IsRecording());
    VerifyNextHoldStartsAndStops();
}

// Deactivating the IME while Start is inside GetConfig must latch the abort even
// if the IME is reactivated before the config read returns.
TEST_CASE(ime_deactivation_during_config_read_does_not_start_capture)
{
    ServiceFixture fixture;
    ResetCapture();
    BlockNextConfigRead();
    BeginGesture(Gesture::RAlt);
    PumpMessages();
    REQUIRE(WaitConfigReadEntered());

    VoiceInput::SetImeActive(false);
    VoiceInput::SetImeActive(true);
    EndGesture(Gesture::RAlt);
    PumpMessages();
    ReleaseConfigRead();

    const bool barriered = QueueToggleBarrierAllowingBrokenCapture();
    const bool capture_started = CaptureEntered();
    ReleaseConfigRead();
    REQUIRE(barriered);
    REQUIRE(!capture_started);
    REQUIRE(!VoiceInput::IsRecording());
    VerifyNextHoldStartsAndStops();
}

// A Toggle that starts a recording and a Stop issued while its GetConfig is
// still blocked must not leave the toggle's Start running to capture.start().
TEST_CASE(toggle_stop_during_config_read_does_not_start_capture)
{
    ServiceFixture fixture;
    ResetCapture();
    BlockNextConfigRead();
    VoiceInput::ToggleRecording();
    REQUIRE(WaitConfigReadEntered());

    VoiceInput::StopRecording();
    ReleaseConfigRead();

    const bool barriered = QueueToggleBarrierAllowingBrokenCapture();
    const bool capture_started = CaptureEntered();
    ReleaseConfigRead();
    REQUIRE(barriered);
    REQUIRE(!capture_started);
    REQUIRE(!VoiceInput::IsRecording());
    VerifyNextHoldStartsAndStops();
}

// ---------------------------------------------------------------------------
// Single-choice hotkey: the six trigger modes, Esc, Space and the middle button.
// ---------------------------------------------------------------------------
namespace
{
// The physical gestures a user can make. The two middle-button modes share one.
enum class Trigger
{
    RAlt,
    CtrlF9,
    CtrlWin,
    RCtrlRAlt,
    MiddleButton
};

// Presses the gesture's keys in order. Returns whether the hook swallowed any
// of the events.
bool PressTrigger(Trigger trigger)
{
    LRESULT swallowed = 0;
    switch (trigger)
    {
    case Trigger::RAlt:
        swallowed |= SendKey(VK_RMENU, true, true);
        break;
    case Trigger::CtrlF9:
        swallowed |= SendKey(VK_LCONTROL, true);
        swallowed |= SendKey(VK_F9, true);
        break;
    case Trigger::CtrlWin:
        swallowed |= SendKey(VK_LCONTROL, true);
        swallowed |= SendKey(VK_LWIN, true);
        break;
    case Trigger::RCtrlRAlt:
        swallowed |= SendKey(VK_RCONTROL, true);
        swallowed |= SendKey(VK_RMENU, true, true);
        break;
    case Trigger::MiddleButton:
        swallowed |= SendMiddle(true);
        break;
    }
    return swallowed != 0;
}

bool ReleaseTrigger(Trigger trigger)
{
    LRESULT swallowed = 0;
    switch (trigger)
    {
    case Trigger::RAlt:
        swallowed |= SendKey(VK_RMENU, false, true);
        break;
    case Trigger::CtrlF9:
        swallowed |= SendKey(VK_F9, false);
        swallowed |= SendKey(VK_LCONTROL, false);
        break;
    case Trigger::CtrlWin:
        swallowed |= SendKey(VK_LWIN, false);
        swallowed |= SendKey(VK_LCONTROL, false);
        break;
    case Trigger::RCtrlRAlt:
        swallowed |= SendKey(VK_RMENU, false, true);
        swallowed |= SendKey(VK_RCONTROL, false);
        break;
    case Trigger::MiddleButton:
        swallowed |= SendMiddle(false);
        break;
    }
    return swallowed != 0;
}

// Whether a gesture belongs to a mode. Right Ctrl + right Alt contains a right
// Alt press, so it also starts a recording in plain ralt mode.
bool ModeAccepts(VoiceInput::HotkeyMode mode, Trigger trigger)
{
    switch (mode)
    {
    case VoiceInput::HotkeyMode::RAlt:
        return trigger == Trigger::RAlt || trigger == Trigger::RCtrlRAlt;
    case VoiceInput::HotkeyMode::CtrlF9:
        return trigger == Trigger::CtrlF9;
    case VoiceInput::HotkeyMode::CtrlWin:
        return trigger == Trigger::CtrlWin;
    case VoiceInput::HotkeyMode::RCtrlRAlt:
        return trigger == Trigger::RCtrlRAlt;
    case VoiceInput::HotkeyMode::MouseMiddleToggle:
    case VoiceInput::HotkeyMode::MouseMiddleHold:
        return trigger == Trigger::MiddleButton;
    }
    return false;
}

// The control thread has crossed everything queued before this call and no
// capture was started: a Start for the wrong gesture would have parked in the
// capture gate and kept the sentinel from ever reaching its config read.
bool NothingStarted(const VoiceInputConfig &restore)
{
    const bool barriered = QueueDisabledStartBarrier();
    const bool entered = CaptureEntered();
    ReleaseConfigRead();
    SetConfig(restore);
    return barriered && !entered && !VoiceInput::IsRecording();
}

// While a recording is live a Start is a no-op, but it still travels through the
// control queue: once the queue is idle again, everything enqueued before it has
// run. (The disabled-Start sentinel cannot be used here: a Start returns before
// its config read when a recording already exists.)
bool DrainQueueWhileRecording()
{
    PumpMessages();
    std::unique_lock<std::mutex> lock(g_queue_gate_mutex);
    const unsigned previous = g_queue_idle_epoch;
    lock.unlock();
    VoiceInput::StartRecording();
    lock.lock();
    return g_queue_gate_cv.wait_for(lock, std::chrono::seconds(5),
                                    [previous] { return g_queue_idle_epoch > previous; });
}

// Starts a recording without any gesture and waits until it is live.
void StartRecordingDirectly()
{
    ResetCapture();
    VoiceInput::StartRecording();
    REQUIRE(WaitCaptureEntered());
    AllowCaptureStart();
    REQUIRE(WaitRecording());
}
} // namespace

// The hooks installed follow the master switch and the mode: the keyboard hook
// whenever voice input is on (Esc and Space need it in every mode), the mouse
// hook only in the two middle-button modes.
// ---- 边说边打字：字跟着光标走 ----

// 开始一次「边说边打字」的录音（公开的 Start 入口，没有物理按键）。假识别器是流式的，文字由 EmitPartial 送。
void StartLiveRecording()
{
    VoiceInputConfig config = TestStreamingConfig(true);
    config.commit_mode = "live";
    SetConfig(config);
    ResetCapture();
    VoiceInput::StartRecording();
    REQUIRE(WaitCaptureEntered());
    AllowCaptureStart();
    REQUIRE(WaitRecording());
    REQUIRE(InjectAudioFrames(4800));
}

void StopLiveRecording(const char *final_text)
{
    SetAsrText(final_text);
    VoiceInput::StopRecording();
    REQUIRE(WaitAsrFinishEntered());
    ReleaseAsrFinish();
}

// 没有可打字的目标时，服务重新取目标有节流（250 ms）；用例里换框之后等过这个间隔再出字。
void WaitOutLiveRecaptureThrottle()
{
    std::this_thread::sleep_for(milliseconds(320));
}

// 在一个框里说了几句，光标换到另一个框接着说，再回到原来的框：每个字只出现在说出它时光标所在的那个框里，
// 离开的框不再收到任何字，回到原来的框也只接着打新说的；全部送出去了，结束时不弹结果卡片。
TEST_CASE(live_typing_follows_the_caret_between_fields)
{
    ServiceFixture fixture;
    FocusField(1);
    StartLiveRecording();
    REQUIRE(EmitPartial("one "));
    REQUIRE_EQ(FieldText(1), std::wstring(L"one "));

    FocusField(2);
    REQUIRE(EmitPartial("one two "));
    REQUIRE_EQ(FieldText(1), std::wstring(L"one "));
    REQUIRE_EQ(FieldText(2), std::wstring(L"two "));

    WaitOutLiveRecaptureThrottle();
    FocusField(1);
    REQUIRE(EmitPartial("one two three "));
    REQUIRE_EQ(FieldText(1), std::wstring(L"one three "));
    REQUIRE_EQ(FieldText(2), std::wstring(L"two "));

    StopLiveRecording("one two three four");
    REQUIRE(WaitFor([] { return FieldText(1) == L"one three four"; }));
    REQUIRE_EQ(FieldText(2), std::wstring(L"two "));
    REQUIRE(WaitFor([] { return !g_actions_visible.load(); }));
    REQUIRE_EQ(ResultCount(), 0);
}

// 光标换框之后识别文本改了口：只退格新框里自己打的字，绝不去动留在旧框里的字。
TEST_CASE(live_typing_revision_after_a_field_change_stays_in_the_new_field)
{
    ServiceFixture fixture;
    FocusField(1);
    StartLiveRecording();
    REQUIRE(EmitPartial("first "));
    FocusField(2);
    REQUIRE(EmitPartial("first secomd"));
    REQUIRE_EQ(FieldText(2), std::wstring(L"secomd"));
    REQUIRE(EmitPartial("first second "));
    REQUIRE_EQ(FieldText(1), std::wstring(L"first "));
    REQUIRE_EQ(FieldText(2), std::wstring(L"second "));
    StopLiveRecording("first second ");
    REQUIRE(WaitFor([] { return !g_actions_visible.load(); }));
    REQUIRE_EQ(ResultCount(), 0);
}

// 光标不在任何可输入的框里时说的话先攒着，等光标进到一个框再补进去；到结束都没送出去的部分才进结果卡片，
// 已经打进输入框的不在卡片里重复。
TEST_CASE(live_typing_without_a_focused_field_waits_for_one_and_cards_the_rest)
{
    ServiceFixture fixture;
    StartLiveRecording();
    REQUIRE(EmitPartial("one "));
    REQUIRE(FieldText(1).empty());

    WaitOutLiveRecaptureThrottle();
    FocusField(1);
    REQUIRE(EmitPartial("one two "));
    REQUIRE_EQ(FieldText(1), std::wstring(L"one two "));

    FocusField(0);
    REQUIRE(EmitPartial("one two three "));
    REQUIRE_EQ(FieldText(1), std::wstring(L"one two "));

    StopLiveRecording("one two three four");
    REQUIRE(WaitForResult());
    REQUIRE_EQ(DeliveredText(), std::wstring(L"three four"));
    REQUIRE_EQ(FieldText(1), std::wstring(L"one two "));
}

// 结束的那一刻光标在另一个框里：还没打出去的最后一段补进光标此刻所在的框，不进卡片。
TEST_CASE(live_typing_final_text_goes_to_the_field_focused_at_stop)
{
    ServiceFixture fixture;
    FocusField(1);
    StartLiveRecording();
    REQUIRE(EmitPartial("head "));
    FocusField(2);
    StopLiveRecording("head tail");
    REQUIRE(WaitFor([] { return FieldText(2) == L"tail"; }));
    REQUIRE_EQ(FieldText(1), std::wstring(L"head "));
    REQUIRE(WaitFor([] { return !g_actions_visible.load(); }));
    REQUIRE_EQ(ResultCount(), 0);
}

TEST_CASE(input_hooks_follow_enabled_switch_and_mode)
{
    {
        ServiceFixture fixture;
        REQUIRE_EQ(g_keyboard_hooks.load(), 1);
        REQUIRE_EQ(g_mouse_hooks.load(), 0);
        for (const char *mode : {"ctrl_f9", "ctrl_win", "rctrl_ralt"})
        {
            UseConfig(TestConfig(true, mode));
            REQUIRE_EQ(g_keyboard_hooks.load(), 1);
            REQUIRE_EQ(g_mouse_hooks.load(), 0);
        }
        for (const char *mode : {"mouse_middle_toggle", "mouse_middle_hold"})
        {
            UseConfig(TestConfig(true, mode));
            REQUIRE_EQ(g_keyboard_hooks.load(), 1);
            REQUIRE_EQ(g_mouse_hooks.load(), 1);
        }
        // Back to a keyboard mode: the mouse hook goes away.
        UseConfig(TestConfig(true, "ralt"));
        REQUIRE_EQ(g_mouse_hooks.load(), 0);
        // Voice input switched off: neither hook stays.
        UseConfig(TestConfig(false, "mouse_middle_hold"));
        REQUIRE_EQ(g_keyboard_hooks.load(), 0);
        REQUIRE_EQ(g_mouse_hooks.load(), 0);
        UseConfig(TestConfig(true, "mouse_middle_toggle"));
        REQUIRE_EQ(g_keyboard_hooks.load(), 1);
        REQUIRE_EQ(g_mouse_hooks.load(), 1);
    }
    // Shutdown removes whatever was installed.
    REQUIRE_EQ(g_keyboard_hooks.load(), 0);
    REQUIRE_EQ(g_mouse_hooks.load(), 0);
}

// Each mode answers to its own gesture and lets every other one through
// untouched: nothing swallowed, nothing started.
TEST_CASE(hotkey_modes_are_mutually_exclusive)
{
    ServiceFixture fixture;
    for (const std::string_view mode_id : VoiceInput::HotkeyModeIds())
    {
        const std::string mode_name(mode_id);
        const VoiceInput::HotkeyMode mode = VoiceInput::ParseHotkeyMode(mode_id);
        // 两种自定义方式没有固定的物理手势（快捷键由用户录），由 custom_* 专项用例覆盖，这里只测六种预设。
        if (VoiceInput::IsCustomHotkeyMode(mode))
            continue;
        const VoiceInputConfig config = TestConfig(true, mode_name.c_str());
        UseConfig(config);
        for (const Trigger trigger :
             {Trigger::RAlt, Trigger::CtrlF9, Trigger::CtrlWin, Trigger::RCtrlRAlt, Trigger::MiddleButton})
        {
            if (ModeAccepts(mode, trigger))
                continue;
            ResetCapture();
            const bool pressed = PressTrigger(trigger);
            // Space does nothing either: no hold is active to lock.
            const LRESULT space_down = SendKey(VK_SPACE, true);
            const LRESULT space_up = SendKey(VK_SPACE, false);
            const bool released = ReleaseTrigger(trigger);
            PumpMessages();
            REQUIRE(!pressed);
            REQUIRE(!released);
            REQUIRE_EQ(space_down, LRESULT{0});
            REQUIRE_EQ(space_up, LRESULT{0});
            REQUIRE(NothingStarted(config));
        }

        // The mode's own gesture starts a recording and ends it again.
        const Trigger own = mode == VoiceInput::HotkeyMode::RAlt        ? Trigger::RAlt
                            : mode == VoiceInput::HotkeyMode::CtrlF9    ? Trigger::CtrlF9
                            : mode == VoiceInput::HotkeyMode::CtrlWin   ? Trigger::CtrlWin
                            : mode == VoiceInput::HotkeyMode::RCtrlRAlt ? Trigger::RCtrlRAlt
                                                                        : Trigger::MiddleButton;
        ResetCapture();
        REQUIRE(PressTrigger(own));
        PumpMessages();
        REQUIRE(WaitCaptureEntered());
        AllowCaptureStart();
        REQUIRE(WaitRecording());
        const int stop_before = CaptureStopCount();
        const int hides_before = g_hide_count.load();
        if (VoiceInput::IsHoldHotkeyMode(mode))
        {
            ReleaseTrigger(own);
        }
        else
        {
            // Toggle modes: releasing does nothing, the second press ends it.
            ReleaseTrigger(own);
            REQUIRE(DrainQueueWhileRecording());
            REQUIRE(VoiceInput::IsRecording());
            REQUIRE(PressTrigger(own));
            ReleaseTrigger(own);
        }
        REQUIRE(WaitNormalStop(stop_before, hides_before));
        REQUIRE(!VoiceInput::IsRecording());
    }
}

// Esc cancels the recording in every mode. The whole press is swallowed -- the
// down that cancels, its auto-repeats and the matching up -- and an Esc that
// has nothing to cancel is left alone.
TEST_CASE(escape_cancels_recording_in_every_mode)
{
    ServiceFixture fixture(false);
    for (const std::string_view mode_id : VoiceInput::HotkeyModeIds())
    {
        const std::string mode_name(mode_id);
        // The streaming recognizer parks in Finish: reaching it would mean the
        // recording was finalized instead of discarded.
        UseConfig(TestStreamingConfig(true, mode_name.c_str()));
        ResetAsr();
        ResetCommit();

        // Nothing to cancel: Esc belongs to the application.
        REQUIRE_EQ(SendKey(VK_ESCAPE, true), LRESULT{0});
        REQUIRE_EQ(SendKey(VK_ESCAPE, false), LRESULT{0});

        StartRecordingDirectly();
        REQUIRE(InjectAudioFrames(4800));
        const int stop_before = CaptureStopCount();
        REQUIRE_EQ(SendKey(VK_ESCAPE, true), LRESULT{1});
        PumpMessages();
        REQUIRE(WaitFor([stop_before] { return CaptureStopCount() > stop_before && !VoiceInput::IsRecording(); }));
        // The key is still held and auto-repeats after the recording is gone.
        REQUIRE_EQ(SendKey(VK_ESCAPE, true), LRESULT{1});
        REQUIRE_EQ(SendKey(VK_ESCAPE, false), LRESULT{1});
        // The next, separate Esc press passes through again.
        REQUIRE_EQ(SendKey(VK_ESCAPE, true), LRESULT{0});
        REQUIRE_EQ(SendKey(VK_ESCAPE, false), LRESULT{0});

        // Discarded, not recognized: Finish was never entered, nothing committed.
        REQUIRE(QueueDisabledStartBarrier());
        ReleaseConfigRead();
        REQUIRE(!AsrFinishEntered());
        REQUIRE_EQ(ResultCount(), 0);
    }
}

// An Esc that was already down when the recording started is not half-swallowed:
// only a press whose down was swallowed has its up swallowed.
TEST_CASE(escape_up_is_swallowed_only_with_its_down)
{
    ServiceFixture fixture;
    REQUIRE_EQ(SendKey(VK_ESCAPE, true), LRESULT{0});
    StartRecordingDirectly();
    REQUIRE_EQ(SendKey(VK_ESCAPE, false), LRESULT{0});
    REQUIRE(VoiceInput::IsRecording());
}

// Space locks a hold recording and is swallowed while the hold is active; with
// the option off, Space is an ordinary key and releasing the hold stops.
TEST_CASE(space_lock_applies_to_hold_modes_only_when_enabled)
{
    ServiceFixture fixture;
    VoiceInputConfig unlocked = TestConfig(true, "ralt");
    unlocked.hotkey_hold_space_lock = false;
    UseConfig(unlocked);
    StartGesture(Gesture::RAlt);
    AllowCaptureStart();
    REQUIRE(WaitRecording());
    REQUIRE_EQ(SendKey(VK_SPACE, true), LRESULT{0});
    REQUIRE_EQ(SendKey(VK_SPACE, false), LRESULT{0});
    PumpMessages();
    int stop_before = CaptureStopCount();
    int hides_before = g_hide_count.load();
    EndGesture(Gesture::RAlt);
    REQUIRE(WaitNormalStop(stop_before, hides_before));
    REQUIRE(!VoiceInput::IsRecording());

    // The option is read when Space is pressed, so switching it on needs no hook refresh.
    SetConfig(TestConfig(true, "ralt"));
    ResetObservations();
    StartGesture(Gesture::RAlt);
    AllowCaptureStart();
    REQUIRE(WaitRecording());
    REQUIRE_EQ(SendKey(VK_SPACE, true), LRESULT{1});
    REQUIRE_EQ(SendKey(VK_SPACE, false), LRESULT{1});
    PumpMessages();
    REQUIRE(WaitFor([] { return g_actions_true_count.load() >= 2; }));
    EndGesture(Gesture::RAlt); // locked: releasing does not stop
    REQUIRE(DrainQueueWhileRecording());
    REQUIRE(VoiceInput::IsRecording());
    stop_before = CaptureStopCount();
    hides_before = g_hide_count.load();
    BeginGesture(Gesture::RAlt); // the next press ends the locked recording
    PumpMessages();
    REQUIRE(WaitNormalStop(stop_before, hides_before));
    EndGesture(Gesture::RAlt);
    REQUIRE(!VoiceInput::IsRecording());
}

// In the toggle modes there is no hold to lock: Space stays an ordinary key
// while recording.
TEST_CASE(space_is_not_swallowed_in_toggle_modes)
{
    ServiceFixture fixture;
    for (const char *mode : {"ctrl_f9", "mouse_middle_toggle"})
    {
        UseConfig(TestConfig(true, mode));
        StartRecordingDirectly();
        REQUIRE_EQ(SendKey(VK_SPACE, true), LRESULT{0});
        REQUIRE_EQ(SendKey(VK_SPACE, false), LRESULT{0});
        const int stop_before = CaptureStopCount();
        VoiceInput::CancelRecording();
        REQUIRE(WaitFor([stop_before] { return CaptureStopCount() > stop_before && !VoiceInput::IsRecording(); }));
    }
}

// mouse_middle_toggle: a click starts, the next click stops. Down and up are
// swallowed as a pair.
TEST_CASE(mouse_middle_toggle_swallows_click_pairs)
{
    ServiceFixture fixture(true, "mouse_middle_toggle");
    ResetCapture();
    REQUIRE_EQ(SendMiddle(true), LRESULT{1});
    REQUIRE_EQ(SendMiddle(false), LRESULT{1});
    PumpMessages();
    REQUIRE(WaitCaptureEntered());
    AllowCaptureStart();
    REQUIRE(WaitRecording());

    // Other mouse messages never reach the decision at all.
    MSLLHOOKSTRUCT move{};
    REQUIRE_EQ(VoiceInput::Detail::MouseHookProc(HC_ACTION, WM_MOUSEMOVE, reinterpret_cast<LPARAM>(&move)), LRESULT{0});
    REQUIRE_EQ(VoiceInput::Detail::MouseHookProc(HC_ACTION, WM_LBUTTONDOWN, reinterpret_cast<LPARAM>(&move)),
               LRESULT{0});
    REQUIRE(DrainQueueWhileRecording());
    REQUIRE(VoiceInput::IsRecording());

    const int stop_before = CaptureStopCount();
    const int hides_before = g_hide_count.load();
    REQUIRE_EQ(SendMiddle(true), LRESULT{1});
    REQUIRE_EQ(SendMiddle(false), LRESULT{1});
    PumpMessages();
    REQUIRE(WaitNormalStop(stop_before, hides_before));
    REQUIRE(!VoiceInput::IsRecording());
}

// With the input method inactive and nothing recording, the middle button is
// not ours: both events pass, and nothing starts.
TEST_CASE(mouse_middle_passes_through_while_ime_inactive)
{
    ServiceFixture fixture;
    for (const char *mode : {"mouse_middle_toggle", "mouse_middle_hold"})
    {
        const VoiceInputConfig config = TestConfig(true, mode);
        UseConfig(config);
        VoiceInput::SetImeActive(false);
        ResetCapture();
        REQUIRE_EQ(SendMiddle(true), LRESULT{0});
        REQUIRE_EQ(SendMiddle(false), LRESULT{0});
        PumpMessages();
        VoiceInput::SetImeActive(true);
        REQUIRE(NothingStarted(config));
    }
}

// Events injected by other programs are never swallowed and never trigger a
// recording; they also leave the pairing of the physical button alone.
TEST_CASE(mouse_middle_ignores_injected_events)
{
    ServiceFixture fixture;
    for (const char *mode : {"mouse_middle_toggle", "mouse_middle_hold"})
    {
        const VoiceInputConfig config = TestConfig(true, mode);
        UseConfig(config);
        ResetCapture();
        REQUIRE_EQ(SendMiddle(true, LLMHF_INJECTED), LRESULT{0});
        REQUIRE_EQ(SendMiddle(false, LLMHF_INJECTED), LRESULT{0});
        REQUIRE_EQ(SendMiddle(true, LLMHF_LOWER_IL_INJECTED), LRESULT{0});
        REQUIRE_EQ(SendMiddle(false, LLMHF_LOWER_IL_INJECTED), LRESULT{0});
        PumpMessages();
        REQUIRE(NothingStarted(config));

        // A physical press is swallowed and starts recording. An injected up arriving
        // while the button is held is passed, ends nothing and does not consume the
        // pairing: the physical up is still swallowed.
        ResetCapture();
        REQUIRE_EQ(SendMiddle(true), LRESULT{1});
        PumpMessages();
        REQUIRE(WaitCaptureEntered());
        AllowCaptureStart();
        REQUIRE(WaitRecording());
        REQUIRE_EQ(SendMiddle(false, LLMHF_INJECTED), LRESULT{0});
        REQUIRE(DrainQueueWhileRecording());
        REQUIRE(VoiceInput::IsRecording());
        const int stop_before = CaptureStopCount();
        const int hides_before = g_hide_count.load();
        REQUIRE_EQ(SendMiddle(false), LRESULT{1});
        if (std::string(mode) == "mouse_middle_hold")
        {
            // The physical release is what ends a hold.
            REQUIRE(WaitNormalStop(stop_before, hides_before));
        }
        else
        {
            REQUIRE(DrainQueueWhileRecording());
            REQUIRE(VoiceInput::IsRecording());
            VoiceInput::CancelRecording();
            REQUIRE(WaitFor([stop_before] { return CaptureStopCount() > stop_before && !VoiceInput::IsRecording(); }));
        }
    }
}

// The pairing follows the down, not the state at the time of the up: an up
// whose down was let through is let through, an up whose down was swallowed is
// swallowed, whatever happened to the input method in between.
TEST_CASE(mouse_middle_up_follows_its_down)
{
    ServiceFixture fixture;
    for (const char *mode : {"mouse_middle_toggle", "mouse_middle_hold"})
    {
        const VoiceInputConfig config = TestConfig(true, mode);
        UseConfig(config);
        ResetCapture();

        // Down while inactive (passed), input method activates before the up.
        VoiceInput::SetImeActive(false);
        REQUIRE_EQ(SendMiddle(true), LRESULT{0});
        VoiceInput::SetImeActive(true);
        REQUIRE_EQ(SendMiddle(false), LRESULT{0});
        PumpMessages();
        REQUIRE(NothingStarted(config));

        // Down while active (swallowed), input method deactivates before the up.
        ResetCapture();
        REQUIRE_EQ(SendMiddle(true), LRESULT{1});
        VoiceInput::SetImeActive(false);
        REQUIRE_EQ(SendMiddle(false), LRESULT{1});
        // The press posted its Start / Toggle; let the control thread run it while
        // the input method is still inactive, and park it once the queue is empty.
        PauseNextIdleQueue();
        PumpMessages();
        REQUIRE(WaitQueuePaused());
        REQUIRE(!CaptureEntered());
        REQUIRE(!VoiceInput::IsRecording());
        ReleaseQueue();
        VoiceInput::SetImeActive(true);
        // And the button is not left in a swallowed state: with nothing to do,
        // the next inactive click passes as a whole.
        VoiceInput::SetImeActive(false);
        REQUIRE_EQ(SendMiddle(true), LRESULT{0});
        REQUIRE_EQ(SendMiddle(false), LRESULT{0});
        VoiceInput::SetImeActive(true);
    }
}

// While a recording is live the middle button stays ours even though the input
// method lost activation in the meantime: the click is swallowed and asks for the
// recording to end. (Deactivation queues its own Cancel, which is what actually
// ends the recording here once the control thread resumes; what this pins is the
// hook's decision in the window before that -- with nothing recording the same
// click passes through, see mouse_middle_passes_through_while_ime_inactive.)
TEST_CASE(mouse_middle_is_handled_while_recording_after_ime_deactivation)
{
    for (const char *mode : {"mouse_middle_toggle", "mouse_middle_hold"})
    {
        ServiceFixture fixture(true, mode);
        StartRecordingDirectly();
        // Park the control thread: a Start is a no-op while recording, and once it
        // has been taken the queue is idle again.
        PauseNextIdleQueue();
        VoiceInput::StartRecording();
        REQUIRE(WaitQueuePaused());
        VoiceInput::SetImeActive(false);
        REQUIRE(VoiceInput::IsRecording());
        REQUIRE_EQ(SendMiddle(true), LRESULT{1});
        REQUIRE_EQ(SendMiddle(false), LRESULT{1});
        PumpMessages();
        const int stop_before = CaptureStopCount();
        ReleaseQueue();
        REQUIRE(WaitFor([stop_before] { return CaptureStopCount() > stop_before && !VoiceInput::IsRecording(); }));
        VoiceInput::SetImeActive(true);
    }
}

// mouse_middle_hold: press to record, release to stop; both events swallowed.
TEST_CASE(mouse_middle_hold_records_while_pressed)
{
    ServiceFixture fixture(true, "mouse_middle_hold");
    for (int i = 0; i < 2; ++i)
    {
        ResetCapture();
        REQUIRE_EQ(SendMiddle(true), LRESULT{1});
        PumpMessages();
        REQUIRE(WaitCaptureEntered());
        AllowCaptureStart();
        REQUIRE(WaitRecording());
        // Keyboard key-ups do not end a mouse hold.
        KeyDown(VK_LCONTROL);
        KeyUp(VK_LCONTROL);
        REQUIRE(DrainQueueWhileRecording());
        REQUIRE(VoiceInput::IsRecording());
        const int stop_before = CaptureStopCount();
        const int hides_before = g_hide_count.load();
        REQUIRE_EQ(SendMiddle(false), LRESULT{1});
        REQUIRE(WaitNormalStop(stop_before, hides_before));
        REQUIRE(!VoiceInput::IsRecording());
    }
}

// Releasing the middle button while the start is still initializing aborts it,
// exactly like releasing a keyboard hold.
TEST_CASE(mouse_middle_hold_release_aborts_startup)
{
    ServiceFixture fixture(true, "mouse_middle_hold");
    ResetCapture();
    REQUIRE_EQ(SendMiddle(true), LRESULT{1});
    PumpMessages();
    REQUIRE(WaitCaptureEntered());
    const int abort_stop = CaptureStopCount();
    REQUIRE_EQ(SendMiddle(false), LRESULT{1});
    PumpMessages();
    AllowCaptureStart();
    REQUIRE(WaitFor([abort_stop] { return CaptureStopCount() > abort_stop; }));
    REQUIRE(!VoiceInput::IsRecording());
}

// Space locks a middle-button hold: releasing no longer stops, the next press
// does, and every one of those button events is swallowed.
TEST_CASE(mouse_middle_hold_space_lock_then_next_press_stops)
{
    ServiceFixture fixture(true, "mouse_middle_hold");
    ResetCapture();
    REQUIRE_EQ(SendMiddle(true), LRESULT{1});
    PumpMessages();
    REQUIRE(WaitCaptureEntered());
    AllowCaptureStart();
    REQUIRE(WaitRecording());

    REQUIRE_EQ(SendKey(VK_SPACE, true), LRESULT{1});
    REQUIRE_EQ(SendKey(VK_SPACE, false), LRESULT{1});
    PumpMessages();
    REQUIRE(WaitFor([] { return g_actions_true_count.load() >= 2; }));
    REQUIRE_EQ(SendMiddle(false), LRESULT{1}); // locked: the release does not stop
    REQUIRE(DrainQueueWhileRecording());
    REQUIRE(VoiceInput::IsRecording());

    const int stop_before = CaptureStopCount();
    const int hides_before = g_hide_count.load();
    REQUIRE_EQ(SendMiddle(true), LRESULT{1}); // the next press ends it
    PumpMessages();
    REQUIRE(WaitNormalStop(stop_before, hides_before));
    REQUIRE_EQ(SendMiddle(false), LRESULT{1});
    PumpMessages();
    REQUIRE(!VoiceInput::IsRecording());

    // No stale lock: a fresh press records and its release stops.
    ResetCapture();
    REQUIRE_EQ(SendMiddle(true), LRESULT{1});
    PumpMessages();
    REQUIRE(WaitCaptureEntered());
    AllowCaptureStart();
    REQUIRE(WaitRecording());
    const int next_stop = CaptureStopCount();
    const int next_hides = g_hide_count.load();
    REQUIRE_EQ(SendMiddle(false), LRESULT{1});
    REQUIRE(WaitNormalStop(next_stop, next_hides));
}

// Changing the mode, or switching voice input off, while the middle button is
// held: the recording is finalized, the mouse hook is gone and no swallow state
// survives -- the late physical up passes, and so does every later click that
// is not ours.
TEST_CASE(mode_change_releases_held_middle_button)
{
    for (const bool disable : {false, true})
    {
        ServiceFixture fixture(true, "mouse_middle_hold");
        ResetCapture();
        REQUIRE_EQ(SendMiddle(true), LRESULT{1});
        PumpMessages();
        REQUIRE(WaitCaptureEntered());
        AllowCaptureStart();
        REQUIRE(WaitRecording());

        const int stop_before = CaptureStopCount();
        const int hides_before = g_hide_count.load();
        UseConfig(disable ? TestConfig(false, "mouse_middle_hold") : TestConfig(true, "ralt"));
        REQUIRE_EQ(g_mouse_hooks.load(), 0);
        REQUIRE(WaitNormalStop(stop_before, hides_before));
        REQUIRE(!VoiceInput::IsRecording());
        // The physical release arrives after the hook was dropped.
        REQUIRE_EQ(SendMiddle(false), LRESULT{0});

        // Back in a mouse mode with the input method inactive: a whole click passes.
        const VoiceInputConfig again = TestConfig(true, "mouse_middle_toggle");
        UseConfig(again);
        ResetCapture();
        VoiceInput::SetImeActive(false);
        REQUIRE_EQ(SendMiddle(true), LRESULT{0});
        REQUIRE_EQ(SendMiddle(false), LRESULT{0});
        VoiceInput::SetImeActive(true);
        REQUIRE(NothingStarted(again));
    }
}

// ---------------------------------------------------------------------------
// Local-only recognition, corrections and polishing.
// ---------------------------------------------------------------------------

// A model that is not downloaded: the user is sent to the settings page before
// the microphone is opened.
TEST_CASE(missing_local_model_shows_settings_notice_without_capture)
{
    ServiceFixture fixture;
    VoiceInputConfig config = TestConfig(true);
    config.local_asr_model = "fake-missing";
    UseConfig(config);
    const int notices_before = NoticeCount();
    ResetCapture();
    BeginGesture(Gesture::RAlt);
    PumpMessages();
    REQUIRE(WaitFor([notices_before] { return NoticeCount() > notices_before; }));
    REQUIRE(LastNoticeKind() == VoiceNoticeKind::SettingsNeeded);
    EndGesture(Gesture::RAlt);
    PumpMessages();
    REQUIRE(NothingStarted(config));
}

// The user's corrections reach all three places text comes out of: the text
// shown while recognizing, the final recognized text, and the polished text.
TEST_CASE(corrections_apply_to_partial_final_and_polished_text)
{
    ServiceFixture fixture;
    REQUIRE(VoiceCorrections::Save({{"建全", "健全"}, {"cloud code", "Claude Code"}}));

    // Partial and final text of a streaming recognition.
    UseConfig(TestStreamingConfig(true));
    SetAsrText("用 cloud code 建全制度");
    ReleaseAsrFinish();
    StartGesture(Gesture::RAlt);
    AllowCaptureStart();
    REQUIRE(WaitRecording());
    REQUIRE(EmitPartial("用 cloud code 建全"));
    REQUIRE_EQ(OverlayTranscript(), std::wstring(L"用 Claude Code 健全"));
    REQUIRE(InjectAudioFrames(4800));
    EndGesture(Gesture::RAlt);
    REQUIRE(WaitForResult());
    REQUIRE_EQ(DeliveredText(), std::wstring(L"用 Claude Code 健全制度"));
    REQUIRE(PolishCalls().empty());

    // Polishing: the request carries the corrected text, and a wrong word the
    // model writes back is corrected again before the text is committed.
    ResetCommit();
    UseConfig(TestPolishConfig("openai", "http://127.0.0.1:9/v1"));
    SetAsrText("制度建全");
    SetPolishReply("<think>先想一想建全</think>\n建全的制度。\n");
    StartRecordingDirectly();
    REQUIRE(InjectAudioFrames(4800));
    VoiceInput::StopRecording();
    REQUIRE(WaitForResult());
    REQUIRE_EQ(DeliveredText(), std::wstring(L"健全的制度。"));
    const std::vector<PolishCall> calls = PolishCalls();
    REQUIRE_EQ(calls.size(), std::size_t{1});
    const nlohmann::json body = nlohmann::json::parse(calls[0].payload);
    REQUIRE_EQ(body.at("messages").at(1).at("content").get<std::string>(),
               std::string("<asr_text>\n制度健全\n</asr_text>"));
}

// One polish request per kind, in the shape that kind's API expects, to the
// address the user typed and nowhere else.
TEST_CASE(polish_request_matches_the_selected_protocol)
{
    ServiceFixture fixture;
    const auto dictate = [](const PolishScenario &scenario) {
        ResetCommit();
        ResetPolish();
        SetPolishReply("润色后的文字");
        UseConfig(scenario);
        SetAsrText("口述的原文");
        StartRecordingDirectly();
        REQUIRE(InjectAudioFrames(4800));
        VoiceInput::StopRecording();
        REQUIRE(WaitForResult());
        REQUIRE_EQ(DeliveredText(), std::wstring(L"润色后的文字"));
        const std::vector<PolishCall> calls = PolishCalls();
        REQUIRE_EQ(calls.size(), std::size_t{1});
        return calls[0];
    };

    // OpenAI-compatible: a bare /v1 base is completed, the token is passed on.
    const PolishScenario openai = TestPolishConfig("openai", " http://192.168.1.10:8000/v1 ");
    const PolishCall openai_call = dictate(openai);
    REQUIRE(openai_call.kind == ChatProtocol::Kind::OpenAi);
    REQUIRE_EQ(openai_call.endpoint, std::string("http://192.168.1.10:8000/v1/chat/completions"));
    REQUIRE_EQ(openai_call.token, std::string("sk-test"));
    REQUIRE_EQ(openai_call.timeout_ms, 8000L);
    // 每功能代理默认 none：这次润色请求强制直连，传给传输层的 force_direct 为真。
    REQUIRE(openai_call.force_direct);

    // 选「跟随全局」时不强制直连，由全局代理决定。
    PolishScenario follow_global = openai;
    follow_global.ai.proxy_mode = "global";
    REQUIRE(!dictate(follow_global).force_direct);
    const nlohmann::json openai_body = nlohmann::json::parse(openai_call.payload);
    REQUIRE_EQ(openai_body.at("model").get<std::string>(), std::string("test-model"));
    REQUIRE_EQ(openai_body.at("stream").get<bool>(), false);
    REQUIRE_EQ(openai_body.at("messages").size(), std::size_t{2});
    REQUIRE_EQ(openai_body.at("messages").at(0).at("role").get<std::string>(), std::string("system"));
    REQUIRE_EQ(openai_body.at("messages").at(0).at("content").get<std::string>(),
               VoiceInput::ResolvePolishSystemPrompt(openai.voice));
    REQUIRE_EQ(openai_body.at("messages").at(1).at("role").get<std::string>(), std::string("user"));
    REQUIRE_EQ(openai_body.at("messages").at(1).at("content").get<std::string>(),
               std::string("<asr_text>\n口述的原文\n</asr_text>"));
    REQUIRE_EQ(openai_body.at("max_tokens").get<int>(), VoiceInput::PolishMaxTokens("口述的原文"));
    REQUIRE(!openai_body.contains("response_format"));
    REQUIRE(!openai_body.contains("thinking"));
    REQUIRE(!openai_body.contains("enable_thinking"));

    // Claude: Messages API shape, its own slot; a placeholder token is not a token.
    PolishScenario claude = TestPolishConfig("claude", "http://10.0.0.8:8080");
    claude.ai.tokens["claude"] = "<YOUR_POLISH_TOKEN>";
    claude.voice.polish_prompt_id = "faithful";
    // The other slot is filled too; it must not be the one that is used.
    claude.ai.endpoints["openai"] = "http://192.168.1.10:8000/v1";
    claude.ai.models["openai"] = "other-model";
    const PolishCall claude_call = dictate(claude);
    REQUIRE(claude_call.kind == ChatProtocol::Kind::Claude);
    REQUIRE_EQ(claude_call.endpoint, std::string("http://10.0.0.8:8080/v1/messages"));
    REQUIRE(claude_call.token.empty());
    const nlohmann::json claude_body = nlohmann::json::parse(claude_call.payload);
    REQUIRE_EQ(claude_body.at("model").get<std::string>(), std::string("test-model"));
    REQUIRE_EQ(claude_body.at("stream").get<bool>(), false);
    REQUIRE_EQ(claude_body.at("system").get<std::string>(), VoiceInput::ResolvePolishSystemPrompt(claude.voice));
    REQUIRE_EQ(claude_body.at("max_tokens").get<int>(), VoiceInput::PolishMaxTokens("口述的原文"));
    REQUIRE_EQ(claude_body.at("messages").size(), std::size_t{1});
    REQUIRE_EQ(claude_body.at("messages").at(0).at("role").get<std::string>(), std::string("user"));
    REQUIRE_EQ(claude_body.at("messages").at(0).at("content").get<std::string>(),
               std::string("<asr_text>\n口述的原文\n</asr_text>"));
}

// Polishing is optional at every step: switched off, or with the address or
// the model missing, no request is made at all; a failed or empty reply commits
// the recognized text unchanged.
TEST_CASE(polish_is_skipped_or_falls_back_to_recognized_text)
{
    ServiceFixture fixture;
    const auto dictate = [](const PolishScenario &scenario) {
        ResetCommit();
        UseConfig(scenario);
        SetAsrText("识别原文");
        StartRecordingDirectly();
        REQUIRE(InjectAudioFrames(4800));
        VoiceInput::StopRecording();
        REQUIRE(WaitForResult());
        return DeliveredText();
    };

    SetPolishReply("不应该出现");
    PolishScenario off = TestPolishConfig("openai", "http://127.0.0.1:9/v1");
    off.voice.polish_text = false;
    REQUIRE_EQ(dictate(off), std::wstring(L"识别原文"));

    PolishScenario no_endpoint = TestPolishConfig("openai", "");
    REQUIRE_EQ(dictate(no_endpoint), std::wstring(L"识别原文"));

    // Not an http(s) address: there is nothing to fall back to, so no request.
    PolishScenario bad_endpoint = TestPolishConfig("openai", "192.168.1.10:8000/v1");
    REQUIRE_EQ(dictate(bad_endpoint), std::wstring(L"识别原文"));

    PolishScenario no_model = TestPolishConfig("claude", "http://127.0.0.1:9");
    no_model.ai.models["claude"].clear();
    REQUIRE_EQ(dictate(no_model), std::wstring(L"识别原文"));

    // The selected slot is empty even though the other one is filled.
    PolishScenario other_slot = TestPolishConfig("openai", "http://127.0.0.1:9/v1");
    other_slot.ai.provider = "claude";
    REQUIRE_EQ(dictate(other_slot), std::wstring(L"识别原文"));
    REQUIRE(PolishCalls().empty());

    // The request was made and failed.
    const PolishScenario usable = TestPolishConfig("openai", "http://127.0.0.1:9/v1");
    for (const ChatCompletions::Failure failure :
         {ChatCompletions::Failure::Network, ChatCompletions::Failure::Timeout, ChatCompletions::Failure::Status,
          ChatCompletions::Failure::NoContent})
    {
        ResetPolish();
        SetPolishFailure(failure);
        REQUIRE_EQ(dictate(usable), std::wstring(L"识别原文"));
        REQUIRE_EQ(PolishCalls().size(), std::size_t{1});
    }

    // The reply was nothing but reasoning, or an unterminated think block.
    for (const char *reply : {"<think>只有思考</think>", "<think>被截断的思考", "  \n"})
    {
        ResetPolish();
        SetPolishReply(reply);
        REQUIRE_EQ(dictate(usable), std::wstring(L"识别原文"));
        REQUIRE_EQ(PolishCalls().size(), std::size_t{1});
    }
}

// 低级键盘/鼠标钩子装在一条专用钩子线程上，不在主线程：Initialize/RefreshInputHooks/Shutdown 都经那条
// 线程装卸，Shutdown 之后不留任何钩子句柄。替身不装真钩子，只记安装所在线程与计数。
TEST_CASE(hooks_run_on_dedicated_thread_and_leave_none_behind)
{
    const int keyboard_before = g_keyboard_hooks.load();
    const DWORD main_thread = GetCurrentThreadId();
    {
        g_hook_install_thread.store(0);
        ServiceFixture fixture; // Initialize：键盘钩子（ralt 方式）装在钩子线程上
        REQUIRE_EQ(g_keyboard_hooks.load(), keyboard_before + 1);
        REQUIRE_EQ(g_mouse_hooks.load(), 0);
        const DWORD install_thread = g_hook_install_thread.load();
        REQUIRE(install_thread != 0);
        REQUIRE(install_thread != main_thread); // 不是主线程

        // RefreshInputHooks 也经钩子线程先卸再装。
        g_hook_install_thread.store(0);
        VoiceInput::RefreshInputHooks();
        REQUIRE_EQ(g_keyboard_hooks.load(), keyboard_before + 1); // 卸 1 装 1，净不变
        REQUIRE(g_hook_install_thread.load() != 0);
        REQUIRE(g_hook_install_thread.load() != main_thread);
    }
    // Shutdown 之后不留钩子句柄。
    REQUIRE_EQ(g_keyboard_hooks.load(), keyboard_before);
    REQUIRE_EQ(g_mouse_hooks.load(), 0);
}

// 鼠标中键方式下，鼠标钩子也装在同一条钩子线程上，Shutdown 后同样不留句柄。
TEST_CASE(mouse_hook_also_runs_on_the_hook_thread)
{
    const int keyboard_before = g_keyboard_hooks.load();
    const DWORD main_thread = GetCurrentThreadId();
    {
        g_hook_install_thread.store(0);
        ServiceFixture fixture(true, "mouse_middle_toggle");
        REQUIRE_EQ(g_keyboard_hooks.load(), keyboard_before + 1); // 键盘钩子（Esc/空格）也要
        REQUIRE_EQ(g_mouse_hooks.load(), 1);                      // 鼠标钩子
        REQUIRE(g_hook_install_thread.load() != main_thread);
    }
    REQUIRE_EQ(g_keyboard_hooks.load(), keyboard_before);
    REQUIRE_EQ(g_mouse_hooks.load(), 0);
}

namespace test
{
std::vector<TestCase> &registry()
{
    static std::vector<TestCase> tests;
    return tests;
}

Registrar::Registrar(const char *name, std::function<void()> fn)
{
    registry().push_back({name, std::move(fn)});
}
} // namespace test

int main()
{
    g_test_thread_id = std::this_thread::get_id();
    // The corrections table lives in the data directory; point it at a scratch
    // directory so the tests never read or write a real user's table.
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    const std::filesystem::path data_directory =
        std::filesystem::path(temp) / (L"msime-voice-service-test-" + std::to_wstring(GetCurrentProcessId()));
    std::filesystem::create_directories(data_directory);
    _wputenv_s(L"METASEQUOIA_IME_DATA_DIR", data_directory.c_str());
    int failures = 0;
    for (const auto &test_case : test::registry())
    {
        try
        {
            test_case.fn();
            std::cout << "[PASS] " << test_case.name << '\n';
        }
        catch (const std::exception &error)
        {
            ++failures;
            std::cerr << "[FAIL] " << test_case.name << ": " << error.what() << '\n';
        }
        catch (...)
        {
            ++failures;
            std::cerr << "[FAIL] " << test_case.name << ": unknown exception\n";
        }
    }
    std::error_code cleanup;
    std::filesystem::remove_all(data_directory, cleanup);
    if (failures != 0)
    {
        std::cerr << failures << " test(s) failed\n";
        return 1;
    }
    std::cout << test::registry().size() << " test(s) passed\n";
    return 0;
}

// ---------------------------------------------------------------------------
// External-effect substitutes. The service translation unit is the real one.
// ---------------------------------------------------------------------------

VoiceInputConfig GetConfiguredVoiceInput()
{
    std::unique_lock<std::mutex> lock(g_config_mutex);
    const VoiceInputConfig snapshot = g_config;
    // Count only after the snapshot is fixed: a waiter may then change the
    // config without changing what this read returns.
    ++g_config_read_count;
    NotifyEffects();
    if (g_block_next_config_read && std::this_thread::get_id() != g_test_thread_id)
    {
        // Only the control thread's one read is gated; test-thread hook calls
        // and RefreshInputHooks must keep working while it is parked.
        g_block_next_config_read = false;
        g_config_read_entered = true;
        g_config_read_waiting = true;
        g_config_cv.notify_all();
        g_config_cv.wait(lock, [] { return g_config_read_release; });
        // Exit before a following BlockNextConfigRead may reset g_config_read_release.
        g_config_read_waiting = false;
        g_config_cv.notify_all();
    }
    return snapshot;
}

AiServiceConfig GetConfiguredAiService()
{
    std::lock_guard<std::mutex> lock(g_config_mutex);
    return g_ai_config;
}

namespace CommonUtils
{
std::wstring get_ime_data_path_w()
{
    return {};
}
} // namespace CommonUtils

std::wstring string_to_wstring(const std::string &text)
{
    if (text.empty())
        return {};
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (size <= 0)
        return {};
    std::wstring wide(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), size);
    return wide;
}

namespace DiagnosticLog
{
bool IsEnabled()
{
    return false;
}

void Write(const std::wstring &)
{
}
} // namespace DiagnosticLog

namespace mvi_utils
{
HMONITOR GetForegroundMonitor()
{
    return nullptr;
}
} // namespace mvi_utils

namespace VoiceInput
{
namespace Detail
{
void ControlQueueCheckpoint(bool idle)
{
    std::unique_lock<std::mutex> lock(g_queue_gate_mutex);
    if (!idle)
        return;
    ++g_queue_idle_epoch;
    g_queue_paused = g_pause_queue;
    g_queue_gate_cv.notify_all();
    g_queue_gate_cv.wait(lock, [] { return !g_pause_queue; });
    g_queue_paused = false;
}

// The handles are only tokens for the bookkeeping: CallNextHookEx ignores its
// hook argument, and nothing here ever reaches SetWindowsHookEx.
HHOOK InstallLowLevelHook(int id, HOOKPROC procedure)
{
    g_hook_install_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
    if (id == WH_KEYBOARD_LL && procedure == KeyboardHookProc)
    {
        ++g_keyboard_hooks;
        return reinterpret_cast<HHOOK>(&g_keyboard_hooks);
    }
    if (id == WH_MOUSE_LL && procedure == MouseHookProc)
    {
        ++g_mouse_hooks;
        return reinterpret_cast<HHOOK>(&g_mouse_hooks);
    }
    return nullptr;
}

void RemoveLowLevelHook(HHOOK hook)
{
    if (hook == reinterpret_cast<HHOOK>(&g_keyboard_hooks))
        --g_keyboard_hooks;
    else if (hook == reinterpret_cast<HHOOK>(&g_mouse_hooks))
        --g_mouse_hooks;
}

void InjectKeyUp(WORD)
{
    ++g_injected_key_ups;
}

// 注入的字落在光标此刻所在的假输入框里；光标不在任何框里时没人收（返回 0，和注入被拦下一样）。
std::size_t InjectText(const std::wstring &text)
{
    std::lock_guard<std::mutex> lock(g_focus_mutex);
    if (g_focused_field == 0)
        return 0;
    g_field_text[g_focused_field] += text;
    return text.size();
}

std::size_t InjectBackspaces(std::size_t count)
{
    std::lock_guard<std::mutex> lock(g_focus_mutex);
    if (g_focused_field == 0)
        return 0;
    std::wstring &text = g_field_text[g_focused_field];
    text.resize(text.size() - (std::min)(count, text.size()));
    return count;
}
} // namespace Detail

void MuteOtherSystemAudio()
{
}

void RestoreOtherSystemAudio()
{
}
// Keep this fixture independent of the desktop focus. Finished recognition
// reaches the result card; the same delivery observations cover both routes.
bool InitializeTargetTracking()
{
    return true;
}
void ShutdownTargetTracking()
{
}
Target CaptureTarget()
{
    std::lock_guard<std::mutex> lock(g_focus_mutex);
    return FocusedFieldTargetLocked();
}
bool IsTargetCurrentFast(const Target &target)
{
    std::lock_guard<std::mutex> lock(g_focus_mutex);
    return target.editable && g_focused_field != 0 && SameTarget(target, FocusedFieldTargetLocked());
}
} // namespace VoiceInput

PipeClientActivation GetActivePipeClient()
{
    PipeClientActivation active;
    active.client_id = 7;
    active.epoch = 11;
    return active;
}

bool SendToTsfWorkerThreadClientViaNamedpipe(uint64_t, uint64_t, UINT msg_type, const std::wstring &text)
{
    if (msg_type == Global::DataFromServerMsgTypeToTsfWorkerThread::InsertText)
    {
        {
            std::lock_guard<std::mutex> lock(g_commit_mutex);
            g_inserted_text += text;
        }
        ++g_insert_text_count;
        NotifyEffects();
    }
    return true;
}

bool SendVoiceCompositionToTsfWorker(uint64_t, uint64_t, UINT, const std::wstring &)
{
    return true;
}

namespace metasequoia::voice
{
struct AudioCapture::Impl
{
};

AudioCapture::AudioCapture() = default;
AudioCapture::~AudioCapture() = default;

bool AudioCapture::start(AudioCallback callback)
{
    return start(AudioCaptureOptions{}, std::move(callback));
}

bool AudioCapture::start(const AudioCaptureOptions &, AudioCallback callback)
{
    std::unique_lock<std::mutex> lock(g_capture_mutex);
    g_capture_entered = true;
    g_capture_cv.notify_all();
    NotifyEffects();
    g_capture_cv.wait(lock, [] { return g_capture_release; });
    g_audio_callback = std::move(callback);
    return true;
}

AudioCaptureError AudioCapture::last_start_error() const
{
    return AudioCaptureError::None;
}

void AudioCapture::stop()
{
    {
        std::lock_guard<std::mutex> lock(g_capture_mutex);
        ++g_capture_stop_count;
    }
    NotifyEffects();
}

bool AudioCapture::callback_failed() const
{
    return false;
}
} // namespace metasequoia::voice

WaveOverlay::WaveOverlay() = default;
WaveOverlay::~WaveOverlay() = default;

bool WaveOverlay::init(HINSTANCE, std::function<void(Action)> action_handler)
{
    {
        std::lock_guard<std::mutex> lock(g_overlay_mutex);
        g_overlay_action_handler = std::move(action_handler);
    }
    return true;
}

void WaveOverlay::set_anchor(const VoiceOverlayAnchor &)
{
}

void WaveOverlay::shutdown()
{
}

void WaveOverlay::show()
{
    NotifyEffects();
}

void WaveOverlay::hide()
{
    ++g_hide_count;
    NotifyEffects();
}

void WaveOverlay::set_listening(bool)
{
}

void WaveOverlay::set_input_level(float)
{
}

void WaveOverlay::set_transcript(const std::wstring &text)
{
    {
        std::lock_guard<std::mutex> lock(g_overlay_mutex);
        g_overlay_transcript = text;
    }
    NotifyEffects();
}

void WaveOverlay::set_show_transcript(bool)
{
}

void WaveOverlay::set_compact_status(CompactStatus)
{
}

void WaveOverlay::set_actions_visible(bool visible)
{
    g_actions_visible = visible;
    if (visible)
        ++g_actions_true_count;
    NotifyEffects();
}

void ShowVoiceNoticeWindow(VoiceNoticeKind kind, std::wstring)
{
    {
        std::lock_guard<std::mutex> lock(g_notice_mutex);
        ++g_notice_count;
        g_last_notice_kind = kind;
    }
    NotifyEffects();
}

VoiceResultCard::VoiceResultCard() = default;
VoiceResultCard::~VoiceResultCard() = default;
bool VoiceResultCard::init(HINSTANCE)
{
    return true;
}
void VoiceResultCard::shutdown()
{
}
void VoiceResultCard::set_anchor(const VoiceOverlayAnchor &)
{
}
void VoiceResultCard::reset(std::uint64_t session)
{
    model_.reset(session);
}
void VoiceResultCard::show(std::uint64_t session, const std::wstring &text)
{
    if (!model_.show(session, text))
        return;
    {
        std::lock_guard<std::mutex> lock(g_commit_mutex);
        g_inserted_text += text;
    }
    ++g_insert_text_count;
    NotifyEffects();
}

CuePlayer::CuePlayer() = default;
CuePlayer::~CuePlayer() = default;

bool CuePlayer::init(const std::wstring &, const std::wstring &, bool)
{
    return true;
}

void CuePlayer::shutdown()
{
}

void CuePlayer::play_start()
{
}

void CuePlayer::play_end()
{
}

// ---------------------------------------------------------------------------
// The local recognizer. Nothing is loaded: readiness, streaming support and the
// recognized text are decided by the model id in the test configuration.
// ---------------------------------------------------------------------------
namespace local_asr
{
std::string ReadinessError(const std::string &model_id)
{
    return model_id == "fake-missing" ? std::string("model not downloaded") : std::string();
}

bool SupportsStreaming(const std::string &model_id)
{
    return model_id == "fake-streaming";
}

bool IsTrueStreaming(const std::string &model_id)
{
    return model_id == "fake-streaming";
}

RecognitionResult Recognize(const std::vector<float> &, const std::string &, const std::string &)
{
    return {AsrText(), {}};
}

StreamingSession::StreamingSession(std::string model_id, std::string language, PartialCallback on_partial)
    : model_id_(std::move(model_id)), language_(std::move(language)), on_partial_(std::move(on_partial))
{
    std::lock_guard<std::mutex> lock(g_asr_mutex);
    g_partial_callback = on_partial_;
    g_partial_owner = this;
}

StreamingSession::~StreamingSession()
{
    // Sessions are destroyed on recognition tasks; an old one must not take a
    // newer session's callback with it.
    std::lock_guard<std::mutex> lock(g_asr_mutex);
    if (g_partial_owner == this)
    {
        g_partial_callback = {};
        g_partial_owner = nullptr;
    }
}

bool StreamingSession::Start()
{
    return true;
}

void StreamingSession::PushFloatSamples(const float *, std::size_t)
{
}

std::string StreamingSession::Finish()
{
    {
        std::lock_guard<std::mutex> lock(g_asr_mutex);
        g_asr_finish_entered = true;
    }
    g_asr_cv.notify_all();
    NotifyEffects();
    std::unique_lock<std::mutex> lock(g_asr_mutex);
    g_asr_cv.wait(lock, [] { return g_asr_finish_release; });
    return g_asr_text;
}

std::string StreamingSession::LastError() const
{
    return {};
}

void StreamingSession::Cancel()
{
}
} // namespace local_asr

// The chat transport. The request is recorded, never sent.
namespace ChatCompletions
{
Result FetchContent(ChatProtocol::Kind kind, const std::string &endpoint, const std::string &token,
                    const std::string &payload, long timeout_ms, const std::function<bool()> &, bool force_direct)
{
    std::lock_guard<std::mutex> lock(g_polish_mutex);
    PolishCall call;
    call.kind = kind;
    call.endpoint = endpoint;
    call.token = token;
    call.payload = payload;
    call.timeout_ms = timeout_ms;
    call.force_direct = force_direct;
    g_polish_calls.push_back(std::move(call));
    return g_polish_reply;
}
} // namespace ChatCompletions
