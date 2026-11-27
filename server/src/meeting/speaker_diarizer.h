#pragma once

// 会议纪要的说话人区分（SPEC3 §3.3 / §3.6）：对一路音频跑 sherpa 的离线说话人区分（分段 + 声纹 +
// 聚类，运行库绑定在 local_asr.cpp），再做碎片清理，然后把识别出的每一句按时间重叠打上说话人标签；
// 一句明显跨了两个说话人时在边界切开、对两半重新解码。
//
// 碎片清理、重叠判定、跨说话人切分都是纯逻辑，可单测；真正调用运行库的 Analyze 由管线用。

#include "voice-input/local_asr.h"

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace SpeakerDiarizer
{

// 说话人分段（聚类号；清理后会重新编号）。
struct Segment
{
    double start_s = 0;
    double end_s = 0;
    int speaker = 0;
};

// 识别出的一句打上说话人标签后的结果。
struct LabeledSegment
{
    double start_s = 0;
    double end_s = 0;
    std::string text;
    int cluster = -1; // 说话人编号（从 0 开始，按首次开口顺序）；-1 = 没有重叠且也找不到邻句
};

// ---- 纯逻辑 ----

// 碎片清理：总发言时长 < max(min_floor_s, 全路发言总时长 * ratio_floor) 的说话人视为碎片（聚类偶尔会把
// 重叠说话、笑声之类的零星几段单独分成一个「人」），把它的每一段改判给时间上最近的、非碎片说话人的段；
// 清理后按首次开口顺序重新从 0 编号。下限定得很低：整场会议只说了一两秒的人并给邻座无伤大雅，但真正开过口
// 的人不能被并掉（实测一分钟的 4 人对话里，每人只有 6–11 秒）。
std::vector<Segment> CleanupFragments(std::vector<Segment> segments, double min_floor_s = 2.0,
                                      double ratio_floor = 0.01);

// 结果里不同说话人的个数。
int NumSpeakers(const std::vector<Segment> &segments);

// [s, e) 里重叠时长最多的说话人；没有任何重叠返回 -1。
int DominantSpeaker(const std::vector<Segment> &segments, double s, double e);

// 一句 [s, e) 是否明显跨了两个说话人（前后两段各 ≥ min_part_s）。是则返回切分时刻，否则返回 -1。
double FindSpeakerSplit(const std::vector<Segment> &segments, double s, double e, double min_part_s = 1.5);

// 给每句打说话人标签：重叠最多的说话人；跨两个说话人的在边界切开并用 redecode 重新解码两半；与任何
// 说话人段都不重叠的句子跟随时间上最近的句子。redecode(start_s, end_s) 返回那一小段重新识别的文字。
std::vector<LabeledSegment> LabelSentences(const std::vector<local_asr::TimedSegment> &sentences,
                                           const std::vector<Segment> &speakers,
                                           const std::function<std::string(double start_s, double end_s)> &redecode,
                                           double min_part_s = 1.5);

// ---- 调用运行库 ----

struct Analysis
{
    bool ok = false;
    std::vector<Segment> speakers; // 已清理、已重新编号
    int num_speakers = 0;
    std::string error;
};

// 对一路音频做说话人区分并清理碎片。参数（分段 / 声纹模型路径、阈值）由管线按 local_asr_catalog.h 的
// 钉死值填。progress(processed, total) 返回 false 表示希望中止（能否真正中止取决于运行库）。
Analysis Analyze(const std::filesystem::path &runtime_root, const std::filesystem::path &segmentation_model,
                 const std::filesystem::path &embedding_model, const std::vector<float> &samples, float threshold,
                 std::string &error, const std::function<bool(int, int)> &progress = {});

} // namespace SpeakerDiarizer
