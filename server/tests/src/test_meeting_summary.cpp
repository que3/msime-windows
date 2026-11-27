// AI 总结（meeting/meeting_summary）：提示词、分块、错误分类。传输层用替身，不连网络。
#include "meeting/meeting_summary.h"
#include "tests/includes/test_framework.h"

#include <string>
#include <vector>

using namespace MeetingSummary;

namespace
{
std::string Repeat(const std::string &unit, std::size_t times)
{
    std::string out;
    for (std::size_t i = 0; i < times; ++i)
        out += unit;
    return out;
}
} // namespace

TEST_CASE(meeting_summary_default_prompt_nonempty)
{
    REQUIRE(!DefaultSummaryPrompt().empty());
    REQUIRE(DefaultSummaryPrompt().find("会议纪要") != std::string::npos);
}

TEST_CASE(meeting_summary_codepoints)
{
    REQUIRE_EQ(CodePointCount("abc"), 3u);
    REQUIRE_EQ(CodePointCount("你好"), 2u); // 两个三字节汉字
}

TEST_CASE(meeting_summary_split_on_paragraph)
{
    std::string text;
    for (int i = 0; i < 10; ++i)
        text += "这是一段文字。\n"; // 每段 8 码点（含换行）
    const std::vector<std::string> chunks = SplitIntoChunks(text, 20);
    REQUIRE(chunks.size() > 1u);
    for (const std::string &chunk : chunks)
        REQUIRE(CodePointCount(chunk) <= 20u + 8u); // 不跨段，至多多一段
}

TEST_CASE(meeting_summary_single_shot_success)
{
    int calls = 0;
    const Transport transport = [&](const Request &request) {
        ++calls;
        Response response;
        response.ok = true;
        response.content = "纪要：" + request.user.substr(0, 4);
        return response;
    };
    Options options;
    const Outcome outcome = Summarize("短原文", options, transport);
    REQUIRE(outcome.ok);
    REQUIRE_EQ(calls, 1); // 短原文一次请求
    REQUIRE(outcome.summary.find("纪要") != std::string::npos);
}

TEST_CASE(meeting_summary_auth_failure_no_chunk)
{
    int calls = 0;
    const Transport transport = [&](const Request &) {
        ++calls;
        Response response;
        response.ok = false;
        response.failure = Failure::AuthOrNetwork;
        response.error = "鉴权失败";
        return response;
    };
    Options options;
    const Outcome outcome = Summarize("随便什么", options, transport);
    REQUIRE(!outcome.ok);
    REQUIRE_EQ(calls, 1); // 鉴权失败不分块重试
    REQUIRE(outcome.error.find("鉴权") != std::string::npos);
}

TEST_CASE(meeting_summary_context_too_long_triggers_chunking)
{
    // 第一次整篇请求返回「上下文太长」→ 转入分块，各块与最终合并都成功。
    int single = 0;
    int chunk_calls = 0;
    const Transport transport = [&](const Request &request) {
        Response response;
        if (request.system.find("第") != std::string::npos && request.system.find("部分") != std::string::npos)
        {
            ++chunk_calls; // 中间分块提示词
            response.ok = true;
            response.content = "要点";
            return response;
        }
        // 用户提示词：第一次（整篇）嫌太长，第二次（合并提要）成功。
        ++single;
        if (single == 1)
        {
            response.ok = false;
            response.failure = Failure::ContextTooLong;
            return response;
        }
        response.ok = true;
        response.content = "最终纪要";
        return response;
    };
    Options options;
    options.single_shot_max_chars = 40;
    options.min_chunk_chars = 4;
    std::string text;
    for (int i = 0; i < 20; ++i)
        text += "一段较长的会议内容。\n";
    const Outcome outcome = Summarize(text, options, transport);
    REQUIRE(outcome.ok);
    REQUIRE(chunk_calls >= 1);
    REQUIRE_EQ(outcome.summary, std::string("最终纪要"));
}

TEST_CASE(meeting_summary_long_input_skips_single_shot)
{
    // 超过 single_shot_max_chars 的原文直接分块，不先整篇试。
    bool single_shot_tried = false;
    const Transport transport = [&](const Request &request) {
        Response response;
        if (request.system.find("部分") != std::string::npos)
        {
            response.ok = true;
            response.content = "要点";
            return response;
        }
        // 用户提示词只应在合并阶段出现。
        if (request.user.find("要点") == std::string::npos)
            single_shot_tried = true;
        response.ok = true;
        response.content = "纪要";
        return response;
    };
    Options options;
    options.single_shot_max_chars = 10;
    options.min_chunk_chars = 4;
    const Outcome outcome = Summarize(Repeat("很长的内容。\n", 30), options, transport);
    REQUIRE(outcome.ok);
    REQUIRE(!single_shot_tried);
}
