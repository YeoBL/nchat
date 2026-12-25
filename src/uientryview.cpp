// uientryview.cpp
//
// Copyright (c) 2019-2025 Kristofer Berggren
// All rights reserved.
//
// nchat is distributed under the MIT license, see LICENSE for details.

#include "uientryview.h"

#include <algorithm>

#include "strutil.h"
#include "uicolorconfig.h"
#include "uimodel.h"

UiEntryView::UiEntryView(const UiViewParams& p_Params)
  : UiViewBase(p_Params)
{
}

void UiEntryView::Draw()
{
  if (!m_Enabled) return;

  if (!m_Dirty)
  {
    wmove(m_Win, m_CursY, m_CursX);
    UiCursesText::Refresh(m_Win);
    return;
  }

  m_Dirty = false;

  curs_set(0);

  // While replying or editing, the first row says what ^X will do.
  const std::string context = m_Model->GetModeContextLocked();
  const int contextRows = (!context.empty() && (m_H >= 2)) ? 1 : 0;
  const int textRows = m_H - contextRows;

  std::wstring input = m_Model->GetEntryStrLocked();
  const int inputPos = m_Model->GetEntryPosLocked();
  std::wstring line;
  std::vector<std::wstring> lines;
  int cx = 0;
  int cy = 0;
  lines = StrUtil::WordWrap(input, m_W, false, false, false, 2, inputPos, cy, cx);

  static int colorPair = UiColorConfig::GetColorPair("entry_color");
  static int attribute = UiColorConfig::GetAttribute("entry_attr");

  UiCursesText::Erase(m_Win);
  wbkgd(m_Win, attribute | colorPair | ' ');
  wattron(m_Win, attribute | colorPair);

  int yoffs = (cy < (textRows - 1)) ? 0 : (cy - (textRows - 1));

  if (contextRows > 0)
  {
    std::wstring wcontext = StrUtil::TrimWString(StrUtil::ToWString(context), m_W);
    wattron(m_Win, A_DIM);
    UiCursesText::Draw(m_Win, 0, 0, wcontext.c_str(), wcontext.size());
    wattroff(m_Win, A_DIM);
  }

  for (int i = 0; i < textRows; ++i)
  {
    if ((i + yoffs) < (int)lines.size())
    {
      line = lines.at(i + yoffs).c_str();
      line.erase(std::remove(line.begin(), line.end(), EMOJI_PAD), line.end());
      UiCursesText::Draw(m_Win, i + contextRows, 0, line.c_str(), line.size());
    }
  }

  wattroff(m_Win, attribute | colorPair);

  std::wstring cursorPrefix = (cy < static_cast<int>(lines.size())) ? lines[cy].substr(0, cx) : L"";
  cursorPrefix.erase(std::remove(cursorPrefix.begin(), cursorPrefix.end(), EMOJI_PAD), cursorPrefix.end());
  m_CursX = std::min(std::max(0, m_W - 1), UiCursesText::Width(cursorPrefix));
  m_CursY = (cy - yoffs) + contextRows;

  wmove(m_Win, m_CursY, m_CursX);
  UiCursesText::Refresh(m_Win);
}
