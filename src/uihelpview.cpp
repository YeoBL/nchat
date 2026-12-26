// uihelpview.cpp
//
// Copyright (c) 2019-2026 Kristofer Berggren
// All rights reserved.
//
// nchat is distributed under the MIT license, see LICENSE for details.

#include "uihelpview.h"

#include <algorithm>

#include "strutil.h"
#include "uicolorconfig.h"
#include "uikeyconfig.h"
#include "uimodel.h"

UiHelpView::UiHelpView(const UiViewParams& p_Params)
  : UiViewBase(p_Params)
{
}

void UiHelpView::Draw()
{
  if (!m_Enabled || !m_Dirty) return;
  m_Dirty = false;

  curs_set(0);

  // Short, plain-word hints for the current mode. Everything else is one key
  // away in the F1 command palette, which the bar always names last.
  static std::wstring otherHelpItem = []()
  {
    std::vector<std::wstring> helpItems;
    AppendHelpItem("other_commands_help", "More", helpItems);
    return !helpItems.empty() ? L"  " + helpItems.at(0) : std::wstring();
  }();

  // The F1 palette hint ends every bar (except in dialogs), on every page.
  static std::wstring paletteHelpItem = []()
  {
    std::vector<std::wstring> helpItems;
    AppendHelpItem("command_palette", "All commands", helpItems);
    return !helpItems.empty() ? helpItems.at(0) : std::wstring();
  }();

  static std::vector<std::wstring> listDialogHelpItems = []()
  {
    std::vector<std::wstring> helpItems;
    AppendHelpItem("ok", "Select", helpItems);
    AppendHelpItem("escape", "Close", helpItems);
    AppendHelpItem("abc", "Type to filter", helpItems);
    AppendHelpItem("backspace", "Delete filter", helpItems);
    AppendHelpItem("left", "Back", helpItems);
    return helpItems;
  }();

  static std::vector<std::wstring> fileListDialogHelpItems = []()
  {
    std::vector<std::wstring> helpItems;
    AppendHelpItem("ok", "Select", helpItems);
    AppendHelpItem("escape", "Close", helpItems);
    AppendHelpItem("abc", "Type to filter", helpItems);
    AppendHelpItem("backspace", "Delete filter", helpItems);
    AppendHelpItem("left", "Parent folder", helpItems);
    return helpItems;
  }();

  static std::vector<std::wstring> messageDialogHelpItems = []()
  {
    std::vector<std::wstring> helpItems;
    AppendHelpItem("ok", "OK", helpItems);
    AppendHelpItem("escape", "Cancel", helpItems);
    return helpItems;
  }();

  static std::vector<std::wstring> editMessageHelpItems = []()
  {
    std::vector<std::wstring> helpItems;
    AppendHelpItem("send_msg", "Save edit", helpItems);
    AppendHelpItem("escape", "Cancel edit", helpItems);
    AppendHelpItem("begin_line_alt", "Line start", helpItems);
    AppendHelpItem("end_line", "Line end", helpItems);
    return helpItems;
  }();

  static std::vector<std::wstring> mainSelectHelpItems = []()
  {
    std::vector<std::wstring> helpItems;
    AppendHelpItem("send_msg", "Reply", helpItems);
    AppendHelpItem("react", "React", helpItems);
    AppendHelpItem("copy", "Copy", helpItems);
    AppendHelpItem("forward_msg", "Forward", helpItems);
    AppendHelpItem("edit_msg", "Edit", helpItems);
    AppendHelpItem("delete_msg", "Delete", helpItems);
    AppendHelpItem("open", "Open file", helpItems);
    AppendHelpItem("open_link", "Open link", helpItems);
    AppendHelpItem("message_info", "Receipts", helpItems);
    AppendHelpItem("jump_quoted", "Go to quote", helpItems);
    AppendHelpItem("escape", "Done", helpItems);
    return helpItems;
  }();

  static std::vector<std::wstring> mainDefaultHelpItems = []()
  {
    std::vector<std::wstring> helpItems;
    AppendHelpItem("send_msg", "Send", helpItems);
    AppendHelpItem("begin_line_alt", "Line start", helpItems);
    AppendHelpItem("end_line", "Line end", helpItems);
    AppendHelpItem("up", "Select message", helpItems);
    AppendHelpItem("next_chat", "Next chat", helpItems);
    AppendHelpItem("unread_chat", "Next unread", helpItems);
    AppendHelpItem("history_newest_alt", "Newest", helpItems);
    AppendHelpItem("goto_chat", "Go to chat", helpItems);
    AppendHelpItem("select_emoji", "Emoji", helpItems);
    AppendHelpItem("transfer", "Send file", helpItems);
    AppendHelpItem("find", "Find", helpItems);
    AppendHelpItem("global_search", "Search all", helpItems);
    AppendHelpItem("client_actions", "Tools", helpItems);
    AppendHelpItem("toggle_read_receipts", "Receipts on/off", helpItems);
    AppendHelpItem("quit", "Quit", helpItems);
    return helpItems;
  }();

  static std::vector<std::wstring> listDialogHelpViews;
  static std::vector<std::wstring> fileListDialogHelpViews;
  static std::vector<std::wstring> messageDialogHelpViews;
  static std::vector<std::wstring> editMessageHelpViews;
  static std::vector<std::wstring> selectHelpViews;
  static std::vector<std::wstring> defaultHelpViews;

  static int prevW = 0;
  if (m_W != prevW)
  {
    prevW = m_W;

    const int maxW = m_W - 2;
    listDialogHelpViews = GetHelpViews(maxW, listDialogHelpItems, otherHelpItem, L"");
    fileListDialogHelpViews = GetHelpViews(maxW, fileListDialogHelpItems, otherHelpItem, L"");
    messageDialogHelpViews = GetHelpViews(maxW, messageDialogHelpItems, otherHelpItem, L"");
    editMessageHelpViews = GetHelpViews(maxW, editMessageHelpItems, otherHelpItem, paletteHelpItem);
    selectHelpViews = GetHelpViews(maxW, mainSelectHelpItems, otherHelpItem, paletteHelpItem);
    defaultHelpViews = GetHelpViews(maxW, mainDefaultHelpItems, otherHelpItem, paletteHelpItem);
  }

  static int colorPair = UiColorConfig::GetColorPair("help_color");
  static int attribute = UiColorConfig::GetAttribute("help_attr");

  UiCursesText::Erase(m_Win);
  wbkgd(m_Win, attribute | colorPair | ' ');
  wattron(m_Win, attribute | colorPair);

  std::wstring wstr;
  if (m_Model->GetFileListDialogActiveLocked())
  {
    wstr = fileListDialogHelpViews.at(m_Model->GetHelpOffsetLocked() % fileListDialogHelpViews.size());
  }
  else if (m_Model->GetListDialogActiveLocked())
  {
    wstr = listDialogHelpViews.at(m_Model->GetHelpOffsetLocked() % listDialogHelpViews.size());
  }
  else if (m_Model->GetMessageDialogActiveLocked())
  {
    wstr = messageDialogHelpViews.at(m_Model->GetHelpOffsetLocked() % messageDialogHelpViews.size());
  }
  else if (m_Model->GetEditMessageActiveLocked())
  {
    wstr = editMessageHelpViews.at(m_Model->GetHelpOffsetLocked() % editMessageHelpViews.size());
  }
  else if (m_Model->GetSelectMessageActiveLocked())
  {
    wstr = selectHelpViews.at(m_Model->GetHelpOffsetLocked() % selectHelpViews.size());
  }
  else
  {
    wstr = defaultHelpViews.at(m_Model->GetHelpOffsetLocked() % defaultHelpViews.size());
  }

  wstr = L" " + wstr + std::wstring(std::max(m_W - (int)wstr.size(), 0), L' ');
  wstr = StrUtil::TrimWString(wstr, m_W);
  UiCursesText::Draw(m_Win, 0, 0, wstr.c_str(), wstr.size());

  wattroff(m_Win, attribute | colorPair);
  UiCursesText::Refresh(m_Win);
}

