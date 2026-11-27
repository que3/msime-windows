#include "meeting/speaker_diarizer.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>

namespace SpeakerDiarizer
{
namespace
{
double Overlap(double a0, double a1, double b0, double b1)
{
    return std::max(0.0, std::min(a1, b1) - std::max(a0, b0));
}

double Gap(const Segment &a, const Segment &b)
{
    if (b.end_s < a.start_s)
        return a.start_s - b.end_s;
    if (b.start_s > a.end_s)
        return b.start_s - a.end_s;
    return 0.0; // 重叠
}
} // namespace

std::vector<Segment> CleanupFragments(std::vector<Segment> segments, double min_floor_s, double ratio_floor)
{
    if (segments.empty())
        return segments;
    std::stable_sort(segments.begin(), segments.end(),
                     [](const Segment &a, const Segment &b) { return a.start_s < b.start_s; });

    std::map<int, double> duration;
    double total = 0;
    for (const Segment &seg : segments)
    {
        const double d = std::max(0.0, seg.end_s - seg.start_s);
        duration[seg.speaker] += d;
        total += d;
    }
    const double floor = std::max(min_floor_s, total * ratio_floor);
    std::set<int> fragment;
    for (const auto &[speaker, d] : duration)
        if (d < floor)
            fragment.insert(speaker);

    const bool has_non_fragment = fragment.size() < duration.size();
    if (has_non_fragment)
    {
        for (std::size_t i = 0; i < segments.size(); ++i)
        {
            if (!fragment.count(segments[i].speaker))
                continue;
            double best_gap = 1e18;
            int best_speaker = segments[i].speaker;
            for (std::size_t j = 0; j < segments.size(); ++j)
            {
                if (j == i || fragment.count(segments[j].speaker))
                    continue;
                const double gap = Gap(segments[i], segments[j]);
                if (gap < best_gap)
                {
                    best_gap = gap;
                    best_speaker = segments[j].speaker;
                }
            }
            segments[i].speaker = best_speaker;
        }
    }

    // 按首次开口顺序重新从 0 编号。
    std::map<int, int> remap;
    int next = 0;
    for (const Segment &seg : segments)
        if (remap.find(seg.speaker) == remap.end())
            remap[seg.speaker] = next++;
    for (Segment &seg : segments)
        seg.speaker = remap[seg.speaker];
    return segments;
}

int NumSpeakers(const std::vector<Segment> &segments)
{
    std::set<int> speakers;
    for (const Segment &seg : segments)
        speakers.insert(seg.speaker);
    return static_cast<int>(speakers.size());
}

int DominantSpeaker(const std::vector<Segment> &segments, double s, double e)
{
    std::map<int, double> overlap;
    for (const Segment &seg : segments)
    {
        const double o = Overlap(s, e, seg.start_s, seg.end_s);
        if (o > 0)
            overlap[seg.speaker] += o;
    }
    int best = -1;
    double best_value = 0;
    for (const auto &[speaker, value] : overlap)
    {
        if (value > best_value)
        {
            best_value = value;
            best = speaker;
        }
    }
    return best;
}

double FindSpeakerSplit(const std::vector<Segment> &segments, double s, double e, double min_part_s)
{
    if (e - s < 2 * min_part_s)
        return -1;
    // 候选切分点：落在 (s, e) 内的段边界。
    std::vector<double> boundaries;
    for (const Segment &seg : segments)
    {
        if (Overlap(s, e, seg.start_s, seg.end_s) <= 0)
            continue;
        for (double t : {seg.start_s, seg.end_s})
            if (t > s + min_part_s && t < e - min_part_s)
                boundaries.push_back(t);
    }
    std::sort(boundaries.begin(), boundaries.end());
    boundaries.erase(std::unique(boundaries.begin(), boundaries.end()), boundaries.end());
    for (double t : boundaries)
    {
        const int a = DominantSpeaker(segments, s, t);
        const int b = DominantSpeaker(segments, t, e);
        if (a != -1 && b != -1 && a != b)
            return t;
    }
    return -1;
}

std::vector<LabeledSegment> LabelSentences(const std::vector<local_asr::TimedSegment> &sentences,
                                           const std::vector<Segment> &speakers,
                                           const std::function<std::string(double, double)> &redecode,
                                           double min_part_s)
{
    std::vector<LabeledSegment> out;
    out.reserve(sentences.size());
    for (const local_asr::TimedSegment &sentence : sentences)
    {
        const double split = FindSpeakerSplit(speakers, sentence.start_s, sentence.end_s, min_part_s);
        if (split > sentence.start_s && split < sentence.end_s)
        {
            const double parts[][2] = {{sentence.start_s, split}, {split, sentence.end_s}};
            for (const auto &part : parts)
            {
                LabeledSegment seg;
                seg.start_s = part[0];
                seg.end_s = part[1];
                seg.text = redecode ? redecode(part[0], part[1]) : sentence.text;
                seg.cluster = DominantSpeaker(speakers, part[0], part[1]);
                if (!seg.text.empty())
                    out.push_back(std::move(seg));
            }
        }
        else
        {
            LabeledSegment seg;
            seg.start_s = sentence.start_s;
            seg.end_s = sentence.end_s;
            seg.text = sentence.text;
            seg.cluster = DominantSpeaker(speakers, sentence.start_s, sentence.end_s);
            out.push_back(std::move(seg));
        }
    }

    // 与任何说话人段都不重叠（cluster == -1）的句子跟随时间上最近的已标注句子。
    for (std::size_t i = 0; i < out.size(); ++i)
    {
        if (out[i].cluster != -1)
            continue;
        double best_gap = 1e18;
        int best_cluster = -1;
        const double ci = (out[i].start_s + out[i].end_s) / 2;
        for (std::size_t j = 0; j < out.size(); ++j)
        {
            if (j == i || out[j].cluster < 0)
                continue;
            const double cj = (out[j].start_s + out[j].end_s) / 2;
            const double gap = std::abs(cj - ci);
            if (gap < best_gap)
            {
                best_gap = gap;
                best_cluster = out[j].cluster;
            }
        }
        out[i].cluster = best_cluster < 0 ? 0 : best_cluster;
    }
    return out;
}

Analysis Analyze(const std::filesystem::path &runtime_root, const std::filesystem::path &segmentation_model,
                 const std::filesystem::path &embedding_model, const std::vector<float> &samples, float threshold,
                 std::string &error, const std::function<bool(int, int)> &progress)
{
    Analysis analysis;
    local_asr::DiarizationParams params;
    params.threshold = threshold;
    const std::vector<local_asr::DiarizationSegment> raw =
        local_asr::Diarize(runtime_root, segmentation_model, embedding_model, samples, params, error, progress);
    if (!error.empty())
    {
        analysis.error = error;
        return analysis;
    }
    std::vector<Segment> segments;
    segments.reserve(raw.size());
    for (const local_asr::DiarizationSegment &r : raw)
        segments.push_back(Segment{r.start_s, r.end_s, r.speaker});
    analysis.speakers = CleanupFragments(std::move(segments));
    analysis.num_speakers = NumSpeakers(analysis.speakers);
    analysis.ok = true;
    return analysis;
}

} // namespace SpeakerDiarizer
