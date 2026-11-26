// 语音纠正词（voice-input/voice_corrections.*）：导入文本的解析与拒收、两种合并、套用规则，以及
// 文件读写与 ApplyCurrent 的缓存。数据目录指到临时目录，不碰真实的用户数据。
#include "voice-input/voice_corrections.h"

#include "tests/includes/test_framework.h"

#include <Windows.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace
{
using VoiceCorrections::Entry;
using VoiceCorrections::Mode;

bool operator==(const Entry &a, const Entry &b)
{
    return a.from == b.from && a.to == b.to;
}

std::string Repeat(const std::string &unit, std::size_t count)
{
    std::string text;
    for (std::size_t i = 0; i < count; ++i)
        text += unit;
    return text;
}

// 把 <DataDir> 指到一个空的临时目录，析构时恢复原值并删掉目录。
struct TempDataDir
{
    TempDataDir()
    {
        wchar_t previous[32768] = {};
        const DWORD length = GetEnvironmentVariableW(L"METASEQUOIA_IME_DATA_DIR", previous, 32768);
        had_previous = length > 0 && length < 32768;
        if (had_previous)
            previous_value.assign(previous, length);
        wchar_t temp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, temp);
        // 中文和空格：数据目录在真实机器上常常就是这样的路径。
        const std::wstring unique = std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
        path = std::filesystem::path(temp) / (L"msime 纠正词测试-" + unique);
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
        _wputenv_s(L"METASEQUOIA_IME_DATA_DIR", path.c_str());
    }
    ~TempDataDir()
    {
        _wputenv_s(L"METASEQUOIA_IME_DATA_DIR", had_previous ? previous_value.c_str() : L"");
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
    std::filesystem::path path;
    bool had_previous = false;
    std::wstring previous_value;
};

void WriteFile(const std::filesystem::path &path, const std::string &text)
{
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(text.data(), static_cast<std::streamsize>(text.size()));
}
} // namespace

TEST_CASE(voice_corrections_parse_recognizes_every_separator)
{
    std::vector<std::string> rejected;
    const auto entries = VoiceCorrections::ParseText("建全\t健全\n"
                                                     "cloud code -> Claude Code\n"
                                                     "open ai => OpenAI\n"
                                                     "水衫 → 水杉\n"
                                                     "吉他哈布=GitHub\n",
                                                     &rejected);
    REQUIRE(rejected.empty());
    REQUIRE_EQ(entries.size(), std::size_t{5});
    REQUIRE(entries[0] == (Entry{"建全", "健全"}));
    REQUIRE(entries[1] == (Entry{"cloud code", "Claude Code"}));
    REQUIRE(entries[2] == (Entry{"open ai", "OpenAI"}));
    REQUIRE(entries[3] == (Entry{"水衫", "水杉"}));
    REQUIRE(entries[4] == (Entry{"吉他哈布", "GitHub"}));
}

TEST_CASE(voice_corrections_parse_separator_priority_and_first_occurrence)
{
    // Tab 优先：导出的文件里 from 带 = 或 -> 也能原样导回。
    auto entries = VoiceCorrections::ParseText("a=b\tc\nx -> y\tz\n");
    REQUIRE_EQ(entries.size(), std::size_t{2});
    REQUIRE(entries[0] == (Entry{"a=b", "c"}));
    REQUIRE(entries[1] == (Entry{"x -> y", "z"}));

    // => 不会被当成 = 加一个多余的 >；-> 排在 = 前面。
    entries = VoiceCorrections::ParseText("a => b\nk=v -> w\n");
    REQUIRE_EQ(entries.size(), std::size_t{2});
    REQUIRE(entries[0] == (Entry{"a", "b"}));
    REQUIRE(entries[1] == (Entry{"k=v", "w"}));

    // 同一种分隔符取第一次出现的位置，后面的都归 to。
    entries = VoiceCorrections::ParseText("a -> b -> c\nk = v = w\n");
    REQUIRE_EQ(entries.size(), std::size_t{2});
    REQUIRE(entries[0] == (Entry{"a", "b -> c"}));
    REQUIRE(entries[1] == (Entry{"k", "v = w"}));
}

