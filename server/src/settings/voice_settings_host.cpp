#include "settings/voice_settings_host.h"

#include "config/ime_config.h"
#include "engine/core/data_path.h"
#include "msime/voice/audio_capture.h"
#include "settings/local_asr_download.h"
#include "voice-input/local_asr_catalog.h"

#include <ShObjIdl.h>
#include <shellapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <mutex>
#include <system_error>

namespace voice_settings_host
{
namespace
{
namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;
using VoiceCorrections::Entry;

std::string Trim(const std::string &text)
{
    const size_t first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
        return {};
    return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}

fs::path PathFromUtf8(const std::string &utf8)
{
    try
    {
        return metasequoia::path_from_utf8(utf8.c_str());
    }
    catch (const std::exception &)
    {
        return {};
    }
}

std::string PathToUtf8(const fs::path &path)
{
    try
    {
        return metasequoia::path_to_utf8(path);
    }
    catch (const std::exception &)
    {
        return {};
    }
}

// 两个路径指的是不是同一个目录：只按字面比较（规范化、去掉结尾的分隔符、不分大小写），不碰磁盘。
bool SameDirectory(const fs::path &a, const fs::path &b)
{
    const auto key = [](const fs::path &path) {
        std::wstring text = path.lexically_normal().wstring();
        while (text.size() > 3 && (text.back() == L'\\' || text.back() == L'/'))
            text.pop_back();
        std::replace(text.begin(), text.end(), L'/', L'\\');
        if (!text.empty())
            CharLowerBuffW(text.data(), static_cast<DWORD>(text.size()));
        return text;
    };
    return key(a) == key(b);
}

// directory 自己或最近的那个已经存在的上级目录；一个都没有（盘符不存在）时返回空。
fs::path NearestExisting(fs::path directory)
{
    directory = directory.lexically_normal();
    for (int guard = 0; guard < 256 && !directory.empty(); ++guard)
    {
        std::error_code error;
        if (fs::is_directory(directory, error) && !error)
            return directory;
        const fs::path parent = directory.parent_path();
        if (parent == directory)
            break;
        directory = parent;
    }
    return {};
}

std::size_t CodePointCount(const std::string &text)
{
    std::size_t count = 0;
    for (const unsigned char ch : text)
        count += (ch & 0xC0) != 0x80 ? 1 : 0;
    return count;
}

// 截到最多 limit 个码点，截断处补省略号；不会切在一个字的中间。
std::string TruncateCodePoints(const std::string &text, std::size_t limit)
{
    std::size_t count = 0;
    for (std::size_t i = 0; i < text.size(); ++i)
    {
        if ((static_cast<unsigned char>(text[i]) & 0xC0) == 0x80)
            continue;
        if (count == limit)
            return text.substr(0, i) + "…";
        ++count;
    }
    return text;
}

std::string WideToUtf8(const wchar_t *text, int length)
{
    if (length <= 0)
        return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, text, length, nullptr, 0, nullptr, nullptr);
    std::string utf8(static_cast<size_t>(size > 0 ? size : 0), '\0');
    if (size > 0)
        WideCharToMultiByte(CP_UTF8, 0, text, length, utf8.data(), size, nullptr, nullptr);
    return utf8;
}

// 文件字节 -> UTF-8。带 BOM 的按 BOM；没有 BOM 且是合法 UTF-8 的原样用；否则按 GB18030 解
// （老版本记事本的「ANSI」在中文系统上就是它）。
std::string DecodeTextFile(const std::string &bytes)
{
    const auto byte = [&bytes](size_t i) { return static_cast<unsigned char>(bytes[i]); };
    if (bytes.size() >= 3 && byte(0) == 0xEF && byte(1) == 0xBB && byte(2) == 0xBF)
        return bytes.substr(3);
    if (bytes.size() >= 2 && ((byte(0) == 0xFF && byte(1) == 0xFE) || (byte(0) == 0xFE && byte(1) == 0xFF)))
    {
        const bool big_endian = byte(0) == 0xFE;
        std::wstring wide;
        wide.reserve(bytes.size() / 2);
        for (size_t i = 2; i + 1 < bytes.size(); i += 2)
        {
            const unsigned low = byte(big_endian ? i + 1 : i);
            const unsigned high = byte(big_endian ? i : i + 1);
            wide.push_back(static_cast<wchar_t>(low | (high << 8)));
        }
        return WideToUtf8(wide.data(), static_cast<int>(wide.size()));
    }
    if (bytes.empty())
        return {};
    const int length = static_cast<int>(bytes.size());
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), length, nullptr, 0) > 0)
        return bytes;
    constexpr UINT kGb18030 = 54936;
    const int size = MultiByteToWideChar(kGb18030, 0, bytes.data(), length, nullptr, 0);
    if (size <= 0)
        return bytes;
    std::wstring wide(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(kGb18030, 0, bytes.data(), length, wide.data(), size);
    return WideToUtf8(wide.data(), size);
}

