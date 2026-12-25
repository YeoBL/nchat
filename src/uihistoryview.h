// uihistoryview.h
//
// Copyright (c) 2019-2023 Kristofer Berggren
// All rights reserved.
//
// nchat is distributed under the MIT license, see LICENSE for details.

#pragma once

#include <cstdint>
#include <string>

#include "uiviewbase.h"

class UiHistoryView : public UiViewBase
{
public:
  UiHistoryView(const UiViewParams& p_Params);
  virtual ~UiHistoryView();

  virtual void Draw();
  int GetHistoryShowCount();
  static void SuspendThumbnails();
  static void ResumeThumbnails();
  static void FlushThumbnails();

  // Text for the row between a message and the older one above it: a date
  // when the day changes, "New messages" above the first unread one.
  static std::string DividerText(int64_t p_NewerMs, int64_t p_OlderMs, bool p_UnreadBoundary, int64_t p_NowMs);

private:
  std::string GetTimeString(int64_t p_TimeSent);

private:
  WINDOW* m_PaddedWin = nullptr;
  int m_PaddedH = 0;
  int m_PaddedW = 0;
  int m_HistoryShowCount = 0;
  std::string m_ThumbnailCommand;
  bool m_ThumbnailCommandHasImages = false;
  bool m_ThumbnailsVisible = false;
  bool m_ThumbnailSelectionActive = false;
  uint64_t m_ThumbnailRevision = 0;
};
