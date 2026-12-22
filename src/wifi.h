#pragma once
#include "common.h"
#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>
#include <wlanapi.h>
#include <cstring>
#include <string>
#include <vector>

// Asks the Wi-Fi driver for its streaming mode while a session runs: without it, the periodic scan for other networks
// can stop all traffic for 100 ms or more. Windows leaves the mode when the handle closes, even if the program crashes.
class WifiStreaming {
public:
    WifiStreaming() = default;
    ~WifiStreaming() { end(); }
    WifiStreaming(const WifiStreaming&) = delete;
    WifiStreaming& operator=(const WifiStreaming&) = delete;

    // Does nothing when the connection does not go through a Wi-Fi adapter.
    void begin(SOCKET s) {
        end();
        GUID id{};
        if (!wifiAdapterOf(s, id)) return;
        dll_ = LoadLibraryExW(L"wlanapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32); // missing on some Windows Server
        if (!dll_) return;
        const auto open = proc<decltype(&WlanOpenHandle)>("WlanOpenHandle");
        const auto set = proc<decltype(&WlanSetInterface)>("WlanSetInterface");
        DWORD version = 0;
        if (!open || !set || open(2, nullptr, &version, &wlan_) != ERROR_SUCCESS) {
            wlan_ = nullptr;
            end();
            return;
        }
        BOOL on = TRUE;
        const DWORD rc = set(wlan_, &id, wlan_intf_opcode_media_streaming_mode, sizeof(on), &on, nullptr);
        if (rc == ERROR_SUCCESS) {
            appendLogFile(L"Wi-Fi: modo de transmissão ligado durante a sessão.");
        } else {
            appendLogFile(L"Wi-Fi: o adaptador não aceitou o modo de transmissão (erro " + std::to_wstring(rc) + L").");
            end();
        }
    }

    void end() {
        if (wlan_) {
            if (const auto close = proc<decltype(&WlanCloseHandle)>("WlanCloseHandle")) close(wlan_, nullptr);
            wlan_ = nullptr;
        }
        if (dll_) FreeLibrary(dll_);
        dll_ = nullptr;
    }

private:
    template <class F> F proc(const char* name) const {
        return reinterpret_cast<F>(reinterpret_cast<void*>(GetProcAddress(dll_, name)));
    }

    static bool wifiAdapterOf(SOCKET s, GUID& id) {
        sockaddr_in local{};
        int len = sizeof(local);
        if (getsockname(s, reinterpret_cast<sockaddr*>(&local), &len) != 0) return false;
        ULONG size = 16 * 1024;
        std::vector<uint8_t> buf;
        ULONG rc = ERROR_BUFFER_OVERFLOW;
        for (int i = 0; i < 3 && rc == ERROR_BUFFER_OVERFLOW; ++i) {
            buf.resize(size);
            rc = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr,
                                      reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &size);
        }
        if (rc != NO_ERROR) return false;
        for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()); a; a = a->Next) {
            if (a->IfType != IF_TYPE_IEEE80211) continue;
            for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
                const auto* sa = reinterpret_cast<const sockaddr_in*>(u->Address.lpSockaddr);
                if (sa->sin_family == AF_INET && sa->sin_addr.s_addr == local.sin_addr.s_addr)
                    return SUCCEEDED(CLSIDFromString(std::wstring(a->AdapterName, a->AdapterName + strlen(a->AdapterName)).c_str(), &id));
            }
        }
        return false;
    }

    HMODULE dll_ = nullptr;
    HANDLE wlan_ = nullptr;
};
