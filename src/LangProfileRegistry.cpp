// Copyright (C) 2013 - 2020 Hong Jen Yee (PCMan) <pcman.tw@gmail.com>
//
// This library is free software; you can redistribute it and/or
// modify it under the terms of the GNU Library General Public
// License as published by the Free Software Foundation; either
// version 2 of the License, or (at your option) any later version.
//
// This library is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
// Library General Public License for more details.
//
// You should have received a copy of the GNU Library General Public
// License along with this library; if not, write to the
// Free Software Foundation, Inc., 51 Franklin St, Fifth Floor,
// Boston, MA  02110-1301, USA.

#include "LangProfileRegistry.h"
#include "ImeModule.h"

#include <ObjBase.h>
#include <ShlObj.h>
#include <Shlwapi.h>
#include <VersionHelpers.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

namespace Ime {

// ============================================================================
// Windows 8+ User Profile Language Settings Helpers
//
// Background & Rationale:
// Starting with Windows 8 (and continued in Windows 10 & 11), Windows introduced
// a per-user language profile store located at:
//   HKEY_CURRENT_USER\Control Panel\International\User Profile\<locale_name>
//
// In this key, each installed keyboard layout or TSF Text Service profile is
// represented by a REG_DWORD value:
//   Name: "<lang ID in hex>:{text service CLSID}{profile GUID}"
//   Data: 1-based DWORD sequence number (1, 2, ..., N)
//
// Why this registry manipulation is necessary:
// Microsoft's classic Win32 TSF APIs (ITfInputProcessorProfiles::AddLanguageProfile)
// only register the TIP in HKLM\SOFTWARE\Microsoft\CTF\TIP. They do NOT add the
// profile to the active user's modern Language Profile store. Without writing to
// this key, the input method will NOT show up in the modern Win+Space switcher
// or in Settings until the user manually configures it in Windows Settings.
//
// Windows 11 InputSwitch.dll Crash Prevention:
// The taskbar language switcher (InputSwitch.dll!CtfHandler::GetActiveProfile)
// indexes an internal array sized to the number of installed profiles using these
// 1-based DWORD values. If any value exceeds the total profile count (e.g. from
// counting non-profile metadata like "CachedLanguageName" on install, or leaving
// gaps after uninstalling a profile), InputSwitch.dll dereferences past the array
// bounds and crashes explorer.exe.
//
// To prevent explorer.exe crashes, these helpers ensure:
//   1. All existing profiles under <locale_name> are collected.
//   2. Non-DWORD and non-profile values (like CachedLanguageName) are ignored.
//   3. Surviving/active profiles are sorted by their existing order to preserve
//      the user's layout preferences.
//   4. Orders are strictly renumbered to a contiguous 1-based sequence: 1, 2, ..., N.
// ============================================================================

namespace {

// Named constants for well-known Windows service account SIDs and hive suffixes.
// Note: The Windows SDK only defines binary RIDs (e.g. SECURITY_LOCAL_SYSTEM_RID in winnt.h)
// and SDDL 2-letter tokens (e.g. SDDL_LOCAL_SYSTEM "SY" in sddl.h), but does not provide
// string constants for HKEY_USERS subkey names.
constexpr wchar_t kLocalSystemSid[]    = L"S-1-5-18";
constexpr wchar_t kLocalServiceSid[]   = L"S-1-5-19";
constexpr wchar_t kNetworkServiceSid[] = L"S-1-5-20";
constexpr wchar_t kClassesSuffix[]     = L"_Classes";

struct ProfileOrderEntry {
    std::wstring name;
    DWORD order;
    bool isNew = false;
};

static void loadDefaultUserRegistry(const wchar_t* defaultUserRegKey) {
    // The registry settings of all newly created users are based on the content of 
    // "C:\Users\Default User\ntuser.dat", so we need to write our settings to this file so 
    // the HKEY_CURRENT_USER key of newly created users can also contain our settings.
    // In order to do this, we need to load the default "hive" to registry first.
    // Reference: https://msdn.microsoft.com/zh-tw/library/windows/desktop/ms724889(v=vs.85).aspx
    wchar_t *userProfilesDir = nullptr;
    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_UserProfiles, 0, NULL, &userProfilesDir))) {
        // get the path of the default ntuser.dat file
        std::wstring defaultRegFile = userProfilesDir;
        defaultRegFile += L"\\Default User\\ntuser.dat";
        if (GetFileAttributesW(defaultRegFile.c_str()) == INVALID_FILE_ATTRIBUTES) {
            defaultRegFile = userProfilesDir;
            defaultRegFile += L"\\Default\\ntuser.dat";
        }
        ::CoTaskMemFree(userProfilesDir);

        // loading registry file requires special privileges SE_RESTORE_NAME and SE_BACKUP_NAME.
        // So let's do privilege elevation for our process.
        HANDLE processToken = NULL;
        ::OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES, &processToken);
        DWORD bufLen = sizeof(TOKEN_PRIVILEGES) + sizeof(LUID_AND_ATTRIBUTES);
        std::unique_ptr<char> buf(new char[bufLen]);
        TOKEN_PRIVILEGES* privileges = reinterpret_cast<TOKEN_PRIVILEGES*>(buf.get());
        privileges->PrivilegeCount = 2;
        ::LookupPrivilegeValue(NULL, SE_RESTORE_NAME, &privileges->Privileges[0].Luid);
        privileges->Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        ::LookupPrivilegeValue(NULL, SE_BACKUP_NAME, &privileges->Privileges[1].Luid);
        privileges->Privileges[1].Attributes = SE_PRIVILEGE_ENABLED;
        ::AdjustTokenPrivileges(processToken, FALSE, privileges, bufLen, NULL, NULL);
        ::CloseHandle(processToken);

        // load the default registry hive under the specified key name
        ::RegLoadKeyW(HKEY_USERS, defaultUserRegKey, defaultRegFile.c_str());
    }
}

