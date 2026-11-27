#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "meeting/meeting_pipeline.h"

#include "meeting/meeting_timeline.h"
#include "meeting/meeting_wav.h"
#include "meeting/speaker_diarizer.h"
#include "voice-input/local_asr.h"
#include "voice-input/local_asr_catalog.h"

#include <Windows.h>

#include <algorithm>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

namespace MeetingMinutes
{
namespace
{
namespace fs = std::filesystem;
constexpr int kSampleRate = 16000;

std::wstring Utf8ToWide(const std::string &text)
{
    if (text.empty())
        return {};
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring wide(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), size);
    return wide;
}

bool WriteUtf8WithBom(const fs::path &path, const std::string &content)
{
    std::error_code error;
    fs::create_directories(path.parent_path(), error);
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream)
        return false;
    static const char bom[] = {static_cast<char>(0xEF), static_cast<char>(0xBB), static_cast<char>(0xBF)};
    stream.write(bom, sizeof(bom));
    stream.write(content.data(), static_cast<std::streamsize>(content.size()));
    return static_cast<bool>(stream);
}

std::tm LocalTime(std::time_t t)
{
    std::tm tm{};
    if (t == 0)
        t = std::time(nullptr);
    localtime_s(&tm, &t);
    return tm;
}

std::string FormatClock(const std::tm &tm)
{
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02d %02d:%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min);
    return buffer;
}
} // namespace

std::filesystem::path Pipeline::MicWavPath(const std::filesystem::path &work_dir)
{
    return work_dir / "mic.wav";
}
std::filesystem::path Pipeline::SystemWavPath(const std::filesystem::path &work_dir)
{
    return work_dir / "system.wav";
}

// ---- 后台转写（边录边识别）----
namespace
{
struct StreamWorker
{
    explicit StreamWorker(std::shared_ptr<local_asr::LongFormModel> model) : stream_(std::move(model))
    {
        thread_ = std::thread([this] { Run(); });
    }

    ~StreamWorker()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            finishing_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable())
            thread_.join();
    }

    void Enqueue(const float *samples, std::size_t count)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (finishing_)
                return;
            queue_.insert(queue_.end(), samples, samples + count);
        }
        cv_.notify_one();
    }

    // 停止进料、等尾句解码完，取走全部句子。
    std::vector<local_asr::TimedSegment> Finish()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            finishing_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable())
            thread_.join();
        return std::move(segments_);
    }

  private:
    void Run()
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        for (;;)
        {
            std::vector<float> chunk;
            bool finishing = false;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this] { return !queue_.empty() || finishing_; });
                chunk.swap(queue_);
                finishing = finishing_;
            }
            if (!chunk.empty())
                stream_.Push(chunk.data(), chunk.size(), segments_);
            if (finishing)
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (queue_.empty())
                {
                    stream_.Finish(segments_);
                    break;
                }
            }
        }
    }

    local_asr::LongFormStream stream_;
    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<float> queue_;
    bool finishing_ = false;
    std::vector<local_asr::TimedSegment> segments_; // 只在 Run 线程或 join 之后访问
};

local_asr::LongFormModel::Options ModelOptions(const PipelineOptions &options)
{
    local_asr::LongFormModel::Options model_options;
    model_options.root = options.model_root;
    model_options.runtime = options.runtime_root.empty() ? options.model_root : options.runtime_root;
    model_options.vad = options.vad_file;
    model_options.model_id = options.model_id;
    model_options.language = options.language;
    model_options.threads = options.transcribe_threads;
    return model_options;
}

std::vector<local_asr::TimedSegment> TranscribeFromDisk(const std::shared_ptr<local_asr::LongFormModel> &model,
                                                        const fs::path &wav, const std::atomic<bool> *cancel)
{
    local_asr::LongFormStream stream(model);
    std::vector<local_asr::TimedSegment> finished;
    const std::uint64_t total = MeetingWav::SampleCount(wav);
    const std::uint64_t chunk = static_cast<std::uint64_t>(kSampleRate); // 一次读 1 秒，内存有界
    for (std::uint64_t offset = 0; offset < total; offset += chunk)
    {
        if (cancel && cancel->load())
            break;
        std::vector<float> audio = MeetingWav::ReadRange(wav, offset, chunk);
        if (audio.empty())
            break;
        stream.Push(audio.data(), audio.size(), finished);
    }
    stream.Finish(finished);
    return finished;
}