TEST_CASE(voice_corrections_parse_trims_and_skips_comments)
{
    std::vector<std::string> rejected;
    const auto entries = VoiceCorrections::ParseText("\xEF\xBB\xBF# 注释行\r\n"
                                                     "\r\n"
                                                     "   \r\n"
                                                     "  # 缩进的注释\r\n"
                                                     "  建全  ->  健全  \r\n"
                                                     "\xE3\x80\x80水衫\xE3\x80\x80→\xE3\x80\x80水杉\xE3\x80\x80\r\n"
                                                     "\t缩进 -> 所进\t\r\n"
                                                     "末行没有换行=也能读",
                                                     &rejected);
    REQUIRE(rejected.empty());
    REQUIRE_EQ(entries.size(), std::size_t{4});
    REQUIRE(entries[3] == (Entry{"末行没有换行", "也能读"}));
    REQUIRE(entries[0] == (Entry{"建全", "健全"}));
    REQUIRE(entries[1] == (Entry{"水衫", "水杉"}));
    // 行首的缩进、行尾多出来的 Tab 不算分隔符。
    REQUIRE(entries[2] == (Entry{"缩进", "所进"}));
}

TEST_CASE(voice_corrections_parse_rejects_invalid_lines)
{
    const std::string limit = Repeat("字", VoiceCorrections::kMaxSideCodePoints);
    const std::string too_long = limit + "字";
    std::vector<std::string> rejected;
    const auto entries = VoiceCorrections::ParseText(" -> 没有错词\n"
                                                     "相同 -> 相同\n"
                                                     "没有分隔符的一行\n" +
                                                         too_long + " -> 短\n" + "短 -> " + too_long + "\n" + limit +
                                                         " -> 刚好\n" + "刚好二 -> " + limit + "\n",
                                                     &rejected);
    REQUIRE_EQ(entries.size(), std::size_t{2});
    REQUIRE_EQ(entries[0].from, limit); // 64 个码点正好可以
    REQUIRE_EQ(entries[1].to, limit);
    REQUIRE_EQ(rejected.size(), std::size_t{5});
    REQUIRE_EQ(rejected[0], std::string("-> 没有错词"));
    REQUIRE_EQ(rejected[1], std::string("相同 -> 相同"));
    REQUIRE_EQ(rejected[2], std::string("没有分隔符的一行"));
    // rejected 可以不传。
    REQUIRE(VoiceCorrections::ParseText("相同=相同\n").empty());
}

TEST_CASE(voice_corrections_parse_accepts_empty_replacement)
{
    // 「把这个词删掉」：to 为空。文件格式写成 `错词<Tab>`，导入时也认 `错词 ->`。
    const auto entries = VoiceCorrections::ParseText("嗯嗯\t\n那个 ->\n");
    REQUIRE_EQ(entries.size(), std::size_t{2});
    REQUIRE(entries[0] == (Entry{"嗯嗯", ""}));
    REQUIRE(entries[1] == (Entry{"那个", ""}));
}

TEST_CASE(voice_corrections_entry_validity)
{
    REQUIRE(VoiceCorrections::IsValidEntry({"a", "b"}));
    REQUIRE(VoiceCorrections::IsValidEntry({"gpt", "GPT"})); // 只改大小写也是一条有效的纠正
    REQUIRE(!VoiceCorrections::IsValidEntry({"", "b"}));
    REQUIRE(!VoiceCorrections::IsValidEntry({"a", "a"}));
    REQUIRE(!VoiceCorrections::IsValidEntry({"a\tb", "c"})); // Tab 会破坏文件格式
    REQUIRE(!VoiceCorrections::IsValidEntry({"a", "b\nc"}));
}

TEST_CASE(voice_corrections_merge_append_prefers_incoming)
{
    const std::vector<Entry> existing = {{"建全", "健全"}, {"gpt", "GPT"}, {"水衫", "水杉"}};
    const std::vector<Entry> incoming = {{"GPT", "ChatGPT"}, {"新词", "心词"}, {"建全", "键全"}};
    const auto merged = VoiceCorrections::Merge(existing, incoming, Mode::Append);
    REQUIRE_EQ(merged.size(), std::size_t{4});
    // 已有条目顺序不变，被覆盖的原位更新（from 不分 ASCII 大小写，与套用时的匹配口径一致）。
    REQUIRE(merged[0] == (Entry{"建全", "键全"}));
    REQUIRE(merged[1] == (Entry{"GPT", "ChatGPT"}));
    REQUIRE(merged[2] == (Entry{"水衫", "水杉"}));
    REQUIRE(merged[3] == (Entry{"新词", "心词"}));
}

