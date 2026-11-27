// 会议纪要管线的真实模型端到端验证工具（SPEC3 §5.6）。不进默认测试集：手动运行，用调研目录里已下载
// 校验过的识别模型 / 说话人模型 / 运行库和多说话人测试音频，按产品磁盘布局摆到临时模型根，用
// Pipeline::ProcessRecorded 跑通「一路多人对话 + 另一路另一段语音」的两路 wav，产出原文、打印前 40 行、
// 记录耗时与峰值内存；AI 总结用一个记录请求的替身传输层（不连网络），验证请求体与分块。
//
// 用法：
//   test_meeting_e2e <model_root> <model_id> <system_wav> <mic_wav> <out_dir> [speaker_seg_onnx speaker_emb_onnx]
// 不传参数时打印用法并以 0 退出（CI 里不跑）。
//
// 不打开麦克风或回环设备；不连外网。

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "meeting/meeting_pipeline.h"
#include "meeting/meeting_wav.h"
#include "meeting/speaker_diarizer.h"
#include "voice-input/local_asr.h"

#include <set>

#include <Windows.h>
#include <psapi.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#pragma comment(lib, "psapi.lib")

namespace fs = std::filesystem;

namespace
{
// 解析标准 PCM WAV（16 位单声道）：扫 chunk 找 fmt 与 data，返回 16 kHz float。假定源文件已是 16 kHz 单声道。
std::vector<float> ReadWavPcm16(const fs::path &path, int &sample_rate, int &channels)
{
    std::vector<float> out;
    std::ifstream stream(path, std::ios::binary);
    if (!stream)
        return out;
    char riff[12];
    stream.read(riff, 12);
    if (std::string(riff, 4) != "RIFF" || std::string(riff + 8, 4) != "WAVE")
        return out;
    sample_rate = 16000;
    channels = 1;
    int bits = 16;
    while (stream)
    {
        char id[4];
        std::uint32_t size = 0;
        stream.read(id, 4);
        stream.read(reinterpret_cast<char *>(&size), 4);
        if (!stream)
            break;
        const std::string chunk(id, 4);
        if (chunk == "fmt ")
        {
            std::vector<char> fmt(size);
            stream.read(fmt.data(), size);
            channels = *reinterpret_cast<std::uint16_t *>(fmt.data() + 2);
            sample_rate = *reinterpret_cast<std::uint32_t *>(fmt.data() + 4);
            bits = *reinterpret_cast<std::uint16_t *>(fmt.data() + 14);
        }
        else if (chunk == "data")
        {
            std::vector<char> data(size);
            stream.read(data.data(), size);
            const std::size_t samples = size / (bits / 8);
            out.reserve(samples / channels);
            for (std::size_t i = 0; i + channels <= samples; i += channels)
            {
                const std::int16_t s = *reinterpret_cast<std::int16_t *>(data.data() + i * 2);
                out.push_back(static_cast<float>(s) / 32768.0f);
            }
            break;
        }
        else
        {
            stream.seekg(size + (size & 1), std::ios::cur); // chunk 按偶字节对齐
        }
    }
    return out;
}

std::string ToUtf8(const std::wstring &w)
{
    if (w.empty())
        return {};
    const int size =
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), size, nullptr, nullptr);
    return out;
}

void WriteStreamWav(const fs::path &path, const std::vector<float> &audio)
{
    MeetingWav::Writer writer;
    writer.Open(path);
    writer.WriteFloat(audio.data(), audio.size());
    writer.Close();
}
} // namespace