// Check if a SID key under HKEY_USERS is a valid user profile hive.
// We must skip:
// - User Classes hives ("_Classes"), which store COM HKCR registrations and should
//   never contain Control Panel settings.
// - Service accounts (S-1-5-18 = LocalSystem, S-1-5-19 = LocalService, S-1-5-20 = NetworkService).
static bool isValidUserProfileSid(const wchar_t* sid) {
    if (!sid || !*sid)
        return false;
    if (wcsstr(sid, kClassesSuffix) != nullptr)
        return false;
    if (_wcsicmp(sid, kLocalSystemSid) == 0 ||
        _wcsicmp(sid, kLocalServiceSid) == 0 ||
        _wcsicmp(sid, kNetworkServiceSid) == 0) {
        return false;
    }
    return true;
}

// Enumerate all valid keyboard/IME layout profile values under a locale key.
// Ignores metadata values (such as "CachedLanguageName" which is REG_SZ).
static std::vector<ProfileOrderEntry> getLocaleProfiles(HKEY localeKey) {
    std::vector<ProfileOrderEntry> entries;
    DWORD valueCount = 0;
    DWORD maxValueNameLen = 0;
    if (::RegQueryInfoKeyW(localeKey, NULL, NULL, NULL, NULL, NULL, NULL, &valueCount, &maxValueNameLen, NULL, NULL, NULL) != ERROR_SUCCESS) {
        return entries;
    }
    std::vector<wchar_t> nameBuf(maxValueNameLen + 2);
    for (DWORD i = 0; i < valueCount; ++i) {
        DWORD nameLen = static_cast<DWORD>(nameBuf.size());
        DWORD type = 0;
        DWORD order = 0;
        DWORD dataSize = sizeof(order);
        if (::RegEnumValueW(localeKey, i, nameBuf.data(), &nameLen, NULL, &type, reinterpret_cast<LPBYTE>(&order), &dataSize) == ERROR_SUCCESS) {
            // Profile values are REG_DWORD and formatted as "<langid>:<layout/guid>" (must contain ':')
            if (type == REG_DWORD && wcschr(nameBuf.data(), L':') != nullptr) {
                entries.push_back({ std::wstring(nameBuf.data(), nameLen), order, false });
            }
        }
    }
    return entries;
}

// Renumber profiles sequentially (1, 2, ..., N), preserving existing relative ordering.
static void renumberLocaleProfiles(HKEY localeKey, std::vector<ProfileOrderEntry>& profiles) {
    std::stable_sort(profiles.begin(), profiles.end(), [](const ProfileOrderEntry& a, const ProfileOrderEntry& b) {
        return a.order < b.order;
    });
    for (size_t i = 0; i < profiles.size(); ++i) {
        DWORD newOrder = static_cast<DWORD>(i + 1);
        if (profiles[i].isNew || profiles[i].order != newOrder) {
            profiles[i].order = newOrder;
            profiles[i].isNew = false;
            ::RegSetValueExW(localeKey, profiles[i].name.c_str(), 0, REG_DWORD,
                             reinterpret_cast<const BYTE*>(&newOrder), sizeof(newOrder));
        }
    }
}

} // anonymous namespace

