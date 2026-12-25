// uiview.cpp
//
// Copyright (c) 2019-2023 Kristofer Berggren
// All rights reserved.
//
// nchat is distributed under the MIT license, see LICENSE for details.

#include "uiview.h"

#include "terminalbadge.h"

#include "log.h"
#include "uiconfig.h"
#include "uientryview.h"
#include "uihelpview.h"
#include "uihistoryview.h"
#include "uikeyconfig.h"
#include "uilistborderview.h"
#include "uilistview.h"
#include "uiscreen.h"
#include "uistatusview.h"
#include "uitopview.h"
#include "uiviewbase.h"

UiView::UiView(UiModel* p_UiModel)
  : m_UiModel(p_UiModel)
{
  m_EmojiEnabled = UiConfig::GetBool("emoji_enabled");
  m_HelpEnabled = UiConfig::GetBool("help_enabled");
  m_ListEnabled = UiConfig::GetBool("list_enabled");
  m_StatusEnabled = UiConfig::GetBool("status_enabled");
  m_TopEnabled = UiConfig::GetBool("top_enabled");
  m_ListWidth = UiConfig::GetNum("list_width");
  m_EntryHeight = std::max(1, UiConfig::GetNum("entry_height"));
}

UiView::~UiView()
{
  UiConfig::SetBool("emoji_enabled", m_EmojiEnabled);
  UiConfig::SetBool("help_enabled", m_HelpEnabled);
  UiConfig::SetBool("list_enabled", m_ListEnabled);
  UiConfig::SetBool("top_enabled", m_TopEnabled);
  UiConfig::SetNum("list_width", m_ListWidth);
}

void UiView::Init()
{
  m_UiScreen = std::make_shared<UiScreen>();

  {
    int w = m_UiScreen->W();
    int h = 1;
    int x = 0;
    int y = 0;
    UiViewParams params(x, y, w, h, m_TopEnabled, m_UiModel);
    m_UiTopView = std::make_shared<UiTopView>(params);
  }

  {
    int w = m_UiScreen->W();
    int h = 1;
    int x = 0;
    int y = m_UiScreen->H() - h;
    UiViewParams params(x, y, w, h, m_HelpEnabled, m_UiModel);
    m_UiHelpView = std::make_shared<UiHelpView>(params);
  }

  {
    int w = m_UiScreen->W();
    int h = m_EntryHeight;
    int x = 0;
    int y = m_UiScreen->H() - m_UiHelpView->H() - h;
    UiViewParams params(x, y, w, h, m_EntryEnabled, m_UiModel);
    m_UiEntryView = std::make_shared<UiEntryView>(params);
  }

  {
    int w = m_UiScreen->W();
    int h = 1;
    int x = 0;
    int y = m_UiScreen->H() - m_UiHelpView->H() - m_UiEntryView->H() - h;
    UiViewParams params(x, y, w, h, m_StatusEnabled, m_UiModel);
    m_UiStatusView = std::make_shared<UiStatusView>(params);
  }

  {
    int w = GetEffectiveListWidth();
    int h = m_UiScreen->H() - m_UiTopView->H() - m_UiHelpView->H() -
      m_UiEntryView->H() - m_UiStatusView->H();
    int x = 0;
    int y = m_UiTopView->H();
    UiViewParams params(x, y, w, h, m_ListEnabled, m_UiModel);
    m_UiListView = std::make_shared<UiListView>(params);
  }

  {
    int w = 1;
    int h = m_UiScreen->H() - m_UiTopView->H() - m_UiHelpView->H() -
      m_UiEntryView->H() - m_UiStatusView->H();
    int x = m_UiListView->X() + m_UiListView->W();
    int y = m_UiTopView->H();
    UiViewParams params(x, y, w, h, m_ListEnabled && (m_ListWidth > 0), m_UiModel);
    m_UiListBorderView = std::make_shared<UiListBorderView>(params);
  }

  {
    int x = m_UiListBorderView->X() + m_UiListBorderView->W();
    int w = m_UiScreen->W() - x;
    int h = m_UiScreen->H() - m_UiTopView->H() - m_UiHelpView->H() -
      m_UiEntryView->H() - m_UiStatusView->H();
    int y = m_UiTopView->H();
    UiViewParams params(x, y, w, h, m_HistoryEnabled, m_UiModel);
    m_UiHistoryView = std::make_shared<UiHistoryView>(params);
  }
}