// 纠正词文件存在却读不了（被别的程序独占）时，Load() 会给一张空表；这时候再保存就把原来的表冲掉了。
bool CorrectionsFileReadable()
{
    const fs::path path = VoiceCorrections::FilePath();
    std::error_code error;
    if (!fs::exists(path, error) || error)
        return true;
    std::ifstream file(path, std::ios::binary);
    return static_cast<bool>(file);
}

CorrectionsResult Busy()
{
    CorrectionsResult result;
    result.message = "纠正词文件正被别的程序占用，请稍后再试。";
    return result;
}

CorrectionsResult Saved(std::vector<Entry> entries, std::string message)
{
    CorrectionsResult result;
    if (!VoiceCorrections::Save(entries))
    {
        result.message = "保存失败，请重试。";
        return result;
    }
    result.ok = true;
    result.message = std::move(message);
    result.has_entries = true;
    // 以落盘后的内容为准：Save 会再规整一遍。
    result.entries = VoiceCorrections::Load();
    return result;
}

std::string EntryProblem(const Entry &entry)
{
    if (entry.from.empty())
        return "请填写「识别成」。";
    if (entry.from == entry.to)
        return "两边不能一样。";
    if (CodePointCount(entry.from) > VoiceCorrections::kMaxSideCodePoints ||
        CodePointCount(entry.to) > VoiceCorrections::kMaxSideCodePoints)
        return "每一边最多 " + std::to_string(VoiceCorrections::kMaxSideCodePoints) + " 个字。";
    return "这一条不能保存，请检查有没有换行或特殊字符。";
}

fs::path ShowFileDialog(HWND owner, bool save, bool folder, const wchar_t *title, const fs::path &start,
                        const wchar_t *file_name)
{
    // 设置窗口的 UI 线程启动时已初始化过 STA，这里的 CoInitializeEx 只是配平引用计数。
    const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    fs::path selected;
    {
        ComPtr<IFileDialog> dialog;
        const HRESULT created =
            save ? CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog))
                 : CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog));
        if (SUCCEEDED(created))
        {
            DWORD options = 0;
            if (SUCCEEDED(dialog->GetOptions(&options)))
            {
                options |= FOS_FORCEFILESYSTEM;
                if (folder)
                    options |= FOS_PICKFOLDERS;
                else if (save)
                    options |= FOS_OVERWRITEPROMPT;
                else
                    options |= FOS_FILEMUSTEXIST;
                dialog->SetOptions(options);
            }
            if (!folder)
            {
                const COMDLG_FILTERSPEC filters[] = {{L"文本文件 (*.txt)", L"*.txt"}, {L"所有文件", L"*.*"}};
                dialog->SetFileTypes(ARRAYSIZE(filters), filters);
                dialog->SetDefaultExtension(L"txt");
            }
            if (file_name)
                dialog->SetFileName(file_name);
            dialog->SetTitle(title);
            if (!start.empty())
            {
                ComPtr<IShellItem> folder_item;
                if (SUCCEEDED(SHCreateItemFromParsingName(start.c_str(), nullptr, IID_PPV_ARGS(&folder_item))))
                    dialog->SetFolder(folder_item.Get());
            }
            ComPtr<IShellItem> item;
            if (SUCCEEDED(dialog->Show(owner)) && SUCCEEDED(dialog->GetResult(&item)))
            {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)))
                {
                    selected = path;
                    CoTaskMemFree(path);
                }
            }
        }
    }
    if (SUCCEEDED(init))
        CoUninitialize();
    return selected;
}
} // namespace

