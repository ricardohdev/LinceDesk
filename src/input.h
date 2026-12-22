#pragma once
#include "events.h"
#include <cstdint>
#include <vector>

namespace input {

// Injects mouse input coming from the remote viewer. nx/ny are normalized (0..65535)
// relative to target (the captured monitor / virtual desktop rectangle).
bool injectMouse(uint8_t action, uint8_t button, int32_t wheelData, uint16_t nx, uint16_t ny, const RECT& target);

// Injects a keyboard event on the host using SendInput.
bool injectKey(uint16_t vk, uint16_t scan, uint32_t flags);

// Windows silently drops input aimed at programs with more rights than this one (UIPI): SendInput does not report it.
enum class Blocked {
    No,
    AdminWindow,   // the window in front belongs to a program with more rights, usually "run as administrator"
    SecureDesktop, // UAC prompt, lock screen or login screen, out of reach without the service
};
Blocked inputBlocked();
bool hasMoreRights(DWORD pid); // than this process

// Sends Ctrl+Alt+Del. Windows only accepts it from a service or a UIAccess program allowed by policy;
// returns false when this process does not qualify (SendSAS itself reports nothing).
bool sendSas();

// Local input blocking (low-level hooks). Must be installed/uninstalled on the UI thread.
bool installInputBlocker(HWND notifyWindow);
void uninstallInputBlocker();
bool inputBlockerInstalled();

} // namespace input
