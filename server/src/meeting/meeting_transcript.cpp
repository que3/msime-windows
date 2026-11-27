#include "meeting/meeting_transcript.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <map>
#include <system_error>

namespace MeetingTranscript
{
namespace
{

std::vector<std::string> CodePoints(const std::string &text)
{
    std::vector<std::string> out;
    for (std::size_t i = 0; i < text.size();)
    {
        const auto lead = static_cast<unsigned char>(text[i]);
        const std::size_t width = lead < 0x80           ? 1
                                  : (lead >> 5) == 0x6  ? 2
                                  : (lead >> 4) == 0xE  ? 3
                                  : (lead >> 3) == 0x1E ? 4
                                                        : 1;
        out.emplace_back(text.substr(i, std::min(width, text.size() - i)));
        i += width;
    }
    return out;
}

bool IsSkippable(const std::string &cp)
{
    if (cp.size() == 1)
    {
        const unsigned char c = static_cast<unsigned char>(cp[0]);
        if (c <= ' ')
            return true;
        // ASCII 标点
        return (c >= '!' && c <= '/') || (c >= ':' && c <= '@') || (c >= '[' && c <= '`') || (c >= '{' && c <= '~');
    }
    // 常见中文标点
    static const std::array<const char *, 16> marks = {"，", "。", "？", "！", "、", "：", "；", "“",
                                                       "”",  "‘",  "’",  "（", "）", "《", "》", "…"};
    for (const char *m : marks)
        if (cp == m)
            return true;
    return false;
}

std::vector<std::string> Normalize(const std::string &text)
{
    std::vector<std::string> out;
    for (std::string &cp : CodePoints(text))
    {
        if (IsSkippable(cp))
            continue;
        if (cp.size() == 1)
            cp[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(cp[0])));
        out.push_back(std::move(cp));
    }
    return out;
}

bool IsAsciiAlnum(char c)
{
    const unsigned char u = static_cast<unsigned char>(c);
    return u < 0x80 && (std::isalnum(u));
}

void AppendText(std::string &dst, const std::string &piece)
{
    if (piece.empty())
        return;
    if (!dst.empty() && IsAsciiAlnum(dst.back()) && IsAsciiAlnum(piece.front()))
        dst += ' ';
    dst += piece;
}

} // namespace

double OverlapRatio(double a0, double a1, double b0, double b1)
{
    const double overlap = std::min(a1, b1) - std::max(a0, b0);
    if (overlap <= 0)
        return 0;
    const double shorter = std::min(a1 - a0, b1 - b0);
    return shorter > 0 ? overlap / shorter : 0;
}

double CharSimilarity(const std::string &a, const std::string &b)
{
    const std::vector<std::string> x = Normalize(a);
    const std::vector<std::string> y = Normalize(b);
    if (x.empty() && y.empty())
        return 1.0;
    if (x.empty() || y.empty())
        return 0.0;
    // 码点级 Levenshtein。
    std::vector<std::size_t> prev(y.size() + 1), curr(y.size() + 1);
    for (std::size_t j = 0; j <= y.size(); ++j)
        prev[j] = j;
    for (std::size_t i = 1; i <= x.size(); ++i)
    {
        curr[0] = i;
        for (std::size_t j = 1; j <= y.size(); ++j)
        {
            const std::size_t cost = x[i - 1] == y[j - 1] ? 0 : 1;
            curr[j] = std::min({prev[j] + 1, curr[j - 1] + 1, prev[j - 1] + cost});
        }
        std::swap(prev, curr);
    }
    const std::size_t dist = prev[y.size()];
    const std::size_t longest = std::max(x.size(), y.size());
    return 1.0 - static_cast<double>(dist) / static_cast<double>(longest);
}

std::vector<Line> DropMicEchoes(const std::vector<Line> &lines, bool both_recorded, double overlap_min,
                                double similarity_min)
{
    if (!both_recorded)
        return lines;
    std::vector<Line> kept;
    kept.reserve(lines.size());
    for (const Line &line : lines)
    {
        if (line.stream == Stream::Mic)
        {
            bool echo = false;
            for (const Line &other : lines)
            {
                if (other.stream != Stream::System)
                    continue;
                if (OverlapRatio(line.start_s, line.end_s, other.start_s, other.end_s) < overlap_min)
                    continue;
                if (CharSimilarity(line.text, other.text) >= similarity_min)
                {
                    echo = true;
                    break;
                }
            }
            if (echo)
                continue;
        }
        kept.push_back(line);
    }
    return kept;
}

