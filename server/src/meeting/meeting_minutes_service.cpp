// 会议纪要服务的真实实现（阶段 B，替换 A4 的桩）。头文件接口不变；这里把编排内核（meeting_service_core.*）
// 接到真实的采集库、管线、磁盘、气泡与配置上，并实现公开的只读查询（托盘文字、进度、已录时长、静音互斥）。
//
// 内核不碰设备 / 网络 / Windows；本文件的生产钩子负责：
//   - 采集：metasequoia::voice::AudioCapture（麦克风按 voice_input.input_device_id，打不开回退默认；系统声音回环）
//   - 管线：MeetingMinutes::Pipeline（边录边识别 / 结束后再识别 / 恢复）
//   - 模型：MeetingModel::Resolve + local_asr 的目录函数（准入、跟随、回退）
//   - AI 总结：AiService::Resolve → ChatCompletions::Send（单次 300 秒超时），失败归类给自适应分块
//   - 气泡：ToolbarBubble（锚在「纪」按钮）
//   - 磁盘空间、输出目录、工作目录。
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "meeting/meeting_minutes_service.h"

#include "ai/ai_service_settings.h"
#include "ai/chat_completions.h"
#include "ai/chat_protocol.h"
#include "config/ime_config.h"
#include "log/candidate_diag_log.h"
#include "meeting/meeting_model_selection.h"
#include "meeting/meeting_pipeline.h"
#include "meeting/meeting_service_core.h"
#include "meeting/meeting_summary.h"
#include "meeting/meeting_transcript.h"
#include "msime/voice/audio_capture.h"
#include "utils/common_utils.h"
#include "voice-input/local_asr.h"
#include "voice-input/local_asr_catalog.h"
#include "voice-input/voice_corrections.h"
#include "window/toolbar_bubble.h"

#include <windows.h>

#include <shlobj.h>

#include <algorithm>
#include <cctype>
#include <ctime>
#include <memory>
#include <string>
#include <vector>

namespace MeetingMinutes
{
namespace
{
namespace fs = std::filesystem;
namespace mv = metasequoia::voice;

std::wstring Utf8ToWide(const std::string &utf8)
{
    if (utf8.empty())
        return {};
    const int size = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), size);
    return out;
}

// ---- 真实采集：包 AudioCapture，麦克风指定设备打不开时回退系统默认 ----
class RealCapture : public detail::ICapture
{
  public:
    explicit RealCapture(detail::CaptureSpec spec) : spec_(std::move(spec))
    {
    }

    bool Start(Callback callback) override
    {
        mv::AudioCaptureOptions options;
        options.source =
            spec_.role == detail::CaptureRole::Mic ? mv::AudioSource::Microphone : mv::AudioSource::SystemLoopback;
        options.device_id = spec_.device_id;
        if (capture_.start(options, callback))
            return true;
        // 麦克风指定设备打不开 → 改用系统默认设备重试（不让这次会议白录）。回环一律用默认播放设备，不回退。
        if (spec_.role == detail::CaptureRole::Mic && !spec_.device_id.empty())
        {
            mv::AudioCaptureOptions fallback;
            fallback.source = mv::AudioSource::Microphone;
            if (capture_.start(fallback, callback))
            {
                used_default_fallback_ = true;
                return true;
            }
        }
        return false;
    }

    void Stop() override
    {
        capture_.stop();
    }

    bool UsedDefaultFallback() const override
    {
        return used_default_fallback_;
    }

  private:
    detail::CaptureSpec spec_;
    mv::AudioCapture capture_;
    bool used_default_fallback_ = false;
};

// ---- 真实管线：包 MeetingMinutes::Pipeline ----
class RealPipeline : public detail::IPipeline
{
  public:
    RealPipeline(const fs::path &work_dir, const PipelineOptions &options) : pipeline_(work_dir, options)
    {
    }

    void PushMic(const float *samples, std::size_t count, std::chrono::steady_clock::time_point arrived) override
    {
        pipeline_.PushMic(samples, count, arrived);
    }
    void PushSystem(const float *samples, std::size_t count, std::chrono::steady_clock::time_point arrived) override
    {
        pipeline_.PushSystem(samples, count, arrived);
    }
    Outcome Finish(ProgressCallback on_progress, TranscriptSavedCallback on_saved) override
    {
        return pipeline_.Finish(std::move(on_progress), std::move(on_saved));
    }
    void Cancel() override
    {
        pipeline_.Cancel();
    }

  private:
    Pipeline pipeline_;
};