TEST_CASE(voice_corrections_merge_replace_keeps_only_incoming)
{
    const std::vector<Entry> existing = {{"建全", "健全"}, {"水衫", "水杉"}};
    const std::vector<Entry> incoming = {{"a", "1"},   {"b", "2"},   {"A", "3"},
                                         {"", "无效"}, {"同", "同"}, {" c ", " 4 "}};
    const auto merged = VoiceCorrections::Merge(existing, incoming, Mode::Replace);
    REQUIRE_EQ(merged.size(), std::size_t{3});
    REQUIRE(merged[0] == (Entry{"A", "3"})); // 重复的 from 以最后一次出现的为准
    REQUIRE(merged[1] == (Entry{"b", "2"}));
    REQUIRE(merged[2] == (Entry{"c", "4"})); // 两侧空白去掉
    REQUIRE(VoiceCorrections::Merge(existing, {}, Mode::Replace).empty());
    REQUIRE_EQ(VoiceCorrections::Merge(existing, {}, Mode::Append).size(), std::size_t{2});
}

TEST_CASE(voice_corrections_merge_caps_the_table)
{
    std::vector<Entry> many;
    for (std::size_t i = 0; i < VoiceCorrections::kMaxEntries + 25; ++i)
        many.push_back({"w" + std::to_string(i), "x"});
    const auto capped = VoiceCorrections::Merge({}, many, Mode::Replace);
    REQUIRE_EQ(capped.size(), VoiceCorrections::kMaxEntries);
    // 表满之后，已有的 from 仍然可以被更新，新的 from 进不来。
    const auto updated = VoiceCorrections::Merge(capped, {{"w0", "y"}, {"brand-new", "z"}}, Mode::Append);
    REQUIRE_EQ(updated.size(), VoiceCorrections::kMaxEntries);
    REQUIRE_EQ(updated.front().to, std::string("y"));
}

TEST_CASE(voice_corrections_apply_takes_longest_match)
{
    const std::vector<Entry> entries = {{"水", "氵"}, {"水衫", "水杉"}, {"水衫输入法", "水杉输入法！"}};
    REQUIRE_EQ(VoiceCorrections::Apply("水衫输入法", entries), std::string("水杉输入法！"));
    REQUIRE_EQ(VoiceCorrections::Apply("水衫很好", entries), std::string("水杉很好"));
    REQUIRE_EQ(VoiceCorrections::Apply("喝水", entries), std::string("喝氵"));
    // 表里的顺序不影响「取最长」。
    const std::vector<Entry> reversed = {{"水衫输入法", "水杉输入法！"}, {"水衫", "水杉"}, {"水", "氵"}};
    REQUIRE_EQ(VoiceCorrections::Apply("水衫输入法", reversed), std::string("水杉输入法！"));
}

TEST_CASE(voice_corrections_apply_does_not_rescan_replacements)
{
    // 换上去的 b 不会再被 b → c 改掉；后面原文里的 b 照常处理。
    const std::vector<Entry> chain = {{"甲", "乙"}, {"乙", "丙"}};
    REQUIRE_EQ(VoiceCorrections::Apply("甲乙甲", chain), std::string("乙丙乙"));
    // 替换结果里带着自己的 from 也不会无限展开。
    const std::vector<Entry> growing = {{"好", "好好"}};
    REQUIRE_EQ(VoiceCorrections::Apply("你好", growing), std::string("你好好"));
    // 替换结果与后面的原文拼起来恰好是另一条的 from，同样不触发。
    const std::vector<Entry> seam = {{"甲", "丙"}, {"丙丁", "X"}};
    REQUIRE_EQ(VoiceCorrections::Apply("甲丁", seam), std::string("丙丁"));
}

