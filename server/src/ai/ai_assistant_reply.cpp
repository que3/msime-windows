#include "ai_assistant_reply.h"
#include "chat_protocol.h"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <optional>
#include <string_view>
#include <utility>

namespace
{
using AiAssistant::detail::kMaxReplyCandidates;

// 一行候选的长度上限（UTF-8 字节）。再长就不是输入法候选，而是模型在写句子。
constexpr std::size_t kMaxLineCandidateBytes = 64;

// 展示给用户的截断内容只留开头，足够看出模型答成了什么格式。
std::string Preview(std::string text)
{
    constexpr std::size_t kMaxPreviewBytes = 160;
    for (char &ch : text)
    {
        if (ch == '\r' || ch == '\n' || ch == '\t')
            ch = ' ';
    }
    if (text.size() <= kMaxPreviewBytes)
        return text;
    text.resize(kMaxPreviewBytes);
    while (!text.empty() && (static_cast<unsigned char>(text.back()) & 0xC0) == 0x80)
        text.pop_back();
    return text + "…";
}

std::string_view Trim(std::string_view text)
{
    const auto is_space = [](char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; };
    while (!text.empty() && is_space(text.front()))
        text.remove_prefix(1);
    while (!text.empty() && is_space(text.back()))
        text.remove_suffix(1);
    return text;
}

bool StartsWith(std::string_view text, std::string_view prefix)
{
    return text.size() >= prefix.size() && text.substr(0, prefix.size()) == prefix;
}

bool EndsWith(std::string_view text, std::string_view suffix)
{
    return text.size() >= suffix.size() && text.substr(text.size() - suffix.size()) == suffix;
}

// 只有对象和数组才算「模型答了 JSON」。裸字符串、数字也是合法 JSON，但那是模型在逐行作答。
std::optional<nlohmann::json> ParseStructured(std::string_view text)
{
    nlohmann::json parsed = nlohmann::json::parse(text, nullptr, false);
    if (parsed.is_discarded() || !(parsed.is_object() || parsed.is_array()))
        return std::nullopt;
    return parsed;
}

// ```json 换行 … 换行 ``` 里面那一段。没有闭合的围栏（输出被截断）取到结尾。
std::optional<std::string_view> FencedBlock(std::string_view text)
{
    constexpr std::string_view kFence = "```";
    const std::size_t open = text.find(kFence);
    if (open == std::string_view::npos)
        return std::nullopt;
    std::size_t begin = text.find('\n', open + kFence.size());
    if (begin == std::string_view::npos)
        return std::nullopt;
    ++begin;
    const std::size_t close = text.find(kFence, begin);
    return text.substr(begin, close == std::string_view::npos ? std::string_view::npos : close - begin);
}

// 模型在 JSON 前后加了一两句话时，第一个 { 到最后一个 } 之间那一段。
std::optional<std::string_view> BraceSpan(std::string_view text)
{
    const std::size_t open = text.find('{');
    const std::size_t close = text.rfind('}');
    if (open == std::string_view::npos || close == std::string_view::npos || close < open)
        return std::nullopt;
    return text.substr(open, close - open + 1);
}

std::optional<nlohmann::json> FindStructured(std::string_view text)
{
    if (auto parsed = ParseStructured(text))
        return parsed;
    if (const auto block = FencedBlock(text))
    {
        if (auto parsed = ParseStructured(Trim(*block)))
            return parsed;
    }
    if (const auto span = BraceSpan(text))
    {
        if (auto parsed = ParseStructured(*span))
            return parsed;
    }
    return std::nullopt;
}

void AddCandidate(std::vector<std::string> &candidates, std::string_view text)
{
    if (candidates.size() >= kMaxReplyCandidates)
        return;
    if (std::find(candidates.begin(), candidates.end(), text) == candidates.end())
        candidates.emplace_back(text);
}

// 去掉行首的列表记号："- "、"* "、"• "，以及 "1." "2)" "3、" 这样的序号。
std::string_view StripListMarker(std::string_view line)
{
    for (const std::string_view bullet : {std::string_view("- "), std::string_view("* "), std::string_view("• ")})
    {
        if (StartsWith(line, bullet))
            return Trim(line.substr(bullet.size()));
    }
    std::size_t digits = 0;
    while (digits < line.size() && digits < 2 && line[digits] >= '0' && line[digits] <= '9')
        ++digits;
    if (digits == 0)
        return line;
    const std::string_view rest = line.substr(digits);
    for (const std::string_view mark : {std::string_view("."), std::string_view(")"), std::string_view("、")})
    {
        if (StartsWith(rest, mark))
            return Trim(rest.substr(mark.size()));
    }
    return line;
}

// 去掉成对包着候选的引号。
std::string_view StripQuotes(std::string_view line)
{
    static constexpr std::pair<std::string_view, std::string_view> kPairs[] = {
        {"\"", "\""}, {"'", "'"}, {"`", "`"}, {"“", "”"}, {"「", "」"}, {"『", "』"}};
    for (const auto &[open, close] : kPairs)
    {
        if (line.size() > open.size() + close.size() && StartsWith(line, open) && EndsWith(line, close))
            return Trim(line.substr(open.size(), line.size() - open.size() - close.size()));
    }
    return line;
}

// 一行纯文本是不是一个候选。候选是词或短语：不长，不含句读，也不含 JSON 或 Markdown 的记号。
// 判断从严，因为误判的代价是把模型的一句解释当成候选插进候选窗。
std::optional<std::string> LineCandidate(std::string_view line)
{
    const std::string_view text = StripQuotes(StripListMarker(line));
    if (text.empty() || text.size() > kMaxLineCandidateBytes)
        return std::nullopt;
    for (const char ch : text)
    {
        if (static_cast<unsigned char>(ch) < 0x20)
            return std::nullopt;
    }
    if (text.find_first_of("{}[]<>\"`:=,;!?") != std::string_view::npos)
        return std::nullopt;
    for (const std::string_view mark :
         {std::string_view("，"), std::string_view("。"), std::string_view("！"), std::string_view("？"),
          std::string_view("；"), std::string_view("："), std::string_view("、")})
    {
        if (text.find(mark) != std::string_view::npos)
            return std::nullopt;
    }
    return std::string(text);
}

// 逐行作答：每个非空行都得像一个候选，有一行不像就整段不认。
std::vector<std::string> ParseLines(std::string_view text)
{
    std::vector<std::string> candidates;
    std::size_t lines = 0;
    std::size_t position = 0;
    while (position < text.size())
    {
        const std::size_t end = text.find('\n', position);
        const std::string_view line =
            Trim(text.substr(position, end == std::string_view::npos ? std::string_view::npos : end - position));
        position = end == std::string_view::npos ? text.size() : end + 1;
        if (line.empty())
            continue;
        if (++lines > kMaxReplyCandidates)
            return {};
        const auto candidate = LineCandidate(line);
        if (!candidate)
            return {};
        AddCandidate(candidates, *candidate);
    }
    return candidates;
}
} // namespace

