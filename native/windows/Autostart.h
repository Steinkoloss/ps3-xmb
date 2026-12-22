// SPDX-License-Identifier: GPL-2.0-or-later
// Start with Windows: a shortcut in the user's Startup folder. Up to v0.5.0 it was a value under
// HKCU\...\Run, which one Windows 11 26H2 PC ignored while the Startup folder worked (issue #2).
// Task Manager's Startup page can switch the shortcut off without removing it; that is a flag in
// StartupApproved, read and cleared here so the setting shows and does what Windows will do.
// Plain Win32 (no Qt) so dev/desktop_state_check.cpp can test it. Needs COM on the calling thread.
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <string>

namespace autostart {

inline constexpr wchar_t runKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
inline constexpr wchar_t approvedKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\";

// `name` is the shortcut's file name without .lnk, and the old Run value's name.
class Entry {
public:
    explicit Entry(std::wstring name) : name_(std::move(name)) {}

    std::wstring shortcut() const {
        PWSTR folder = nullptr;
        std::wstring path;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Startup, KF_FLAG_CREATE, nullptr, &folder)))
            path = std::wstring(folder) + L"\\" + name_ + L".lnk";
        CoTaskMemFree(folder);
        return path;
    }
    // The program the shortcut starts; empty without one.
    std::wstring target() const {
        std::wstring result;
        IShellLinkW* link = nullptr;
        IPersistFile* file = nullptr;
        wchar_t path[MAX_PATH] = {};
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, reinterpret_cast<void**>(&link))) &&
            SUCCEEDED(link->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&file))) &&
            SUCCEEDED(file->Load(shortcut().c_str(), STGM_READ)) && SUCCEEDED(link->GetPath(path, MAX_PATH, nullptr, 0)))
            result = path;
        if (file) file->Release();
        if (link) link->Release();
        return result;
    }
    // Windows will start `program` at sign-in.
    bool enabled(const std::wstring& program) const {
        return _wcsicmp(target().c_str(), program.c_str()) == 0 && !switchedOff(L"StartupFolder", name_ + L".lnk");
    }
    bool enable(const std::wstring& program) const {
        IShellLinkW* link = nullptr;
        IPersistFile* file = nullptr;
        const bool saved =
            SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, reinterpret_cast<void**>(&link))) &&
            SUCCEEDED(link->SetPath(program.c_str())) &&
            SUCCEEDED(link->SetWorkingDirectory(program.substr(0, program.find_last_of(L'\\')).c_str())) &&
            SUCCEEDED(link->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&file))) &&
            SUCCEEDED(file->Save(shortcut().c_str(), TRUE));
        if (file) file->Release();
        if (link) link->Release();
        RegDeleteKeyValueW(HKEY_CURRENT_USER, (std::wstring(approvedKey) + L"StartupFolder").c_str(), (name_ + L".lnk").c_str());
        if (saved) removeRunValue();   // both would start it twice
        return saved && enabled(program);
    }
    bool disable() const {
        removeRunValue();
        return DeleteFileW(shortcut().c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND;
    }
    // Once at start: turn the Run value of an older version into the shortcut (unless it was
    // switched off in Task Manager), and follow the program when it has moved.
    void update(const std::wstring& program) const {
        if (RegGetValueW(HKEY_CURRENT_USER, runKey, name_.c_str(), RRF_RT_ANY, nullptr, nullptr, nullptr) == ERROR_SUCCESS) {
            if (switchedOff(L"Run", name_)) removeRunValue();
            else enable(program);
        } else if (!target().empty() && _wcsicmp(target().c_str(), program.c_str()) != 0 &&
                   !switchedOff(L"StartupFolder", name_ + L".lnk")) {
            enable(program);
        }
    }

private:
    // The first byte is even for "enabled" (2, 6) and odd for "disabled" (3, 7); no value: enabled.
    static bool switchedOff(const wchar_t* list, const std::wstring& name) {
        BYTE state[64] = {};
        DWORD size = sizeof state;
        return RegGetValueW(HKEY_CURRENT_USER, (std::wstring(approvedKey) + list).c_str(), name.c_str(), RRF_RT_REG_BINARY,
                            nullptr, state, &size) == ERROR_SUCCESS && size && (state[0] & 1);
    }
    void removeRunValue() const {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, runKey, name_.c_str());
        RegDeleteKeyValueW(HKEY_CURRENT_USER, (std::wstring(approvedKey) + L"Run").c_str(), name_.c_str());
    }
    std::wstring name_;
};

}  // namespace autostart
#endif
