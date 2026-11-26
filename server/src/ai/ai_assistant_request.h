#pragma once

#include "ai_assistant.h"
#include "chat_completions.h"
#include "chat_protocol.h"

#include <string>

namespace AiAssistant::detail
{
// 联想请求的整体超时。候选要在用户还盯着这次输入时回来，超过这个时间的回复已经没用了。
inline constexpr long kRequestTimeoutMs = ChatCompletions::kDefaultTimeoutMs;

// 联想此刻能不能用：总开关开着，当前服务商的地址能规范化成 http(s) 地址，模型已填。地址是用户
// 填的，没有可以回退的默认地址，所以三条缺一条都不联网。
bool IsReady(const AiAssistantConfig &config);

// 这次输入要不要发请求：联想可用，并且有拼音。
bool ShouldRequest(const Request &request);

// 发给模型的内容：system 是当前提示词（空槽位用默认提示词），user 是
// {"segmented_pinyin":[...],"context":"...","candidate_limit":N}。设置页的「测试连接」用同一个
// 构造器发固定样例，测的就是真实的联想请求。
ChatProtocol::Request BuildChatRequest(const Request &request);

// 上面那份请求按当前服务商的协议序列化后的请求体。
std::string BuildRequestBody(const Request &request);
} // namespace AiAssistant::detail