void ApplyCorrections(const PipelineOptions &options, std::vector<local_asr::TimedSegment> &segments)
{
    if (!options.apply_corrections)
        return;
    for (local_asr::TimedSegment &segment : segments)
        segment.text = options.apply_corrections(segment.text);
}

// 对一路做说话人区分并打标签，追加进 lines；失败或不区分则整路一个说话人（cluster = -1）。
void LabelStream(const PipelineOptions &options, const std::shared_ptr<local_asr::LongFormModel> &model,
                 std::vector<local_asr::TimedSegment> segments, const fs::path &wav,
                 MeetingTranscript::Stream stream_kind, bool diarize, std::vector<MeetingTranscript::Line> &lines,
                 ProgressCallback progress, const std::atomic<bool> *cancel, std::wstring &diar_note)
{
    const auto append_plain = [&] {
        for (const local_asr::TimedSegment &s : segments)
            lines.push_back(MeetingTranscript::Line{stream_kind, s.start_s, s.end_s, s.text, -1});
    };
    if (!diarize)
    {
        append_plain();
        return;
    }
    if (progress)
        progress(Progress{Progress::Stage::Diarizing, 0});
    std::vector<float> audio = MeetingWav::ReadAll(wav);
    std::string error;
    const auto on_progress = [&](int processed, int total) {
        if (progress && total > 0)
            progress(Progress{Progress::Stage::Diarizing, processed * 100 / total});
        return !(cancel && cancel->load());
    };
    // 聚类阈值按这一路的发言总时长取（识别出的句子时长之和）：短录音与长录音合适的阈值不同，见目录里的说明。
    double speech_seconds = 0;
    for (const local_asr::TimedSegment &s : segments)
        speech_seconds += std::max(0.0, s.end_s - s.start_s);
    const float threshold = options.speaker_threshold > 0.0f ? options.speaker_threshold
                                                             : local_asr::SpeakerClusteringThreshold(speech_seconds);
    SpeakerDiarizer::Analysis analysis =
        SpeakerDiarizer::Analyze(options.speaker_runtime_root, options.speaker_segmentation, options.speaker_embedding,
                                 audio, threshold, error, on_progress);
    if (!analysis.ok)
    {
        diar_note = Utf8ToWide(error);
        append_plain(); // 区分失败：退回整路一个说话人，原文照常出
        return;
    }
    local_asr::LongFormStream redecode_stream(model);
    const auto redecode = [&](double start_s, double end_s) -> std::string {
        std::uint64_t a = static_cast<std::uint64_t>(start_s * kSampleRate);
        std::uint64_t b = static_cast<std::uint64_t>(end_s * kSampleRate);
        if (b <= a || a >= audio.size())
            return {};
        b = std::min<std::uint64_t>(b, audio.size());
        std::string text = redecode_stream.DecodeRange(audio.data() + a, static_cast<std::size_t>(b - a));
        if (options.apply_corrections)
            text = options.apply_corrections(text);
        return text;
    };
    std::vector<SpeakerDiarizer::LabeledSegment> labeled =
        SpeakerDiarizer::LabelSentences(segments, analysis.speakers, redecode);
    for (const SpeakerDiarizer::LabeledSegment &l : labeled)
        lines.push_back(MeetingTranscript::Line{stream_kind, l.start_s, l.end_s, l.text, l.cluster});
}

double MaxEnd(const std::vector<MeetingTranscript::Paragraph> &paragraphs,
              const std::vector<MeetingTranscript::Line> &lines)
{
    double end = 0;
    for (const MeetingTranscript::Line &line : lines)
        end = std::max(end, line.end_s);
    for (const MeetingTranscript::Paragraph &p : paragraphs)
        end = std::max(end, p.start_s);
    return end;
}