namespace AiAssistant::detail
{
Reply ParseSuggestion(const std::string &content)
{
    Reply reply;
    const auto fail = [&reply](ChatCompletions::Failure failure, std::string detail) {
        reply.failure = failure;
        reply.detail = std::move(detail);
        return reply;
    };
    if (content.empty())
        return fail(ChatCompletions::Failure::EmptyContent, "模型返回了空内容");

    const std::string stripped = ChatProtocol::StripReasoning(content);
    if (stripped.empty())
    {
        // 整段都是思考段，或者是被输出上限截断的半截思考。这一种在对接推理模型时最常见，
        // 提示要明确指向思考，而不是笼统说「解析失败」。
        return fail(ChatCompletions::Failure::EmptyContent,
                    "回复只有思考内容，没有给出候选；请换用不带思考的模型，或在服务端关闭思考");
    }

    const auto parsed = FindStructured(stripped);
    if (!parsed)
    {
        const std::string_view body = FencedBlock(stripped).value_or(std::string_view(stripped));
        reply.candidates = ParseLines(body);
        if (reply.candidates.empty())
            return fail(ChatCompletions::Failure::InvalidJson, "模型没有按要求返回 JSON：" + Preview(stripped));
        reply.candidate = reply.candidates.front();
        return reply;
    }

    if (!parsed->is_object() || !parsed->contains("candidates") || !parsed->at("candidates").is_array())
        return fail(ChatCompletions::Failure::NoContent, "回复里没有 candidates 数组：" + Preview(stripped));
    const auto &items = parsed->at("candidates");
    if (items.empty())
        return fail(ChatCompletions::Failure::NoContent, "模型返回了空候选列表");

    bool saw_blank = false;
    for (const auto &item : items)
    {
        // 约定是 {"text": "..."}，也认直接写成字符串的候选。
        std::string text;
        if (item.is_string())
            text = item.get<std::string>();
        else if (item.is_object() && item.contains("text") && item.at("text").is_string())
            text = item.at("text").get<std::string>();
        else
            continue;
        const std::string_view trimmed = Trim(text);
        if (trimmed.empty())
        {
            saw_blank = true;
            continue;
        }
        AddCandidate(reply.candidates, trimmed);
    }
    if (reply.candidates.empty())
    {
        return saw_blank ? fail(ChatCompletions::Failure::EmptyContent, "候选文本为空：" + Preview(stripped))
                         : fail(ChatCompletions::Failure::NoContent, "候选格式不对：" + Preview(stripped));
    }
    reply.candidate = reply.candidates.front();
    return reply;
}

std::string DescribeReplyFailure(const Reply &reply)
{
    return ChatCompletions::DescribeFailure(reply.failure, reply.detail);
}
} // namespace AiAssistant::detail
