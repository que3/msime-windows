#pragma once

#include <functional>
#include <string>

namespace VoiceInput
{
bool Initialize();
// 录音真正开始 / 结束时回调（参数为是否正在录音）。回调可能在任意线程触发，接收方（工具栏）
// 自己切回 UI 线程。只有一个监听者；传入空的 std::function 可注销。只加通知，不改语音服务的其他行为。
void SetRecordingStateListener(std::function<void(bool)> listener);
// 配置重载后 voice_input 的总开关或触发方式（hotkey_mode）变了就调用：卸掉旧的低级键盘、鼠标钩子，
// 放掉它们攥着的按键状态，再按新配置装回。必须在带消息循环的 UI 线程上调用（与 Initialize 同一个线程）。
void RefreshInputHooks();
void SetImeActive(bool active);
void Shutdown();
void ToggleRecording();
// External platform controllers enqueue lifecycle commands on the same
// serialized voice-control thread as tray and hotkey input.
void StartRecording();
void StopRecording();
void CancelRecording();
bool IsRecording();

// ---- 会议纪要快捷键接进这个共用的低级键盘钩子（SPEC3 §6.1）----
// 全局键盘钩子只有这一个（独立钩子线程）。会议纪要的组合键在同一个钩子回调里判断：按下（不含自动
// 重复）即触发并吞掉这次按键，与语音的 hotkey_mode 无关；语音输入整体关闭时纪要快捷键仍然可用。
//
// chord 的格式与校验复用 voice_hotkey_chord；空串 = 未设置。SetMeetingHotkey 设置组合键并（在 UI 线程上，
// g_initialized 后）按需重装钩子。为了不让这个组件反向依赖会议纪要模块，真正「按下要做什么」由函数
// 指针注入：生产在 main 里接 MeetingMinutes::Toggle；静音互斥同理接 MeetingMinutes::ShouldSkipDictationMute。
void SetMeetingHotkey(const std::string &chord);
void SetMeetingToggleHandler(void (*handler)());
// 听写的「录音时静音其他应用」在纪要录制 / 整理期间要跳过（否则会把会议声音掐掉）；predicate 返回 true 时跳过。
void SetMeetingMuteSkipPredicate(bool (*predicate)());
} // namespace VoiceInput