// 整理的后半段（两路句子已到手）：区分说话人、合并、排版、写原文、AI 总结。
Outcome Finalize(const PipelineOptions &options, const fs::path &work_dir,
                 const std::shared_ptr<local_asr::LongFormModel> &model,
                 std::vector<local_asr::TimedSegment> mic_segments,
                 std::vector<local_asr::TimedSegment> system_segments, bool mic_recorded, bool system_recorded,
                 ProgressCallback progress, TranscriptSavedCallback on_transcript_saved,
                 const std::atomic<bool> *cancel)
{
    Outcome outcome;
    outcome.work_dir = work_dir.wstring();

    ApplyCorrections(options, mic_segments);
    ApplyCorrections(options, system_segments);

    const bool have_speaker =
        options.speaker_separation && !options.speaker_segmentation.empty() && !options.speaker_embedding.empty();
    const bool diarize_mic = have_speaker && options.capture == MeetingTranscript::CaptureSources::Mic && mic_recorded;
    const bool diarize_system = have_speaker &&
                                (options.capture == MeetingTranscript::CaptureSources::Both ||
                                 options.capture == MeetingTranscript::CaptureSources::System) &&
                                system_recorded;

    std::vector<MeetingTranscript::Line> lines;
    std::wstring diar_note;
    if (mic_recorded)
        LabelStream(options, model, std::move(mic_segments), Pipeline::MicWavPath(work_dir),
                    MeetingTranscript::Stream::Mic, diarize_mic, lines, progress, cancel, diar_note);
    if (system_recorded)
        LabelStream(options, model, std::move(system_segments), Pipeline::SystemWavPath(work_dir),
                    MeetingTranscript::Stream::System, diarize_system, lines, progress, cancel, diar_note);

    lines = MeetingTranscript::DropMicEchoes(lines, mic_recorded && system_recorded);

    MeetingTranscript::BuildOptions build_options;
    build_options.capture = options.capture;
    build_options.diarized_mic = diarize_mic;
    build_options.diarized_system = diarize_system;
    std::vector<MeetingTranscript::Paragraph> paragraphs = MeetingTranscript::BuildParagraphs(lines, build_options);

    if (paragraphs.empty())
    {
        // 没识别出任何文字：不写文件。
        outcome.ok = true;
        outcome.no_speech = true;
        return outcome;
    }

    if (progress)
        progress(Progress{Progress::Stage::Writing, 0});

    const std::tm tm = LocalTime(options.start_time);
    const double duration = MaxEnd(paragraphs, lines);
    MeetingTranscript::Header header;
    header.title = "会议纪要";
    header.time_range = "时间：" + FormatClock(tm) + "，时长 " + MeetingTranscript::FormatTimestamp(duration);
    const bool any_diarized = diarize_mic || diarize_system;
    header.model_line = std::string("识别模型：") +
                        (options.model_title.empty() ? options.model_id : options.model_title) +
                        (any_diarized ? "，已区分说话人" : "，未区分说话人");

    const bool markdown = options.file_format == "md";
    const std::string body = MeetingTranscript::Render(header, paragraphs, markdown);

    std::error_code error;
    fs::create_directories(options.output_dir, error);
    const std::string transcript_stem = MeetingTranscript::FileStem(tm, "原文");
    const fs::path transcript_path =
        MeetingTranscript::UniquePath(options.output_dir, transcript_stem, options.file_format);
    if (!WriteUtf8WithBom(transcript_path, body))
    {
        outcome.error = L"无法写入原文文件，请检查保存位置是否可写";
        return outcome;
    }
    outcome.transcript_path = transcript_path.wstring();
    if (on_transcript_saved)
        on_transcript_saved(transcript_path.wstring());

    if (options.keep_audio)
    {
        const auto keep = [&](const fs::path &src, const char *suffix) {
            if (MeetingWav::SampleCount(src) == 0)
                return;
            // 与原文同名前缀（原文重名时带的 _2 之类也跟着），中文文件名按 UTF-8 转成路径。
            const fs::path dst = options.output_dir / MeetingTranscript::PathFromUtf8(
                                                          transcript_path.stem().u8string() + "_" + suffix + ".wav");
            std::error_code copy_error;
            fs::copy_file(src, dst, fs::copy_options::overwrite_existing, copy_error);
        };
        keep(Pipeline::MicWavPath(work_dir), "麦克风");
        keep(Pipeline::SystemWavPath(work_dir), "系统声音");
    }

    if (options.summary.enabled && options.summary.transport)
    {
        if (progress)
            progress(Progress{Progress::Stage::Summarizing, 0});
        MeetingSummary::Options summary_options;
        summary_options.prompt = options.summary.prompt;
        summary_options.model = options.summary.model;
        summary_options.max_tokens = options.summary.max_tokens;
        const MeetingSummary::Outcome summary =
            MeetingSummary::Summarize(body, summary_options, options.summary.transport);
        if (summary.ok)
        {
            std::string summary_body;
            summary_body += "会议纪要（AI 总结）\n";
            summary_body += "时间：" + FormatClock(tm) + "\n";
            summary_body += "由 AI 根据会议原文生成，可能有误，请对照原文\n";
            summary_body += "原文文件：" + transcript_path.filename().u8string() + "\n\n";
            summary_body += summary.summary;
            const std::string summary_stem = MeetingTranscript::FileStem(tm, "总结");
            const fs::path summary_path =
                MeetingTranscript::UniquePath(options.output_dir, summary_stem, options.file_format);
            if (WriteUtf8WithBom(summary_path, summary_body))
                outcome.summary_path = summary_path.wstring();
            else
                outcome.summary_error = L"无法写入总结文件";
        }
        else
        {
            outcome.summary_error = Utf8ToWide(summary.error);
        }
    }

    outcome.ok = true;
    return outcome;
}
} // namespace

