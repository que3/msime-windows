#pragma once

bool OpenSettingsApplication();
bool OpenSettingsAboutApplication();
// 打开设置并直接停在「语音输入」页。
bool OpenSettingsVoiceApplication();
// 打开设置并直接停在「AI 服务」页（纪要气泡用它）。
bool OpenSettingsAiServiceApplication();
// 打开设置并直接停在「会议纪要」页（纪要气泡 settings:--meeting-minutes 用它）。
bool OpenSettingsMeetingMinutesApplication();
bool CloseSettingsApplication();
bool OpenEmojiPanelApplication();
bool CloseEmojiPanelApplication();
bool OpenKeyboardPanelApplication();
bool CloseKeyboardPanelApplication();
bool OpenHandwritingPanelApplication();
bool CloseHandwritingPanelApplication();
