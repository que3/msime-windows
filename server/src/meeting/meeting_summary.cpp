#include "meeting/meeting_summary.h"

#include <algorithm>

namespace MeetingSummary
{

std::string DefaultSummaryPrompt()
{
    return "你是会议纪要助手。下面是一场会议的逐字转写，由语音识别生成，可能有错别字和同音字错误；"
           "每段开头是时间和说话人。请整理成会议纪要：一、会议主题与结论摘要；二、讨论要点（按议题分条，"
           "注明是谁提出的）；三、决定事项；四、待办事项（负责人、时间，原文没有提到就写「未提及」）。"
           "只依据转写内容，不要编造；明显的识别错字按上下文纠正；用简体中文，条理清楚。";
}

std::string ChunkPrompt(int index, int total)
{
    return "这是会议转写的第 " + std::to_string(index) + "/" + std::to_string(total) +
           " 部分，请提取这一部分的讨论要点、决定和待办，保留说话人。";
}

std::size_t CodePointCount(const std::string &text)
{
    std::size_t count = 0;
    for (const char c : text)
    {
        if ((static_cast<unsigned char>(c) & 0xC0) != 0x80)
            ++count;
    }
    return count;
}

std::vector<std::string> SplitIntoChunks(const std::string &text, std::size_t max_chars)
{
    if (max_chars == 0)
        max_chars = 1;
    std::vector<std::string> chunks;
    std::string current;
    std::size_t current_chars = 0;

    std::size_t pos = 0;
    while (pos < text.size())
    {
        std::size_t newline = text.find('\n', pos);
        const std::size_t end = newline == std::string::npos ? text.size() : newline + 1;
        const std::string paragraph = text.substr(pos, end - pos);
        pos = end;
        const std::size_t paragraph_chars = CodePointCount(paragraph);

        if (current_chars > 0 && current_chars + paragraph_chars > max_chars)
        {
            chunks.push_back(std::move(current));
            current.clear();
            current_chars = 0;
        }
        current += paragraph;
        current_chars += paragraph_chars;
    }
    if (!current.empty())
        chunks.push_back(std::move(current));
    if (chunks.empty())
        chunks.push_back(std::string());
    return chunks;
}

namespace
{
std::string PromptOrDefault(const Options &options)
{
    return options.prompt.empty() ? DefaultSummaryPrompt() : options.prompt;
}

Outcome Fail(const std::string &error)
{
    Outcome outcome;
    outcome.ok = false;
    outcome.error = error;
    return outcome;
}

// 分块总结：各块提要再合并出最终纪要。chunk_chars 不断减半直到成功或低于下限。
Outcome Chunked(const std::string &transcript, const Options &options, const Transport &transport,
                std::size_t chunk_chars)
{
    const std::string user_prompt = PromptOrDefault(options);
    for (;;)
    {
        const std::vector<std::string> chunks = SplitIntoChunks(transcript, chunk_chars);
        const int total = static_cast<int>(chunks.size());
        std::vector<std::string> digests;
        bool too_long = false;
        for (int i = 0; i < total; ++i)
        {
            Request request;
            request.system = ChunkPrompt(i + 1, total);
            request.user = chunks[static_cast<std::size_t>(i)];
            request.model = options.model;
            request.max_tokens = options.max_tokens;
            const Response response = transport(request);
            if (response.ok)
            {
                digests.push_back(response.content);
                continue;
            }
            if (response.failure == Failure::ContextTooLong)
            {
                too_long = true;
                break;
            }
            return Fail(response.error.empty() ? "AI 总结请求失败" : response.error);
        }
        if (too_long)
        {
            const std::size_t halved = chunk_chars / 2;
            if (halved < options.min_chunk_chars)
                return Fail("原文太长，接口无法处理，请改用上下文更大的模型");
            chunk_chars = halved;
            continue;
        }
        // 把各块提要合起来出最终纪要。
        std::string combined;
        for (std::size_t i = 0; i < digests.size(); ++i)
        {
            combined += "【第 " + std::to_string(i + 1) + " 部分要点】\n";
            combined += digests[i];
            combined += "\n\n";
        }
        Request final_request;
        final_request.system = user_prompt;
        final_request.user = combined;
        final_request.model = options.model;
        final_request.max_tokens = options.max_tokens;
        const Response response = transport(final_request);
        if (response.ok)
        {
            Outcome outcome;
            outcome.ok = true;
            outcome.summary = response.content;
            return outcome;
        }
        if (response.failure == Failure::ContextTooLong)
        {
            // 合并后的提要仍太长：继续减半分块（提要会更短，最终收敛）。
            const std::size_t halved = chunk_chars / 2;
            if (halved < options.min_chunk_chars)
                return Fail("原文太长，接口无法处理，请改用上下文更大的模型");
            chunk_chars = halved;
            continue;
        }
        return Fail(response.error.empty() ? "AI 总结请求失败" : response.error);
    }
}
} // namespace

Outcome Summarize(const std::string &transcript, const Options &options, const Transport &transport)
{
    if (!transport)
        return Fail("没有可用的 AI 服务");
    if (transcript.empty())
        return Fail("没有可供总结的内容");

    const std::size_t length = CodePointCount(transcript);
    if (length <= options.single_shot_max_chars)
    {
        Request request;
        request.system = PromptOrDefault(options);
        request.user = transcript;
        request.model = options.model;
        request.max_tokens = options.max_tokens;
        const Response response = transport(request);
        if (response.ok)
        {
            Outcome outcome;
            outcome.ok = true;
            outcome.summary = response.content;
            return outcome;
        }
        if (response.failure != Failure::ContextTooLong)
            return Fail(response.error.empty() ? "AI 总结请求失败" : response.error);
        // 上下文太长：转入分块。
    }

    std::size_t chunk_chars = std::max(options.min_chunk_chars, options.single_shot_max_chars / 2);
    return Chunked(transcript, options, transport, chunk_chars);
}

} // namespace MeetingSummary
