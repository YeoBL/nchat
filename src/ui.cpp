// ui.cpp
//
// Copyright (c) 2019-2025 Kristofer Berggren
// All rights reserved.
//
// nchat is distributed under the MIT license, see LICENSE for details.

#include "ui.h"

#include <algorithm>
#include <locale.h>
#include <unistd.h>

#include <ncurses.h>

#include "emojilist.h"
#include "log.h"
#include "messagecache.h"
#include "peekdownloads.h"
#include "terminalfocus.h"
#include "widgetreplies.h"
#include "timeutil.h"
#include "uicolorconfig.h"
#include "uiconfig.h"
#include "uicontroller.h"
#include "uikeyconfig.h"
#include "uikeydump.h"
#include "uimodel.h"

Ui::Ui()
{
  UiConfig::Init();

  m_Controller = std::make_shared<UiController>();
  m_Model = std::make_shared<UiModel>();
}

Ui::~Ui()
{
  m_Model.reset();
  m_Controller.reset();

  UiConfig::Cleanup();
}

void Ui::Init()
{
  m_TerminalTitle = UiConfig::GetStr("terminal_title");
  if (!m_TerminalTitle.empty())
  {
    printf("\033]0;%s\007", m_TerminalTitle.c_str());
  }

  setlocale(LC_ALL, "");
  initscr();
  noecho();
  cbreak();
  UiConfig::GetBool("linefeed_on_enter") ? nl() : nonl();
  keypad(stdscr, TRUE);
  // A lone Escape cancels; Option keys arrive as Escape-prefixed sequences that
  // the terminal writes in one burst, so a short wait still separates them.
  set_escdelay(std::max(1, UiConfig::GetNum("escape_delay_ms")));
  curs_set(0);
  timeout(0);
  EmojiList::Init();
  UiKeyConfig::Init(true);
  UiColorConfig::Init();
  m_Model->Init();
  m_Controller->Init();
  SetTerminalFocusReporting(true);
}

void Ui::Cleanup()
{
  m_Controller->Cleanup();
  m_Model->Cleanup();
  UiColorConfig::Cleanup();
  UiKeyConfig::Cleanup();
  EmojiList::Cleanup();

  wclear(stdscr);
  endwin();

  SetTerminalFocusReporting(false);

  if (!m_TerminalTitle.empty())
  {
    printf("\033]0;%s\007", "");
  }
}

void Ui::Run()
{
  std::unordered_map<std::string, std::shared_ptr<Protocol>> protocols = m_Model->GetProtocols();
  PeekDownloads peekDownloads(protocols);
  WidgetReplies widgetReplies(protocols);

  // retrieve cached contacts for use until receiving latest from chat service
  for (auto& protocol : protocols)
  {
    MessageCache::FetchContacts(protocol.first);
  }

  LOG_INFO("ui loop start");

  raw();
  curs_set(1);
  const wint_t keyUp = UiKeyConfig::GetKey("up");
  const wint_t keyDown = UiKeyConfig::GetKey("down");
  while (m_Model->Process())
  {
    // Apply a navigation burst before drawing its final position. Bound the batch
    // so incoming messages and other model work still get regular processing.
    for (int count = 0; count < 32; ++count)
    {
      const wint_t key = UiController::GetKey(count == 0 ? 50 : 0);
      if (key == 0) break;
      m_Model->KeyHandler(key);
      if (key != keyUp && key != keyDown) break;
    }
  }

  LOG_INFO("ui loop end");

  // set as offline before logging off
  for (auto& protocol : protocols)
  {
    m_Model->SetStatusOnline(protocol.first, false);
  }

  TimeUtil::Sleep(0.100);
}

void Ui::AddProtocol(std::shared_ptr<Protocol> p_Protocol)
{
  m_Model->AddProtocol(p_Protocol);
}

std::unordered_map<std::string, std::shared_ptr<Protocol>> Ui::GetProtocols()
{
  return m_Model->GetProtocols();
}

void Ui::MessageHandler(std::shared_ptr<ServiceMessage> p_ServiceMessage)
{
  m_Model->MessageHandler(p_ServiceMessage);
}

void Ui::RunKeyDump()
{
  UiKeyDump::Run();
}