namespace
{
// 一路里把聚类号映射成「首次开口顺序」（从 1 开始）。lines 已按时间排序。
std::map<int, int> ClusterOrder(const std::vector<Line> &lines, Stream stream)
{
    std::map<int, int> order;
    int next = 1;
    for (const Line &line : lines)
    {
        if (line.stream != stream || line.cluster < 0)
            continue;
        if (order.find(line.cluster) == order.end())
            order[line.cluster] = next++;
    }
    return order;
}

std::string SpeakerName(const Line &line, const BuildOptions &options, const std::map<int, int> &mic_order,
                        const std::map<int, int> &system_order)
{
    if (line.stream == Stream::Mic)
    {
        if (options.diarized_mic && mic_order.size() > 1)
        {
            const auto found = mic_order.find(line.cluster);
            return "发言人" + std::to_string(found != mic_order.end() ? found->second : mic_order.size() + 1);
        }
        return "我";
    }
    // System
    if (options.diarized_system && system_order.size() > 1)
    {
        const auto found = system_order.find(line.cluster);
        return "对方" + std::to_string(found != system_order.end() ? found->second : system_order.size() + 1);
    }
    return "对方";
}
} // namespace

std::vector<Paragraph> BuildParagraphs(std::vector<Line> lines, const BuildOptions &options, double merge_gap_s)
{
    std::stable_sort(lines.begin(), lines.end(), [](const Line &a, const Line &b) { return a.start_s < b.start_s; });
    const std::map<int, int> mic_order = ClusterOrder(lines, Stream::Mic);
    const std::map<int, int> system_order = ClusterOrder(lines, Stream::System);

    std::vector<Paragraph> paragraphs;
    double last_end = 0;
    for (const Line &line : lines)
    {
        if (line.text.empty())
            continue;
        const std::string speaker = SpeakerName(line, options, mic_order, system_order);
        if (!paragraphs.empty() && paragraphs.back().speaker == speaker && line.start_s - last_end < merge_gap_s)
        {
            AppendText(paragraphs.back().text, line.text);
        }
        else
        {
            Paragraph p;
            p.start_s = line.start_s;
            p.speaker = speaker;
            p.text = line.text;
            paragraphs.push_back(std::move(p));
        }
        last_end = line.end_s;
    }
    return paragraphs;
}

std::string FormatTimestamp(double seconds)
{
    if (seconds < 0)
        seconds = 0;
    const long long total = static_cast<long long>(seconds);
    const long long h = total / 3600;
    const long long m = (total % 3600) / 60;
    const long long s = total % 60;
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%02lld:%02lld:%02lld", h, m, s);
    return buffer;
}

std::string Render(const Header &header, const std::vector<Paragraph> &paragraphs, bool markdown)
{
    std::string out;
    if (markdown)
    {
        out += "# " + header.title + "\n";
        out += header.time_range + "\n";
        out += header.model_line + "\n\n";
        for (const Paragraph &p : paragraphs)
            out += "- `[" + FormatTimestamp(p.start_s) + "]` **" + p.speaker + "**：" + p.text + "\n";
    }
    else
    {
        out += header.title + "\n";
        out += header.time_range + "\n";
        out += header.model_line + "\n\n";
        for (const Paragraph &p : paragraphs)
            out += "[" + FormatTimestamp(p.start_s) + "] " + p.speaker + "：" + p.text + "\n";
    }
    return out;
}

std::string FileStem(const std::tm &local_time, const std::string &kind)
{
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%04d%02d%02d_%02d%02d", local_time.tm_year + 1900, local_time.tm_mon + 1,
                  local_time.tm_mday, local_time.tm_hour, local_time.tm_min);
    return std::string("会议纪要_") + buffer + "_" + kind;
}

std::filesystem::path PathFromUtf8(const std::string &utf8)
{
#if defined(__cpp_char8_t)
    return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
#else
    return std::filesystem::u8path(utf8);
#endif
}

std::filesystem::path UniquePath(const std::filesystem::path &dir, const std::string &stem, const std::string &ext)
{
    const std::string dot_ext = ext.empty() ? "" : (ext.front() == '.' ? ext : "." + ext);
    std::error_code error;
    std::filesystem::path candidate = dir / PathFromUtf8(stem + dot_ext);
    if (!std::filesystem::exists(candidate, error))
        return candidate;
    for (int suffix = 2; suffix < 10000; ++suffix)
    {
        candidate = dir / PathFromUtf8(stem + "_" + std::to_string(suffix) + dot_ext);
        if (!std::filesystem::exists(candidate, error))
            return candidate;
    }
    return candidate;
}

} // namespace MeetingTranscript
