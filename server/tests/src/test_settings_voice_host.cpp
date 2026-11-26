// 语音页的宿主逻辑（settings/voice_settings_host.*）：纠正词的添加、删除、两种导入方式与拒收计数、
// 导入文件的编码、导出再导回，以及更改模型目录之前的检查。数据目录指到临时目录，不碰真实的用户数据。
#include "settings/voice_settings_host.h"

#include "tests/includes/test_framework.h"

#include "engine/core/data_path.h"
#include "voice-input/local_asr_catalog.h"

#include <Windows.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace
{
namespace fs = std::filesystem;
using VoiceCorrections::Entry;
using VoiceCorrections::Mode;
using namespace voice_settings_host;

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
        path = fs::path(temp) / (L"msime 语音设置测试-" + unique);
        fs::remove_all(path);
        fs::create_directories(path);
        _wputenv_s(L"METASEQUOIA_IME_DATA_DIR", path.c_str());
    }
    ~TempDataDir()
    {
        _wputenv_s(L"METASEQUOIA_IME_DATA_DIR", had_previous ? previous_value.c_str() : L"");
        std::error_code error;
        fs::remove_all(path, error);
    }
    fs::path path;
    bool had_previous = false;
    std::wstring previous_value;
};

void WriteBytes(const fs::path &path, const std::string &bytes)
{
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

std::string Encode(const std::wstring &text, UINT code_page)
{
    const int size =
        WideCharToMultiByte(code_page, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string bytes(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(code_page, 0, text.data(), static_cast<int>(text.size()), bytes.data(), size, nullptr, nullptr);
    return bytes;
}

bool Has(const std::vector<Entry> &entries, const std::string &from, const std::string &to)
{
    for (const Entry &entry : entries)
        if (entry.from == from && entry.to == to)
            return true;
    return false;
}

// 一个不存在的盘符，用来造「怎么也建不出来」的目录。全被占满时返回 0。
wchar_t UnusedDriveLetter()
{
    const DWORD drives = GetLogicalDrives();
    for (wchar_t letter = L'Z'; letter >= L'D'; --letter)
        if (!(drives & (1u << (letter - L'A'))))
            return letter;
    return 0;
}
} // namespace

TEST_CASE(voice_host_corrections_add_update_delete)
{
    TempDataDir data;
    CorrectionsResult result = ListCorrections();
    REQUIRE(result.ok && result.has_entries && result.entries.empty());

    // 两侧的空白去掉后保存；返回的是落盘后的整张表。
    result = AddCorrection("  剪权 ", "鉴权");
    REQUIRE(result.ok);
    REQUIRE(result.message == "已添加。");
    REQUIRE(result.entries.size() == 1);
    REQUIRE(Has(result.entries, "剪权", "鉴权"));
    REQUIRE(fs::exists(VoiceCorrections::FilePath()));
    REQUIRE(Has(VoiceCorrections::Load(), "剪权", "鉴权"));

    // 不合法的条目各有一句人话，表不变。
    result = AddCorrection("   ", "x");
    REQUIRE(!result.ok && !result.has_entries);
    REQUIRE(result.message == "请填写「识别成」。");
    result = AddCorrection("一样", " 一样 ");
    REQUIRE(!result.ok);
    REQUIRE(result.message == "两边不能一样。");
    std::string too_long;
    for (int i = 0; i < 65; ++i)
        too_long += "字";
    result = AddCorrection(too_long, "短");
    REQUIRE(!result.ok);
    REQUIRE(result.message == "每一边最多 64 个字。");
    REQUIRE(VoiceCorrections::Load().size() == 1);

    // 同一个「识别成」再加一次是更新，不是多出一条；「改为」可以留空，表示把这个词删掉。
    result = AddCorrection("剪权", "鉴权 Token");
    REQUIRE(result.ok);
    REQUIRE(result.message == "已更新这一条。");
    REQUIRE(result.entries.size() == 1);
    REQUIRE(Has(result.entries, "剪权", "鉴权 Token"));
    result = AddCorrection("嗯嗯", "");
    REQUIRE(result.ok);
    REQUIRE(result.entries.size() == 2);
    REQUIRE(Has(result.entries, "嗯嗯", ""));

    result = DeleteCorrection("剪权");
    REQUIRE(result.ok);
    REQUIRE(result.entries.size() == 1);
    REQUIRE(!Has(result.entries, "剪权", "鉴权 Token"));
    REQUIRE(VoiceCorrections::Load().size() == 1);
    // 要删的那条已经不在了（表被别处改过）：把现在的表发回去，不报错也不动文件。
    result = DeleteCorrection("剪权");
    REQUIRE(result.has_entries);
    REQUIRE(result.entries.size() == 1);
    REQUIRE(result.message == "这一条已经不在了。");
}

TEST_CASE(voice_host_corrections_import_append_and_replace)
{
    TempDataDir data;
    REQUIRE(VoiceCorrections::Save({Entry{"保留", "原样"}, Entry{"剪权", "旧的"}}));

    // 五种分隔符各一行；没有分隔符的、两边一样的拒收；注释和空行不算。
    const std::string text = "剪权 -> 鉴权\n"
                             "奥特曼\tAltman\n"
                             "没有分隔符的一行\n"
                             "一样=一样\n"
                             "# 注释\n"
                             "\n"
                             "token => Token\n"
                             "箭头 → 目标\n"
                             "等号 = 值\n";
    CorrectionsResult result = ImportCorrections(text, Mode::Append);
    REQUIRE(result.ok);
    REQUIRE(result.imported == 5);
    REQUIRE(result.rejected == 2);
    REQUIRE(result.rejected_lines.size() == 2);
    REQUIRE(result.rejected_lines[0] == "没有分隔符的一行");
    REQUIRE(result.message.find("已导入 5 条，拒收 2 条") == 0);
    REQUIRE(result.message.find("现在共 6 条") != std::string::npos);
    // 新增：已有的留着，同一个「识别成」以新的为准。
    REQUIRE(result.entries.size() == 6);
    REQUIRE(Has(result.entries, "保留", "原样"));
    REQUIRE(Has(result.entries, "剪权", "鉴权"));
    REQUIRE(!Has(result.entries, "剪权", "旧的"));
    REQUIRE(Has(result.entries, "奥特曼", "Altman"));
    REQUIRE(Has(result.entries, "token", "Token"));
    REQUIRE(Has(result.entries, "箭头", "目标"));
    REQUIRE(Has(result.entries, "等号", "值"));
    REQUIRE(VoiceCorrections::Load().size() == 6);

    // 覆盖：清空后只留这次导入的。
    result = ImportCorrections("只留\t这一条\n坏行\n", Mode::Replace);
    REQUIRE(result.ok);
    REQUIRE(result.imported == 1);
    REQUIRE(result.rejected == 1);
    REQUIRE(result.entries.size() == 1);
    REQUIRE(Has(result.entries, "只留", "这一条"));
    REQUIRE(VoiceCorrections::Load().size() == 1);

    // 一条能用的都没有：不动文件（覆盖模式也不会把表清空），告诉用户几行写得不对。
    result = ImportCorrections("坏行一\n坏行二\n", Mode::Replace);
    REQUIRE(!result.ok);
    REQUIRE(result.imported == 0);
    REQUIRE(result.rejected == 2);
    REQUIRE(!result.has_entries);
    REQUIRE(VoiceCorrections::Load().size() == 1);
    result = ImportCorrections("  \n# 只有注释\n", Mode::Append);
    REQUIRE(!result.ok);
    REQUIRE(result.rejected == 0);
    REQUIRE(result.message == "没有可以导入的内容。");
}

// 拒收的行只回传前面一部分，太长的行截短：页面上放得下。
TEST_CASE(voice_host_corrections_import_limits_rejected_report)
{
    TempDataDir data;
    std::string text = "好的 -> 可以\n";
    for (int i = 0; i < 30; ++i)
        text += "坏行" + std::to_string(i) + "\n";
    std::string long_line;
    for (int i = 0; i < 200; ++i)
        long_line += "长";
    const CorrectionsResult result = ImportCorrections(long_line + "\n" + text, Mode::Append);
    REQUIRE(result.ok);
    REQUIRE(result.imported == 1);
    REQUIRE(result.rejected == 31);
    REQUIRE(result.rejected_lines.size() == kMaxRejectedLines);
    // 第一行被截到 60 个字加省略号。
    REQUIRE(result.rejected_lines[0].size() == kMaxRejectedLineCodePoints * 3 + 3);
    REQUIRE(result.rejected_lines[1] == "坏行0");
}

TEST_CASE(voice_host_reads_import_files_in_common_encodings)
{
    TempDataDir data;
    const std::wstring wide = L"剪权\t鉴权\r\ntoken -> Token\r\n";
    const std::string utf8 = Encode(wide, CP_UTF8);

    WriteBytes(data.path / "plain.txt", utf8);
    CorrectionsResult result = ReadCorrectionsFile(data.path / "plain.txt");
    REQUIRE(result.ok && result.has_text);
    REQUIRE(result.text == utf8);

    WriteBytes(data.path / "bom.txt", "\xEF\xBB\xBF" + utf8);
    REQUIRE(ReadCorrectionsFile(data.path / "bom.txt").text == utf8);

    std::string utf16le = "\xFF\xFE";
    std::string utf16be = "\xFE\xFF";
    for (const wchar_t ch : wide)
    {
        utf16le.push_back(static_cast<char>(ch & 0xFF));
        utf16le.push_back(static_cast<char>((ch >> 8) & 0xFF));
        utf16be.push_back(static_cast<char>((ch >> 8) & 0xFF));
        utf16be.push_back(static_cast<char>(ch & 0xFF));
    }
    WriteBytes(data.path / "utf16le.txt", utf16le);
    REQUIRE(ReadCorrectionsFile(data.path / "utf16le.txt").text == utf8);
    WriteBytes(data.path / "utf16be.txt", utf16be);
    REQUIRE(ReadCorrectionsFile(data.path / "utf16be.txt").text == utf8);

    // 老版本记事本存的「ANSI」：中文系统上是 GBK / GB18030。
    WriteBytes(data.path / "gbk.txt", Encode(wide, 54936));
    REQUIRE(ReadCorrectionsFile(data.path / "gbk.txt").text == utf8);

    // 读出来的内容原样交给导入。
    const CorrectionsResult imported =
        ImportCorrections(ReadCorrectionsFile(data.path / "gbk.txt").text, Mode::Replace);
    REQUIRE(imported.ok);
    REQUIRE(imported.imported == 2);
    REQUIRE(Has(imported.entries, "剪权", "鉴权"));

    WriteBytes(data.path / "empty.txt", "");
    result = ReadCorrectionsFile(data.path / "empty.txt");
    REQUIRE(result.ok && result.text.empty());

    REQUIRE(!ReadCorrectionsFile(data.path / L"不存在.txt").ok);
    REQUIRE(!ReadCorrectionsFile(data.path).ok);
    WriteBytes(data.path / "huge.txt", std::string(static_cast<size_t>(kMaxImportFileBytes) + 1, 'a'));
    result = ReadCorrectionsFile(data.path / "huge.txt");
    REQUIRE(!result.ok);
    REQUIRE(!result.has_text);
}

// 导出的文件就是 voice_corrections.txt 的格式：带 `=`、`->` 的词也能原样导回来。
TEST_CASE(voice_host_export_round_trips)
{
    TempDataDir data;
    const std::vector<Entry> entries = {Entry{"剪权", "鉴权"}, Entry{"a=b", "c->d"}, Entry{"嗯嗯", ""}};
    REQUIRE(VoiceCorrections::Save(entries));
    const fs::path file = data.path / L"导出 的 纠正词.txt";
    CorrectionsResult result = ExportCorrections(file);
    REQUIRE(result.ok);
    REQUIRE(result.message == "已导出 3 条。");
    REQUIRE(!result.has_entries);

    REQUIRE(VoiceCorrections::Save({}));
    result = ImportCorrections(ReadCorrectionsFile(file).text, Mode::Replace);
    REQUIRE(result.ok);
    REQUIRE(result.imported == 3);
    REQUIRE(result.rejected == 0);
    REQUIRE(result.entries.size() == 3);
    for (const Entry &entry : entries)
        REQUIRE(Has(result.entries, entry.from, entry.to));

    // 写不进去的位置（这里是一个目录）报错，不抛异常。
    REQUIRE(!ExportCorrections(data.path).ok);
}

TEST_CASE(voice_host_model_directory_checks)
{
    TempDataDir data;
    // 能不能写：存在的目录直接看；还不存在的看最近的已有上级，不创建任何东西。
    REQUIRE(CanWriteDirectory(data.path));
    const fs::path nested = data.path / L"还没有" / L"的 目录";
    REQUIRE(CanWriteDirectory(nested));
    REQUIRE(!fs::exists(data.path / L"还没有"));
    const wchar_t unused = UnusedDriveLetter();
    if (unused != 0)
    {
        const fs::path nowhere = fs::path(std::wstring(1, unused) + L":\\models");
        REQUIRE(!CanWriteDirectory(nowhere));
        REQUIRE(!EnsureWritableDirectory(nowhere));
    }

    // 更改目录前真的建出来、写一个探测文件再删掉：目录留下，里面是空的。
    REQUIRE(EnsureWritableDirectory(nested));
    REQUIRE(fs::is_directory(nested));
    REQUIRE(fs::is_empty(nested));
    REQUIRE(!EnsureWritableDirectory(L"相对\\路径"));
    REQUIRE(!EnsureWritableDirectory({}));
    // 上级是个文件：建不出来。
    WriteBytes(data.path / "file.txt", "x");
    REQUIRE(!EnsureWritableDirectory(data.path / "file.txt" / "sub"));

    // CheckModelDirectory：空串 = 恢复默认；相对路径拒绝；可写的绝对路径通过并给出要写进配置的值。
    std::string normalized = "未改动";
    ActionResult result = CheckModelDirectory("  ", &normalized);
    REQUIRE(result.ok);
    REQUIRE(normalized.empty());
    REQUIRE(result.message == "已恢复默认目录。");

    result = CheckModelDirectory("models\\voice", &normalized);
    REQUIRE(!result.ok);
    REQUIRE(normalized.empty());
    REQUIRE(result.message == "请选择一个完整的文件夹路径。");

    const fs::path chosen = data.path / L"语音 模型";
    result = CheckModelDirectory(metasequoia::path_to_utf8(chosen), &normalized);
    REQUIRE(result.ok);
    REQUIRE(normalized == metasequoia::path_to_utf8(chosen));
    REQUIRE(fs::is_directory(chosen));
    REQUIRE(result.message.find("新目录里没有的模型会显示为未安装") != std::string::npos);

    // 选中的正好是默认目录：等同于恢复默认，配置里存空串。
    result = CheckModelDirectory(metasequoia::path_to_utf8(local_asr::DefaultRoot()) + "\\", &normalized);
    REQUIRE(result.ok);
    REQUIRE(normalized.empty());

    result = CheckModelDirectory(metasequoia::path_to_utf8(data.path / "file.txt" / "sub"), &normalized);
    REQUIRE(!result.ok);
    REQUIRE(result.message == "这个文件夹无法写入，请换一个。");
    if (unused != 0)
        REQUIRE(!CheckModelDirectory(std::string(1, static_cast<char>(unused)) + ":\\models").ok);
}

// 快照里的目录信息：没改过时是默认目录；改过后是新目录，并且不再标「默认」。
TEST_CASE(voice_host_reports_current_model_directory)
{
    TempDataDir data;
    local_asr::SetRootOverride({});
    ModelDirectoryInfo info = CurrentModelDirectory();
    REQUIRE(info.is_default);
    REQUIRE(info.path == info.default_path);
    REQUIRE(info.path == metasequoia::path_to_utf8(data.path / "models" / "voice-asr"));
    // 默认目录还没建出来，但数据目录可写。
    REQUIRE(info.writable);

    const fs::path custom = data.path / L"别处";
    local_asr::SetRootOverride(custom);
    info = CurrentModelDirectory();
    REQUIRE(!info.is_default);
    REQUIRE(info.path == metasequoia::path_to_utf8(custom));
    REQUIRE(info.default_path == metasequoia::path_to_utf8(data.path / "models" / "voice-asr"));
    REQUIRE(info.writable);

    const wchar_t unused = UnusedDriveLetter();
    if (unused != 0)
    {
        local_asr::SetRootOverride(fs::path(std::wstring(1, unused) + L":\\models"));
        info = CurrentModelDirectory();
        REQUIRE(!info.is_default);
        REQUIRE(!info.writable);
    }
    local_asr::SetRootOverride({});
}
