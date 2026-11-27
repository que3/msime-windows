#pragma once

#include <functional>
#include <string>

// 会议纪要服务：点击开始录制（监听麦克风与系统声音），再次点击结束并整理成文本与可选的 AI 总结。
//
// 本头文件是阶段 B 要落地的正式接口，不要改动它的形状；A4 只提供桩实现（不录音、不碰设备），
// 让工具栏按钮的三态、呼吸动画、不自动隐藏、以及气泡定位与点击能独立验证。阶段 B 会整个替换 .cpp。
//
// 线程模型：Initialize / Shutdown 在 Server 的 UI 线程调用（与语音服务同一处）。CurrentPhase、Toggle
// 可在任意线程调用并立即返回。SetPhaseListener 的回调可能在任意线程触发，接收方（工具栏）自己切回
// UI 线程。只有一个监听者。
namespace MeetingMinutes
{
enum class Phase
{
    Idle,       // 未录制
    Recording,  // 正在录制（按钮点亮）
    Processing, // 已停止录制、正在整理 / AI 总结（按钮缓慢呼吸）
};

// Server 启动时调用。
void Initialize();
// Server 退出时调用。
void Shutdown();

// 任意线程可读的当前阶段。
Phase CurrentPhase();

// 任意线程可调，立即返回：
//   Idle → 开始录制；
//   Recording → 结束录制并进入整理；
//   Processing → 不改变状态，仅提示「正在整理」。
void Toggle();

// 阶段变化通知；回调可能在任意线程触发。传入空的 std::function 可注销。
void SetPhaseListener(std::function<void(Phase)> listener);

// ---- 以下是阶段 B 为托盘项、气泡与听写静音互斥新增的只读查询（接口形状不变，只新增函数）----

// 当前录制已持续的秒数；非录制（Idle / Processing）时返回 0。任意线程可读。
int RecordingElapsedSeconds();

// 托盘菜单项的文字（随状态）：「开始会议纪要」/「结束会议纪要（已录 mm:ss）」/「正在整理会议纪要…」。
std::wstring TrayMenuText();

// 整理阶段当前的进度文字（给「正在整理」气泡用）：「正在识别 63%」/「正在区分说话人」/「正在生成 AI 总结」等。
// 非整理状态返回空串。任意线程可读。
std::wstring ProgressText();

// 纪要录制 / 整理期间，听写的「录音时静音其他应用」要跳过（否则会把会议声音掐掉）。
// = CurrentPhase() != Idle。任意线程可读。
bool ShouldSkipDictationMute();
} // namespace MeetingMinutes
