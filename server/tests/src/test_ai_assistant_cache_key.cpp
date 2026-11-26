#include "ai/ai_assistant_cache_key.h"
#include "tests/includes/test_framework.h"

namespace
{
AiAssistant::Request MakeRequest()
{
    AiAssistant::Request request;
    request.pinyin_segments = {"shang", "hai"};
    request.context = "我准备去";
    request.config.provider = "openai";
    request.config.endpoint = "http://192.168.1.10:8000/v1/chat/completions";
    request.config.model = "example-model";
    request.config.prompt = "Return the best candidate.";
    request.config.candidate_limit = 3;
    return request;
}
} // namespace

TEST_CASE(ai_suggestion_cache_hits_for_the_same_semantic_request)
{
    const auto request = MakeRequest();
    const auto same_request = request;

    REQUIRE(AiAssistant::detail::BuildSuggestionCacheKey(request) ==
            AiAssistant::detail::BuildSuggestionCacheKey(same_request));
}

TEST_CASE(ai_suggestion_cache_misses_when_context_changes)
{
    const auto request = MakeRequest();
    auto changed_request = request;
    changed_request.context = "他受到了严重";

    REQUIRE(AiAssistant::detail::BuildSuggestionCacheKey(request) !=
            AiAssistant::detail::BuildSuggestionCacheKey(changed_request));
}

TEST_CASE(ai_suggestion_cache_misses_when_prompt_changes)
{
    const auto request = MakeRequest();
    auto changed_request = request;
    changed_request.config.prompt = "Prefer place names.";

    REQUIRE(AiAssistant::detail::BuildSuggestionCacheKey(request) !=
            AiAssistant::detail::BuildSuggestionCacheKey(changed_request));
}

// 换了服务商、地址、模型或输出格式，旧结果都不能再用：它们决定了请求发给谁、长什么样。
TEST_CASE(ai_suggestion_cache_misses_when_the_target_changes)
{
    const auto request = MakeRequest();
    auto other_provider = request;
    other_provider.config.provider = "claude";
    auto other_endpoint = request;
    other_endpoint.config.endpoint = "http://192.168.1.11:8000/v1/chat/completions";
    auto other_model = request;
    other_model.config.model = "another-model";
    auto other_json_mode = request;
    other_json_mode.config.json_mode = "force";
    for (const auto &changed : {other_provider, other_endpoint, other_model, other_json_mode})
    {
        REQUIRE(AiAssistant::detail::BuildSuggestionCacheKey(request) !=
                AiAssistant::detail::BuildSuggestionCacheKey(changed));
    }
}

// Token 不进缓存键：键会留在内存里的哈希表中，不该带着凭据。
TEST_CASE(ai_suggestion_cache_key_does_not_contain_the_token)
{
    auto request = MakeRequest();
    request.config.token = "sk-secret-token";
    REQUIRE(AiAssistant::detail::BuildSuggestionCacheKey(request).find("sk-secret-token") == std::string::npos);
}

TEST_CASE(ai_suggestion_cache_key_tolerates_invalid_utf8)
{
    auto request = MakeRequest();
    request.context = std::string("\xE6\x88", 2);
    request.config.prompt = std::string("\xFF", 1);

    REQUIRE(!AiAssistant::detail::BuildSuggestionCacheKey(request).empty());
}

TEST_CASE(ai_suggestion_cache_misses_when_candidate_limit_changes)
{
    const auto request = MakeRequest();
    auto changed_request = request;
    changed_request.config.candidate_limit = 1;

    REQUIRE(AiAssistant::detail::BuildSuggestionCacheKey(request) !=
            AiAssistant::detail::BuildSuggestionCacheKey(changed_request));
}
