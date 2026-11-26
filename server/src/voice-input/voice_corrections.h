#pragma once

// 语音输入的纠正词：用户自己维护的一张「识别成 A 时自动改成 B」的表。Server 在出字的三个位置
// （识别中的文字、识别最终文本、润色结果）套用它，设置页负责增删与导入导出，两个进程都链接这个模块。
//
// 文件 <DataDir>\voice_corrections.txt，UTF-8（读时容忍 BOM），每行 `错词<Tab>正词`；`#` 开头的行是
// 注释，空行忽略。除引擎的 data_path.h 外没有任何依赖，全部可以脱离 Server 单测。

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace VoiceCorrections
{
struct Entry
{
    std::string from; // 识别成的词
    std::string to;   // 改成的词；可以为空（把这个词删掉）
};

// 一张表最多这么多条；from / to 各自最多这么多个字符（按 Unicode 码点算）。
inline constexpr std::size_t kMaxEntries = 5000;
inline constexpr std::size_t kMaxSideCodePoints = 64;

// 一条纠正词能不能进表：from 非空、from 与 to 不相同、两侧都不超过 kMaxSideCodePoints 个码点、
// 都不含控制字符（Tab、换行会破坏文件格式）。
bool IsValidEntry(const Entry &entry);

// 解析用户粘贴或从文件读入的导入文本，每行一条。
// 分隔符按这个顺序认：Tab、`->`、`=>`、`→`、`=`——一行里有 Tab 就用 Tab，没有再找 `->`，依此类推；
// 选定的那种分隔符取它第一次出现的位置，之后的内容全部归 to。这样导出的 Tab 文件里 from 带 `=` 或
// `->` 也能原样导回。两侧去空白（含全角空格）；行首的缩进、行尾多出来的 Tab 不算分隔符，唯一的例外是
// 文件格式里 to 为空的行 `错词<Tab>`。`#` 开头的行与空行忽略。
// 没有分隔符的行、以及不满足 IsValidEntry 的行拒收，原样（去掉首尾空白后）记进 rejected。
// 返回值按出现顺序，不去重；交给 Merge 去重。
std::vector<Entry> ParseText(std::string_view text, std::vector<std::string> *rejected = nullptr);

enum class Mode
{
    Append,  // 新增：保留已有；同一个 from 以新的为准
    Replace, // 覆盖：清空后只留 incoming
};

// 合并两张表。结果里 from 不重复（ASCII 字母不分大小写，与 Apply 的匹配口径一致），不合法的条目
// 丢弃，最多 kMaxEntries 条（超出的部分丢弃）。
// Append：existing 的顺序不变，被 incoming 覆盖的条目原位更新，新的 from 依次接在后面。
// Replace：只留 incoming；incoming 里重复的 from 以最后一次出现的为准。
std::vector<Entry> Merge(const std::vector<Entry> &existing, const std::vector<Entry> &incoming, Mode mode);

// <DataDir>\voice_corrections.txt
std::filesystem::path FilePath();
// 文件内容：一行注释说明，然后每行 `from<Tab>to`。Save 写的、设置页「导出」存的都是这一份。
std::string Serialize(const std::vector<Entry> &entries);
// 读文件。文件不存在或读不了返回空表。经过与 Merge(…, Replace) 相同的去重与上限。
std::vector<Entry> Load();
// 先写同目录的临时文件再原子替换，中途失败不会留下半截文件。条目先按 Merge(…, Replace) 规整。
bool Save(const std::vector<Entry> &entries);

// 套用纠正词：从左到右扫一趟，每个位置取能匹配的最长 from 换成对应的 to；换上去的文字不再参与
// 后面的匹配。ASCII 字母不分大小写，其余按字节精确比较。
// from 以 ASCII 字母或数字开头（结尾）时，匹配处的前（后）一个字符不能也是 ASCII 字母或数字：
// 「ai → AI」不会把 main 改成 mAIn。中文等非 ASCII 文字没有这个限制。
// to 里本身含着 from 的条目（「杉 → 水杉」）不会改已经是 to 的地方：原文里的「水杉」保持原样，
// 所以同一张表套两遍和套一遍结果相同——润色之后的文本会再套一遍，靠的就是这一点。
std::string Apply(std::string_view text, const std::vector<Entry> &entries);

// 用磁盘上当前的表套用。表带缓存，文件的大小或修改时间变了才重读；线程安全，可以在识别回调线程上
// 频繁调用。没有文件或表为空时原样返回。
std::string ApplyCurrent(std::string_view text);
} // namespace VoiceCorrections