// ---- AI 总结传输层：AiService::Resolved → ChatCompletions::Send，失败归类给自适应分块 ----

int ParseHttpStatus(const std::string &detail)
{
    // detail 形如 "HTTP 400：..."。取第一串数字。
    int code = 0;
    bool in_number = false;
    for (char c : detail)
    {
        if (c >= '0' && c <= '9')
        {
            code = code * 10 + (c - '0');
            in_number = true;
        }
        else if (in_number)
        {
            break;
        }
    }
    return code;
}

MeetingSummary::Failure ClassifyFailure(ChatCompletions::Failure failure, const std::string &detail)
{
    using CF = ChatCompletions::Failure;
    using MF = MeetingSummary::Failure;
    switch (failure)
    {
    case CF::Status: {
        const int code = ParseHttpStatus(detail);
        if (code == 401 || code == 403)
            return MF::AuthOrNetwork; // 鉴权失败：不分块重试
        if (code == 400 || code == 413 || code == 422)
            return MF::ContextTooLong; // 「上下文太长」类：分块重试
        return MF::Other;
    }
    case CF::Network:
    case CF::Timeout:
    case CF::Request:
        return MF::AuthOrNetwork; // 连不上：不分块重试
    default:
        return MF::Other; // NoContent / EmptyContent / InvalidJson / TooLarge / Cancelled
    }
}

MeetingSummary::Transport MakeSummaryTransport(AiService::Resolved resolved)
{
    return [resolved](const MeetingSummary::Request &request) -> MeetingSummary::Response {
        MeetingSummary::Response out;
        ChatProtocol::Request cr;
        cr.model = request.model.empty() ? resolved.model : request.model;
        cr.system = request.system;
        cr.user = request.user;
        cr.max_tokens = request.max_tokens;
        const ChatCompletions::Result result =
            ChatCompletions::Send(ChatProtocol::ProviderOfKind(resolved.kind), resolved.endpoint, resolved.token, cr,
                                  300000 /*单次 300 秒*/, {}, resolved.force_direct);
        if (result.content && !result.content->empty())
        {
            out.ok = true;
            out.content = *result.content;
            return out;
        }
        out.ok = false;
        out.error = ChatCompletions::DescribeFailure(result.failure, result.detail);
        out.failure = ClassifyFailure(result.failure, result.detail);
        return out;
    };
}

// AI 服务开了但没填齐时用：不联网，直接报一句原因，让管线把它写进 summary_error。
MeetingSummary::Response SummaryUnavailable(const MeetingSummary::Request &)
{
    MeetingSummary::Response out;
    out.ok = false;
    out.error = "还没有填写 AI 服务（接口地址或模型）";
    out.failure = MeetingSummary::Failure::AuthOrNetwork;
    return out;
}

// ---- 模型选择的磁盘查询（接 local_asr 目录函数）----
MeetingModel::DiskQuery MakeDiskQuery()
{
    MeetingModel::DiskQuery q;
    q.model_known = [](const fs::path &root, const std::string &id) {
        return local_asr::FindModel(root, id) != nullptr;
    };
    q.model_files_installed = [](const fs::path &root, const std::string &id) {
        const local_asr::ModelEntry *entry = local_asr::FindModel(root, id);
        return entry != nullptr && local_asr::ModelFilesInstalled(root, *entry);
    };
    q.meeting_eligible = [](const std::string &id) {
        const local_asr::ModelEntry *entry = local_asr::FindModel(id);
        return entry != nullptr && local_asr::MeetingEligible(*entry);
    };
    q.needs_vad = [](const std::string &id) {
        const local_asr::ModelEntry *entry = local_asr::FindModel(id);
        return entry != nullptr && local_asr::NeedsVad(*entry);
    };
    q.runtime_installed = [](const fs::path &root) { return local_asr::RuntimeInstalled(root); };
    q.vad_installed = [](const fs::path &root) { return local_asr::VadInstalled(root); };
    q.speaker_installed = [](const fs::path &root) { return local_asr::SpeakerModelInstalled(root); };
    q.title_of = [](const std::string &id) {
        const local_asr::ModelEntry *entry = local_asr::FindModel(id);
        return entry != nullptr ? std::string(entry->title) : id;
    };
    return q;
}

