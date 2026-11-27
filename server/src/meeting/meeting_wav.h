#pragma once

// 会议纪要录音用的最小 WAV 工具：单声道 16 kHz 16 位 PCM。
//   - 增量写：边录边追加样本，RIFF/data 两个长度字段定期回填，进程被杀也能从已写的字节里读出内容
//     （读取端以文件实际大小为准，不信任可能过期的长度字段）。
//   - 分块读：把文件读成 float（整段或指定区间），供识别、说话人区分、回声去重用。
// engine/voice 的 wav_writer.h 在 Server 不链接的库里，不为它改链接关系，这里自带一个小工具。
// 纯文件 I/O，不碰设备，可单测。

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

namespace MeetingWav
{

inline constexpr int kSampleRate = 16000;
inline constexpr int kChannels = 1;
inline constexpr int kBitsPerSample = 16;
inline constexpr std::size_t kHeaderSize = 44;

inline std::int16_t FloatToPcm16(float sample)
{
    const float clamped = std::min(1.0f, std::max(-1.0f, sample));
    const float scaled = clamped * 32767.0f;
    return static_cast<std::int16_t>(scaled >= 0 ? scaled + 0.5f : scaled - 0.5f);
}

inline float Pcm16ToFloat(std::int16_t sample)
{
    return static_cast<float>(sample) / 32768.0f;
}

// 构造 44 字节 RIFF/WAVE 头。data_bytes 是 data 区的字节数（增量写时先填 0，收尾回填）。
inline void FillHeader(unsigned char header[kHeaderSize], std::uint32_t data_bytes)
{
    const std::uint32_t byte_rate = static_cast<std::uint32_t>(kSampleRate) * kChannels * (kBitsPerSample / 8);
    const std::uint16_t block_align = static_cast<std::uint16_t>(kChannels * (kBitsPerSample / 8));
    const std::uint32_t riff_size = 36 + data_bytes;
    const auto put32 = [&](std::size_t at, std::uint32_t v) {
        header[at] = static_cast<unsigned char>(v & 0xff);
        header[at + 1] = static_cast<unsigned char>((v >> 8) & 0xff);
        header[at + 2] = static_cast<unsigned char>((v >> 16) & 0xff);
        header[at + 3] = static_cast<unsigned char>((v >> 24) & 0xff);
    };
    const auto put16 = [&](std::size_t at, std::uint16_t v) {
        header[at] = static_cast<unsigned char>(v & 0xff);
        header[at + 1] = static_cast<unsigned char>((v >> 8) & 0xff);
    };
    std::memcpy(header, "RIFF", 4);
    put32(4, riff_size);
    std::memcpy(header + 8, "WAVE", 4);
    std::memcpy(header + 12, "fmt ", 4);
    put32(16, 16); // fmt chunk size
    put16(20, 1);  // PCM
    put16(22, static_cast<std::uint16_t>(kChannels));
    put32(24, static_cast<std::uint32_t>(kSampleRate));
    put32(28, byte_rate);
    put16(32, block_align);
    put16(34, static_cast<std::uint16_t>(kBitsPerSample));
    std::memcpy(header + 36, "data", 4);
    put32(40, data_bytes);
}

// 增量写。Open 写一份长度为 0 的头，WriteFloat 追加样本，每累计约 1 秒回填一次长度，Close 最终回填。
class Writer
{
  public:
    bool Open(const std::filesystem::path &path)
    {
        stream_.open(path, std::ios::binary | std::ios::out | std::ios::trunc);
        if (!stream_)
            return false;
        unsigned char header[kHeaderSize];
        FillHeader(header, 0);
        stream_.write(reinterpret_cast<const char *>(header), kHeaderSize);
        samples_ = 0;
        patched_samples_ = 0;
        return static_cast<bool>(stream_);
    }

    void WriteFloat(const float *samples, std::size_t count)
    {
        if (!stream_ || !samples)
            return;
        for (std::size_t i = 0; i < count; ++i)
        {
            const std::int16_t pcm = FloatToPcm16(samples[i]);
            unsigned char bytes[2] = {static_cast<unsigned char>(pcm & 0xff),
                                      static_cast<unsigned char>((pcm >> 8) & 0xff)};
            stream_.write(reinterpret_cast<const char *>(bytes), 2);
        }
        samples_ += count;
        if (samples_ - patched_samples_ >= static_cast<std::uint64_t>(kSampleRate))
            PatchHeader();
    }

