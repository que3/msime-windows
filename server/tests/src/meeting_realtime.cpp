// 会议纪要「边录边识别」实时链路的手动验证工具（SPEC3 §5.6、§7.4）。不进默认测试集。
//
// 和 meeting_e2e 的区别：meeting_e2e 走 Pipeline::ProcessRecorded（从磁盘 wav 整理），本工具走采集回调相同的
// 代码路径——把 wav 按块经 Pipeline::PushMic / PushSystem 喂进去（到达时间按音频位置加速模拟，让时间轴对齐与
// 补静音逻辑生效），录完再 Finish()。用来验证 A3 只编译过、没端到端跑过的实时链路（section 7.4）。
//
// 用法：
//   test_meeting_realtime <model_root> <model_id> <system_wav> <mic_wav> <out_dir> [speaker_seg_onnx speaker_emb_onnx]
// 不传参数时打印用法并以 0 退出（CI 里不跑）。不打开麦克风或回环设备；不连外网（AI 总结用替身）。

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "meeting/meeting_pipeline.h"

#include <Windows.h>
#include <psapi.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "psapi.lib")

namespace fs = std::filesystem;

namespace
{
std::vector<float> ReadWavPcm16(const fs::path &path)
{
    std::vector<float> out;
    std::ifstream stream(path, std::ios::binary);
    if (!stream)
        return out;
    char riff[12];
    stream.read(riff, 12);
    if (std::string(riff, 4) != "RIFF" || std::string(riff + 8, 4) != "WAVE")
        return out;
    int channels = 1, bits = 16;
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
            bits = *reinterpret_cast<std::uint16_t *>(fmt.data() + 14);
        }
        else if (chunk == "data")
        {
            std::vector<char> data(size);
            stream.read(data.data(), size);
            const std::size_t samples = size / (bits / 8);
            for (std::size_t i = 0; i + channels <= samples; i += channels)
            {
                const std::int16_t s = *reinterpret_cast<std::int16_t *>(data.data() + i * 2);
                out.push_back(static_cast<float>(s) / 32768.0f);
            }
            break;
        }
        else
        {
            stream.seekg(size + (size & 1), std::ios::cur);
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

// 按块把一路音频喂给管线，到达时间按音频位置模拟（相对 base），不真的 sleep。
void FeedStream(const std::vector<float> &audio, bool mic, MeetingMinutes::Pipeline &pipeline,
                std::chrono::steady_clock::time_point base)
{
    constexpr std::size_t kChunk = 1600; // 100 ms @ 16 kHz
    for (std::size_t offset = 0; offset < audio.size(); offset += kChunk)
    {
        const std::size_t count = (std::min)(kChunk, audio.size() - offset);
        const auto arrived = base + std::chrono::milliseconds(static_cast<long long>(offset) / 16);
        if (mic)
            pipeline.PushMic(audio.data() + offset, count, arrived);
        else
            pipeline.PushSystem(audio.data() + offset, count, arrived);
    }
}
} // namespace

int main(int argc, char **argv)
{
    if (argc < 6)
    {
        std::puts("usage: test_meeting_realtime <model_root> <model_id> <system_wav> <mic_wav> <out_dir> "
                  "[speaker_seg_onnx speaker_emb_onnx]");
        return 0;
    }
    const fs::path model_root = argv[1];
    const std::string model_id = argv[2];
    const std::vector<float> system_audio = ReadWavPcm16(argv[3]);
    const std::vector<float> mic_audio = ReadWavPcm16(argv[4]);
    const fs::path out_dir = argv[5];
    const bool have_speaker = argc >= 8;
    std::printf("system wav: %zu samples, mic wav: %zu samples\n", system_audio.size(), mic_audio.size());

    const fs::path work_dir = out_dir / "work_realtime";
    std::error_code ec;
    fs::remove_all(work_dir, ec);
    fs::create_directories(work_dir);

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
    options.transcribe_while_recording = true; // 实时链路
    options.start_time = std::time(nullptr);
    if (have_speaker)
    {
        options.speaker_separation = true;
        options.speaker_segmentation = argv[6];
        options.speaker_embedding = argv[7];
        options.speaker_runtime_root = model_root;
    }

    int summary_calls = 0;
    options.summary.enabled = true;
    options.summary.model = "stub-model";
    options.summary.transport = [&](const MeetingSummary::Request &request) {
        ++summary_calls;
        std::printf("summary request: user chars=%zu\n", request.user.size());
        MeetingSummary::Response response;
        response.ok = true;
        response.content = "（替身 AI 总结）本次会议讨论了若干议题。";
        return response;
    };

    std::printf("feeding via PushMic/PushSystem (transcribe_while_recording=true)...\n");
    const auto t0 = std::chrono::steady_clock::now();
    MeetingMinutes::Pipeline pipeline(work_dir, options);
    const auto base = std::chrono::steady_clock::now();
    // 两路独立线程喂，模拟两路采集回调并发（用各自的到达时间对齐）。
    std::thread sys_thread([&] { FeedStream(system_audio, false, pipeline, base); });
    FeedStream(mic_audio, true, pipeline, base);
    sys_thread.join();

    std::printf("finishing...\n");
    int last_bucket = -1;
    const MeetingMinutes::Outcome outcome = pipeline.Finish(
        [&](const MeetingMinutes::Progress &p) {
            const int bucket = static_cast<int>(p.stage) * 100 + p.percent / 10;
            if (bucket == last_bucket)
                return;
            last_bucket = bucket;
            const char *stage = p.stage == MeetingMinutes::Progress::Stage::Transcribing ? "转写"
                                : p.stage == MeetingMinutes::Progress::Stage::Diarizing  ? "区分说话人"
                                : p.stage == MeetingMinutes::Progress::Stage::Writing    ? "写原文"
                                                                                         : "AI 总结";
            std::printf("  [%s %d%%]\n", stage, p.percent);
        },
        [](const std::wstring &path) { std::printf("transcript saved: %s\n", ToUtf8(path).c_str()); });
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

    PROCESS_MEMORY_COUNTERS pmc{};
    GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc));

    std::printf("\n==== RESULT ====\n");
    std::printf("ok=%d no_speech=%d elapsed=%.1f s peak_working_set=%.0f MB summary_calls=%d\n", outcome.ok ? 1 : 0,
                outcome.no_speech ? 1 : 0, seconds, pmc.PeakWorkingSetSize / 1e6, summary_calls);
    if (!outcome.error.empty())
        std::printf("error=%s\n", ToUtf8(outcome.error).c_str());
    if (!outcome.summary_error.empty())
        std::printf("summary_error=%s\n", ToUtf8(outcome.summary_error).c_str());
    if (!outcome.transcript_path.empty())
    {
        std::printf("transcript=%s\nsummary=%s\n\n", ToUtf8(outcome.transcript_path).c_str(),
                    ToUtf8(outcome.summary_path).c_str());
        std::printf("---- transcript (first 40 lines) ----\n");
        std::ifstream in(fs::path(outcome.transcript_path), std::ios::binary);
        char bom[3];
        in.read(bom, 3);
        if (static_cast<unsigned char>(bom[0]) != 0xEF)
            in.seekg(0);
        std::string line;
        int count = 0;
        while (count < 40 && std::getline(in, line))
        {
            std::printf("%s\n", line.c_str());
            ++count;
        }
    }
    return 0;
}
