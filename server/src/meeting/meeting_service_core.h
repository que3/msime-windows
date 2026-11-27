#pragma once

// 会议纪要服务的编排内核（SPEC3 §6.1、§3.1）：Idle / Recording / Processing 状态机、安全上限、磁盘空间、
// 气泡文案、进度查询、录音文件处置、工作目录清理、启动时恢复被打断的会话、退出时不阻塞的收尾。
//
// 所有碰设备 / 网络 / Windows 的东西都经注入的 Hooks（采集工厂、时钟、管线工厂、气泡、磁盘探针、
// 工作目录、日志），这样整条状态机逻辑能脱离设备用替身单测：Idle→Recording→Processing→Idle、4 小时上限、
// 低磁盘自动结束、整理中再按、失败路径、启动恢复与尝试上限、跳过静音的判定，都不需要真麦克风 / 真网络。
// 生产接线（真实 AudioCapture / Pipeline / ToolbarBubble / 磁盘查询）在 meeting_minutes_service.cpp。

#include "meeting/meeting_minutes_service.h" // Phase
#include "meeting/meeting_pipeline.h"        // Outcome / Progress / PipelineOptions
#include "meeting/meeting_session_state.h"
#include "meeting/meeting_transcript.h" // CaptureSources

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace MeetingMinutes
{
namespace detail
{

// 要开哪一路采集。
enum class CaptureRole
{
    Mic,
    System,
};

struct CaptureSpec
{
    CaptureRole role = CaptureRole::Mic;
    std::string device_id; // 空 = 系统默认（麦克风：默认录音设备；系统声音：默认播放设备的回环）
};

// 一路采集的抽象（真实实现包 metasequoia::voice::AudioCapture）。回调在采集线程上触发。
class ICapture
{
  public:
    using Callback = std::function<void(const float *samples, std::size_t count)>;
    virtual ~ICapture() = default;
    // 打不开返回 false。麦克风指定设备打不开时由实现自行回退系统默认（UsedDefaultFallback 为真）。
    virtual bool Start(Callback callback) = 0;
    virtual void Stop() = 0; // 幂等，等回调结束
    // 指定的录音设备打不开、已改用系统默认设备（仅麦克风）。
    virtual bool UsedDefaultFallback() const
    {
        return false;
    }
};

// 管线的抽象（真实实现包 MeetingMinutes::Pipeline）。
class IPipeline
{
  public:
    virtual ~IPipeline() = default;
    virtual void PushMic(const float *samples, std::size_t count, std::chrono::steady_clock::time_point arrived) = 0;
    virtual void PushSystem(const float *samples, std::size_t count, std::chrono::steady_clock::time_point arrived) = 0;
    // 阻塞到整条管线做完。on_transcript_saved 在原文写完、开始总结前回调。
    virtual Outcome Finish(ProgressCallback on_progress, TranscriptSavedCallback on_transcript_saved) = 0;
    virtual void Cancel() = 0;
};

// 气泡内容（和 ToolbarBubble::Content 同构，但内核不依赖窗口头）。锚点一律是「纪」按钮。
struct Bubble
{
    std::wstring text;
    std::wstring link_text;
    std::wstring link_target;
    int duration_ms = 5000;
};

// 开始一场会议的计划（生产里由 plan_start 读配置 + 解析模型得出）。
struct StartPlan
{
    bool ok = false;
    std::wstring error; // 非空 = 不能开始（气泡提示；offer_settings 决定是否带「打开设置」链接）
    bool offer_settings = false; // 错误气泡是否带「打开设置」链接
    std::vector<CaptureSpec> captures;
    PipelineOptions options; // 交给管线；含（可用时的）AI 总结传输层
    bool summary_pending = false; // AI 总结开启且服务可用：原文写完后出「正在生成 AI 总结…」的中间气泡
    nlohmann::json params;      // state.json 的参数快照
    std::string start_time_iso; // 本地时间文本（给 state.json / 显示用）
    long long start_unix = 0;   // 开始时刻 unix 秒；0 = 取当前时间
    std::wstring work_dir_name; // 工作目录名（开始时间戳）；空 = 由内核按 start_unix 生成
};

struct Hooks
{
    // 单调时钟：已录时长、4 小时上限。
    std::function<std::chrono::steady_clock::time_point()> steady_now;
    // 墙上时钟（unix 秒）：工作目录 7 天清理、起止时间戳。
    std::function<long long()> wall_now_unix;
    // 解析配置 + 模型，给出开始计划。
    std::function<StartPlan()> plan_start;
    // 采集工厂。
    std::function<std::unique_ptr<ICapture>(const CaptureSpec &)> make_capture;
    // 管线工厂（边录边识别的实时链路）。
    std::function<std::shared_ptr<IPipeline>(const std::filesystem::path &work_dir, const PipelineOptions &)>
        make_pipeline;
    // 从工作目录里已有的 wav 整理（恢复被打断的会话）。
    std::function<Outcome(const std::filesystem::path &work_dir, const PipelineOptions &,
                          const std::atomic<bool> *cancel)>
        process_recorded;
    // 气泡（锚在「纪」按钮）。
    std::function<void(const Bubble &)> show_bubble;
    // 路径所在卷的剩余字节；查不到返回 < 0（不触发低磁盘逻辑）。
    std::function<long long(const std::filesystem::path &)> free_bytes;
    // 工作目录根 <DataDir>\meeting。
    std::function<std::filesystem::path()> work_root;
    // 诊断日志（不记录识别出的文字内容）。
    std::function<void(const std::wstring &)> log;
    // 阶段变化通知（内核已在内部维护监听者；这个钩子让生产层把 Phase 落到 atomic / 工具栏）。
    std::function<void(Phase)> notify_phase;
    // 生产里为 true：录制时起一条监视线程定期 TickMonitor。测试设 false，手动调 TickMonitor。
    bool spawn_monitor_thread = true;
    // 监视线程的检查间隔。
    std::chrono::milliseconds monitor_interval{2000};
    // 为 true 时 Start() 的恢复扫描在同线程里同步做（测试用，便于断言）。生产留 false：后台线程做。
    bool synchronous_resume = false;
    // 生产留 false：Stop() 不阻塞进程退出（整理线程 detach，随进程结束）。测试设 true：Stop() join 整理
    // 线程（替身管线很快返回），避免 detach 的线程活过被析构的测试对象。
    bool join_worker_on_stop = false;
};

// 阈值常量（SPEC3 §3.1 第 3 条）。
inline constexpr long long kLowDiskWarnBytes = 1LL * 1024 * 1024 * 1024; // 1 GB
inline constexpr long long kLowDiskStopBytes = 200LL * 1024 * 1024;      // 200 MB
inline constexpr std::chrono::seconds kMaxRecordingDuration{4 * 60 * 60};
inline constexpr int kLeftoverRetentionDays = 7;

class ServiceCore
{
  public:
    explicit ServiceCore(Hooks hooks);
    ~ServiceCore();

    ServiceCore(const ServiceCore &) = delete;
    ServiceCore &operator=(const ServiceCore &) = delete;

    // Server 启动：后台恢复被打断的会话、清理过期的工作目录。
    void Start();
    // Server 退出：取消整理、收尾录音，绝不阻塞进程退出。
    void Stop();

    // SPEC3 §4.4 的三态语义。任意线程可调，立即返回。
    void Toggle();

    Phase CurrentPhase() const;
    int RecordingElapsedSeconds() const;
    std::wstring ProgressText() const;

    void SetPhaseListener(std::function<void(Phase)> listener);

    // 周期检查（4 小时上限、低磁盘自动结束）：生产由监视线程调，测试直接调。
    void TickMonitor();

    // 测试用：等整理 / 恢复线程结束。
    void JoinForTest();

  private:
    void SetPhase(Phase phase);
    void BeginRecording();
    void StopAndProcess(bool auto_stop);
    void StopCaptures();
    void MonitorLoop();
    void ProcessingWorker();
    void ResumeAndCleanup();
    void FinishOutcome(const Outcome &outcome, const std::filesystem::path &work_dir, bool summary_pending,
                       bool resumed);
    void Log(const std::wstring &line) const;

    Hooks hooks_;

    mutable std::mutex mutex_;
    std::atomic<Phase> phase_{Phase::Idle};
    std::function<void(Phase)> listener_;

    // 录制态。
    std::vector<std::unique_ptr<ICapture>> captures_;
    std::shared_ptr<IPipeline> pipeline_;
    std::filesystem::path work_dir_;
    PipelineOptions options_;
    bool summary_pending_ = false;
    std::chrono::steady_clock::time_point record_start_{};
    MeetingSession::State session_state_;

    // 整理线程 + 取消旗标。
    std::thread worker_;
    std::atomic<bool> cancel_{false};

    // 监视线程。
    std::thread monitor_;
    std::condition_variable monitor_cv_;
    bool monitor_stop_ = false;
    int monitor_gen_ = 0; // 每次开始录制 +1，旧的被 detach 的监视线程据此自行退出

    // 恢复线程。
    std::thread resume_;

    // 进度文字（整理期间）。
    mutable std::mutex progress_mutex_;
    std::wstring progress_text_;

    std::atomic<bool> running_{false};
    std::atomic<bool> shutting_down_{false};
};

// ---- 纯文案 / 判定（可单测，不碰状态）----

// mm:ss。
std::wstring FormatElapsed(int seconds);
// 托盘项文字。
std::wstring TrayItemText(Phase phase, int elapsed_seconds);
// 整理阶段的进度文字。
std::wstring ProgressStageText(const Progress &progress);
// 听写静音互斥：录制 / 整理期间跳过。
inline bool IsDictationMuteSkipped(Phase phase)
{
    return phase != Phase::Idle;
}

} // namespace detail
} // namespace MeetingMinutes
