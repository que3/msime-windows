#pragma once

// 把采集回调送来的音频块对齐到一条时间轴上。WASAPI 回环在没有任何程序出声时不送数据，时间轴会出现
// 空洞；靠「到达时间」判断落后了多少，空洞超过阈值就在块前补零，让两路声音按同一起点对齐（阶段 B 的
// 录音器会用它）。只认「到达时间 + 样本数」，不碰设备，纯逻辑，可单测。
//
// 两路（麦克风、系统声音）各一个 Aligner，但共用同一个 start（录音真正开始的时刻）。

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>

namespace MeetingTimeline
{

inline constexpr double kSampleRate = 16000.0;
// 小于这个时长的落后当作抖动忽略（采集块本身有调度延迟，补零会引入错位的静音）。
inline constexpr double kMinGapSeconds = 0.12;

// 到这一块到达为止，时间轴「应该」已经有多少样本，减去「实际已写的 + 这块的样本数」，就是这块之前
// 需要补的零样本数。负数（到得早 / 重叠）夹到 0；不足 min_gap 秒的空洞也当 0（忽略抖动）。纯函数。
inline long long ComputeGapSamples(long long samples_written, double elapsed_seconds, long long chunk_count,
                                   double sample_rate, double min_gap_seconds)
{
    if (elapsed_seconds <= 0.0 || sample_rate <= 0.0)
        return 0;
    const long long expected_end = static_cast<long long>(std::llround(elapsed_seconds * sample_rate));
    const long long expected_start = expected_end - chunk_count;
    const long long gap = expected_start - samples_written;
    if (gap <= 0)
        return 0;
    if (static_cast<double>(gap) < min_gap_seconds * sample_rate)
        return 0;
    return gap;
}

class Aligner
{
  public:
    explicit Aligner(double sample_rate = kSampleRate, double min_gap_seconds = kMinGapSeconds)
        : sample_rate_(sample_rate), min_gap_seconds_(min_gap_seconds)
    {
    }

    // 录音开始时刻，两路相同。
    void SetStart(std::chrono::steady_clock::time_point start)
    {
        start_ = start;
        has_start_ = true;
    }

    // 收到一块（arrived 到达时间、count 样本数），返回这块之前应补的零样本数，并把「已写样本数」
    // 推进 gap + count。阶段 B 据返回值先写 gap 个零、再写这块音频。
    long long OnChunk(std::chrono::steady_clock::time_point arrived, long long count)
    {
        if (!has_start_)
        {
            start_ = arrived;
            has_start_ = true;
        }
        const double elapsed = std::chrono::duration<double>(arrived - start_).count();
        const long long gap = ComputeGapSamples(written_, elapsed, count, sample_rate_, min_gap_seconds_);
        written_ += gap + count;
        return gap;
    }

    long long written() const
    {
        return written_;
    }

  private:
    double sample_rate_;
    double min_gap_seconds_;
    std::chrono::steady_clock::time_point start_{};
    bool has_start_ = false;
    long long written_ = 0;
};

} // namespace MeetingTimeline