// to 里含着 from 的条目：已经是改好的样子的地方不再改，所以整张表套两遍和套一遍一样。
// Server 对润色之后的文本会再套一遍，不能把第一遍的结果又展开一次。
TEST_CASE(voice_corrections_apply_is_idempotent_for_self_containing_entries)
{
    const std::vector<Entry> entries = {{"杉", "水杉"}, {"北京", "北京市"}, {"gpt", "ChatGPT"}, {"建全", "健全"}};
    const std::string raw = "杉树在北京，gpt 说制度建全";
    const std::string once = VoiceCorrections::Apply(raw, entries);
    REQUIRE_EQ(once, std::string("水杉树在北京市，ChatGPT 说制度健全"));
    REQUIRE_EQ(VoiceCorrections::Apply(once, entries), once);
    // 原文本来就对的地方也不动。
    REQUIRE_EQ(VoiceCorrections::Apply("水杉与北京市", entries), std::string("水杉与北京市"));
    // 只改大小写的条目：写法已经对的不动，其余大小写的照常改（判断「已经改好」要逐字节相同）。
    REQUIRE_EQ(VoiceCorrections::Apply("GitHub github GITHUB", {{"github", "GitHub"}}),
               std::string("GitHub GitHub GitHub"));
    // 只是碰巧挨着同样的字、并不构成 to 的地方照常改。
    REQUIRE_EQ(VoiceCorrections::Apply("水边的杉", entries), std::string("水边的水杉"));
    REQUIRE_EQ(VoiceCorrections::Apply("北京人", entries), std::string("北京市人"));
}

TEST_CASE(voice_corrections_apply_ignores_ascii_case_only)
{
    const std::vector<Entry> entries = {{"github", "GitHub"}, {"Open AI", "OpenAI"}};
    REQUIRE_EQ(VoiceCorrections::Apply("去 GITHUB 看看 github 和 GitHub", entries),
               std::string("去 GitHub 看看 GitHub 和 GitHub"));
    REQUIRE_EQ(VoiceCorrections::Apply("open ai 的模型", entries), std::string("OpenAI 的模型"));
    // 非 ASCII 字符按字节精确比较：全角字母不等于半角字母。
    REQUIRE_EQ(VoiceCorrections::Apply("ｇｉｔｈｕｂ", entries), std::string("ｇｉｔｈｕｂ"));
}

TEST_CASE(voice_corrections_apply_matches_whole_ascii_words)
{
    const std::vector<Entry> entries = {{"ai", "AI"}, {"open ai", "OpenAI"}, {"v2", "V2"}};
    // 英文词中间的一段不动。
    REQUIRE_EQ(VoiceCorrections::Apply("main said ai is fine", entries), std::string("main said AI is fine"));
    REQUIRE_EQ(VoiceCorrections::Apply("open air", entries), std::string("open air"));
    REQUIRE_EQ(VoiceCorrections::Apply("rev2 v2 v20", entries), std::string("rev2 V2 v20"));
    // 紧挨着中文或标点不算在词中间。
    REQUIRE_EQ(VoiceCorrections::Apply("用ai写代码，ai。", entries), std::string("用AI写代码，AI。"));
    // 中文词没有这个限制。
    REQUIRE_EQ(VoiceCorrections::Apply("不健全", {{"健全", "建全"}}), std::string("不建全"));
}

TEST_CASE(voice_corrections_apply_is_utf8_safe)
{
    // 「一」(E4 B8 80) 与「丁」(E4 B8 81) 只差最后一个字节，不能错配；替换后的文字仍是完整的 UTF-8。
    const std::vector<Entry> entries = {{"一", "壹"}, {"😀", "[笑]"}, {"é", "e"}};
    REQUIRE_EQ(VoiceCorrections::Apply("丁一丁", entries), std::string("丁壹丁"));
    REQUIRE_EQ(VoiceCorrections::Apply("好😀café", entries), std::string("好[笑]cafe"));
    // 输入里有坏字节也照样往下走，不崩也不丢后面的内容。
    const std::string broken = std::string("\xE4\xB8") + "一";
    REQUIRE_EQ(VoiceCorrections::Apply(broken, entries), std::string("\xE4\xB8") + "壹");
}

TEST_CASE(voice_corrections_apply_empty_table_and_deletion)
{
    REQUIRE_EQ(VoiceCorrections::Apply("原样返回", {}), std::string("原样返回"));
    REQUIRE_EQ(VoiceCorrections::Apply("", {{"a", "b"}}), std::string());
    REQUIRE_EQ(VoiceCorrections::Apply("嗯嗯我觉得可以", {{"嗯嗯", ""}}), std::string("我觉得可以"));
}

