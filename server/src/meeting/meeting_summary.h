#pragma once

// 会议纪要的 AI 总结（SPEC3 §3.4）：拼装提示词、长原文自适应分块、调用可注入的传输层。
// 传输层做成函数对象：产品里由阶段 B 用 AiService::Resolve 的结果（协议种类、地址、模型、Token、
// 是否强制直连）接 ChatCompletions::Send，测试里用替身，不连真实网络。本模块不依赖 AI 服务的配置头。

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace MeetingSummary
{

// 一次请求：system = 提示词，user = 要总结的文字，model = 用哪个模型（空 = 由传输层决定）。
struct Request
{
    std::string system;
    std::string user;
    std::string model;
    int max_tokens = 4096;
};

// 失败分类：接口「上下文太长」类错误（HTTP 400/413/422 且不是鉴权错误）才触发分块重试；鉴权失败、
// 连不上这类不重试，直接报失败。
enum class Failure
{
    None,
    ContextTooLong,
    AuthOrNetwork,
    Other,
};

struct Response
{
    bool ok = false;
    std::string content;
    std::string error;
    Failure failure = Failure::None;
};

using Transport = std::function<Response(const Request &)>;

struct Options
{
    std::string prompt; // 空 = DefaultSummaryPrompt()
    std::string model;  // 请求用的模型名（summary_model 或 AI 服务页的模型）；空 = 传输层决定
    int max_tokens = 4096;
    std::size_t single_shot_max_chars = 30000; // 原文 ≤ 这个字数时整篇一次请求
    std::size_t min_chunk_chars = 4000;        // 分块最小块
};

struct Outcome
{
    bool ok = false;
    std::string summary; // 成功时的纪要正文
    std::string error;   // 失败时的一句原因
};

// 内置默认总结提示词。
std::string DefaultSummaryPrompt();

// 中间分块提示词（给每块各自提要用）。
std::string ChunkPrompt(int index, int total);

// UTF-8 码点数。
std::size_t CodePointCount(const std::string &text);

// 按段落边界（换行）把文本切成若干块，每块不超过 max_chars 个码点；单个段落超长时自成一块。
std::vector<std::string> SplitIntoChunks(const std::string &text, std::size_t max_chars);

// 对原文做总结。短原文一次请求；长原文或接口以「上下文太长」拒绝时分块（块大小每次失败减半，最小
// min_chunk_chars），每块各自提要，再把提要合起来用用户提示词出最终纪要。鉴权 / 连不上不分块重试。
Outcome Summarize(const std::string &transcript, const Options &options, const Transport &transport);

} // namespace MeetingSummary
