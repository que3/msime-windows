// 说话人区分（meeting/speaker_diarizer）的纯逻辑测试：碎片清理、重叠判定、跨说话人切分、句子打标签。
// 不载入运行库（Analyze 的真机部分靠环境变量另测）。
#include "meeting/speaker_diarizer.h"
#include "tests/includes/test_framework.h"

#include <string>
#include <vector>

using namespace SpeakerDiarizer;

namespace
{
Segment S(double s, double e, int spk)
{
    return Segment{s, e, spk};
}
local_asr::TimedSegment T(double s, double e, const std::string &text)
{
    return local_asr::TimedSegment{s, e, text};
}
} // namespace

TEST_CASE(diarizer_cleanup_removes_fragment)
{
    // 说话人 7 只有 1.5 秒，小于 max(2 秒, 1% * 总时长)；它的段改判给时间上最近的非碎片说话人，再重新编号。
    std::vector<Segment> segments = {
        S(0, 30, 2),    // 大说话人 A
        S(30, 31.5, 7), // 碎片（夹在 A 和 B 的边界上）
        S(31.5, 70, 5), // 大说话人 B
        S(70, 100, 2),
    };
    const std::vector<Segment> cleaned = CleanupFragments(segments);
    // 只剩两个说话人，重新从 0 编号。
    REQUIRE_EQ(NumSpeakers(cleaned), 2);
    for (const Segment &seg : cleaned)
        REQUIRE(seg.speaker == 0 || seg.speaker == 1);
    // 首次开口的是说话人 2（原）→ 新 0。
    REQUIRE_EQ(cleaned.front().speaker, 0);
}

TEST_CASE(diarizer_cleanup_renumbers_by_first_appearance)
{
    std::vector<Segment> segments = {
        S(0, 20, 9),
        S(20, 40, 3),
        S(40, 60, 9),
    };
    const std::vector<Segment> cleaned = CleanupFragments(segments);
    REQUIRE_EQ(cleaned[0].speaker, 0); // 9 先开口 → 0
    REQUIRE_EQ(cleaned[1].speaker, 1); // 3 次之 → 1
    REQUIRE_EQ(cleaned[2].speaker, 0);
}

TEST_CASE(diarizer_dominant_speaker)
{
    std::vector<Segment> speakers = {S(0, 5, 0), S(5, 10, 1)};
    REQUIRE_EQ(DominantSpeaker(speakers, 0, 4), 0);
    REQUIRE_EQ(DominantSpeaker(speakers, 6, 10), 1);
    REQUIRE_EQ(DominantSpeaker(speakers, 0, 7), 0);    // 重叠 0 的多（5 vs 2）
    REQUIRE_EQ(DominantSpeaker(speakers, 20, 30), -1); // 无重叠
}

TEST_CASE(diarizer_find_split)
{
    std::vector<Segment> speakers = {S(0, 5, 0), S(5, 10, 1)};
    // 句子 [0,10] 跨两个说话人，各 5 秒 ≥ 1.5 → 在 5 附近切开。
    const double split = FindSpeakerSplit(speakers, 0, 10, 1.5);
    REQUIRE(split > 0 && split < 10);
    // 句子太短（< 2*1.5）不切。
    REQUIRE(FindSpeakerSplit(speakers, 4, 6, 1.5) < 0);
    // 单说话人不切。
    std::vector<Segment> one = {S(0, 10, 0)};
    REQUIRE(FindSpeakerSplit(one, 0, 10, 1.5) < 0);
}

TEST_CASE(diarizer_label_sentences_with_split)
{
    std::vector<Segment> speakers = {S(0, 5, 0), S(5, 10, 1)};
    std::vector<local_asr::TimedSegment> sentences = {T(0, 10, "整句跨两人")};
    int redecode_calls = 0;
    const auto redecode = [&](double s, double e) {
        ++redecode_calls;
        return s < 5 ? std::string("前半") : std::string("后半");
    };
    const std::vector<LabeledSegment> labeled = LabelSentences(sentences, speakers, redecode);
    REQUIRE_EQ(labeled.size(), 2u); // 切成两半
    REQUIRE_EQ(redecode_calls, 2);
    REQUIRE_EQ(labeled[0].cluster, 0);
    REQUIRE_EQ(labeled[1].cluster, 1);
    REQUIRE_EQ(labeled[0].text, std::string("前半"));
}

TEST_CASE(diarizer_label_no_overlap_follows_nearest)
{
    std::vector<Segment> speakers = {S(0, 5, 0)};
    std::vector<local_asr::TimedSegment> sentences = {
        T(0, 4, "有重叠"), T(100, 101, "远处没重叠"), // 与任何说话人段都不重叠
    };
    const std::vector<LabeledSegment> labeled = LabelSentences(sentences, speakers, {});
    REQUIRE_EQ(labeled.size(), 2u);
    REQUIRE_EQ(labeled[0].cluster, 0);
    REQUIRE_EQ(labeled[1].cluster, 0); // 跟随最近的已标注句
}
