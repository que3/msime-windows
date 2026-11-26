#include "chat_protocol.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <exception>
#include <utility>

namespace
{
std::string_view Trim(std::string_view text)
{
    const auto is_space = [](char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; };
    while (!text.empty() && is_space(text.front()))
        text.remove_prefix(1);
    while (!text.empty() && is_space(text.back()))
        text.remove_suffix(1);
    return text;
}

std::string Lower(std::string_view text)
{
    std::string lower(text);
    for (char &ch : lower)
    {
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
    }
    return lower;
}

bool EndsWith(std::string_view text, std::string_view suffix)
{
    return text.size() >= suffix.size() && text.substr(text.size() - suffix.size()) == suffix;
}

// 返回 scheme://host[:port] 之后的路径起点；不是 http(s) 地址时返回 npos。
size_t PathStart(std::string_view url)
{
    const std::string lower = Lower(url.substr(0, (std::min)(url.size(), size_t{8})));
    size_t authority = std::string_view::npos;
    if (lower.rfind("http://", 0) == 0)
        authority = 7;
    else if (lower.rfind("https://", 0) == 0)
        authority = 8;
    if (authority == std::string_view::npos || authority >= url.size())
        return std::string_view::npos;
    const size_t slash = url.find('/', authority);
    return slash == std::string_view::npos ? url.size() : slash;
}

// o 系列与 GPT-5 之后的推理模型不接受 max_tokens，只认 max_completion_tokens。
bool UsesCompletionTokenLimit(std::string_view model)
{
    const std::string lower = Lower(model);
    const std::string_view name = lower;
    const auto has_family = [name](std::string_view family) {
        return name == family || (name.size() > family.size() && name.substr(0, family.size()) == family &&
                                  (name[family.size()] == '-' || name[family.size()] == '.'));
    };
    if (has_family("gpt-5") || has_family("gpt-6"))
        return true;
    return name.size() >= 2 && name.front() == 'o' && name[1] >= '1' && name[1] <= '9' &&
           (name.size() == 2 || name[2] == '-');
}

std::string ErrorMessage(const nlohmann::json &root)
{
    if (!root.is_object())
        return {};
    if (root.contains("error"))
    {
        const auto &error = root.at("error");
        if (error.is_object() && error.contains("message") && error.at("message").is_string())
            return error.at("message").get<std::string>();
        if (error.is_string())
            return error.get<std::string>();
    }
    for (const char *key : {"message", "detail"})
    {
        if (root.contains(key) && root.at(key).is_string())
            return root.at(key).get<std::string>();
    }
    return {};
}

// 提示词和用户文本是自由文本，上文还可能在多字节字符中间被截断。请求体在没有 try 的工作线程里
// 构造，非法 UTF-8 替换成 U+FFFD，而不是让 dump 抛异常。
std::string Dump(const nlohmann::json &body)
{
    return body.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

constexpr char kTruncatedBeforeText[] = "输出上限用完了还没有正文，模型可能把额度花在了思考上";

std::string StringField(const nlohmann::json &object, const char *key)
{
    if (object.is_object() && object.contains(key) && object.at(key).is_string())
        return object.at(key).get<std::string>();
    return {};
}

void SetError(std::string *error, std::string text)
{
    if (error != nullptr)
        *error = std::move(text);
}

// content 既可能是字符串，也可能是 [{"type":"text","text":"..."}] 这样的分段数组。
std::optional<std::string> TextOfContent(const nlohmann::json &content)
{
    if (content.is_string())
        return content.get<std::string>();
    if (!content.is_array())
        return std::nullopt;
    std::string text;
    bool found = false;
    for (const auto &part : content)
    {
        if (!part.is_object() || !part.contains("text") || !part.at("text").is_string())
            continue;
        if (part.contains("type") && part.at("type").is_string() && part.at("type").get<std::string>() != "text")
            continue;
        text += part.at("text").get<std::string>();
        found = true;
    }
    return found ? std::optional<std::string>(text) : std::nullopt;
}
} // namespace

namespace ChatProtocol
{
bool IsKnownProvider(std::string_view provider)
{
    const std::string id = Lower(Trim(provider));
    return id == kProviderOpenAi || id == kProviderClaude;
}

Kind KindOfProvider(std::string_view provider)
{
    return Lower(Trim(provider)) == kProviderClaude ? Kind::Claude : Kind::OpenAi;
}

const char *ProviderOfKind(Kind kind)
{
    return kind == Kind::Claude ? kProviderClaude : kProviderOpenAi;
}

std::string NormalizeProvider(std::string_view provider)
{
    return ProviderOfKind(KindOfProvider(provider));
}

std::string NormalizeEndpoint(Kind kind, std::string_view endpoint)
{
    const std::string_view trimmed = Trim(endpoint);
    const size_t path_start = PathStart(trimmed);
    if (path_start == std::string_view::npos)
        return {};
    // 带查询串或片段的地址是用户刻意写的（Azure 的 api-version 等），不去猜。
    if (trimmed.find_first_of("?#") != std::string_view::npos)
        return std::string(trimmed);

    const std::string_view leaf = kind == Kind::Claude ? "/messages" : "/chat/completions";
    std::string url(trimmed);
    while (url.size() > path_start && url.back() == '/')
        url.pop_back();
    const std::string_view path = std::string_view(url).substr((std::min)(path_start, url.size()));
    if (path.empty())
        return url + "/v1" + std::string(leaf);
    if (EndsWith(Lower(path), "/v1"))
        return url + std::string(leaf);
    return url;
}

std::string ModelsEndpoint(Kind kind, std::string_view endpoint)
{
    std::string url = NormalizeEndpoint(kind, endpoint);
    if (url.empty() || url.find_first_of("?#") != std::string::npos)
        return {};
    const std::string lower = Lower(url);
    for (const std::string_view leaf : {std::string_view("/chat/completions"), std::string_view("/messages"),
                                        std::string_view("/completions"), std::string_view("/responses")})
    {
        if (EndsWith(lower, leaf))
            return url.substr(0, url.size() - leaf.size()) + "/models";
    }
    return {};
}

std::string UsableToken(std::string_view token)
{
    const std::string_view secret = Trim(token);
    if (secret.empty())
        return {};
    if (secret.front() == '<' && secret.back() == '>')
        return {};
    if (secret.substr(0, 11) == "FAKESECRET_")
        return {};
    return std::string(secret);
}

std::vector<std::string> RequestHeaders(Kind kind, std::string_view token)
{
    const std::string secret = UsableToken(token);
    std::vector<std::string> headers;
    if (kind == Kind::Claude)
    {
        if (!secret.empty())
            headers.push_back("x-api-key: " + secret);
        headers.push_back(std::string("anthropic-version: ") + kAnthropicVersion);
        return headers;
    }
    if (!secret.empty())
        headers.push_back("Authorization: Bearer " + secret);
    return headers;
}

std::string BuildBody(Kind kind, const Request &request)
{
    nlohmann::json body;
    body["model"] = request.model;
    body["stream"] = false;
    if (kind == Kind::Claude)
    {
        body["max_tokens"] = request.max_tokens > 0 ? request.max_tokens : kClaudeDefaultMaxTokens;
        if (!request.system.empty())
            body["system"] = request.system;
        body["messages"] = nlohmann::json::array({{{"role", "user"}, {"content", request.user}}});
        return Dump(body);
    }

    nlohmann::json messages = nlohmann::json::array();
    if (!request.system.empty())
        messages.push_back({{"role", "system"}, {"content", request.system}});
    messages.push_back({{"role", "user"}, {"content", request.user}});
    body["messages"] = std::move(messages);
    if (request.max_tokens > 0)
        body[UsesCompletionTokenLimit(request.model) ? "max_completion_tokens" : "max_tokens"] = request.max_tokens;
    if (request.json_object)
        body["response_format"] = {{"type", "json_object"}};
    return Dump(body);
}

std::optional<std::string> ParseReply(Kind kind, std::string_view body, std::string *error)
{
    nlohmann::json root;
    try
    {
        root = nlohmann::json::parse(body);
    }
    catch (const std::exception &)
    {
        SetError(error, "响应不是合法的 JSON");
        return std::nullopt;
    }
    if (!root.is_object())
    {
        SetError(error, "响应不是 JSON 对象");
        return std::nullopt;
    }

    try
    {
        if (kind == Kind::Claude)
        {
            if (root.contains("content"))
            {
                if (auto text = TextOfContent(root.at("content")))
                    return text;
            }
            // 没有正文时先看停止原因：这两种都是 200 响应，光说「没有 content」用户无从下手。
            const std::string stop_reason = StringField(root, "stop_reason");
            if (stop_reason == "max_tokens")
            {
                SetError(error, kTruncatedBeforeText);
                return std::nullopt;
            }
            if (stop_reason == "refusal")
            {
                SetError(error, "模型拒绝了这次请求");
                return std::nullopt;
            }
            const std::string message = ErrorMessage(root);
            SetError(error, message.empty() ? "响应里没有 content[].text" : message);
            return std::nullopt;
        }

        if (root.contains("choices") && root.at("choices").is_array() && !root.at("choices").empty())
        {
            const auto &choice = root.at("choices").at(0);
            std::optional<std::string> text;
            if (choice.is_object() && choice.contains("message") && choice.at("message").is_object() &&
                choice.at("message").contains("content"))
            {
                text = TextOfContent(choice.at("message").at("content"));
            }
            // 推理模型的思考也算在输出上限里：额度用完时 content 是空串或 null，finish_reason 是 length。
            if ((!text || text->empty()) && choice.is_object() && StringField(choice, "finish_reason") == "length")
            {
                SetError(error, kTruncatedBeforeText);
                return std::nullopt;
            }
            if (text)
                return text;
            SetError(error, "响应里没有 choices[0].message.content");
            return std::nullopt;
        }
    }
    catch (const std::exception &)
    {
    }
    const std::string message = ErrorMessage(root);
    SetError(error, message.empty() ? "响应里没有 choices" : message);
    return std::nullopt;
}

std::string ParseErrorMessage(std::string_view body)
{
    const nlohmann::json root = nlohmann::json::parse(body, nullptr, false);
    return root.is_discarded() ? std::string() : ErrorMessage(root);
}

std::vector<std::string> ParseModelIds(std::string_view body)
{
    std::vector<std::string> ids;
    try
    {
        const auto root = nlohmann::json::parse(body);
        const nlohmann::json *list = nullptr;
        const char *field = "id";
        if (root.is_object() && root.contains("data") && root.at("data").is_array())
        {
            list = &root.at("data");
        }
        else if (root.is_object() && root.contains("models") && root.at("models").is_array())
        {
            list = &root.at("models");
            field = "name";
        }
        else if (root.is_array())
        {
            list = &root;
        }
        if (list == nullptr)
            return ids;
        for (const auto &entry : *list)
        {
            if (entry.is_string())
                ids.push_back(entry.get<std::string>());
            else if (entry.is_object() && entry.contains(field) && entry.at(field).is_string())
                ids.push_back(entry.at(field).get<std::string>());
            else if (entry.is_object() && entry.contains("id") && entry.at("id").is_string())
                ids.push_back(entry.at("id").get<std::string>());
        }
    }
    catch (const std::exception &)
    {
        ids.clear();
    }
    return ids;
}

std::string StripReasoning(std::string_view text)
{
    constexpr std::string_view kOpen = "<think>";
    constexpr std::string_view kClose = "</think>";
    std::string result;
    size_t position = 0;
    while (position < text.size())
    {
        const size_t open = text.find(kOpen, position);
        if (open == std::string_view::npos)
        {
            result.append(text.substr(position));
            break;
        }
        result.append(text.substr(position, open - position));
        const size_t close = text.find(kClose, open + kOpen.size());
        if (close == std::string_view::npos)
            break;
        position = close + kClose.size();
    }
    const std::string_view trimmed = Trim(result);
    return std::string(trimmed);
}
} // namespace ChatProtocol
