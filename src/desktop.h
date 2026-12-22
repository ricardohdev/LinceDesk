#pragma once
#include <windows.h>

// Used by the service agent, which runs as SYSTEM and must keep working on the login screen and on UAC prompts.
// In the normal program following is off and everything here does nothing.
namespace desktop {

void enableFollow();
bool following();

// Moves the calling thread to the desktop that receives input. Returns true when it changed.
// The thread must own no windows or hooks.
bool sync();

// False while the login screen, the lock screen password prompt or a UAC prompt is up.
bool inputOnUserDesktop();

// Impersonates the user logged on to this session, so files are never created with SYSTEM rights.
// Without following, ok() is true and the thread keeps its own identity.
class UserScope {
public:
    UserScope();
    ~UserScope();
    UserScope(const UserScope&) = delete;
    UserScope& operator=(const UserScope&) = delete;
    bool ok() const { return ok_; }
    HANDLE token() const { return token_; }

private:
    HANDLE token_ = nullptr;
    bool ok_ = false;
};

} // namespace desktop
