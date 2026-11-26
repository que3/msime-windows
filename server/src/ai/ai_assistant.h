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
    // 不再使用：只有已删除的「从候选里挑」模式会填它。保留这个字段是因为 src/ipc/ 里还有给它赋值的
    // 代码，见 jev_candidate_policy.h 的说明。
    std::vector<std::string> candidates;
};

using ApplyCallback = std::function<void(const std::string &, const std::string &, uint64_t)>;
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
