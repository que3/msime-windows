#include "voice_corrections.h"

#include "engine/core/data_path.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>

#ifdef _WIN32
#include <Windows.h>
#endif

namespace VoiceCorrections
{
namespace
{
// 读文件的上限。5000 条、每侧 64 个字符的表不到 2 MiB；再大的文件不是这个功能写出来的。
constexpr std::uintmax_t kMaxFileBytes = 8u * 1024u * 1024u;

constexpr std::string_view kUtf8Bom = "\xEF\xBB\xBF";
constexpr std::string_view kIdeographicSpace = "\xE3\x80\x80"; // U+3000 全角空格
constexpr std::string_view kNoBreakSpace = "\xC2\xA0";         // U+00A0
constexpr std::string_view kRightArrow = "\xE2\x86\x92";       // U+2192 →

char FoldAscii(char ch)
{
    return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
}

std::string Fold(std::string_view text)
{
    std::string folded(text);
    std::transform(folded.begin(), folded.end(), folded.begin(), FoldAscii);
    return folded;
}

bool IsAsciiAlnum(char ch)
{
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

bool StartsWith(std::string_view text, std::string_view prefix)
{
    return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

bool EndsWith(std::string_view text, std::string_view suffix)
{
    return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// 首尾的空白：ASCII 空白，以及中文输入里常见的全角空格和不换行空格。
std::string_view Trim(std::string_view text)
{
    const auto is_ascii_space = [](char ch) {
        return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\v' || ch == '\f';
    };
    for (;;)
    {
        if (!text.empty() && is_ascii_space(text.front()))
            text.remove_prefix(1);
        else if (StartsWith(text, kIdeographicSpace))
            text.remove_prefix(kIdeographicSpace.size());
        else if (StartsWith(text, kNoBreakSpace))
            text.remove_prefix(kNoBreakSpace.size());
        else
            break;
    }
    for (;;)
    {
        if (!text.empty() && is_ascii_space(text.back()))
            text.remove_suffix(1);
        else if (EndsWith(text, kIdeographicSpace))
            text.remove_suffix(kIdeographicSpace.size());
        else if (EndsWith(text, kNoBreakSpace))
            text.remove_suffix(kNoBreakSpace.size());
        else
            break;
    }
    return text;
}

// 码点数：UTF-8 里不是续字节的字节数。
std::size_t CodePoints(std::string_view text)
{
    std::size_t count = 0;
    for (const char ch : text)
    {
        if ((static_cast<unsigned char>(ch) & 0xC0) != 0x80)
            ++count;
    }
    return count;
}

bool HasControlCharacter(std::string_view text)
{
    for (const char ch : text)
    {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte < 0x20 || byte == 0x7F)
            return true;
    }
    return false;
}

// text[offset] 起的这个 UTF-8 字符占几个字节。坏字节按 1 个字节走，保证总能前进。
std::size_t CharacterWidth(std::string_view text, std::size_t offset)
{
    const auto lead = static_cast<unsigned char>(text[offset]);
    std::size_t width = lead < 0x80 ? 1 : (lead >> 5) == 0x6 ? 2 : (lead >> 4) == 0xE ? 3 : (lead >> 3) == 0x1E ? 4 : 1;
    width = (std::min)(width, text.size() - offset);
    for (std::size_t i = 1; i < width; ++i)
    {
        if ((static_cast<unsigned char>(text[offset + i]) & 0xC0) != 0x80)
            return 1;
    }
    return width;
}

Entry Normalized(const Entry &entry)
{
    return {std::string(Trim(entry.from)), std::string(Trim(entry.to))};
}

// 一张编好索引的表：按 from 的第一个字符分桶，桶内从长到短，扫描时第一个匹配上的就是最长的。
class Matcher
{
  public:
    explicit Matcher(const std::vector<Entry> &entries)
    {
        for (const Entry &entry : entries)
        {
            if (entry.from.empty())
                continue;
            Rule rule;
            rule.from = Fold(entry.from);
            rule.to = entry.to;
            rule.word_start = IsAsciiAlnum(entry.from.front());
            rule.word_end = IsAsciiAlnum(entry.from.back());
            // to 里本身就含着 from（「杉 → 水杉」「北京 → 北京市」）：记下 from 在 to 里出现的位置，
            // 匹配时用来认出「这里已经是改好的样子」。绝大多数条目这张表是空的。
            const std::string folded_to = Fold(entry.to);
            for (std::size_t offset = folded_to.find(rule.from); offset != std::string::npos;
                 offset = folded_to.find(rule.from, offset + 1))
                rule.self_offsets.push_back(offset);
            const std::string key = rule.from.substr(0, CharacterWidth(rule.from, 0));
            buckets_[key].push_back(std::move(rule));
        }
        for (auto &bucket : buckets_)
        {
            // stable：同样长度（同一个 from 出现两次）时先列出的那条生效。
            std::stable_sort(bucket.second.begin(), bucket.second.end(),
                             [](const Rule &a, const Rule &b) { return a.from.size() > b.from.size(); });
        }
    }

    bool Empty() const
    {
        return buckets_.empty();
    }

    std::string Apply(std::string_view text) const
    {
        std::string out;
        out.reserve(text.size());
        std::string key;
        for (std::size_t at = 0; at < text.size();)
        {
            const std::size_t width = CharacterWidth(text, at);
            key.assign(text.substr(at, width));
            if (width == 1)
                key[0] = FoldAscii(key[0]);
            const Rule *matched = nullptr;
            if (const auto bucket = buckets_.find(key); bucket != buckets_.end())
            {
                for (const Rule &rule : bucket->second)
                {
                    if (Matches(text, at, rule))
                    {
                        matched = &rule;
                        break;
                    }
                }
            }
            if (matched)
            {
                // 换上去的文字直接进输出，扫描位置跳过被替换的原文：结果不会被再扫一遍。
                out += matched->to;
                at += matched->from.size();
            }
            else
            {
                out.append(text.substr(at, width));
                at += width;
            }
        }
        return out;
    }

  private:
    struct Rule
    {
        std::string from; // ASCII 字母已折成小写
        std::string to;
        bool word_start = false;
        bool word_end = false;
        std::vector<std::size_t> self_offsets; // from 在 to 里出现的位置（不分 ASCII 大小写）；不含时为空
    };

    static bool Matches(std::string_view text, std::size_t at, const Rule &rule)
    {
        const std::size_t length = rule.from.size();
        if (length > text.size() - at)
            return false;
        for (std::size_t i = 0; i < length; ++i)
        {
            if (FoldAscii(text[at + i]) != rule.from[i])
                return false;
        }
        // 英文单词、数字按整词匹配，不动别的词中间的一段。
        if (rule.word_start && at > 0 && IsAsciiAlnum(text[at - 1]))
            return false;
        if (rule.word_end && at + length < text.size() && IsAsciiAlnum(text[at + length]))
            return false;
        // 这一处连同前后的文字已经正好是 to：原文本来就对，或者是上一遍套用留下的结果（润色之后会再套
        // 一遍）。再换一次只会把「水杉」变成「水水杉」。
        for (const std::size_t offset : rule.self_offsets)
        {
            // 要求与 to 逐字节相同：只改大小写的条目（「github → GitHub」）遇到 GITHUB 仍然要改。
            if (offset <= at && text.compare(at - offset, rule.to.size(), rule.to) == 0)
                return false;
        }
        return true;
    }

    std::unordered_map<std::string, std::vector<Rule>> buckets_;
};

// 用来判断文件有没有变。除了大小和修改时间，还带上文件 ID：Save 每次都是换一个新文件上去，
// 即使改动前后大小相同、又落在同一个时间戳刻度里（FAT 系的刻度是 2 秒），文件 ID 也会变。
struct FileStamp
{
    bool exists = false;
    std::uint64_t size = 0;
    std::uint64_t modified = 0;
    std::uint64_t identity = 0;

    bool operator==(const FileStamp &other) const
    {
        return exists == other.exists && size == other.size && modified == other.modified && identity == other.identity;
    }
};

FileStamp StampOf(const std::filesystem::path &path)
{
    FileStamp stamp;
    if (path.empty())
        return stamp;
#ifdef _WIN32
    // 只读属性，不要求读写权限，也不妨碍别的进程替换这个文件。
    const HANDLE file =
        CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return stamp;
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileInformationByHandle(file, &info) && (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
    {
        const auto join = [](DWORD high, DWORD low) { return (static_cast<std::uint64_t>(high) << 32) | low; };
        stamp.exists = true;
        stamp.size = join(info.nFileSizeHigh, info.nFileSizeLow);
        stamp.modified = join(info.ftLastWriteTime.dwHighDateTime, info.ftLastWriteTime.dwLowDateTime);
        stamp.identity = join(info.nFileIndexHigh, info.nFileIndexLow);
    }
    CloseHandle(file);
#else
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error) || error)
        return stamp;
    stamp.exists = true;
    stamp.size = static_cast<std::uint64_t>(std::filesystem::file_size(path, error));
    stamp.modified =
        static_cast<std::uint64_t>(std::filesystem::last_write_time(path, error).time_since_epoch().count());
#endif
    return stamp;
}

// 整个文件读进内存；读不了、为空或超过上限时返回 false。
// Windows 上以完全共享的方式打开：Server 正在读的时候，设置进程照样能把新文件换上来。
bool ReadWholeFile(const std::filesystem::path &path, std::string &text)
{
    text.clear();
#ifdef _WIN32
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER size{};
    bool ok =
        GetFileSizeEx(file, &size) && size.QuadPart > 0 && static_cast<std::uintmax_t>(size.QuadPart) <= kMaxFileBytes;
    if (ok)
    {
        text.resize(static_cast<std::size_t>(size.QuadPart));
        std::size_t done = 0;
        while (ok && done < text.size())
        {
            DWORD read = 0;
            const DWORD wanted = static_cast<DWORD>((std::min<std::size_t>)(text.size() - done, 1u << 20));
            ok = ReadFile(file, text.data() + done, wanted, &read, nullptr) && read > 0;
            done += read;
        }
        // 读的途中文件被截短：有多少算多少，解析时不完整的最后一行最多是一条被拒收的坏行。
        text.resize(done);
        ok = done > 0;
    }
    CloseHandle(file);
    return ok;
#else
    std::error_code error;
    const std::uintmax_t size = std::filesystem::file_size(path, error);
    if (error || size == 0 || size > kMaxFileBytes)
        return false;
    std::ifstream input(path, std::ios::binary);
    if (!input)
        return false;
    text.assign((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    return !text.empty();
#endif
}

// ApplyCurrent 的缓存，都由 g_current_mutex 保护。g_current 为空指针表示没有可用的纠正词。
std::mutex g_current_mutex;
bool g_current_loaded = false;
FileStamp g_current_stamp;
std::shared_ptr<const Matcher> g_current;
} // namespace

bool IsValidEntry(const Entry &entry)
{
    return !entry.from.empty() && entry.from != entry.to && CodePoints(entry.from) <= kMaxSideCodePoints &&
           CodePoints(entry.to) <= kMaxSideCodePoints && !HasControlCharacter(entry.from) &&
           !HasControlCharacter(entry.to);
}

std::vector<Entry> ParseText(std::string_view text, std::vector<std::string> *rejected)
{
    std::vector<Entry> entries;
    if (StartsWith(text, kUtf8Bom))
        text.remove_prefix(kUtf8Bom.size());
    // 按优先级排：Tab 是文件格式自己的分隔符，排最前，from 里带 `=` 或 `->` 的行才不会被拆错；
    // `=>` 排在 `=` 前面，否则 `=>` 会被当成 `=` 加一个多余的 `>`。
    static constexpr std::string_view kSeparators[] = {"\t", "->", "=>", kRightArrow, "="};
    while (!text.empty())
    {
        const std::size_t newline = text.find('\n');
        std::string_view line = text.substr(0, newline);
        text.remove_prefix(newline == std::string_view::npos ? text.size() : newline + 1);
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);
        const std::string_view trimmed = Trim(line);
        if (trimmed.empty() || trimmed.front() == '#')
            continue;
        Entry entry;
        bool separated = false;
        for (const std::string_view separator : kSeparators)
        {
            // 在去掉首尾空白之后的内容里找：行首的缩进、行尾多出来的 Tab 都不算分隔符。
            const std::size_t at = trimmed.find(separator);
            if (at == std::string_view::npos)
                continue;
            entry.from = std::string(Trim(trimmed.substr(0, at)));
            entry.to = std::string(Trim(trimmed.substr(at + separator.size())));
            separated = true;
            break;
        }
        if (!separated)
        {
            // 文件格式里 to 为空的行写成 `错词<Tab>`：分隔符在行尾，被上面当空白去掉了。内容后面紧跟着
            // Tab 的就是这种行。
            const std::size_t content_end = static_cast<std::size_t>(trimmed.data() - line.data()) + trimmed.size();
            if (line.find('\t', content_end) != std::string_view::npos)
            {
                entry.from = std::string(trimmed);
                separated = true;
            }
        }
        if (separated && IsValidEntry(entry))
            entries.push_back(std::move(entry));
        else if (rejected)
            rejected->emplace_back(trimmed);
    }
    return entries;
}

std::vector<Entry> Merge(const std::vector<Entry> &existing, const std::vector<Entry> &incoming, Mode mode)
{
    std::vector<Entry> merged;
    std::unordered_map<std::string, std::size_t> index;
    const auto add = [&](const Entry &raw) {
        Entry entry = Normalized(raw);
        if (!IsValidEntry(entry))
            return;
        const std::string key = Fold(entry.from);
        if (const auto found = index.find(key); found != index.end())
        {
            merged[found->second] = std::move(entry);
            return;
        }
        if (merged.size() >= kMaxEntries)
            return;
        index.emplace(key, merged.size());
        merged.push_back(std::move(entry));
    };
    if (mode == Mode::Append)
    {
        for (const Entry &entry : existing)
            add(entry);
    }
    for (const Entry &entry : incoming)
        add(entry);
    return merged;
}

std::filesystem::path FilePath()
{
    return metasequoia::data_file_path("voice_corrections.txt");
}

std::string Serialize(const std::vector<Entry> &entries)
{
    std::string text = "# 语音输入纠正词：每行一条，「识别成的词<Tab>改成的词」；# 开头的行是注释。\n";
    for (const Entry &entry : entries)
    {
        text += entry.from;
        text += '\t';
        text += entry.to;
        text += '\n';
    }
    return text;
}

std::vector<Entry> Load()
{
    const std::filesystem::path path = FilePath();
    if (path.empty())
        return {};
    std::string text;
    if (!ReadWholeFile(path, text))
        return {};
    return Merge({}, ParseText(text), Mode::Replace);
}

bool Save(const std::vector<Entry> &entries)
{
    const std::filesystem::path path = FilePath();
    if (path.empty())
        return false;
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    const std::string text = Serialize(Merge({}, entries, Mode::Replace));
    std::filesystem::path temporary = path;
    temporary += ".tmp";
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output)
            return false;
        output.write(text.data(), static_cast<std::streamsize>(text.size()));
        output.flush();
        if (!output)
        {
            output.close();
            std::filesystem::remove(temporary, error);
            return false;
        }
    }
    // rename 在同一个卷上是原子的：读的一方要么看到旧文件，要么看到完整的新文件。
    // 目标文件正被别的程序以不允许删除的方式打开时（杀毒软件扫描、编辑器），替换会暂时失败，稍等再试几次。
    for (int attempt = 0; attempt < 5; ++attempt)
    {
        std::filesystem::rename(temporary, path, error);
        if (!error)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    std::error_code cleanup;
    std::filesystem::remove(temporary, cleanup);
    return false;
}

std::string Apply(std::string_view text, const std::vector<Entry> &entries)
{
    if (text.empty() || entries.empty())
        return std::string(text);
    return Matcher(entries).Apply(text);
}

std::string ApplyCurrent(std::string_view text)
{
    if (text.empty())
        return {};
    std::shared_ptr<const Matcher> matcher;
    {
        std::lock_guard<std::mutex> lock(g_current_mutex);
        const FileStamp stamp = StampOf(FilePath());
        if (!g_current_loaded || !(stamp == g_current_stamp))
        {
            // 读到的内容可能比 stamp 新（两步之间文件又被换了）；那样下一次调用会发现 stamp 对不上再读一遍。
            std::shared_ptr<const Matcher> loaded;
            if (stamp.exists)
            {
                auto candidate = std::make_shared<const Matcher>(Load());
                if (!candidate->Empty())
                    loaded = std::move(candidate);
            }
            g_current = std::move(loaded);
            g_current_stamp = stamp;
            g_current_loaded = true;
        }
        matcher = g_current;
    }
    return matcher ? matcher->Apply(text) : std::string(text);
}
} // namespace VoiceCorrections