int main(int argc, char **argv)
{
    if (argc < 6)
    {
        std::puts("usage: meeting_e2e <model_root> <model_id> <system_wav> <mic_wav> <out_dir> "
                  "[speaker_seg_onnx speaker_emb_onnx]");
        return 0;
    }
    const fs::path model_root = argv[1];
    const std::string model_id = argv[2];
    const fs::path system_wav = argv[3];
    const fs::path mic_wav = argv[4];
    const fs::path out_dir = argv[5];
    const bool have_speaker = argc >= 8;

    int sr = 0, ch = 0;
    std::vector<float> system_audio = ReadWavPcm16(system_wav, sr, ch);
    std::printf("system wav: %zu samples, %d Hz, %d ch\n", system_audio.size(), sr, ch);
    std::vector<float> mic_audio = ReadWavPcm16(mic_wav, sr, ch);
    std::printf("mic wav: %zu samples\n", mic_audio.size());
    if (system_audio.empty() && mic_audio.empty())
    {
        std::puts("ERROR: both wavs empty");
        return 1;
    }

    const fs::path work_dir = out_dir / "work";
    fs::create_directories(work_dir);
    WriteStreamWav(MeetingMinutes::Pipeline::SystemWavPath(work_dir), system_audio);
    WriteStreamWav(MeetingMinutes::Pipeline::MicWavPath(work_dir), mic_audio);

    MeetingMinutes::PipelineOptions options;
    options.model_root = model_root;
    options.runtime_root = model_root;
    options.vad_file = model_root / "vad" / "silero_vad.onnx";
    options.model_id = model_id;
    options.model_title = model_id;
    options.language = "zh-cn";
    options.capture = MeetingTranscript::CaptureSources::Both;
    options.output_dir = out_dir;
    options.file_format = "txt";
    options.transcribe_while_recording = false; // 直接走 ProcessRecorded
    options.start_time = std::time(nullptr);
    if (have_speaker)
    {
        options.speaker_separation = true;
        options.speaker_segmentation = argv[6];
        options.speaker_embedding = argv[7];
        options.speaker_runtime_root = model_root;
        if (argc >= 9)
            options.speaker_threshold = static_cast<float>(std::atof(argv[8])); // 可选：调研阈值标定用
    }
    std::printf("speaker_threshold=%.2f\n", options.speaker_threshold);

    // AI 总结替身：记录每次请求的 system/user 长度，返回固定纪要（不连网络）。
    int summary_calls = 0;
    std::vector<std::size_t> request_user_chars;
    options.summary.enabled = true;
    options.summary.model = "stub-model";
    options.summary.transport = [&](const MeetingSummary::Request &request) {
        ++summary_calls;
        request_user_chars.push_back(request.user.size());
        MeetingSummary::Response response;
        response.ok = true;
        response.content = "（替身 AI 总结）本次会议讨论了若干议题。";
        return response;
    };

    if (have_speaker && options.speaker_threshold > 0.0f)
    {
        // 诊断（只在命令行显式给了阈值时做）：直接对系统声音一路跑说话人区分，打印清理前后的说话人数，
        // 和 Python 基线比对。不给阈值时管线按发言时长自动取阈值，说话人数看产出的原文。
        std::string derr;
        local_asr::DiarizationParams dp;
        dp.threshold = options.speaker_threshold;
        const std::vector<local_asr::DiarizationSegment> raw = local_asr::Diarize(
            model_root, options.speaker_segmentation, options.speaker_embedding, system_audio, dp, derr, {});
        std::set<int> raw_speakers;
        for (const auto &s : raw)
            raw_speakers.insert(s.speaker);
        std::vector<SpeakerDiarizer::Segment> segs;
        for (const auto &s : raw)
            segs.push_back(SpeakerDiarizer::Segment{s.start_s, s.end_s, s.speaker});
        const auto cleaned = SpeakerDiarizer::CleanupFragments(segs);
        std::printf("diag: raw_speakers=%zu raw_segments=%zu cleaned_speakers=%d (err=%s)\n", raw_speakers.size(),
                    raw.size(), SpeakerDiarizer::NumSpeakers(cleaned), derr.c_str());
        std::map<int, double> durations;
        double total = 0;
        for (const auto &s : raw)
        {
            durations[s.speaker] += s.end_s - s.start_s;
            total += s.end_s - s.start_s;
        }
        std::printf("diag: total_speech=%.1fs floor=%.1fs per-speaker:", total, std::max(6.0, total * 0.015));
        for (const auto &[spk, d] : durations)
            std::printf(" spk%d=%.1fs", spk, d);
        std::printf("\n");
    }

    std::printf("running pipeline (model=%s, speaker=%s)...\n", model_id.c_str(), have_speaker ? "yes" : "no");
    const auto t0 = std::chrono::steady_clock::now();
    int last_percent = -1;
    int last_stage = -1;
    const MeetingMinutes::Outcome outcome = MeetingMinutes::Pipeline::ProcessRecorded(
        work_dir, options,
        [&](const MeetingMinutes::Progress &p) {
            const int stage_index = static_cast<int>(p.stage);
            const int bucket = p.percent / 10; // 每 10% 报一次，避免刷屏
            if (stage_index == last_stage && bucket == last_percent)
                return;
            last_stage = stage_index;
            last_percent = bucket;
            const char *stage = p.stage == MeetingMinutes::Progress::Stage::Transcribing ? "转写"
                                : p.stage == MeetingMinutes::Progress::Stage::Diarizing  ? "区分说话人"
                                : p.stage == MeetingMinutes::Progress::Stage::Writing    ? "写原文"
                                                                                         : "AI 总结";
            std::printf("  [%s %d%%]\n", stage, p.percent);
        },
        {}, nullptr);
    const auto t1 = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(t1 - t0).count();

    PROCESS_MEMORY_COUNTERS pmc{};
    GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc));

    std::printf("\n==== RESULT ====\n");
    std::printf("ok=%d no_speech=%d\n", outcome.ok ? 1 : 0, outcome.no_speech ? 1 : 0);
    std::printf("elapsed=%.1f s\n", seconds);
    std::printf("peak_working_set=%.0f MB\n", pmc.PeakWorkingSetSize / 1e6);
    std::printf("summary_calls=%d (chunk sizes:", summary_calls);
    for (std::size_t n : request_user_chars)
        std::printf(" %zu", n);
    std::printf(")\n");
    if (!outcome.error.empty())
        std::printf("error=%s\n", ToUtf8(outcome.error).c_str());
    if (!outcome.summary_error.empty())
        std::printf("summary_error=%s\n", ToUtf8(outcome.summary_error).c_str());
    if (!outcome.transcript_path.empty())
    {
        const fs::path transcript = outcome.transcript_path;
        std::printf("transcript=%s\n", ToUtf8(outcome.transcript_path).c_str());
        std::printf("summary=%s\n\n", ToUtf8(outcome.summary_path).c_str());
        std::printf("---- transcript (first 40 lines) ----\n");
        std::ifstream in(transcript, std::ios::binary);
        std::string line;
        int count = 0;
        // 跳过 UTF-8 BOM。
        char bom[3];
        in.read(bom, 3);
        if (!(static_cast<unsigned char>(bom[0]) == 0xEF))
            in.seekg(0);
        while (count < 40 && std::getline(in, line))
        {
            std::printf("%s\n", line.c_str());
            ++count;
        }
    }
    return 0;
}