TEST_CASE(voice_corrections_file_round_trip)
{
    TempDataDir data;
    REQUIRE(VoiceCorrections::FilePath() == data.path / "voice_corrections.txt");
    REQUIRE(VoiceCorrections::Load().empty());

    const std::vector<Entry> entries = {{"建全", "健全"}, {"a=b", "c -> d"}, {"嗯嗯", ""}, {"x -> y", "z"}};
    REQUIRE(VoiceCorrections::Save(entries));
    REQUIRE(!std::filesystem::exists(data.path / "voice_corrections.txt.tmp"));
    const auto loaded = VoiceCorrections::Load();
    REQUIRE_EQ(loaded.size(), entries.size());
    for (std::size_t i = 0; i < entries.size(); ++i)
        REQUIRE(loaded[i] == entries[i]);
    // 文件就是导出的格式：重新解析得到同一张表。
    REQUIRE_EQ(VoiceCorrections::ParseText(VoiceCorrections::Serialize(entries)).size(), entries.size());

    // 带 BOM、CRLF、注释和坏行的手写文件也能读。
    WriteFile(VoiceCorrections::FilePath(), "\xEF\xBB\xBF# 手写的\r\n建全\t健全\r\n坏行\r\n\r\n水衫\t水杉\r\n");
    const auto handwritten = VoiceCorrections::Load();
    REQUIRE_EQ(handwritten.size(), std::size_t{2});
    REQUIRE(handwritten[1] == (Entry{"水衫", "水杉"}));

    // 覆盖已有文件；Save 会先去重。
    REQUIRE(VoiceCorrections::Save({{"a", "1"}, {"A", "2"}}));
    const auto deduplicated = VoiceCorrections::Load();
    REQUIRE_EQ(deduplicated.size(), std::size_t{1});
    REQUIRE(deduplicated[0] == (Entry{"A", "2"}));
}

TEST_CASE(voice_corrections_apply_current_follows_the_file)
{
    TempDataDir data;
    // 没有文件：原样返回。
    REQUIRE_EQ(VoiceCorrections::ApplyCurrent("建全的制度"), std::string("建全的制度"));

    REQUIRE(VoiceCorrections::Save({{"建全", "健全"}}));
    REQUIRE_EQ(VoiceCorrections::ApplyCurrent("建全的制度"), std::string("健全的制度"));
    // 文件没变时走缓存，结果一致。
    REQUIRE_EQ(VoiceCorrections::ApplyCurrent("建全的制度"), std::string("健全的制度"));

    // 大小相同的改动（健全 → 键全，字节数不变）也要立刻生效：别的进程（设置页）就是这样改文件的。
    REQUIRE(VoiceCorrections::Save({{"建全", "键全"}}));
    REQUIRE_EQ(VoiceCorrections::ApplyCurrent("建全的制度"), std::string("键全的制度"));

    // 清空表、删掉文件都回到原样返回。
    REQUIRE(VoiceCorrections::Save({}));
    REQUIRE_EQ(VoiceCorrections::ApplyCurrent("建全的制度"), std::string("建全的制度"));
    REQUIRE(VoiceCorrections::Save({{"建全", "健全"}}));
    REQUIRE_EQ(VoiceCorrections::ApplyCurrent("建全的制度"), std::string("健全的制度"));
    std::filesystem::remove(VoiceCorrections::FilePath());
    REQUIRE_EQ(VoiceCorrections::ApplyCurrent("建全的制度"), std::string("建全的制度"));
    REQUIRE_EQ(VoiceCorrections::ApplyCurrent(""), std::string());
}

TEST_CASE(voice_corrections_apply_current_is_thread_safe)
{
    TempDataDir data;
    REQUIRE(VoiceCorrections::Save({{"建全", "健全"}}));
    std::atomic<bool> stop{false};
    std::atomic<int> wrong{0};
    std::vector<std::thread> readers;
    for (int i = 0; i < 4; ++i)
    {
        readers.emplace_back([&] {
            while (!stop.load())
            {
                // 读的一方要么看到旧表，要么看到新表，不会看到半截文件。
                const std::string result = VoiceCorrections::ApplyCurrent("建全");
                if (result != "健全" && result != "键全")
                    ++wrong;
            }
        });
    }
    for (int i = 0; i < 40; ++i)
    {
        // 读线程开着文件的时候也要能把新表换上去。
        REQUIRE(VoiceCorrections::Save({{"建全", i % 2 == 0 ? "键全" : "健全"}}));
    }
    stop = true;
    for (std::thread &reader : readers)
        reader.join();
    REQUIRE_EQ(wrong.load(), 0);
}