// 合格内置模型按推荐顺序（meeting_rank 小在前）。
std::vector<std::string> MeetingFallbackOrder()
{
    std::vector<std::pair<int, std::string>> ranked;
    for (const local_asr::ModelEntry &entry : local_asr::Catalog())
    {
        if (entry.meeting_eligible && entry.meeting_rank > 0)
            ranked.emplace_back(entry.meeting_rank, entry.id);
    }
    std::sort(ranked.begin(), ranked.end());
    std::vector<std::string> ids;
    for (auto &r : ranked)
        ids.push_back(std::move(r.second));
    return ids;
}

MeetingTranscript::CaptureSources ParseCaptureSources(const std::string &value)
{
    if (value == "mic")
        return MeetingTranscript::CaptureSources::Mic;
    if (value == "system")
        return MeetingTranscript::CaptureSources::System;
    return MeetingTranscript::CaptureSources::Both;
}

std::vector<detail::CaptureSpec> CaptureSpecsFor(MeetingTranscript::CaptureSources sources,
                                                 const std::string &mic_device)
{
    std::vector<detail::CaptureSpec> specs;
    if (sources == MeetingTranscript::CaptureSources::Both || sources == MeetingTranscript::CaptureSources::Mic)
        specs.push_back({detail::CaptureRole::Mic, mic_device});
    if (sources == MeetingTranscript::CaptureSources::Both || sources == MeetingTranscript::CaptureSources::System)
        specs.push_back({detail::CaptureRole::System, std::string()}); // 回环用默认播放设备
    return specs;
}

fs::path ResolveOutputDir(const std::string &configured)
{
    if (!configured.empty())
        return MeetingTranscript::PathFromUtf8(configured);
    fs::path base;
    PWSTR documents = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &documents)) && documents)
        base = fs::path(documents);
    if (documents)
        CoTaskMemFree(documents);
    if (base.empty())
        base = fs::path(CommonUtils::get_ime_data_path_w());
    return base / L"水杉会议纪要";
}

// ---- 开始计划：读配置 + 解析模型，拼出 PipelineOptions 与采集计划 ----
detail::StartPlan PlanStart()
{
    detail::StartPlan plan;
    const MeetingMinutesConfig meeting = GetConfiguredMeetingMinutes();
    const VoiceInputConfig voice = GetConfiguredVoiceInput();

    MeetingModel::Inputs inputs;
    inputs.voice_root = local_asr::Root();
    inputs.voice_model = voice.local_asr_model;
    inputs.has_dir_override = !meeting.model_dir.empty();
    if (inputs.has_dir_override)
        inputs.meeting_dir_override = MeetingTranscript::PathFromUtf8(meeting.model_dir);
    inputs.meeting_model = meeting.model;
    inputs.fallback_candidates = MeetingFallbackOrder();

    const MeetingModel::Selection selection = MeetingModel::Resolve(inputs, MakeDiskQuery());
    if (!selection.ok)
    {
        plan.error =
            Utf8ToWide(selection.error.empty() ? "没有可用于会议纪要的识别模型，请在设置里下载" : selection.error);
        plan.offer_settings = true;
        return plan;
    }

    PipelineOptions options;
    options.model_root = selection.root;
    options.runtime_root = selection.runtime_dir;
    options.vad_file = local_asr::VadFile(selection.vad_root);
    options.model_id = selection.model_id;
    const local_asr::ModelEntry *entry = local_asr::FindModel(selection.root, selection.model_id);
    options.model_title = entry != nullptr ? std::string(entry->title) : selection.model_id;
    options.language = voice.language.empty() ? "zh-cn" : voice.language;
    options.transcribe_threads = 0;

    const bool want_speaker =
        meeting.speaker_separation && selection.speaker_available && local_asr::DiarizationAvailable();
    options.speaker_separation = want_speaker;
    if (want_speaker)
    {
        options.speaker_segmentation = local_asr::SpeakerSegmentationFile(selection.speaker_root);
        options.speaker_embedding = local_asr::SpeakerEmbeddingFile(selection.speaker_root);
        options.speaker_runtime_root = selection.runtime_dir;
    }
    options.speaker_threshold = 0.0f; // 按发言时长自动取档

    options.capture = ParseCaptureSources(meeting.capture_sources);
    options.output_dir = ResolveOutputDir(meeting.output_dir);
    options.file_format = meeting.file_format == "md" ? "md" : "txt";
    options.keep_audio = meeting.keep_audio;
    options.transcribe_while_recording = meeting.transcribe_while_recording;
    options.apply_corrections = [](const std::string &text) { return VoiceCorrections::ApplyCurrent(text); };

    if (meeting.ai_summary)
    {
        const AiService::Resolved resolved = AiService::Resolve(GetConfiguredAiService(), meeting.summary_model);
        options.summary.enabled = true;
        options.summary.prompt = meeting.summary_prompt; // 空 = 内置默认（由 MeetingSummary 处理）
        options.summary.max_tokens = 4096;
        if (resolved.Usable())
        {
            options.summary.model = resolved.model;
            options.summary.transport = MakeSummaryTransport(resolved);
            plan.summary_pending = true;
        }
        else
        {
            options.summary.transport = &SummaryUnavailable; // 不联网，直接报原因
            plan.summary_pending = false;
        }
    }

    plan.captures = CaptureSpecsFor(options.capture, voice.input_device_id);
    plan.params = {
        {"capture_sources", meeting.capture_sources},
        {"model", selection.model_id},
        {"ai_summary", meeting.ai_summary},
        {"speaker_separation", want_speaker},
    };
    plan.options = std::move(options);
    plan.ok = true;
    return plan;
}

