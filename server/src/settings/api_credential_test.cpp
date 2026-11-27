#include "api_credential_test.h"
#include "ai/ai_assistant_reply.h"
#include "ai/chat_completions.h"
#include "ai/chat_protocol.h"
#include "api_credential_test_request.h"

#include "utils/network_proxy.h"
#include <curl/curl.h>
#include <algorithm>
#include <mutex>
#include <string_view>
#include <vector>

namespace ApiCredentialTest
{
namespace
{
constexpr long kConnectTimeoutMs = 5000;
constexpr long kModelListTimeoutMs = 15000;
// 聚合网关的 /models 带描述和价格，能到数 MB。
constexpr std::size_t kMaxModelListBytes = 16 * 1024 * 1024;
constexpr char kEndpointHint[] = "请先填写接口地址：以 http:// 或 https:// 开头，可以是内网地址。";
constexpr char kTypeModelHint[] = "请直接填写模型名。";

struct HttpResponse
{
    CURLcode code = CURLE_FAILED_INIT;
    long status = 0;
    std::string body;
    std::string error;
};

std::string Value(const ApiCredentialTest::Request &request, const char *key)
{
    const auto found = request.config.find(key);
    if (found == request.config.end())
        return {};
    const std::string &value = found->second;
    const size_t begin = value.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos)
        return {};
    return value.substr(begin, value.find_last_not_of(" \t\r\n") - begin + 1);
}

size_t WriteResponse(char *data, size_t size, size_t count, void *user)
{
    const size_t bytes = size * count;
    auto *response = static_cast<HttpResponse *>(user);
    if (bytes > kMaxModelListBytes - (std::min)(response->body.size(), kMaxModelListBytes))
        return 0;
    response->body.append(data, bytes);
    return bytes;
}

void InitCurl()
{
    static std::once_flag once;
    std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

// 失败原因：连不上时是 curl 的错误，连上了是 HTTP 状态码，后面跟服务端自己的说法（如果有）。
std::string ErrorDetail(const HttpResponse &response)
{
    if (response.code != CURLE_OK)
        return response.error.empty() ? curl_easy_strerror(response.code) : response.error;
    std::string detail = "HTTP " + std::to_string(response.status);
    std::string message = ChatProtocol::ParseErrorMessage(response.body);
    if (message.empty())
        return detail;
    // 服务端的说明可能是一整段堆栈，只留开头；截断点退回到完整的 UTF-8 字符边界。
    constexpr size_t kMaxMessageBytes = 200;
    if (message.size() > kMaxMessageBytes)
    {
        message.resize(kMaxMessageBytes);
        while (!message.empty() && (static_cast<unsigned char>(message.back()) & 0xC0) == 0x80)
            message.pop_back();
        message += "…";
    }
    return detail + "：" + message;
}

HttpResponse Get(ChatProtocol::Kind kind, const std::string &url, const std::string &token, bool force_direct)
{
    InitCurl();
    HttpResponse response;
    CURL *curl = curl_easy_init();
    if (!curl)
        return response;
    char error[CURL_ERROR_SIZE] = {};
    curl_slist *headers = curl_slist_append(nullptr, "Accept: application/json");
    for (const std::string &header : ChatProtocol::RequestHeaders(kind, token))
        headers = curl_slist_append(headers, header.c_str());
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    NetworkProxy::ApplyToCurl(curl, force_direct);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteResponse);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, error);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, kConnectTimeoutMs);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, kModelListTimeoutMs);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    response.code = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.status);
    response.error = error;
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return response;
}

bool Succeeded(const HttpResponse &response)
{
    return response.code == CURLE_OK && response.status >= 200 && response.status < 300;
}

// 两个服务共用的前置检查：地址和模型由用户填，缺了就不发请求。Token 可以空着（不鉴权的服务）。
std::string MissingField(const ApiCredentialTest::Request &request)
{
    const ChatProtocol::Kind kind = ChatProtocol::KindOfProvider(Value(request, "provider"));
    if (ChatProtocol::NormalizeEndpoint(kind, Value(request, "endpoint")).empty())
        return kEndpointHint;
    if (Value(request, "model").empty())
        return "请先填写模型名。";
    return {};
}

