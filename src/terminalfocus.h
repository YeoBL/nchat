#pragma once

#include <cstdio>
#include <cstdlib>

inline bool InGnuScreen()
{
  const char* session = std::getenv("STY");
  return session && *session;
}

inline void SetTerminalFocusReporting(bool enabled)
{
  // GNU Screen handles focus bytes from the outer terminal but drops mode
  // 1004 on output unless it is passed through in a DCS wrapper.
  const char* prefix = InGnuScreen() ? "\033P" : "";
  const char* suffix = InGnuScreen() ? "\033\\" : "";
  std::printf("%s\033[?1004%c%s", prefix, enabled ? 'h' : 'l', suffix);
  std::fflush(stdout);
}
