#pragma once

// 会议纪要原文的生成：合并两路识别出的句子、去回声、按 SPEC3 §3.2 的规则给说话人贴标签、同一说话人
// 相邻句合成段、排版成原文文件内容（§3.1 第 8 条），以及输出文件名与重名处理。全部纯逻辑，可单测。

#include <ctime>
#include <filesystem>
#include <string>
#include <vector>

namespace MeetingTranscript
{

enum class Stream
{
    Mic,    // 麦克风（本机这边）
    System, // 系统声音（对方）
};

// 识别出的一句，时间相对各自那一路音频的起点（两路共用同一起点，见 meeting_timeline.h）。
struct Line
{
    Stream stream = Stream::Mic;
    double start_s = 0;
    double end_s = 0;
    std::string text;
    int cluster = -1; // 说话人区分给这一路算出的聚类号（-1 = 没做区分）
};

enum class CaptureSources
{
    Both,   // 麦克风 + 系统声音
    Mic,    // 仅麦克风
    System, // 仅系统声音
};

struct BuildOptions
{
    CaptureSources capture = CaptureSources::Both;
    // 这一路做了说话人区分（cluster 有效）。每场会议最多对一路做（§3.2）。
    bool diarized_mic = false;
    bool diarized_system = false;
};

// 一段（排版后的最小单位）。
struct Paragraph
{
    double start_s = 0;
    std::string speaker;
    std::string text;
};

struct Header
{
    std::string title;      // 第一行标题
    std::string time_range; // 起止时间与时长
    std::string model_line; // 识别模型与是否区分说话人
};

// 两段时间的重叠时长 / 两者中较短的那段时长（0~1）。任一时长为 0 返回 0。
double OverlapRatio(double a0, double a1, double b0, double b1);

// 归一化字符相似度（0~1）：去掉空白与标点、按 Unicode 码点算编辑距离，1 - 距离/较长长度。两边都空算 1。
double CharSimilarity(const std::string &a, const std::string &b);

// 回声去重（仅两路都录时）：麦克风的一句与系统声音的某句时间重叠过半、且文字相似度 ≥ 0.6 时，丢掉
// 麦克风这一句（外放时麦克风把对方的声音又录了一遍）。返回保留下来的句子（顺序不变）。
std::vector<Line> DropMicEchoes(const std::vector<Line> &lines, bool both_recorded, double overlap_min = 0.5,
                                double similarity_min = 0.6);

// 给每句定说话人显示名并合成段：
//   - 按开始时间排序；
//   - 按 §3.2 的命名规则（我 / 对方 / 对方 1… / 发言人 1…）给每句一个显示名；
//   - 同一说话人、间隔 < 2 秒的相邻句并成一段，时间取段首。
std::vector<Paragraph> BuildParagraphs(std::vector<Line> lines, const BuildOptions &options, double merge_gap_s = 2.0);

// 秒 → hh:mm:ss。
std::string FormatTimestamp(double seconds);

// 排版成文件内容：文件头三行、空一行，然后每段一行 `[hh:mm:ss] 说话人：文字`。markdown 为真时标题用
// `#`、每段前加 `- `。UTF-8（调用方负责加 BOM）。
std::string Render(const Header &header, const std::vector<Paragraph> &paragraphs, bool markdown);

// UTF-8 字节串 → 路径。std::filesystem::path(std::string) 在 Windows 上按系统本地编码（中文系统是 GBK）
// 解释窄字符串，UTF-8 的中文文件名会变成乱码，所以凡是把本模块的 UTF-8 字符串拼进路径都必须走这里。
std::filesystem::path PathFromUtf8(const std::string &utf8);

// 文件名主干（不含扩展名）：会议纪要_<yyyyMMdd_HHmm>_<kind>。kind 是「原文」或「总结」。UTF-8。
std::string FileStem(const std::tm &local_time, const std::string &kind);

// 在 dir 下给出一个不重名的完整路径：<dir>/<stem>.<ext>，已存在就接 _2、_3…（§3.1 第 8 条）。
std::filesystem::path UniquePath(const std::filesystem::path &dir, const std::string &stem, const std::string &ext);

} // namespace MeetingTranscript