    void WriteSilence(std::size_t count)
    {
        if (!stream_)
            return;
        static const std::vector<char> zeros(4096, 0);
        std::size_t remaining = count * 2; // bytes
        while (remaining > 0)
        {
            const std::size_t chunk = std::min(remaining, zeros.size());
            stream_.write(zeros.data(), static_cast<std::streamsize>(chunk));
            remaining -= chunk;
        }
        samples_ += count;
        if (samples_ - patched_samples_ >= static_cast<std::uint64_t>(kSampleRate))
            PatchHeader();
    }

    std::uint64_t samples() const
    {
        return samples_;
    }

    void Flush()
    {
        if (stream_)
        {
            PatchHeader();
            stream_.flush();
        }
    }

    void Close()
    {
        if (stream_)
        {
            PatchHeader();
            stream_.close();
        }
    }

    ~Writer()
    {
        Close();
    }

  private:
    void PatchHeader()
    {
        if (!stream_)
            return;
        const std::uint32_t data_bytes =
            static_cast<std::uint32_t>(std::min<std::uint64_t>(samples_ * 2, 0xffffffffu - 36));
        unsigned char header[kHeaderSize];
        FillHeader(header, data_bytes);
        const std::streampos end = stream_.tellp();
        stream_.seekp(0);
        stream_.write(reinterpret_cast<const char *>(header), kHeaderSize);
        stream_.seekp(end);
        patched_samples_ = samples_;
    }

    std::ofstream stream_;
    std::uint64_t samples_ = 0;
    std::uint64_t patched_samples_ = 0;
};

// 读取端：不信任长度字段，直接按文件实际大小算样本数（被杀的录音头可能没回填）。假定 44 字节标准头后
// 全是 data（我们自己写的文件就是这样）。返回总样本数（int16 个数）。
inline std::uint64_t SampleCount(const std::filesystem::path &path)
{
    std::error_code error;
    const std::uintmax_t size = std::filesystem::file_size(path, error);
    if (error || size <= kHeaderSize)
        return 0;
    return static_cast<std::uint64_t>(size - kHeaderSize) / 2;
}

// 读指定区间 [start, start+count) 的样本为 float。越界部分截断。
inline std::vector<float> ReadRange(const std::filesystem::path &path, std::uint64_t start, std::uint64_t count)
{
    std::vector<float> out;
    std::ifstream stream(path, std::ios::binary);
    if (!stream)
        return out;
    const std::uint64_t total = SampleCount(path);
    if (start >= total)
        return out;
    const std::uint64_t available = std::min(count, total - start);
    stream.seekg(static_cast<std::streamoff>(kHeaderSize + start * 2));
    out.reserve(static_cast<std::size_t>(available));
    std::vector<unsigned char> buffer(static_cast<std::size_t>(std::min<std::uint64_t>(available, 1u << 16) * 2));
    std::uint64_t read = 0;
    while (read < available)
    {
        const std::uint64_t want = std::min<std::uint64_t>(available - read, buffer.size() / 2);
        stream.read(reinterpret_cast<char *>(buffer.data()), static_cast<std::streamsize>(want * 2));
        const std::streamsize got = stream.gcount();
        const std::uint64_t got_samples = static_cast<std::uint64_t>(got) / 2;
        for (std::uint64_t i = 0; i < got_samples; ++i)
        {
            const std::int16_t pcm =
                static_cast<std::int16_t>(buffer[i * 2] | (static_cast<std::uint16_t>(buffer[i * 2 + 1]) << 8));
            out.push_back(Pcm16ToFloat(pcm));
        }
        read += got_samples;
        if (got_samples == 0)
            break;
    }
    return out;
}

// 读整段。
inline std::vector<float> ReadAll(const std::filesystem::path &path)
{
    return ReadRange(path, 0, SampleCount(path));
}

} // namespace MeetingWav
