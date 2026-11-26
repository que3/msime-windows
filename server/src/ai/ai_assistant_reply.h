#pragma once

#include "ai/chat_completions.h"

#include <cstddef>
#include <string>
#include <vector>

// AI 联想取回回复文本之后还要解析出候选。这一步失败同样只能表现为「没有候选」，和网络失败混在
// 一起用户就分不清了。这里只放纯函数，方便单测和设置页复用。
namespace AiAssistant::detail
{
// 一次回复里最多取这么多候选，与 candidate_limit 的上限一致。
inline constexpr std::size_t kMaxReplyCandidates = 10;

struct Reply
{
    // 解析出的候选，按模型给的顺序，去掉了空串和重复项。
    std::vector<std::string> candidates;
    // 第一个候选。空串表示这次没有可上屏的结果。
    std::string candidate;
    ChatCompletions::Failure failure = ChatCompletions::Failure::None;
    std::string detail;
};

// content 是模型的回复文本。先剥 <think> 思考段，再按 {"candidates":[{"text":...}]} 解析。
// 地址和模型都是用户自己接的，不少模型不严格照提示词作答，所以解析放宽到三种形态：
//   纯 JSON；包在 ``` 代码块里、或前后带一两句话的 JSON；一行一个候选的纯文本。
// 整段都是思考、既不是 JSON 也不像候选列表、candidates 为空，都算失败并给出各自的原因。
Reply ParseSuggestion(const std::string &content);

// 把 ParseSuggestion 的失败原因变成一句中文。
std::string DescribeReplyFailure(const Reply &reply);
} // namespace AiAssistant::detail
