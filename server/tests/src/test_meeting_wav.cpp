// 增量 WAV（meeting/meeting_wav）：写读往返、长度回填、分块读、被杀后按文件大小恢复。
#include "meeting/meeting_wav.h"
#include "tests/includes/test_framework.h"

#include <cmath>
#include <filesystem>
#include <random>

using namespace MeetingWav;
namespace fs = std::filesystem;

namespace
{
fs::path TempDir()
{
    static std::mt19937_64 rng{std::random_device{}()};
    const fs::path dir = fs::temp_directory_path() / ("mm_wav_" + std::to_string(rng()));
    fs::create_directories(dir);
    return dir;
}
} // namespace

TEST_CASE(wav_roundtrip)
{
    const fs::path dir = TempDir();
    const fs::path path = dir / "a.wav";
    std::vector<float> samples;
    for (int i = 0; i < 48000; ++i) // 3 秒
        samples.push_back(0.5f * std::sin(i * 0.01f));
    {
        Writer writer;
        REQUIRE(writer.Open(path));
        writer.WriteFloat(samples.data(), samples.size());
        writer.Close();
    }
    REQUIRE_EQ(SampleCount(path), static_cast<std::uint64_t>(samples.size()));
    const std::vector<float> read = ReadAll(path);
    REQUIRE_EQ(read.size(), samples.size());
    double max_error = 0;
    for (std::size_t i = 0; i < samples.size(); ++i)
        max_error = std::max(max_error, static_cast<double>(std::fabs(read[i] - samples[i])));
    REQUIRE(max_error < 1.0 / 32000.0); // 16 位量化误差
    fs::remove_all(dir);
}

TEST_CASE(wav_read_range)
{
    const fs::path dir = TempDir();
    const fs::path path = dir / "b.wav";
    std::vector<float> samples(16000);
    for (int i = 0; i < 16000; ++i)
        samples[i] = static_cast<float>(i % 100) / 100.0f;
    {
        Writer writer;
        writer.Open(path);
        writer.WriteFloat(samples.data(), samples.size());
        writer.Close();
    }
    const std::vector<float> mid = ReadRange(path, 8000, 100);
    REQUIRE_EQ(mid.size(), 100u);
    REQUIRE(std::fabs(mid[0] - samples[8000]) < 1.0 / 32000.0);
    // 越界截断。
    REQUIRE(ReadRange(path, 15990, 100).size() == 10u);
    REQUIRE(ReadRange(path, 20000, 100).empty());
    fs::remove_all(dir);
}

TEST_CASE(wav_silence_and_recover_without_close)
{
    const fs::path dir = TempDir();
    const fs::path path = dir / "c.wav";
    {
        Writer writer;
        writer.Open(path);
        writer.WriteSilence(16000); // 1 秒静音
        std::vector<float> tone(16000, 0.3f);
        writer.WriteFloat(tone.data(), tone.size());
        writer.Flush();
        // 故意不 Close（模拟进程被杀）：读取端按文件实际大小恢复。
    }
    // 析构会 Close，但 SampleCount 不依赖头里的长度字段，按文件大小算。
    REQUIRE_EQ(SampleCount(path), 32000u);
    const std::vector<float> all = ReadAll(path);
    REQUIRE_EQ(all.size(), 32000u);
    REQUIRE(std::fabs(all[0]) < 1e-4);            // 前半静音
    REQUIRE(std::fabs(all[16000] - 0.3f) < 1e-3); // 后半有声
    fs::remove_all(dir);
}