// ---- Pipeline ----

struct Pipeline::Impl
{
    Impl(fs::path dir, PipelineOptions opts) : work_dir(std::move(dir)), options(std::move(opts))
    {
        std::error_code error;
        fs::create_directories(work_dir, error);
        const auto now = std::chrono::steady_clock::now();
        mic_aligner.SetStart(now);
        system_aligner.SetStart(now);
        mic_writer.Open(MicWavPath(work_dir));
        system_writer.Open(SystemWavPath(work_dir));

        if (options.transcribe_while_recording)
        {
            std::string error_text;
            live_model = local_asr::LongFormModel::Load(ModelOptions(options), error_text);
            if (live_model)
            {
                mic_worker = std::make_unique<StreamWorker>(live_model);
                system_worker = std::make_unique<StreamWorker>(live_model);
                live_active = true;
            }
            // 载入失败就回退到结束后从 wav 识别（Finish 里处理）。
        }
    }

    fs::path work_dir;
    PipelineOptions options;
    std::mutex write_mutex;
    bool recording = true;
    MeetingTimeline::Aligner mic_aligner;
    MeetingTimeline::Aligner system_aligner;
    MeetingWav::Writer mic_writer;
    MeetingWav::Writer system_writer;
    bool mic_recorded = false;
    bool system_recorded = false;

    std::shared_ptr<local_asr::LongFormModel> live_model;
    std::unique_ptr<StreamWorker> mic_worker;
    std::unique_ptr<StreamWorker> system_worker;
    bool live_active = false;

    std::atomic<bool> cancel{false};
};

Pipeline::Pipeline(std::filesystem::path work_dir, PipelineOptions options)
    : impl_(std::make_unique<Impl>(std::move(work_dir), std::move(options)))
{
}
Pipeline::~Pipeline() = default;

void Pipeline::PushMic(const float *samples, std::size_t count, std::chrono::steady_clock::time_point arrived)
{
    if (!samples || count == 0)
        return;
    std::lock_guard<std::mutex> lock(impl_->write_mutex);
    if (!impl_->recording)
        return;
    impl_->mic_recorded = true;
    const long long gap = impl_->mic_aligner.OnChunk(arrived, static_cast<long long>(count));
    if (gap > 0)
        impl_->mic_writer.WriteSilence(static_cast<std::size_t>(gap));
    impl_->mic_writer.WriteFloat(samples, count);
    if (impl_->live_active && impl_->mic_worker)
        impl_->mic_worker->Enqueue(samples, count);
}