void UiView::Draw()
{
  UiCursesText::BeginFrame();
  m_UiTopView->Draw();
  m_UiHelpView->Draw();
  m_UiStatusView->Draw();
  m_UiListView->Draw();
  m_UiListBorderView->Draw();
  m_UiHistoryView->Draw();
  m_UiEntryView->Draw();
  curs_set(1);
  UiCursesText::EndFrame();
  UiHistoryView::FlushThumbnails();
}

void UiView::TerminalBell()
{
  LOG_DEBUG("bell");
#ifdef __APPLE__
  // Own both transitions. Kitty's BEL badge caches its label internally, so
  // externally clearing it can prevent the next identical BEL from restoring it.
  if (SetKittyBadge(true)) return;
#endif
  beep();
}

void UiView::ClearTerminalBadge()
{
  SyncTerminalBadge(false);
}

bool UiView::SyncTerminalBadge(bool p_Active)
{
#ifdef __APPLE__
  if (!SetKittyBadge(p_Active))
  {
    LOG_DEBUG("terminal badge awaiting Kitty acknowledgement; will retry");
    return false;
  }
#else
  (void)p_Active;
#endif
  return true;
}

void UiView::SetEmojiEnabled(bool p_Enabled)
{
  m_EmojiEnabled = p_Enabled;
}

bool UiView::GetEmojiEnabled()
{
  return m_EmojiEnabled;
}

void UiView::SetTopEnabled(bool p_Enabled)
{
  m_TopEnabled = p_Enabled;
}

bool UiView::GetTopEnabled()
{
  return m_TopEnabled;
}

void UiView::SetHelpEnabled(bool p_Enabled)
{
  m_HelpEnabled = p_Enabled;
}

bool UiView::GetHelpEnabled()
{
  return m_HelpEnabled;
}

void UiView::SetListEnabled(bool p_Enabled)
{
  m_ListEnabled = p_Enabled;
}

bool UiView::GetListEnabled()
{
  return m_ListEnabled;
}

void UiView::SetListDirty(bool p_Dirty)
{
  m_UiListView->SetDirty(p_Dirty);
}

void UiView::SetStatusDirty(bool p_Dirty)
{
  m_UiStatusView->SetDirty(p_Dirty);
}

void UiView::SetHistoryDirty(bool p_Dirty)
{
  m_UiHistoryView->SetDirty(p_Dirty);
}

void UiView::SetHelpDirty(bool p_Dirty)
{
  m_UiHelpView->SetDirty(p_Dirty);
}

void UiView::SetEntryDirty(bool p_Dirty)
{
  m_UiEntryView->SetDirty(p_Dirty);
}

int UiView::GetHistoryShowCount()
{
  return m_UiHistoryView->GetHistoryShowCount();
}

int UiView::GetHistoryLines()
{
  return m_UiHistoryView->H();
}

int UiView::GetEntryWidth()
{
  return m_UiEntryView->W();
}

int UiView::GetScreenWidth()
{
  return m_UiScreen->W();
}

int UiView::GetScreenHeight()
{
  return m_UiScreen->H();
}

int UiView::GetEffectiveListWidth()
{
  // Automatic width: about a seventh of the terminal, at most 32 columns and
  // never narrower than list_width. Adjusting the width by key turns it off.
  if (!UiConfig::GetBool("list_width_auto") || (m_ListWidth <= 0) || !m_UiScreen) return m_ListWidth;

  return std::max(m_ListWidth, std::min(32, (m_UiScreen->W() * 14) / 100));
}

void UiView::DecreaseListWidth()
{
  m_ListWidth = GetEffectiveListWidth();
  UiConfig::SetBool("list_width_auto", false);
  if (m_ListWidth > 0)
  {
    --m_ListWidth;
  }
}

void UiView::IncreaseListWidth()
{
  m_ListWidth = GetEffectiveListWidth();
  UiConfig::SetBool("list_width_auto", false);
  if (m_ListWidth < m_UiScreen->W())
  {
    ++m_ListWidth;
  }
}
