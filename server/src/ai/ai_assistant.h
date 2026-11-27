#pragma once

#include "config/ime_config.h"
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace AiAssistant
{
struct Request
{
    std::vector<std::string> pinyin_segments;
    std::string context;
    std::string identity;
    AiAssistantConfig config;
};

// candidates：这次输入的全部建议，按模型给的顺序，已去空去重并截到 config.candidate_limit 条，至少一条。
// identity 与 generation 原样带回，消费方据此判断结果是否还属于当前输入。
using ApplyCallback = std::function<void(const std::vector<std::string> &, const std::string &, uint64_t)>;
void Start(ApplyCallback callback);
void Stop();
void OnInputChanged(Request request);
void Clear();
#if defined(MSIME_AI_ASSISTANT_TEST)
namespace testing
{
void SetAfterFetchHook(std::function<void(const std::string &)> hook);
}
#endif
} // namespace AiAssistant
