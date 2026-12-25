// uilistview.cpp
//
// Copyright (c) 2019-2025 Kristofer Berggren
// All rights reserved.
//
// nchat is distributed under the MIT license, see LICENSE for details.

#include "uilistview.h"

#include <ctime>

#include "strutil.h"
#include "uicolorconfig.h"
#include "uiconfig.h"
#include "uimodel.h"

std::string UiListView::ServiceMarker(const std::string& p_ProfileId)
{
  if (p_ProfileId.rfind("WhatsApp", 0) == 0) return "W";
  if (p_ProfileId.rfind("Telegram", 0) == 0) return "T";
  if (p_ProfileId.rfind("Signal", 0) == 0) return "S";
  return p_ProfileId.empty() ? " " : p_ProfileId.substr(0, 1);
}

std::string UiListView::ShortTime(int64_t p_TimeMs)
{
  // Today: 14:05. Past week: Tue. Older: 5 Nov.
  if (p_TimeMs <= 0) return "";

  const time_t then = (time_t)(p_TimeMs / 1000);
  const time_t now = time(nullptr);
  struct tm thenTm;
  struct tm nowTm;
  localtime_r(&then, &thenTm);
  localtime_r(&now, &nowTm);

  char buf[16] = { 0 };
  if ((thenTm.tm_year == nowTm.tm_year) && (thenTm.tm_yday == nowTm.tm_yday))
  {
    strftime(buf, sizeof(buf), "%H:%M", &thenTm);
  }
  else if ((now >= then) && ((now - then) < (6 * 24 * 3600)))
  {
    strftime(buf, sizeof(buf), "%a", &thenTm);
  }
  else
  {
    strftime(buf, sizeof(buf), "%e %b", &thenTm);
  }

  std::string str = buf;
  if (!str.empty() && (str.at(0) == ' ')) str.erase(0, 1);
  return str;
}

UiListView::UiListView(const UiViewParams& p_Params)
  : UiViewBase(p_Params)
{
  if (m_Enabled)
  {
    int paddedY = m_Y + 1;
    int paddedX = m_X + 1;
    m_PaddedH = m_H - 2;
    m_PaddedW = m_W - 2;
    m_PaddedWin = newwin(m_PaddedH, m_PaddedW, paddedY, paddedX);

    static int colorPair = UiColorConfig::GetColorPair("list_color");
    static int attribute = UiColorConfig::GetAttribute("list_attr");

    UiCursesText::Erase(m_Win);
    wbkgd(m_Win, attribute | colorPair | ' ');
    UiCursesText::Refresh(m_Win);
  }
}

UiListView::~UiListView()
{
  if (m_PaddedWin != nullptr)
  {
    UiCursesText::Delete(m_PaddedWin);
    m_PaddedWin = nullptr;
  }
}

void UiListView::Draw()
{
  if (!m_Enabled || !m_Dirty) return;
  m_Dirty = false;

  curs_set(0);

  static int colorPair = UiColorConfig::GetColorPair("list_color");
  static int attribute = UiColorConfig::GetAttribute("list_attr");
  static int attributeSelected = UiColorConfig::GetAttribute("list_attr_selected");
  static int colorPairUnread = UiColorConfig::GetColorPair("list_color_unread");

  int index = std::max(0, m_Model->GetCurrentChatIndexLocked());
  const std::vector<std::pair<std::string, std::string>>& p_ChatVec = m_Model->GetChatVecLocked();

  const bool emojiEnabled = m_Model->GetEmojiEnabledLocked();
  static const bool showTimeConfig = UiConfig::GetBool("list_show_time");
  static const bool serviceMarkerConfig = UiConfig::GetBool("list_service_marker");
  const bool showService = serviceMarkerConfig && m_Model->IsMultipleProfilesLocked();
  const bool showTime = showTimeConfig && (m_PaddedW >= 20);

  struct Row
  {
    std::string name;
    bool isUnread = false;
    bool isMuted = false;
    std::string service;
    std::string time;
  };
  std::vector<Row> rows;
  for (auto& chatPair : p_ChatVec)
  {
    Row row;
    row.name = m_Model->GetContactListNameLocked(chatPair.first, chatPair.second, true /*p_AllowId*/,
                                                 true /*p_AllowAlias*/);
    row.isUnread = m_Model->GetChatIsUnreadLocked(chatPair.first, chatPair.second);
    row.isMuted = m_Model->GetChatInfoLocked(chatPair.first, chatPair.second).isMuted;
    if (showService) row.service = ServiceMarker(chatPair.first);
    if (showTime) row.time = ShortTime(m_Model->GetLastMessageTimeLocked(chatPair.first, chatPair.second));
    rows.push_back(row);
  }

  UiCursesText::Erase(m_PaddedWin);
  wbkgd(m_PaddedWin, attribute | colorPair | ' ');
  wattron(m_PaddedWin, attribute | colorPair);

  if (!rows.empty())
  {
    static const std::wstring wunread = StrUtil::ToWString(UiConfig::GetStr("unread_indicator"));
    int height = m_PaddedH;
    int count = rows.size();
    int offset = std::min(std::max(0, index - ((height - 1) / 2)), std::max(0, count - height));
    int last = std::min((height + offset), count);
    for (int i = offset; i < last; ++i)
    {
      const Row& row = rows[i];
      const int y = i - offset;
      const bool selected = (i == index);

      // Unread chats are bold and marked; muted chats are dim. The selection
      // keeps its own attribute so it reads the same as before.
      attr_t rowAttr = selected ? attributeSelected : attribute;
      if (row.isUnread) rowAttr |= A_BOLD;
      if (row.isMuted && !row.isUnread && !selected) rowAttr |= A_DIM;
      wattrset(m_PaddedWin, rowAttr | (row.isUnread ? colorPairUnread : colorPair));

      std::string name = emojiEnabled ? row.name : StrUtil::Textize(row.name);
      std::wstring left = row.service.empty() ? std::wstring() : StrUtil::ToWString(row.service + " ");
      std::wstring right;
      if (row.isUnread) right += wunread;
      if (!row.time.empty())
      {
        if (!right.empty()) right += L" ";
        right += StrUtil::ToWString(row.time);
      }

      const int rightW = right.empty() ? 0 : (StrUtil::WStringWidth(right) + 1);
      const int nameW = std::max(1, m_PaddedW - StrUtil::WStringWidth(left) - rightW);
      std::wstring line = left + StrUtil::TrimPadWString(StrUtil::ToWString(name), nameW);
      if (!right.empty()) line += L" " + right;
      line = StrUtil::TrimPadWString(line, m_PaddedW);
      UiCursesText::Draw(m_PaddedWin, y, 0, line.c_str(), line.size());
    }

    wattrset(m_PaddedWin, attribute | colorPair);
  }

  wattroff(m_PaddedWin, attribute | colorPair);
  UiCursesText::Refresh(m_PaddedWin);
}