ApiCredentialTest::Result TestAssistant(const ApiCredentialTest::Request &request)
{
    if (const std::string missing = MissingField(request); !missing.empty())
        return {false, missing};
    const AiAssistantConfig config = ApiCredentialTest::detail::ChatProbeConfig(
        Value(request, "provider"), Value(request, "endpoint"), Value(request, "model"), Value(request, "token"),
        Value(request, "json_mode"), Value(request, "prompt"), Value(request, "candidate_limit"));
    InitCurl();
    const auto fetched = ChatCompletions::Send(
        config.provider, config.endpoint, config.token,
        AiAssistant::detail::BuildChatRequest(ApiCredentialTest::detail::BuildChatProbeRequest(config)),
        ApiCredentialTest::detail::kProbeTimeoutMs, {}, ChatProtocol::ProxyModeForcesDirect(Value(request, "proxy")));
    if (!fetched.content)
    {
        // 提示里带上具体原因。用户反馈自己的服务报错时，这一句就是全部线索。
        return {false, "测试失败：" + ChatCompletions::DescribeFailure(fetched.failure, fetched.detail)};
    }
    // 请求就是真实的联想请求，按候选验收才站得住：200 只说明连得上，模型答的东西解析不出候选的话，
    // 正式使用同样出不了候选，这里提前暴露出来。
    const auto reply = AiAssistant::detail::ParseSuggestion(*fetched.content);
    if (reply.candidate.empty())
        return {false, "连接成功，但回复格式不对：" + AiAssistant::detail::DescribeReplyFailure(reply)};
    return {true, "连接成功，模型返回了候选「" + reply.candidate + "」。"};
}

ApiCredentialTest::Result TestPolish(const ApiCredentialTest::Request &request)
{
    if (const std::string missing = MissingField(request); !missing.empty())
        return {false, missing};
    InitCurl();
    const auto fetched = ChatCompletions::Send(
        Value(request, "provider"), Value(request, "endpoint"), Value(request, "token"),
        ApiCredentialTest::detail::BuildPolishProbeRequest(Value(request, "model"), Value(request, "prompt")),
        ApiCredentialTest::detail::kProbeTimeoutMs, {}, ChatProtocol::ProxyModeForcesDirect(Value(request, "proxy")));
    if (!fetched.content)
        return {false, "测试失败：" + ChatCompletions::DescribeFailure(fetched.failure, fetched.detail)};
    return {true, "连接成功，接口地址和模型配置有效。"};
}
} // namespace

Result Run(const Request &request)
{
    if (request.service == "ai.assistant")
        return TestAssistant(request);
    if (request.service == "ai.service")
        return TestPolish(request);
    return {false, "不支持的配置测试类型。"};
}

ModelListResult FetchModels(const Request &request)
{
    // 「AI 联想」页和「AI 服务」页的「查询模型」走同一条路：模型清单只取决于服务商、接口地址和 Token。
    if (request.service != "ai.assistant" && request.service != "ai.service")
        return {false, "不支持的模型列表类型。", {}};
    const ChatProtocol::Kind kind = ChatProtocol::KindOfProvider(Value(request, "provider"));
    const std::string endpoint = Value(request, "endpoint");
    const std::string token = Value(request, "token");
    // 「查询模型」和正式请求、测试连接用同一个每功能代理选择：config 里带 proxy = none | global。
    const bool direct = ChatProtocol::ProxyModeForcesDirect(Value(request, "proxy"));
    if (ChatProtocol::NormalizeEndpoint(kind, endpoint).empty())
        return {false, kEndpointHint, {}};
    const std::string url = ChatProtocol::ModelsEndpoint(kind, endpoint);
    if (url.empty())
    {
        // 地址不是以 /chat/completions、/messages 这类标准末段结尾，或者带着查询串，猜不出清单在哪。
        return {false, std::string("无法从这个接口地址推出模型列表地址。") + kTypeModelHint, {}};
    }

    HttpResponse response;
    if (kind == ChatProtocol::Kind::Claude)
    {
        // Anthropic 的清单是分页的，默认一页 20 个。先要一大页；不认这个参数的兼容网关再按原地址要一次。
        response = Get(kind, url + "?limit=1000", token, direct);
        if (response.code == CURLE_OK && response.status >= 400 && response.status < 500 && response.status != 401 &&
            response.status != 403)
            response = Get(kind, url, token, direct);
    }
    else
    {
        response = Get(kind, url, token, direct);
    }
    if (!Succeeded(response))
        return {false, "查询模型失败：" + ErrorDetail(response) + "。" + kTypeModelHint, {}};

    std::vector<std::string> models = ChatProtocol::ParseModelIds(response.body);
    models.erase(std::remove_if(models.begin(), models.end(), [](const std::string &id) { return id.empty(); }),
                 models.end());
    if (models.empty())
        return {false, std::string("服务没有返回可用的模型列表。") + kTypeModelHint, {}};
    std::sort(models.begin(), models.end());
    models.erase(std::unique(models.begin(), models.end()), models.end());
    return {true, "获取成功", std::move(models)};
}
} // namespace ApiCredentialTest
