// 时间轴对齐（meeting/meeting_timeline）：空洞补零判定。
#include "meeting/meeting_timeline.h"
#include "tests/includes/test_framework.h"

using namespace MeetingTimeline;
using Clock = std::chrono::steady_clock;

TEST_CASE(timeline_no_gap_when_on_time)
{
    // 写了 16000 样本（1 秒），1 秒时来一块 1600 样本 → 预期结束 = 1.1s*16000，起点 = 结束-1600 ≈ 已写，无空洞。
    REQUIRE_EQ(ComputeGapSamples(16000, 1.1, 1600, 16000.0, 0.12), 0);
}

TEST_CASE(timeline_fills_large_gap)
{
    // 已写 16000（1 秒），但 5 秒才来下一块（回环静音不送数据）→ 补约 4 秒的零。
    const long long gap = ComputeGapSamples(16000, 5.0, 1600, 16000.0, 0.12);
    REQUIRE(gap > 16000 * 3); // 大致 4 秒
}

TEST_CASE(timeline_ignores_small_jitter)
{
    // 落后不足 120 ms 当抖动忽略。
    REQUIRE_EQ(ComputeGapSamples(16000, 1.05, 1600, 16000.0, 0.12), 0);
}

TEST_CASE(timeline_never_negative)
{
    // 到得早 / 重叠 → 不补零。
    REQUIRE_EQ(ComputeGapSamples(32000, 1.0, 1600, 16000.0, 0.12), 0);
}

TEST_CASE(timeline_aligner_tracks_written)
{
    Aligner aligner;
    const auto start = Clock::now();
    aligner.SetStart(start);
    // 第一块：到达即开始，几乎无空洞。
    const long long g1 = aligner.OnChunk(start + std::chrono::milliseconds(10), 1600);
    REQUIRE_EQ(g1, 0);
    REQUIRE_EQ(aligner.written(), 1600);
    // 5 秒后来第二块：补一大段零。
    const long long g2 = aligner.OnChunk(start + std::chrono::milliseconds(5000), 1600);
    REQUIRE(g2 > 0);
    REQUIRE_EQ(aligner.written(), 1600 + g2 + 1600);
}
