// uiconfig.cpp
//
// Copyright (c) 2019-2026 Kristofer Berggren
// All rights reserved.
//
// nchat is distributed under the MIT license, see LICENSE for details.

#include "uiconfig.h"

#include <map>

#include "fileutil.h"
#include "strutil.h"

Config UiConfig::m_Config;

void UiConfig::Init()
{
  const std::map<std::string, std::string> defaultConfig =
  {
    { "attachment_indicator", "\xF0\x9F\x93\x8E" },
    { "attachment_open_command", "" },
    { "auto_compose_command", "" },
    { "auto_compose_enabled", "0" },
    { "auto_compose_history_count", "25" },
    { "auto_select_chat_timeout_sec", "1" },
    { "away_status_indication", "0" },
    { "call_command", "" },
    { "chat_picker_sorted_alphabetically", "0" },
    { "confirm_archiving", "1" },
    { "confirm_deletion", "1" },
    { "confirm_send_pasted_image", "1" },
    { "desktop_notify_active_current", "0" },
    { "desktop_notify_active_noncurrent", "1" },
    { "desktop_notify_command", "" },
    { "desktop_notify_connectivity", "1" },
    { "desktop_notify_enabled", "0" },
    { "desktop_notify_inactive", "1" },
    { "downloadable_indicator", "+" },
    { "edited_indicator", "\xe2\x9c\x8e" },
    { "emoji_enabled", "1" },
    { "entry_height", "4" },
    { "failed_indicator", "\xe2\x9c\x97" },
    { "file_picker_command", "" },
    { "file_picker_persist_dir", "1" },
    { "help_enabled", "1" },
    { "home_fetch_all", "0" },
    { "linefeed_on_enter", "1" },
    { "link_open_command", "" },
    { "list_enabled", "1" },
    { "list_width", "14" },
    { "listdialog_show_filter", "1" },
    { "mark_read_any_chat", "0" },
    { "mark_read_on_view", "1" },
    { "mark_read_when_inactive", "0" },
    { "message_edit_command", "" },
    { "message_open_command", "" },
    { "muted_indicate_unread", "1" },
    { "muted_notify_unread", "0" },
    { "muted_position_by_timestamp", "1" },
    { "notify_every_unread", "1" },
    { "online_status_share", "1" },
    { "online_status_dynamic", "1" },
    { "phone_number_indicator", "" },
    { "pinned_indicator", "\xe2\x9a\xb2" },
    { "presence_keep_available", "1" },
    { "presence_poll_count", "50" },
    { "presence_poll_count_telegram", "-1" },
    { "presence_poll_count_whatsapp", "-1" },
    { "presence_poll_enabled", "1" },
    { "presence_poll_fast_interval", "5" },
    { "presence_poll_heartbeat_sec", "300" },
    { "presence_poll_hidden_detect_sec", "172800" },
    { "presence_poll_interval", "120" },
    { "presence_poll_telegram_interval", "5" },
    { "proxy_indicator", "\xF0\x9F\x94\x92" },
    { "read_indicator", "\xe2\x9c\x93" },
    { "record_app", "" },
    { "reactions_enabled", "1" },
    { "spell_check_command", "" },
    { "status_broadcast", "1" },
    { "status_enabled", "1" },
    { "syncing_indicator", "\xe2\x87\x84" },
    { "tab_size", "4" },
    { "terminal_bell_active", "0" },
    { "terminal_bell_inactive", "1" },
    { "terminal_title", "" },
    { "top_enabled", "1" },
    { "top_show_version", "0" },
    { "thumbnail_command", "nchat-thumbnails" },
    { "transfer_send_caption", "1" },
    { "transcribe_command", "" },
    { "transcribe_app", "" },
    { "typing_status_share", "1" },
    { "undo_clear_input", "1" },
    { "escape_delay_ms", "50" },
    { "entry_mode_hint", "1" },
    { "read_receipts", "1" },
    { "list_width_auto", "1" },
    { "list_show_time", "1" },
    { "list_service_marker", "1" },
    { "top_status_per_account", "1" },
    { "history_date_divider", "1" },
    { "history_unread_divider", "1" },
    { "unread_indicator", "*" },
  };

  const std::string configPath(FileUtil::GetApplicationDir() + std::string("/ui.conf"));
  m_Config = Config(configPath, defaultConfig);
}

void UiConfig::Cleanup()
{
  m_Config.Save();
}

bool UiConfig::GetBool(const std::string& p_Param)
{
  return m_Config.Get(p_Param) == "1";
}

void UiConfig::SetBool(const std::string& p_Param, const bool& p_Value)
{
  m_Config.Set(p_Param, p_Value ? "1" : "0");
}

std::string UiConfig::GetStr(const std::string& p_Param)
{
  return m_Config.Get(p_Param);
}

int UiConfig::GetNum(const std::string& p_Param)
{
  const std::string value = m_Config.Get(p_Param);
  if (!StrUtil::IsInteger(value)) return 0;

  return StrUtil::ToInteger(value);
}

void UiConfig::SetNum(const std::string& p_Param, const int& p_Value)
{
  m_Config.Set(p_Param, std::to_string(p_Value));
}