void Pipeline::PushSystem(const float *samples, std::size_t count, std::chrono::steady_clock::time_point arrived)
{
    if (!samples || count == 0)
        return;
    std::lock_guard<std::mutex> lock(impl_->write_mutex);
    if (!impl_->recording)
        return;
    impl_->system_recorded = true;
    const long long gap = impl_->system_aligner.OnChunk(arrived, static_cast<long long>(count));
    if (gap > 0)
        impl_->system_writer.WriteSilence(static_cast<std::size_t>(gap));
    impl_->system_writer.WriteFloat(samples, count);
    if (impl_->live_active && impl_->system_worker)
        impl_->system_worker->Enqueue(samples, count);
}

void Pipeline::Cancel()
{
    impl_->cancel.store(true);
}

Outcome Pipeline::Finish(ProgressCallback on_progress, TranscriptSavedCallback on_transcript_saved)
{
    bool mic_recorded = false;
    bool system_recorded = false;
    {
        std::lock_guard<std::mutex> lock(impl_->write_mutex);
        impl_->recording = false;
        mic_recorded = impl_->mic_recorded;
        system_recorded = impl_->system_recorded;
    }
    impl_->mic_writer.Close();
    impl_->system_writer.Close();

    if (impl_->live_active && impl_->live_model)
    {
        std::vector<local_asr::TimedSegment> mic_segments =
            impl_->mic_worker ? impl_->mic_worker->Finish() : std::vector<local_asr::TimedSegment>{};
        std::vector<local_asr::TimedSegment> system_segments =
            impl_->system_worker ? impl_->system_worker->Finish() : std::vector<local_asr::TimedSegment>{};
        return Finalize(impl_->options, impl_->work_dir, impl_->live_model, std::move(mic_segments),
                        std::move(system_segments), mic_recorded, system_recorded, std::move(on_progress),
                        std::move(on_transcript_saved), &impl_->cancel);
    }
    return ProcessRecorded(impl_->work_dir, impl_->options, std::move(on_progress), std::move(on_transcript_saved),
                           &impl_->cancel);
}

Outcome Pipeline::ProcessRecorded(const std::filesystem::path &work_dir, const PipelineOptions &options,
                                  ProgressCallback on_progress, TranscriptSavedCallback on_transcript_saved,
                                  const std::atomic<bool> *cancel)
{
    Outcome outcome;
    outcome.work_dir = work_dir.wstring();

    const bool mic_present = options.capture != MeetingTranscript::CaptureSources::System &&
                             MeetingWav::SampleCount(MicWavPath(work_dir)) > 0;
    const bool system_present = options.capture != MeetingTranscript::CaptureSources::Mic &&
                                MeetingWav::SampleCount(SystemWavPath(work_dir)) > 0;
    if (!mic_present && !system_present)
    {
        outcome.error = L"工作目录里没有可用的录音";
        return outcome;
    }

    std::string error;
    std::shared_ptr<local_asr::LongFormModel> model = local_asr::LongFormModel::Load(ModelOptions(options), error);
    if (!model)
    {
        outcome.error = Utf8ToWide(error);
        return outcome;
    }

    if (on_progress)
        on_progress(Progress{Progress::Stage::Transcribing, 0});
    std::vector<local_asr::TimedSegment> mic_segments;
    std::vector<local_asr::TimedSegment> system_segments;
    if (mic_present)
        mic_segments = TranscribeFromDisk(model, MicWavPath(work_dir), cancel);
    if (system_present)
        system_segments = TranscribeFromDisk(model, SystemWavPath(work_dir), cancel);

    return Finalize(options, work_dir, model, std::move(mic_segments), std::move(system_segments), mic_present,
                    system_present, std::move(on_progress), std::move(on_transcript_saved), cancel);
}

} // namespace MeetingMinutes
