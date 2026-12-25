// uikeyconfig.h
//
// Copyright (c) 2019-2024 Kristofer Berggren
// All rights reserved.
//
// nchat is distributed under the MIT license, see LICENSE for details.

#pragma once

#include <string>

#include "config.h"

class UiKeyConfig
{
public:
  static void Init(bool p_MapKeys);
  static void Cleanup();
  static std::string GetStr(const std::string& p_Param);
  static int GetKey(const std::string& p_Param);
  static int GetKeyCode(const std::string& p_KeyName);
  static std::string GetKeyName(int p_KeyCode);
  static int GetOffsettedKeyCode(int p_KeyCode, bool p_IsFunctionKey);
  static std::map<std::string, std::string> GetMap();
  // True for keys that may be typed as text. Function keys and the private
  // codes reserved for Alt/Option sequences are commands, never characters.
  static bool IsTextKey(int p_Key);
  // Cancel (Ctrl-C by default) or Escape: either closes a dialog.
  static bool IsCancelKey(int p_Key);
  // Short user-facing name of the key bound to an action, e.g. "F2", "^X" or
  // "⌥S". Empty when the action is unbound or its key has no short name.
  static std::string GetKeyDisplay(const std::string& p_Func);
  static std::string GetKeyNameDisplay(const std::string& p_KeyName);

private:
  static void InitKeyCodes(bool p_MapKeys);
  static int GetOffsettedKeyCode(int p_KeyCode);
  static int GetVirtualKeyCodeFromOct(const std::string& p_KeyOct);
  static int ReserveVirtualKeyCode();
  static int& NextVirtualKeyCode();
  static int GetFunctionKeyOffset();
  static void DetectConflicts();

private:
  static Config m_Config;
  static std::map<std::string, int> m_KeyCodes;
};
