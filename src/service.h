#pragma once
#include "common.h"
#include <string>

// Optional Windows service: remote access also on the login screen and on UAC prompts.
//
// The service (SYSTEM, session 0) only supervises. It keeps one agent (LinceDesk.exe --agent, SYSTEM) in the session shown
// on the physical screen, and the agent runs the same Server as the normal program. The executable, settings and log
// live in Program Files\LinceDesk, where only administrators can write: a SYSTEM process must not run or trust files
// that a standard user can change.
namespace service {

enum class State { NotInstalled, Stopped, Running };
State state();

std::wstring installedExe();
// True when the installed copy is identical to exe.
bool installedMatches(const std::wstring& exe);

// Both show a UAC prompt and wait. install() also updates an existing installation (program and settings).
bool install(const std::wstring& exe, const Config& cfg, std::wstring& message);
bool remove(const std::wstring& exe, std::wstring& message);

// Internal command lines (--service, --agent, --service-install, --service-remove).
// Returns false when the command line is a normal start.
bool runCommandLine(int& exitCode);

// Runs the server without a window until stop is signaled.
int runAgent(HANDLE stop);

} // namespace service
