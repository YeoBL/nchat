// uitopview.cpp
//
// Copyright (c) 2019-2024 Kristofer Berggren
// All rights reserved.
//
// nchat is distributed under the MIT license, see LICENSE for details.

#include "uitopview.h"

#include "appconfig.h"
#include "apputil.h"
#include "status.h"
#include "strutil.h"
#include "uicolorconfig.h"
#include "uiconfig.h"
#include "uimodel.h"

UiTopView::UiTopView(const UiViewParams& p_Params)
  : UiViewBase(p_Params)
{
}

std::string UiTopView::AccountLabel(const std::string& p_ProfileId, bool p_Full)
{
  if (p_ProfileId.rfind("WhatsApp", 0) == 0) return p_Full ? "WhatsApp" : "WA";
  if (p_ProfileId.rfind("Telegram", 0) == 0) return p_Full ? "Telegram" : "TG";
  if (p_ProfileId.rfind("Signal", 0) == 0) return p_Full ? "Signal" : "SG";
  return p_ProfileId.substr(0, p_ProfileId.find('_'));
}

bool UiTopView::IsAccountAlert(uint32_t p_Flags)
{
  // Offline or still connecting; syncing and the like are normal activity.
  return !(p_Flags & Status::FlagOnline) || (p_Flags & Status::FlagConnecting);
}

std::wstring UiTopView::LayoutAccounts(const std::vector<std::pair<std::string, uint32_t>>& p_Accounts, int p_MaxW,
                                       std::vector<std::pair<int, int>>& p_AlertSpans)
{
  std::vector<std::pair<std::string, uint32_t>> ordered;
  for (const auto& account : p_Accounts)
  {
    if (IsAccountAlert(account.second)) ordered.push_back(account);
  }
  for (const auto& account : p_Accounts)
  {
    if (!IsAccountAlert(account.second)) ordered.push_back(account);
  }

  static const std::wstring separator = L" \x00B7 ";
  std::wstring result;
  for (const bool full : { true, false })
  {
    result.clear();
    p_AlertSpans.clear();
    for (const auto& account : ordered)
    {
      if (!result.empty()) result += separator;
      const int start = StrUtil::WStringWidth(result);
      result += StrUtil::ToWString(AccountLabel(account.first, full) + " " + Status::ToString(account.second));
      if (IsAccountAlert(account.second)) p_AlertSpans.push_back({ start, StrUtil::WStringWidth(result) });
    }

    if (StrUtil::WStringWidth(result) <= p_MaxW) return result;
  }

  result = StrUtil::TrimWString(result, std::max(0, p_MaxW));
  const int width = StrUtil::WStringWidth(result);
  for (auto& span : p_AlertSpans)
  {
    span.first = std::min(span.first, width);
    span.second = std::min(span.second, width);
  }

  return result;
}

