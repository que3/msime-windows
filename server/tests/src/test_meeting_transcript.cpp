// 会议纪要原文生成（meeting/meeting_transcript）的纯逻辑测试：重叠、相似度、回声去重、说话人命名与
// 分段、排版、文件名。
#include "meeting/meeting_transcript.h"
#include "tests/includes/test_framework.h"

#include <cmath>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <system_error>

using namespace MeetingTranscript;

namespace
{
bool Near(double a, double b)
{
    return std::fabs(a - b) < 1e-6;
}

Line L(Stream stream, double s, double e, const std::string &text, int cluster = -1)
{
    return Line{stream, s, e, text, cluster};
}
} // namespace

TEST_CASE(meeting_transcript_overlap_ratio)
{
    REQUIRE(Near(OverlapRatio(0, 10, 5, 15), 0.5)); // 重叠 5，较短 10
    REQUIRE(Near(OverlapRatio(2, 4, 0, 10), 1.0));  // 短段 [2,4] 完全落在 [0,10] 里
    REQUIRE(Near(OverlapRatio(0, 5, 6, 10), 0.0));  // 不重叠
    REQUIRE(Near(OverlapRatio(0, 0, 0, 5), 0.0));   // 零长度
}

TEST_CASE(meeting_transcript_char_similarity)
{
    REQUIRE(Near(CharSimilarity("你好世界", "你好世界"), 1.0));
    REQUIRE(CharSimilarity("今天天气不错", "今天天气不错啊") > 0.6);
    REQUIRE(CharSimilarity("完全不同的句子", "another sentence") < 0.3);
    REQUIRE(Near(CharSimilarity("，。！", "？；"), 1.0)); // 全是标点，归一化后都空
    // 大小写与空白不影响。
    REQUIRE(Near(CharSimilarity("Hello World", "helloworld"), 1.0));
}

TEST_CASE(meeting_transcript_echo_dedup)
{
    std::vector<Line> lines = {
        L(Stream::System, 1.0, 3.0, "对方说这个方案可以"),
        L(Stream::Mic, 1.1, 3.1, "对方说这个方案可以"), // 外放回声：和系统声音重叠且高度相似
        L(Stream::Mic, 5.0, 6.0, "我这边补充一句"),     // 我自己说的，不该被删
    };
    const std::vector<Line> kept = DropMicEchoes(lines, true);
    REQUIRE_EQ(kept.size(), 2u);
    REQUIRE_EQ(kept[0].stream, Stream::System);
    REQUIRE_EQ(kept[1].text, std::string("我这边补充一句"));
    // 只录一路时不去重。
    REQUIRE_EQ(DropMicEchoes(lines, false).size(), 3u);
}

TEST_CASE(meeting_transcript_speaker_names_both)
{
    // both 模式：麦克风整路「我」，系统声音区分出两人 → 对方 1 / 对方 2（按首次开口顺序）。
    std::vector<Line> lines = {
        L(Stream::Mic, 0.0, 1.0, "大家好", -1),
        L(Stream::System, 2.0, 3.0, "你好", 0),
        L(Stream::System, 4.0, 5.0, "我也在", 1),
        L(Stream::System, 10.0, 11.0, "第一个人又说话", 0),
    };
    BuildOptions options;
    options.capture = CaptureSources::Both;
    options.diarized_system = true;
    const std::vector<Paragraph> paragraphs = BuildParagraphs(lines, options);
    REQUIRE_EQ(paragraphs.size(), 4u);
    REQUIRE_EQ(paragraphs[0].speaker, std::string("我"));
    REQUIRE_EQ(paragraphs[1].speaker, std::string("对方1"));
    REQUIRE_EQ(paragraphs[2].speaker, std::string("对方2"));
    REQUIRE_EQ(paragraphs[3].speaker, std::string("对方1"));
}

TEST_CASE(meeting_transcript_speaker_single_system)
{
    // 系统声音只有一个人 → 「对方」（不带编号）。
    std::vector<Line> lines = {
        L(Stream::Mic, 0.0, 1.0, "我说", -1),
        L(Stream::System, 2.0, 3.0, "对方说", 0),
    };
    BuildOptions options;
    options.capture = CaptureSources::Both;
    options.diarized_system = true;
    const std::vector<Paragraph> paragraphs = BuildParagraphs(lines, options);
    REQUIRE_EQ(paragraphs[1].speaker, std::string("对方"));
}