std::vector<std::wstring> UiHelpView::GetHelpViews(const int p_MaxW, const std::vector<std::wstring>& p_HelpItems,
                                                   const std::wstring& p_OtherHelpItem,
                                                   const std::wstring& p_LastHelpItem)
{
  static const std::wstring separator = L"  ";
  const std::wstring last = p_LastHelpItem.empty() ? std::wstring() : separator + p_LastHelpItem;
  std::vector<std::wstring> helpViews;
  std::wstring helpView = StrUtil::Join(p_HelpItems, separator) + last;
  if (StrUtil::WStringWidth(helpView) <= p_MaxW)
  {
    helpViews.push_back(helpView);
  }
  else
  {
    // Every page ends with the "more" key and the last item, so the F1 hint
    // stays visible however narrow the terminal is.
    const std::wstring suffix = p_OtherHelpItem + last;
    helpView.clear();
    for (int i = 0; i < (int)p_HelpItems.size(); ++i)
    {
      if (helpView.empty())
      {
        helpView = p_HelpItems.at(i);
      }
      else
      {
        if (StrUtil::WStringWidth(helpView + separator + p_HelpItems.at(i) + suffix) < p_MaxW)
        {
          helpView += separator + p_HelpItems.at(i);
        }
        else
        {
          helpView += suffix;
          helpViews.push_back(helpView);
          helpView = p_HelpItems.at(i);
        }
      }
    }

    if (!helpView.empty())
    {
      helpView += suffix;
      helpViews.push_back(helpView);
    }
  }

  return helpViews;
}

void UiHelpView::AppendHelpItem(const std::string& p_Func, const std::string& p_Desc,
                                std::vector<std::wstring>& p_HelpItems)
{
  const std::string keyDisplay = GetKeyDisplay(p_Func);
  if (!keyDisplay.empty())
  {
    const std::string helpItem = keyDisplay + " " + p_Desc;
    p_HelpItems.push_back(StrUtil::ToWString(helpItem));
  }
}

std::string UiHelpView::GetKeyDisplay(const std::string& p_Func)
{
  return UiKeyConfig::GetKeyDisplay(p_Func);
}
