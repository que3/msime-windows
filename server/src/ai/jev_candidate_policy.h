#pragma once

// 兼容垫片，不是功能。「从候选里挑」（Jev）模式已经整个删除：服务商只剩 openai / claude，配置加载时
// 其它 id 一律归一成 openai，所以 provider 再也不会是 "jev"，这里的函数没有任何路径能调到。
// 文件还留着，只因为 src/ipc/event_listener*.cpp 仍然 include 它并引用这四个名字；那几个文件正由
// 别的改动（候选翻译、云候选、AI 行）同时在改，这里不去碰。等 ipc 里 provider == "jev" 的分支、
// ClearJevSelection / RefreshJevSelection / JevSelectionWord 和 〔Jev〕 徽标删掉之后，把本文件和
// AiAssistant::Request::candidates 一起删除。
#include "engine/core/word_item.h"
#include "engine/core/input_session_types.h"
#include "engine/common/helpcode_utils.h"
#include "ipc/traditional_variant_expansion_policy.h"
#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace Jev
{
inline bool SameQuery(const metasequoia::OnlineQuery &, const metasequoia::OnlineQuery &)
{
    return false;
}

inline bool IsPoolSource(const WordItem &)
{
    return false;
}

inline std::vector<std::string> CandidatePool(const std::vector<WordItem> &, size_t)
{
    return {};
}

inline bool Promote(std::vector<WordItem> &, const std::string &)
{
    return false;
}
} // namespace Jev