void UiTopView::Draw()
{
  static const bool awayStatusIndication = UiConfig::GetBool("away_status_indication");
  static const uint32_t fullMask = ~static_cast<uint32_t>(0);
  static const uint32_t statusMask = fullMask & (awayStatusIndication ? fullMask : ~Status::FlagAway);

  static uint32_t lastStatus = 0;
  uint32_t status = Status::Get(statusMask);
  m_Dirty |= (status != lastStatus);
  lastStatus = status;

  // With several accounts, show each one's own state so one account dropping
  // offline is not hidden behind another being online.
  static const bool perAccount = UiConfig::GetBool("top_status_per_account");
  std::vector<std::pair<std::string, uint32_t>> accounts;
  std::string accountsStr;
  const std::vector<std::string> profileIds = perAccount ? m_Model->GetProfileIdsLocked() : std::vector<std::string>();
  if (profileIds.size() > 1)
  {
    for (const auto& profileId : profileIds)
    {
      const uint32_t flags = Status::GetProfileFlags(profileId) & statusMask;
      accounts.push_back({ profileId, flags });
      accountsStr += profileId + ":" + Status::ToString(flags) + ";";
    }
  }

  static std::string lastAccountsStr;
  m_Dirty |= (accountsStr != lastAccountsStr);
  lastAccountsStr = accountsStr;

  if (!m_Dirty) return;
  m_Dirty = false;

  m_Model->OnStatusUpdateLocked(status);

  if (!m_Enabled) return;

  curs_set(0);

  int topPadLeft = 1;
  int topPadRight = 1;
  static int colorPair = UiColorConfig::GetColorPair("top_color");
  static int attribute = UiColorConfig::GetAttribute("top_attr");

  UiCursesText::Erase(m_Win);
  wbkgd(m_Win, attribute | colorPair | ' ');
  wattron(m_Win, attribute | colorPair);

  // simple proxy config check
  static const std::string statusSuffixStr = []()
  {
    const std::string proxyHost = AppConfig::GetStr("proxy_host");
    const int proxyPort = AppConfig::GetNum("proxy_port");
    const bool proxyEnabled = (!proxyHost.empty() && (proxyPort != 0));
    if (proxyEnabled)
    {
      std::string proxyIndicator = UiConfig::GetStr("proxy_indicator");
      return " " + proxyIndicator;
    }

    return std::string("");
  }();

  static const bool topShowVersion = UiConfig::GetBool("top_show_version");
  static const std::string appNameVersion = AppUtil::GetAppName(topShowVersion);
  std::wstring topWStrLeft = StrUtil::ToWString(std::string(topPadLeft, ' ') + appNameVersion);
  int topStrLeftWidth = StrUtil::WStringWidth(topWStrLeft);

  if (!accounts.empty())
  {
    // Account states sit right after the app name, where the eye starts.
    static const std::wstring gap = L"  ";
    const std::wstring suffix = StrUtil::ToWString(statusSuffixStr);
    const int accountsX = topStrLeftWidth + StrUtil::WStringWidth(gap);
    const int maxW = m_W - accountsX - StrUtil::WStringWidth(suffix) - topPadRight;
    std::vector<std::pair<int, int>> alertSpans;
    const std::wstring accountsWStr = LayoutAccounts(accounts, maxW, alertSpans);
    std::wstring topWStr = StrUtil::TrimPadWString(topWStrLeft + gap + accountsWStr + suffix, m_W);
    UiCursesText::Draw(m_Win, 0, 0, topWStr.c_str(), topWStr.size());

    // Offline or connecting accounts are drawn inverted so they stand out.
    for (const auto& span : alertSpans)
    {
      if (span.second <= span.first) continue;
      std::wstring alertText;
      int col = 0;
      for (const wchar_t ch : accountsWStr)
      {
        if ((col >= span.first) && (col < span.second)) alertText += ch;
        col += StrUtil::WStringWidth(std::wstring(1, ch));
      }
      wattroff(m_Win, attribute);
      wattron(m_Win, (attribute ^ A_REVERSE) | A_BOLD);
      UiCursesText::Draw(m_Win, 0, accountsX + span.first, alertText.c_str(), alertText.size());
      wattroff(m_Win, (attribute ^ A_REVERSE) | A_BOLD);
      wattron(m_Win, attribute);
    }
  }
  else
  {
    const std::string statusStr = Status::ToString(status) + statusSuffixStr;
    std::wstring topWStrRight = StrUtil::ToWString(statusStr + std::string(topPadRight, ' '));
    int topStrRightWidth = StrUtil::WStringWidth(topWStrRight);
    const int pad = std::max(0, m_W - topStrLeftWidth - topStrRightWidth);
    std::wstring topWStr = StrUtil::TrimPadWString(topWStrLeft + std::wstring(pad, ' ') + topWStrRight, m_W);
    UiCursesText::Draw(m_Win, 0, 0, topWStr.c_str(), topWStr.size());
  }

  wattroff(m_Win, attribute | colorPair);
  UiCursesText::Refresh(m_Win);
}
