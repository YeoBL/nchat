// uitopview.h
//
// Copyright (c) 2019-2021 Kristofer Berggren
// All rights reserved.
//
// nchat is distributed under the MIT license, see LICENSE for details.

#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "uiviewbase.h"

class UiTopView : public UiViewBase
{
public:
  UiTopView(const UiViewParams& p_Params);

  virtual void Draw();

  static std::string AccountLabel(const std::string& p_ProfileId, bool p_Full = false);
  static bool IsAccountAlert(uint32_t p_Flags);

  // Accounts as "WhatsApp Online · Telegram Offline", offline/connecting ones
  // first. Falls back to "WA"/"TG" and then trims to fit p_MaxW columns.
  // p_AlertSpans gets [start, end) display columns of each alert account.
  static std::wstring LayoutAccounts(const std::vector<std::pair<std::string, uint32_t>>& p_Accounts, int p_MaxW,
                                     std::vector<std::pair<int, int>>& p_AlertSpans);
};