TEST_CASE(meeting_transcript_mic_only_multi)
{
    // 仅麦克风、现场多人 → 发言人 1 / 发言人 2。
    std::vector<Line> lines = {
        L(Stream::Mic, 0.0, 1.0, "甲说", 0),
        L(Stream::Mic, 2.0, 3.0, "乙说", 1),
    };
    BuildOptions options;
    options.capture = CaptureSources::Mic;
    options.diarized_mic = true;
    const std::vector<Paragraph> paragraphs = BuildParagraphs(lines, options);
    REQUIRE_EQ(paragraphs[0].speaker, std::string("发言人1"));
    REQUIRE_EQ(paragraphs[1].speaker, std::string("发言人2"));
}

TEST_CASE(meeting_transcript_paragraph_merge)
{
    // 同一说话人、间隔 < 2 秒的相邻句并成一段；超过 2 秒分段。
    std::vector<Line> lines = {
        L(Stream::Mic, 0.0, 1.0, "第一句。", -1),
        L(Stream::Mic, 1.5, 2.5, "第二句。", -1), // 间隔 0.5 秒 → 并入
        L(Stream::Mic, 10.0, 11.0, "隔了很久。", -1),
    };
    BuildOptions options;
    options.capture = CaptureSources::Mic;
    const std::vector<Paragraph> paragraphs = BuildParagraphs(lines, options);
    REQUIRE_EQ(paragraphs.size(), 2u);
    REQUIRE_EQ(paragraphs[0].text, std::string("第一句。第二句。"));
    REQUIRE(Near(paragraphs[0].start_s, 0.0)); // 段首时间
}

TEST_CASE(meeting_transcript_timestamp_and_render)
{
    REQUIRE_EQ(FormatTimestamp(0), std::string("00:00:00"));
    REQUIRE_EQ(FormatTimestamp(3661), std::string("01:01:01"));
    REQUIRE_EQ(FormatTimestamp(59), std::string("00:00:59"));

    Header header;
    header.title = "会议纪要";
    header.time_range = "时间：2026-01-01 10:00，时长 00:05:00";
    header.model_line = "识别模型：X，未区分说话人";
    std::vector<Paragraph> paragraphs = {Paragraph{65, "我", "你好"}};
    const std::string txt = Render(header, paragraphs, false);
    REQUIRE(txt.find("会议纪要\n") != std::string::npos);
    REQUIRE(txt.find("[00:01:05] 我：你好") != std::string::npos);
    const std::string md = Render(header, paragraphs, true);
    REQUIRE(md.find("# 会议纪要") != std::string::npos);
    REQUIRE(md.find("**我**") != std::string::npos);
}

TEST_CASE(meeting_transcript_file_stem)
{
    std::tm tm{};
    tm.tm_year = 126; // 2026
    tm.tm_mon = 0;
    tm.tm_mday = 2;
    tm.tm_hour = 9;
    tm.tm_min = 5;
    REQUIRE_EQ(FileStem(tm, "原文"), std::string("会议纪要_20260102_0905_原文"));
    REQUIRE_EQ(FileStem(tm, "总结"), std::string("会议纪要_20260102_0905_总结"));
}

// 中文文件名必须按 UTF-8 转成路径：直接把 UTF-8 的 std::string 交给 std::filesystem::path，在中文 Windows 上
// 会按 GBK 解释，磁盘上的文件名就成了乱码（真实模型端到端验证时抓到的）。
TEST_CASE(transcript_unique_path_keeps_the_chinese_file_name)
{
    std::tm tm{};
    tm.tm_year = 2026 - 1900;
    tm.tm_mon = 10;
    tm.tm_mday = 27;
    tm.tm_hour = 14;
    tm.tm_min = 3;
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / L"msime-meeting-name-test";
    std::error_code error;
    std::filesystem::remove_all(dir, error);
    std::filesystem::create_directories(dir, error);

    const std::filesystem::path first = MeetingTranscript::UniquePath(dir, FileStem(tm, "原文"), "txt");
    REQUIRE(first.filename().wstring() == L"会议纪要_20261127_1403_原文.txt");
    REQUIRE(MeetingTranscript::PathFromUtf8("总结.md").wstring() == L"总结.md");

    // 重名时接 _2，名字里的中文照样完好。
    {
        std::ofstream stream(first, std::ios::binary);
        stream << "x";
    }
    const std::filesystem::path second = MeetingTranscript::UniquePath(dir, FileStem(tm, "原文"), "txt");
    REQUIRE(second.filename().wstring() == L"会议纪要_20261127_1403_原文_2.txt");
    std::filesystem::remove_all(dir, error);
}
