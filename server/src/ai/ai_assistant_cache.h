#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace AiAssistant::detail
{
class SuggestionCache
{
  public:
    static constexpr std::size_t kMaxEntries = 128;

    // 一次回复里的全部候选（按模型给的顺序），候选窗的 AI 行按 candidate_limit 取前几条。
    std::optional<std::vector<std::string>> Find(const std::string &key) const;
    void Store(std::string key, std::vector<std::string> candidates);
    void Clear();
    std::size_t Size() const;

  private:
    std::unordered_map<std::string, std::vector<std::string>> entries_;
};
} // namespace AiAssistant::detail
