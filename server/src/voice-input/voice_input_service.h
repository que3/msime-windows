#pragma once

namespace VoiceInput
{
bool Initialize();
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
} // namespace VoiceInput
