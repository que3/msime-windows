#pragma once

// 设置进程里语音页的宿主逻辑：本地模型目录的检查与切换、纠正词的增删与导入导出。
// settings_app.cpp 只负责收发消息和线程调度，能脱离窗口单测的部分都在这里。
//
// 除了三个弹系统对话框的函数（Prompt*）和 OpenModelDirectory 必须在 UI 线程调用外，其余都做文件 I/O，
// 由设置进程的串行工作队列调用。

#include "voice-input/voice_corrections.h"

#include <Windows.h>

#include <filesystem>
#include <string>
#include <vector>

namespace voice_settings_host
{
// ---- 录音设备 ----

struct AudioInputDevice
{
    std::string id; // WASAPI 端点 ID（UTF-8）；空 = 系统默认（枚举结果里不含这一项，由页面另加）。
    std::string name; // 显示名（UTF-8）
    bool is_default = false;
};

// 枚举本机的录音端点（麦克风等），经采集库 metasequoia::voice::EnumerateCaptureDevices。
// 带一个很短的时间缓存（~1.5 秒）：快照每次重建都调它，缓存避免每次写配置都重新起 COM 枚举。
// 不打开任何设备、不录音。枚举失败返回空表。
std::vector<AudioInputDevice> EnumerateInputDevices();
} // namespace voice_settings_host

namespace voice_settings_host
{
// ---- 本地模型目录 ----

struct ModelDirectoryInfo
{
    std::string path;         // 当前生效的目录（UTF-8）
    std::string default_path; // 没有更改过时用的目录
    bool is_default = true;
    // 能不能往里放文件。目录还不存在时看最近的那个已有上级目录；只看权限，不创建任何东西。
    bool writable = true;
};

ModelDirectoryInfo CurrentModelDirectory();

// directory（不存在时取最近的已有上级目录）允许创建文件和子目录。只打开目录句柄，不落盘。
bool CanWriteDirectory(const std::filesystem::path &directory);
// 真的把目录建出来，并在里面写一个探测文件再删掉。更改目录前用它把关。
bool EnsureWritableDirectory(const std::filesystem::path &directory);

struct ActionResult
{
    bool ok = false;
    std::string message;
    bool cancelled = false;
};

// 更改目录前的检查：有下载或导入在进行、不是绝对路径、建不出来或写不进去时拒绝。
// utf8_directory 为空（或全是空白）= 恢复默认，总是通过。normalized 收到要写进配置的值：
// 恢复默认、或选中的正好是默认目录时为空串。
ActionResult CheckModelDirectory(const std::string &utf8_directory, std::string *normalized = nullptr);
// 检查通过后写配置（voice_input.local_asr_model_dir）。只换「去哪里找」，不搬运、不删除任何模型文件。
ActionResult SetModelDirectory(const std::string &utf8_directory);
// 在资源管理器里打开当前目录，没有就先建。
ActionResult OpenModelDirectory(HWND owner);
// 在资源管理器里打开某个自定义模型自己的目录（<模型目录>\<目录名>）。model_id 形如 custom:<目录名>。
ActionResult OpenCustomModelDirectory(HWND owner, const std::string &model_id);
// 文件夹选择对话框，从当前目录开始；取消时返回空路径。
std::filesystem::path PromptForModelDirectory(HWND owner);
// 会议纪要：选识别模型目录 / 保存位置的文件夹对话框，从 start（取最近的已有上级）开始；取消返回空。
std::filesystem::path PromptForMeetingModelDirectory(HWND owner, const std::filesystem::path &start);
std::filesystem::path PromptForMeetingOutputDirectory(HWND owner, const std::filesystem::path &start);

// ---- 纠正词 ----

struct CorrectionsResult
{
    bool ok = false;
    std::string message;
    // 操作之后的整张表；has_entries 为 false 时页面保持原样（读文件、导出、失败）。
    bool has_entries = false;
    std::vector<VoiceCorrections::Entry> entries;
    // 导入：解析出的条数与拒收的行数；其他操作为 -1。
    int imported = -1;
    int rejected = -1;
    // 被拒收的行（最多 kMaxRejectedLines 行，每行截到 kMaxRejectedLineCodePoints 个字），给用户看哪里写错了。
    std::vector<std::string> rejected_lines;
    // 读文件：文件内容（已转成 UTF-8），交给页面填进导入框。
    bool has_text = false;
    std::string text;
    bool cancelled = false;
};

inline constexpr std::size_t kMaxRejectedLines = 20;
inline constexpr std::size_t kMaxRejectedLineCodePoints = 60;
// 导入用的文本文件最大 2 MB：5000 条、每侧 64 个字的表远小于这个数，再大就不是纠正词表了。
inline constexpr std::uintmax_t kMaxImportFileBytes = 2 * 1024 * 1024;

CorrectionsResult ListCorrections();
CorrectionsResult AddCorrection(const std::string &from, const std::string &to);
CorrectionsResult DeleteCorrection(const std::string &from);
CorrectionsResult ImportCorrections(const std::string &text, VoiceCorrections::Mode mode);
// 读入一个文本文件：UTF-8（可带 BOM）、带 BOM 的 UTF-16，都不是时按系统的 GB18030 解。
CorrectionsResult ReadCorrectionsFile(const std::filesystem::path &path);
// 把当前的表存成文本文件，格式与 voice_corrections.txt 相同，可以原样导回。
CorrectionsResult ExportCorrections(const std::filesystem::path &path);
// 「打开」「另存为」对话框；取消时返回空路径。
std::filesystem::path PromptForCorrectionsFile(HWND owner);
std::filesystem::path PromptForCorrectionsExport(HWND owner);
} // namespace voice_settings_host