// Write language profile settings to modern Windows 8+ per-user registry
// ("HKEY_USERS\<sid>\Control Panel\International\User Profile\<locale_name>").
// Ensures all profiles are sequentially renumbered (1..N) to prevent InputSwitch.dll crashes.
HRESULT registerLangProfilesInRegistry(const CLSID& textServiceClsid, const LangProfileInfo* langs, int langsCount) {
    if (!::IsWindows8OrGreater()) {
        return S_OK;
    }

    DWORD sidCount = 0;
    if (::RegQueryInfoKeyW(HKEY_USERS, NULL, NULL, NULL, &sidCount, NULL, NULL, NULL, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) {
        // Do not abort on failure; we still want the rest of the registration to succeed.
        sidCount = 0;
    }
    wchar_t* textServiceClsIdStr = nullptr;
    if (FAILED(::StringFromCLSID(textServiceClsid, &textServiceClsIdStr))) {
        return E_FAIL;
    }

    const wchar_t* defaultUserRegKey = L"__PIME_Default_user__";
    loadDefaultUserRegistry(defaultUserRegKey);

    // Write the language settings to user-specific registry.
    wchar_t sid[256];
    for (DWORD iSid = 0; iSid < sidCount; ++iSid) {
        DWORD sidLen = sizeof(sid) / sizeof(wchar_t);
        if (::RegEnumKeyExW(HKEY_USERS, iSid, sid, &sidLen, NULL, NULL, NULL, NULL) == ERROR_SUCCESS) {
            if (!isValidUserProfileSid(sid)) {
                continue;
            }
            // Write settings of each input module to the user's registry
            for (int i = 0; i < langsCount; ++i) {
                const auto& lang = langs[i];
                std::wstring localeRegPath = sid;
                localeRegPath += L"\\Control Panel\\International\\User Profile\\";
                localeRegPath += lang.locale;
                HKEY localeRegKey = NULL;
                DWORD err = ::RegCreateKeyExW(HKEY_USERS, localeRegPath.c_str(), 0, NULL, REG_OPTION_NON_VOLATILE, KEY_ALL_ACCESS, NULL, &localeRegKey, NULL);
                if (err == ERROR_SUCCESS) {
                    LCID lcid = LocaleNameToLCID(lang.locale.c_str(), 0);
                    if (lcid == 0 && !lang.fallbackLocale.empty()) { // the conversion fails
                        lcid = LocaleNameToLCID(lang.fallbackLocale.c_str(), 0);  // try the fallback locale name
                    }
                    wchar_t lcid_hex[16];
                    wsprintf(lcid_hex, L"%04x", lcid);
                    std::wstring valueName = lcid_hex;
                    valueName += L":";
                    valueName += textServiceClsIdStr;
                    wchar_t* profileClsIdStr = nullptr;
                    if (SUCCEEDED(::StringFromCLSID(lang.profileGuid, &profileClsIdStr))) {
                        valueName += profileClsIdStr;
                        ::CoTaskMemFree(profileClsIdStr);

                        auto profiles = getLocaleProfiles(localeRegKey);
                        auto it = std::find_if(profiles.begin(), profiles.end(), [&](const ProfileOrderEntry& e) {
                            return _wcsicmp(e.name.c_str(), valueName.c_str()) == 0;
                        });
                        if (it == profiles.end()) {
                            DWORD maxOrder = 0;
                            for (const auto& p : profiles) {
                                if (p.order > maxOrder)
                                    maxOrder = p.order;
                            }
                            profiles.push_back({ valueName, maxOrder + 1, true });
                        }
                        // Compact and renumber all profiles (1..N) to ensure a contiguous sequence
                        renumberLocaleProfiles(localeRegKey, profiles);
                    }
                    ::RegCloseKey(localeRegKey);
                }
            }
        }
    }
    ::CoTaskMemFree(textServiceClsIdStr);

    // Unload the default user registry hive
    ::RegUnLoadKeyW(HKEY_USERS, defaultUserRegKey);
    return S_OK;
}

// Remove language profile settings from modern Windows 8+ per-user registry
// ("HKEY_USERS\<sid>\Control Panel\International\User Profile\<locale_name>").
// Renumbers surviving profiles sequentially (1..K) to eliminate gaps that crash InputSwitch.dll.
HRESULT unregisterLangProfilesFromRegistry(const CLSID& textServiceClsid) {
    if (!::IsWindows8OrGreater()) {
        return S_OK;
    }

    DWORD sidCount = 0;
    if (::RegQueryInfoKeyW(HKEY_USERS, NULL, NULL, NULL, &sidCount, NULL, NULL, NULL, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) {
        // Do not abort on failure; we still want the rest of the unregistration to succeed.
        sidCount = 0;
    }
    wchar_t* textServiceClsIdStr = nullptr;
    if (FAILED(::StringFromCLSID(textServiceClsid, &textServiceClsIdStr))) {
        return E_FAIL;
    }

    const wchar_t* defaultUserRegKey = L"__PIME_Default_user__";
    loadDefaultUserRegistry(defaultUserRegKey);

    // Delete the language settings from user-specific registry.
    wchar_t sid[256];
    for (DWORD iSid = 0; iSid < sidCount; ++iSid) {
        DWORD sidLen = sizeof(sid) / sizeof(wchar_t);
        if (::RegEnumKeyExW(HKEY_USERS, iSid, sid, &sidLen, NULL, NULL, NULL, NULL) == ERROR_SUCCESS) {
            // If this is a _Classes key, clean up any bogus Control Panel entries mistakenly created
            // by older PIME versions that did not filter out _Classes.
            if (wcsstr(sid, kClassesSuffix) != nullptr) {
                std::wstring bogusPath = sid;
                bogusPath += L"\\Control Panel\\International\\User Profile";
                ::SHDeleteKeyW(HKEY_USERS, bogusPath.c_str());
                continue;
            }
            if (!isValidUserProfileSid(sid)) {
                continue;
            }

            // Remove settings of each input module from the user's registry
            std::wstring userRegPath = sid;
            userRegPath += L"\\Control Panel\\International\\User Profile";
            HKEY userKey = NULL;
            if (::RegOpenKeyExW(HKEY_USERS, userRegPath.c_str(), 0, KEY_READ, &userKey) == ERROR_SUCCESS) {
                DWORD localeCount = 0;
                if (::RegQueryInfoKeyW(userKey, NULL, NULL, NULL, &localeCount, NULL, NULL, NULL, NULL, NULL, NULL, NULL) == ERROR_SUCCESS) {
                    // List all locales under this user
                    wchar_t locale[100];
                    for (DWORD iLocale = 0; iLocale < localeCount; ++iLocale) {
                        DWORD localeLen = sizeof(locale) / sizeof(wchar_t);
                        if (::RegEnumKeyExW(userKey, iLocale, locale, &localeLen, NULL, NULL, NULL, NULL) == ERROR_SUCCESS) {
                            HKEY localeKey = NULL;
                            if (::RegOpenKeyExW(userKey, locale, 0, KEY_ALL_ACCESS | KEY_READ, &localeKey) == ERROR_SUCCESS) {
                                auto profiles = getLocaleProfiles(localeKey);
                                std::vector<ProfileOrderEntry> remainingProfiles;
                                for (const auto& p : profiles) {
                                    if (wcsstr(p.name.c_str(), textServiceClsIdStr) != nullptr) {
                                        // Belongs to us: delete the profile value
                                        ::RegDeleteValueW(localeKey, p.name.c_str());
                                    } else {
                                        remainingProfiles.push_back(p);
                                    }
                                }
                                // Renumber remaining profiles sequentially (1, 2, ..., N) to eliminate gaps
                                // that would otherwise cause InputSwitch.dll to crash explorer.exe!
                                renumberLocaleProfiles(localeKey, remainingProfiles);
                                ::RegCloseKey(localeKey);
                            }
                        }
                    }
                }
                ::RegCloseKey(userKey);
            }
        }
    }
    ::CoTaskMemFree(textServiceClsIdStr);

    // Unload the default user registry hive
    ::RegUnLoadKeyW(HKEY_USERS, defaultUserRegKey);
    return S_OK;
}

} // namespace Ime