long long FreeBytes(const fs::path &path)
{
    // path 可能还没创建；用它存在的最近父目录查卷剩余。
    fs::path probe = path;
    std::error_code ec;
    while (!probe.empty() && !fs::exists(probe, ec))
        probe = probe.parent_path();
    if (probe.empty())
        return -1;
    ULARGE_INTEGER free_bytes{};
    if (!GetDiskFreeSpaceExW(probe.wstring().c_str(), &free_bytes, nullptr, nullptr))
        return -1;
    return static_cast<long long>(free_bytes.QuadPart);
}

void ShowBubble(const detail::Bubble &bubble)
{
    ToolbarBubble::Content content;
    content.text = bubble.text;
    content.link_text = bubble.link_text;
    content.link_target = bubble.link_target;
    content.duration_ms = bubble.duration_ms;
    ToolbarBubble::Show(ToolbarBubble::Anchor::MinutesButton, content);
}

detail::Hooks MakeProductionHooks()
{
    detail::Hooks hooks;
    hooks.steady_now = [] { return std::chrono::steady_clock::now(); };
    hooks.wall_now_unix = [] { return static_cast<long long>(std::time(nullptr)); };
    hooks.plan_start = [] { return PlanStart(); };
    hooks.make_capture = [](const detail::CaptureSpec &spec) {
        return std::unique_ptr<detail::ICapture>(new RealCapture(spec));
    };
    hooks.make_pipeline = [](const fs::path &work_dir, const PipelineOptions &options) {
        return std::shared_ptr<detail::IPipeline>(new RealPipeline(work_dir, options));
    };
    hooks.process_recorded = [](const fs::path &work_dir, const PipelineOptions &options,
                                const std::atomic<bool> *cancel) {
        return Pipeline::ProcessRecorded(work_dir, options, {}, {}, cancel);
    };
    hooks.show_bubble = [](const detail::Bubble &bubble) { ShowBubble(bubble); };
    hooks.free_bytes = [](const fs::path &path) { return FreeBytes(path); };
    hooks.work_root = [] { return fs::path(CommonUtils::get_ime_data_path_w()) / L"meeting"; };
    hooks.log = [](const std::wstring &line) { DIAG_LOGF(L"{}", line); };
    hooks.spawn_monitor_thread = true;
    hooks.monitor_interval = std::chrono::milliseconds(2000);
    hooks.synchronous_resume = false;
    hooks.join_worker_on_stop = false; // 退出不阻塞
    return hooks;
}

// 生产单例：有意 leak（不走析构），避免被 detach 的整理线程活过对象。
detail::ServiceCore &Core()
{
    static detail::ServiceCore *core = new detail::ServiceCore(MakeProductionHooks());
    return *core;
}

} // namespace

void Initialize()
{
    Core().Start();
}

void Shutdown()
{
    Core().Stop();
}

Phase CurrentPhase()
{
    return Core().CurrentPhase();
}

void Toggle()
{
    Core().Toggle();
}

void SetPhaseListener(std::function<void(Phase)> listener)
{
    Core().SetPhaseListener(std::move(listener));
}

int RecordingElapsedSeconds()
{
    return Core().RecordingElapsedSeconds();
}

std::wstring TrayMenuText()
{
    return detail::TrayItemText(Core().CurrentPhase(), Core().RecordingElapsedSeconds());
}

std::wstring ProgressText()
{
    return Core().ProgressText();
}

bool ShouldSkipDictationMute()
{
    return detail::IsDictationMuteSkipped(Core().CurrentPhase());
}

} // namespace MeetingMinutes
