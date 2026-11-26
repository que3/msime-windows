#pragma once

#include <windows.h>

namespace VoiceInput::Detail
{
// The low-level keyboard hook entry installed by Initialize(). Tests feed this
// same boundary synthetic KBDLLHOOKSTRUCT events; no OS hook is installed.
LRESULT CALLBACK KeyboardHookProc(int code, WPARAM wparam, LPARAM lparam);
// 鼠标中键两种触发方式用的低级鼠标钩子入口，只在那两种方式下安装。测试同样直接喂合成的
// MSLLHOOKSTRUCT，不装系统钩子。
LRESULT CALLBACK MouseHookProc(int code, WPARAM wparam, LPARAM lparam);
} // namespace VoiceInput::Detail
