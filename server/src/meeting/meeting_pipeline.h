#pragma once

// 会议纪要的核心管线（SPEC3 §5.5）：给两路音频，出原文和（可选）AI 总结。把 local_asr 的长录音转写、
// speaker_diarizer 的说话人区分、meeting_transcript 的合并排版、meeting_summary 的分块总结拼成一个类，
// 阶段 B 的服务直接用。不做采集、状态机、快捷键、界面。
//
// 两种用法：
//   1) 边录边识别：录制期间采集线程调 PushMic / PushSystem（只写 wav + 排队），结束后 Finish() 一次跑完。
//   2) 结束后再识别 / 恢复被打断的会话：ProcessRecorded() 从工作目录里已有的 wav 重新整理。

#include "meeting/meeting_summary.h"
#include "meeting/meeting_transcript.h"

#include <atomic>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace MeetingMinutes
{

// AI 总结的接口参数：由阶段 B 用 AiService::Resolve 的结果填，并提供接 ChatCompletions::Send 的传输层。
struct SummaryParams
{
    bool enabled = false;
    MeetingSummary::Transport transport; // 可注入；为空则视为不可用
    std::string prompt;                  // 空 = 内置默认
    std::string model;                   // summary_model 或 AI 服务页的模型
    int max_tokens = 4096;
};

struct PipelineOptions
{
    // ---- 识别模型位置（由 MeetingModel::Resolve 得到）----
    std::filesystem::path model_root;
    std::filesystem::path runtime_root;
    std::filesystem::path vad_file;
    std::string model_id;
    std::string model_title; // 给原文文件头显示的模型名
    std::string language = "zh-cn";
    int transcribe_threads = 0; // 0 = 默认

    // ---- 说话人区分 ----
    bool speaker_separation = false;
    std::filesystem::path speaker_segmentation; // 空 = 没有说话人模型，不做区分
    std::filesystem::path speaker_embedding;
    std::filesystem::path speaker_runtime_root;
    float speaker_threshold = 0.0f; // 聚类阈值；0 = 按这一路的发言时长自动取（local_asr::SpeakerClusteringThreshold）

    // ---- 采集与输出 ----
    MeetingTranscript::CaptureSources capture = MeetingTranscript::CaptureSources::Both;
    std::filesystem::path output_dir;
    std::string file_format = "txt"; // txt | md
    bool keep_audio = false;
    bool transcribe_while_recording = true;

    std::time_t start_time = 0; // 会议开始时刻（文件头与文件名用）；0 = 取当前时间

    // ---- AI 总结 ----
    SummaryParams summary;

    // 纠正词套用（阶段 B 接 VoiceCorrections::ApplyCurrent）；为空则不套。
    std::function<std::string(const std::string &)> apply_corrections;
};

struct Progress
{
    enum class Stage
    {
        Transcribing,
        Diarizing,
        Writing,
        Summarizing,
    } stage = Stage::Transcribing;
    int percent = 0;
};

struct Outcome
{
    bool ok = false;
    std::wstring transcript_path; // 写出的原文文件；没识别到内容时为空
    std::wstring summary_path;    // 写出的总结文件；没做或失败时为空
    std::wstring summary_error;   // AI 总结失败的一句原因；空 = 没失败或没开
    std::wstring error;           // 整理失败的原因
    std::wstring work_dir;        // 失败时保留的工作目录
    bool no_speech = false;       // 没有识别到任何文字
};

using ProgressCallback = std::function<void(const Progress &)>;
using TranscriptSavedCallback = std::function<void(const std::wstring &)>;

class Pipeline
{
  public:
    // work_dir 是本场会议的工作目录（内有 mic.wav / system.wav / state.json）。
    Pipeline(std::filesystem::path work_dir, PipelineOptions options);
    ~Pipeline();
    Pipeline(const Pipeline &) = delete;
    Pipeline &operator=(const Pipeline &) = delete;

    // 录制期间由采集线程调用：对齐时间轴、写 wav，边录边识别时排队给后台转写。不做重活。
    void PushMic(const float *samples, std::size_t count, std::chrono::steady_clock::time_point arrived);
    void PushSystem(const float *samples, std::size_t count, std::chrono::steady_clock::time_point arrived);

    // 结束录制后调用一次，阻塞到整条管线做完（在服务的工作线程上）。on_transcript_saved 在原文写完、
    // 开始总结前回调。
    Outcome Finish(ProgressCallback on_progress, TranscriptSavedCallback on_transcript_saved);

    // 从工作目录里已有的 wav 重新整理（恢复被打断的会话、「结束后再识别」都走它）。
    static Outcome ProcessRecorded(const std::filesystem::path &work_dir, const PipelineOptions &options,
                                   ProgressCallback on_progress = {}, TranscriptSavedCallback on_transcript_saved = {},
                                   const std::atomic<bool> *cancel = nullptr);

    // 请求取消（转写循环与说话人区分进度回调会尽快停下）。
    void Cancel();

    // 工作目录里两路 wav 的标准文件名。
    static std::filesystem::path MicWavPath(const std::filesystem::path &work_dir);
    static std::filesystem::path SystemWavPath(const std::filesystem::path &work_dir);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace MeetingMinutes