// ---------------------------------------------------------------------------------------------
// 本地模型目录
// ---------------------------------------------------------------------------------------------

bool CanWriteDirectory(const fs::path &directory)
{
    const fs::path existing = NearestExisting(directory);
    if (existing.empty())
        return false;
    // 只要求「能在里面新建文件和子目录」这两项权限；FILE_FLAG_BACKUP_SEMANTICS 是打开目录句柄的固定写法。
    const HANDLE handle = CreateFileW(existing.c_str(), FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                      FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    CloseHandle(handle);
    return true;
}

bool EnsureWritableDirectory(const fs::path &directory)
{
    if (directory.empty() || !directory.is_absolute())
        return false;
    std::error_code error;
    fs::create_directories(directory, error);
    if (error || !fs::is_directory(directory, error) || error)
        return false;
    const fs::path probe = directory / (L".msime-write-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                                        std::to_wstring(GetTickCount64()));
    const HANDLE handle = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                      FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    CloseHandle(handle);
    return true;
}

ModelDirectoryInfo CurrentModelDirectory()
{
    ModelDirectoryInfo info;
    const fs::path root = local_asr::Root();
    const fs::path fallback = local_asr::DefaultRoot();
    info.path = PathToUtf8(root);
    info.default_path = PathToUtf8(fallback);
    info.is_default = local_asr::RootOverride().empty() || SameDirectory(root, fallback);
    info.writable = CanWriteDirectory(root);
    return info;
}

ActionResult CheckModelDirectory(const std::string &utf8_directory, std::string *normalized)
{
    ActionResult result;
    if (normalized)
        normalized->clear();
    if (local_asr_download::IsBusy())
    {
        result.message = "正在下载或导入模型，等它完成后再更改目录。";
        return result;
    }
    const std::string trimmed = Trim(utf8_directory);
    if (trimmed.empty())
    {
        result.ok = true;
        result.message = "已恢复默认目录。";
        return result;
    }
    const fs::path directory = PathFromUtf8(trimmed);
    if (directory.empty() || !directory.is_absolute())
    {
        result.message = "请选择一个完整的文件夹路径。";
        return result;
    }
    if (!EnsureWritableDirectory(directory))
    {
        result.message = "这个文件夹无法写入，请换一个。";
        return result;
    }
    result.ok = true;
    if (SameDirectory(directory, local_asr::DefaultRoot()))
    {
        result.message = "已恢复默认目录。";
        return result;
    }
    if (normalized)
        *normalized = PathToUtf8(directory.lexically_normal());
    result.message = "模型目录已更改。新目录里没有的模型会显示为未安装。";
    return result;
}

ActionResult SetModelDirectory(const std::string &utf8_directory)
{
    std::string normalized;
    ActionResult result = CheckModelDirectory(utf8_directory, &normalized);
    if (!result.ok)
        return result;
    if (!SetConfiguredVoiceInputString("local_asr_model_dir", normalized))
    {
        result.ok = false;
        result.message = "保存失败，请重试。";
        return result;
    }
    // 上一个目录里留下的「下载失败」不再作数：新目录里这个模型是什么状态，重新看磁盘。
    local_asr_download::ClearErrors();
    return result;
}

ActionResult OpenModelDirectory(HWND owner)
{
    ActionResult result;
    const fs::path directory = local_asr::Root();
    std::error_code error;
    fs::create_directories(directory, error);
    if (error || !fs::is_directory(directory, error) || error)
    {
        result.message = "这个文件夹无法创建，请换一个目录。";
        return result;
    }
    ShellExecuteW(owner, L"open", directory.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    result.ok = true;
    return result;
}

ActionResult OpenCustomModelDirectory(HWND owner, const std::string &model_id)
{
    ActionResult result;
    if (model_id.rfind(local_asr::kCustomIdPrefix, 0) != 0)
    {
        result.message = "这不是一个自定义模型。";
        return result;
    }
    const std::string name = model_id.substr(sizeof(local_asr::kCustomIdPrefix) - 1);
    const fs::path directory = local_asr::CustomModelDirectory(name);
    std::error_code error;
    if (name.empty() || !fs::is_directory(directory, error) || error)
    {
        result.message = "这个模型的目录已经不在了。";
        return result;
    }
    ShellExecuteW(owner, L"open", directory.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    result.ok = true;
    return result;
}

fs::path PromptForModelDirectory(HWND owner)
{
    return ShowFileDialog(owner, false, true, L"选择保存语音模型的文件夹", NearestExisting(local_asr::Root()), nullptr);
}

fs::path PromptForMeetingModelDirectory(HWND owner, const fs::path &start)
{
    return ShowFileDialog(owner, false, true, L"选择会议纪要识别模型的文件夹", NearestExisting(start), nullptr);
}

fs::path PromptForMeetingOutputDirectory(HWND owner, const fs::path &start)
{
    return ShowFileDialog(owner, false, true, L"选择会议纪要的保存位置", NearestExisting(start), nullptr);
}

// ---------------------------------------------------------------------------------------------
// 纠正词
// ---------------------------------------------------------------------------------------------

CorrectionsResult ListCorrections()
{
    CorrectionsResult result;
    result.ok = true;
    result.has_entries = true;
    result.entries = VoiceCorrections::Load();
    return result;
}

CorrectionsResult AddCorrection(const std::string &from, const std::string &to)
{
    CorrectionsResult result;
    // 与 Merge 同一口径：两侧去掉首尾空白后再判断。
    const std::vector<Entry> cleaned = VoiceCorrections::Merge({}, {Entry{from, to}}, VoiceCorrections::Mode::Replace);
    if (cleaned.empty())
    {
        result.message = EntryProblem(Entry{Trim(from), Trim(to)});
        return result;
    }
    if (!CorrectionsFileReadable())
        return Busy();
    const std::vector<Entry> existing = VoiceCorrections::Load();
    std::vector<Entry> merged = VoiceCorrections::Merge(existing, cleaned, VoiceCorrections::Mode::Append);
    const bool replaced = merged.size() == existing.size();
    if (replaced && existing.size() >= VoiceCorrections::kMaxEntries)
    {
        // 表满时 Merge 会把新词丢掉，结果和原来一样长：分清「改了已有的一条」和「没加进去」。
        const auto same = [](const Entry &a, const Entry &b) { return a.from == b.from && a.to == b.to; };
        if (std::equal(merged.begin(), merged.end(), existing.begin(), existing.end(), same))
        {
            result.message = "纠正词已经有 " + std::to_string(VoiceCorrections::kMaxEntries) + " 条，不能再加了。";
            return result;
        }
    }
    return Saved(std::move(merged), replaced ? "已更新这一条。" : "已添加。");
}

CorrectionsResult DeleteCorrection(const std::string &from)
{
    if (!CorrectionsFileReadable())
        return Busy();
    std::vector<Entry> entries = VoiceCorrections::Load();
    const auto found =
        std::find_if(entries.begin(), entries.end(), [&from](const Entry &entry) { return entry.from == from; });
    if (found == entries.end())
    {
        // 表已经被别处改过：把现在的样子发回去，页面跟着刷新。
        CorrectionsResult result = ListCorrections();
        result.message = "这一条已经不在了。";
        return result;
    }
    entries.erase(found);
    return Saved(std::move(entries), "已删除。");
}

CorrectionsResult ImportCorrections(const std::string &text, VoiceCorrections::Mode mode)
{
    CorrectionsResult result;
    std::vector<std::string> rejected;
    const std::vector<Entry> incoming = VoiceCorrections::ParseText(text, &rejected);
    result.imported = static_cast<int>(incoming.size());
    result.rejected = static_cast<int>(rejected.size());
    for (std::size_t i = 0; i < rejected.size() && i < kMaxRejectedLines; ++i)
        result.rejected_lines.push_back(TruncateCodePoints(rejected[i], kMaxRejectedLineCodePoints));
    if (incoming.empty())
    {
        result.imported = 0;
        result.message = rejected.empty() ? "没有可以导入的内容。"
                                          : "没有可以导入的内容，" + std::to_string(rejected.size()) + " 行写得不对。";
        return result;
    }
    if (!CorrectionsFileReadable())
    {
        CorrectionsResult busy = Busy();
        busy.imported = 0;
        busy.rejected = result.rejected;
        busy.rejected_lines = std::move(result.rejected_lines);
        return busy;
    }
    const std::vector<Entry> existing =
        mode == VoiceCorrections::Mode::Append ? VoiceCorrections::Load() : std::vector<Entry>();
    std::vector<Entry> merged = VoiceCorrections::Merge(existing, incoming, mode);
    std::string message = "已导入 " + std::to_string(incoming.size()) + " 条";
    if (!rejected.empty())
        message += "，拒收 " + std::to_string(rejected.size()) + " 条";
    message += "；现在共 " + std::to_string(merged.size()) + " 条。";
    if (merged.size() >= VoiceCorrections::kMaxEntries)
        message += "最多保存 " + std::to_string(VoiceCorrections::kMaxEntries) + " 条，超出的没有保存。";
    CorrectionsResult saved = Saved(std::move(merged), std::move(message));
    saved.imported = saved.ok ? result.imported : 0;
    saved.rejected = result.rejected;
    saved.rejected_lines = std::move(result.rejected_lines);
    return saved;
}

CorrectionsResult ReadCorrectionsFile(const fs::path &path)
{
    CorrectionsResult result;
    std::error_code error;
    const std::uintmax_t size = fs::file_size(path, error);
    if (error || !fs::is_regular_file(path, error) || error)
    {
        result.message = "无法读取这个文件。";
        return result;
    }
    if (size > kMaxImportFileBytes)
    {
        result.message = "这个文件太大了（超过 2 MB），不像是纠正词表。";
        return result;
    }
    std::ifstream file(path, std::ios::binary);
    std::string bytes(static_cast<size_t>(size), '\0');
    if (!file || (size > 0 && !file.read(bytes.data(), static_cast<std::streamsize>(size))))
    {
        result.message = "无法读取这个文件。";
        return result;
    }
    result.ok = true;
    result.has_text = true;
    result.text = DecodeTextFile(bytes);
    return result;
}

CorrectionsResult ExportCorrections(const fs::path &path)
{
    CorrectionsResult result;
    const std::vector<Entry> entries = VoiceCorrections::Load();
    const std::string content = VoiceCorrections::Serialize(entries);
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(content.data(), static_cast<std::streamsize>(content.size()));
    file.close();
    if (!file)
    {
        result.message = "导出失败，请换一个位置再试。";
        return result;
    }
    result.ok = true;
    result.message = "已导出 " + std::to_string(entries.size()) + " 条。";
    return result;
}

fs::path PromptForCorrectionsFile(HWND owner)
{
    return ShowFileDialog(owner, false, false, L"选择纠正词文本文件", {}, nullptr);
}

fs::path PromptForCorrectionsExport(HWND owner)
{
    return ShowFileDialog(owner, true, false, L"导出纠正词", {}, L"语音纠正词.txt");
}

std::vector<AudioInputDevice> EnumerateInputDevices()
{
    // 快照每次重建都会调它（包括语音页可见时每 2 秒的轮询，和每次写配置）。WASAPI 枚举要起 COM，
    // 连点几下配置时重复枚举是浪费，所以缓存 ~1.5 秒；插拔设备最多 1.5 秒后反映到列表上，足够。
    static std::mutex cache_mutex;
    static std::vector<AudioInputDevice> cached;
    static std::chrono::steady_clock::time_point cached_at{};
    static bool has_cache = false;

    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(cache_mutex);
        if (has_cache && now - cached_at < std::chrono::milliseconds(1500))
            return cached;
    }

    std::vector<AudioInputDevice> fresh;
    for (const auto &device : metasequoia::voice::EnumerateCaptureDevices())
        fresh.push_back(AudioInputDevice{device.id, device.name, device.is_default});

    std::lock_guard<std::mutex> lock(cache_mutex);
    cached = fresh;
    cached_at = now;
    has_cache = true;
    return fresh;
}
} // namespace voice_settings_host
