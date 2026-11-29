// Copyright (C) 2026 Hong Jen Yee (PCMan) <pcman.tw@gmail.com>
//
// API design and architecture by Hong Jen Yee (PCMan).
// Implementation generated with AI assistance from Google Antigravity.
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
#include <sddl.h>

#include <algorithm>
#include <cwchar>
#include <vector>

namespace Ime {

namespace {

// Well-known non-user registry keys and service account SIDs under HKEY_USERS.
// Note: The Windows SDK only defines binary RIDs (e.g. SECURITY_LOCAL_SYSTEM_RID in winnt.h)
// and 2-letter SDDL tokens (e.g. SDDL_LOCAL_SYSTEM "SY" in sddl.h), not full SID strings.
constexpr wchar_t kDefaultKey[] = L".DEFAULT";
constexpr wchar_t kLocalSystemSid[] = L"S-1-5-18";
constexpr wchar_t kLocalServiceSid[] = L"S-1-5-19";
constexpr wchar_t kNetworkServiceSid[] = L"S-1-5-20";
constexpr wchar_t kClassesSuffix[] = L"_Classes";
constexpr wchar_t kDefaultUserHiveMountName[] = L"__PIME_Default_user__";

// Loads "C:\Users\Default\ntuser.dat" into HKEY_USERS\<defaultUserRegKey> so newly created
// user accounts inherit the same language profile settings. Returns true if loaded.
bool loadDefaultUserRegistry(const wchar_t* defaultUserRegKey) {
    wchar_t* userProfilesDir = nullptr;
    if (FAILED(::SHGetKnownFolderPath(FOLDERID_UserProfiles, 0, NULL, &userProfilesDir))) {
        return false;
    }

    std::wstring defaultRegFile = userProfilesDir;
    defaultRegFile += L"\\Default User\\ntuser.dat";
    if (::GetFileAttributesW(defaultRegFile.c_str()) == INVALID_FILE_ATTRIBUTES) {
        defaultRegFile = userProfilesDir;
        defaultRegFile += L"\\Default\\ntuser.dat";
    }
    ::CoTaskMemFree(userProfilesDir);

    // Loading a registry hive requires SE_RESTORE_NAME and SE_BACKUP_NAME privileges.
    HANDLE processToken = NULL;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES, &processToken)) {
        DWORD bufLen = sizeof(TOKEN_PRIVILEGES) + sizeof(LUID_AND_ATTRIBUTES);
        std::vector<BYTE> buf(bufLen, 0);
        auto* privileges = reinterpret_cast<TOKEN_PRIVILEGES*>(buf.data());
        privileges->PrivilegeCount = 2;
        ::LookupPrivilegeValueW(NULL, SE_RESTORE_NAME, &privileges->Privileges[0].Luid);
        privileges->Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        ::LookupPrivilegeValueW(NULL, SE_BACKUP_NAME, &privileges->Privileges[1].Luid);
        privileges->Privileges[1].Attributes = SE_PRIVILEGE_ENABLED;
        ::AdjustTokenPrivileges(processToken, FALSE, privileges, bufLen, NULL, NULL);
        ::CloseHandle(processToken);
    }

    return ::RegLoadKeyW(HKEY_USERS, defaultUserRegKey, defaultRegFile.c_str()) == ERROR_SUCCESS;
}

// Enumerates all valid keyboard/IME layout profile DWORD values under a locale key,
// ignoring non-profile metadata such as "CachedLanguageName" (REG_SZ).
std::vector<ProfileOrderEntry> getLocaleProfiles(HKEY localeKey) {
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
            if (type == REG_DWORD && wcschr(nameBuf.data(), L':') != nullptr) {
                entries.push_back({ std::wstring(nameBuf.data(), nameLen), order, false });
            }
        }
    }
    return entries;
}

// Renumbers profiles sequentially (1..N) in the registry, preserving relative order.
// Contiguous 1..N numbering prevents InputSwitch.dll!CtfHandler::GetActiveProfile
// from indexing past its profile array and crashing explorer.exe.
void renumberLocaleProfiles(HKEY localeKey, const std::vector<ProfileOrderEntry>& profiles) {
    auto renumbered = computeRenumberedOrders(profiles);
    for (size_t i = 0; i < renumbered.size(); ++i) {
        // Always write entries that were newly added or whose order changed.
        auto origIt = std::find_if(profiles.begin(), profiles.end(), [&](const ProfileOrderEntry& orig) {
            return orig.name == renumbered[i].name;
        });
        if (origIt == profiles.end() || origIt->isNew || origIt->order != renumbered[i].order) {
            ::RegSetValueExW(localeKey, renumbered[i].name.c_str(), 0, REG_DWORD,
                             reinterpret_cast<const BYTE*>(&renumbered[i].order), sizeof(renumbered[i].order));
        }
    }
}

std::vector<std::wstring> enumUserHiveSubkeys() {
    std::vector<std::wstring> subkeys;
    DWORD sidCount = 0;
    if (::RegQueryInfoKeyW(HKEY_USERS, NULL, NULL, NULL, &sidCount, NULL, NULL, NULL, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) {
        return subkeys;
    }

    wchar_t sid[256];
    for (DWORD iSid = 0; iSid < sidCount; ++iSid) {
        DWORD sidLen = static_cast<DWORD>(sizeof(sid) / sizeof(wchar_t));
        if (::RegEnumKeyExW(HKEY_USERS, iSid, sid, &sidLen, NULL, NULL, NULL, NULL) == ERROR_SUCCESS) {
            subkeys.emplace_back(sid, sidLen);
        }
    }
    return subkeys;
}

std::wstring guidToString(const GUID& guid) {
    wchar_t buf[64] = {};
    if (::StringFromGUID2(guid, buf, static_cast<int>(sizeof(buf) / sizeof(wchar_t))) > 0) {
        return buf;
    }
    return {};
}

std::wstring buildProfileListFromLangs(const CLSID& textServiceClsid, const LangProfileInfo* langs, int langsCount) {
    std::vector<std::wstring> formatted;
    if (!langs || langsCount <= 0) {
        return {};
    }
    formatted.reserve(static_cast<size_t>(langsCount));
    for (int i = 0; i < langsCount; ++i) {
        LANGID langId = resolveLangId(langs[i]);
        if (langId != 0) {
            formatted.push_back(formatTipProfileString(langId, textServiceClsid, langs[i].profileGuid));
        }
    }
    return joinProfileStrings(formatted);
}

void writeUserProfileEntriesForHive(const std::wstring& sid,
                                    const CLSID& textServiceClsid,
                                    const LangProfileInfo* langs,
                                    int langsCount) {
    for (int i = 0; i < langsCount; ++i) {
        const auto& lang = langs[i];
        LANGID langId = resolveLangId(lang);
        if (langId == 0) {
            continue;
        }

        std::wstring valueName = formatTipProfileString(langId, textServiceClsid, lang.profileGuid);
        if (valueName.empty()) {
            continue;
        }

        std::wstring localeRegPath = sid + L"\\Control Panel\\International\\User Profile\\" + lang.locale;
        HKEY localeRegKey = NULL;
        DWORD err = ::RegCreateKeyExW(HKEY_USERS, localeRegPath.c_str(), 0, NULL, REG_OPTION_NON_VOLATILE,
                                      KEY_ALL_ACCESS, NULL, &localeRegKey, NULL);
        if (err == ERROR_SUCCESS) {
            auto profiles = getLocaleProfiles(localeRegKey);
            auto it = std::find_if(profiles.begin(), profiles.end(), [&](const ProfileOrderEntry& e) {
                return _wcsicmp(e.name.c_str(), valueName.c_str()) == 0;
            });
            if (it == profiles.end()) {
                DWORD maxOrder = 0;
                for (const auto& p : profiles) {
                    if (p.order > maxOrder) {
                        maxOrder = p.order;
                    }
                }
                profiles.push_back({ valueName, maxOrder + 1, true });
            }
            renumberLocaleProfiles(localeRegKey, profiles);
            ::RegCloseKey(localeRegKey);
        }
    }
}

void removeUserProfileEntriesForHive(const std::wstring& sid, const std::wstring& clsidStr) {
    std::wstring userRegPath = sid + L"\\Control Panel\\International\\User Profile";
    HKEY userKey = NULL;
    if (::RegOpenKeyExW(HKEY_USERS, userRegPath.c_str(), 0, KEY_READ, &userKey) == ERROR_SUCCESS) {
        DWORD localeCount = 0;
        if (::RegQueryInfoKeyW(userKey, NULL, NULL, NULL, &localeCount, NULL, NULL, NULL, NULL, NULL, NULL, NULL) == ERROR_SUCCESS) {
            wchar_t locale[100];
            for (DWORD iLocale = 0; iLocale < localeCount; ++iLocale) {
                DWORD localeLen = static_cast<DWORD>(sizeof(locale) / sizeof(wchar_t));
                if (::RegEnumKeyExW(userKey, iLocale, locale, &localeLen, NULL, NULL, NULL, NULL) == ERROR_SUCCESS) {
                    HKEY localeKey = NULL;
                    if (::RegOpenKeyExW(userKey, locale, 0, KEY_ALL_ACCESS | KEY_READ, &localeKey) == ERROR_SUCCESS) {
                        auto profiles = getLocaleProfiles(localeKey);
                        std::vector<ProfileOrderEntry> remainingProfiles;
                        for (const auto& p : profiles) {
                            if (wcsstr(p.name.c_str(), clsidStr.c_str()) != nullptr) {
                                ::RegDeleteValueW(localeKey, p.name.c_str());
                            } else {
                                remainingProfiles.push_back(p);
                            }
                        }
                        renumberLocaleProfiles(localeKey, remainingProfiles);
                        ::RegCloseKey(localeKey);
                    }
                }
            }
        }
        ::RegCloseKey(userKey);
    }

    // Remove stale per-user CTF TIP entries (e.g. Enable = 1 left by Windows after prior upgrades)
    // so removed IME profiles do not accumulate in HKCU\SOFTWARE\Microsoft\CTF\TIP.
    std::wstring tipUserKeyPath = sid + L"\\SOFTWARE\\Microsoft\\CTF\\TIP\\" + clsidStr;
    ::SHDeleteKeyW(HKEY_USERS, tipUserKeyPath.c_str());
}

} // namespace

bool isValidUserProfileSid(const wchar_t* sid) {
    if (!sid || !*sid) {
        return false;
    }
    if (wcsstr(sid, kClassesSuffix) != nullptr) {
        return false;
    }
    if (_wcsicmp(sid, kDefaultKey) == 0 ||
        _wcsicmp(sid, kDefaultUserHiveMountName) == 0 ||
        _wcsicmp(sid, kLocalSystemSid) == 0 ||
        _wcsicmp(sid, kLocalServiceSid) == 0 ||
        _wcsicmp(sid, kNetworkServiceSid) == 0) {
        return false;
    }
    return true;
}

std::wstring formatTipProfileString(LANGID langId, const CLSID& tipClsid, const GUID& profileGuid) {
    std::wstring tipStr = guidToString(tipClsid);
    std::wstring profileStr = guidToString(profileGuid);
    if (tipStr.empty() || profileStr.empty()) {
        return {};
    }
    wchar_t langHex[8] = {};
    ::wsprintfW(langHex, L"%04x", langId);
    return std::wstring(langHex) + L":" + tipStr + profileStr;
}

std::wstring joinProfileStrings(const std::vector<std::wstring>& profiles) {
    std::wstring joined;
    for (const auto& entry : profiles) {
        if (entry.empty()) {
            continue;
        }
        if (!joined.empty()) {
            joined += L';';
        }
        joined += entry;
    }
    return joined;
}

std::vector<ProfileOrderEntry> computeRenumberedOrders(std::vector<ProfileOrderEntry> profiles) {
    std::stable_sort(profiles.begin(), profiles.end(), [](const ProfileOrderEntry& a, const ProfileOrderEntry& b) {
        return a.order < b.order;
    });
    for (size_t i = 0; i < profiles.size(); ++i) {
        profiles[i].order = static_cast<DWORD>(i + 1);
        profiles[i].isNew = false;
    }
    return profiles;
}

LANGID resolveLangId(const LangProfileInfo& lang) {
    LCID lcid = ::LocaleNameToLCID(lang.locale.c_str(), 0);
    if (lcid == 0 && !lang.fallbackLocale.empty()) {
        // Older Windows versions may not recognize newer RFC 4646 tags; try RFC 1766 fallback.
        lcid = ::LocaleNameToLCID(lang.fallbackLocale.c_str(), 0);
    }
    return lcid != 0 ? LANGIDFROMLCID(lcid) : 0;
}

std::wstring getCurrentProcessUserSid() {
    HANDLE token = NULL;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return {};
    }

    DWORD size = 0;
    ::GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    if (size == 0) {
        ::CloseHandle(token);
        return {};
    }

    std::vector<BYTE> buffer(size);
    std::wstring result;
    if (::GetTokenInformation(token, TokenUser, buffer.data(), size, &size)) {
        auto* tokenUser = reinterpret_cast<const TOKEN_USER*>(buffer.data());
        LPWSTR sidStr = nullptr;
        if (::ConvertSidToStringSidW(tokenUser->User.Sid, &sidStr) && sidStr) {
            result = sidStr;
            ::LocalFree(sidStr);
        }
    }
    ::CloseHandle(token);
    return result;
}

bool isOnlyCurrentUserLoggedOn() {
    std::wstring currentSid = getCurrentProcessUserSid();
    if (!isValidUserProfileSid(currentSid.c_str())) {
        return false;
    }

    int userSidCount = 0;
    bool matchesCurrent = false;
    for (const auto& sid : enumUserHiveSubkeys()) {
        if (isValidUserProfileSid(sid.c_str())) {
            ++userSidCount;
            if (_wcsicmp(sid.c_str(), currentSid.c_str()) == 0) {
                matchesCurrent = true;
            }
        }
    }
    return userSidCount == 1 && matchesCurrent;
}

bool installLayoutOrTipUserReg(const wchar_t* userRegKey, const wchar_t* profileList, DWORD flags) {
    if (!profileList || !*profileList) {
        return false;
    }

    // InstallLayoutOrTipUserReg is exported by Windows' input.dll (Vista+), but Microsoft
    // never shipped a public SDK header or import library (.lib) for it, so we must resolve
    // it dynamically. LOAD_LIBRARY_SEARCH_SYSTEM32 prevents DLL search-order hijacking.
    //
    // Why we need it instead of raw registry edits alone:
    // On Windows 10/11, calling InstallLayoutOrTipUserReg(nullptr, nullptr, nullptr, psz, flags)
    // delegates to Bcp47Langs.dll to maintain HKCU\Control Panel\International\User Profile,
    // keeps CTF\TIP, CTF\SortOrder, and Keyboard Layout\Preload synchronized, and invokes
    // NotifyUiLanguageChange so ctfmon/InputSwitch.dll cleanly switch away from an IME
    // before its CLSID is unregistered (avoiding stale out-of-bounds m_iCurrentTile crashes
    // in explorer.exe inside InputSwitch!CInputSwitchUI::_AdjustModalityTileLayouts).
    //
    // Note on userRegKey:
    // - nullptr targets the current user (HKCU) and updates Bcp47Langs.dll + live session.
    // - Non-null (an HKEY_USERS subkey name such as "S-1-5-21-...") updates CTF\TIP,
    //   SortOrder, and Preload for that hive, while skipping Bcp47Langs.dll and live session
    //   notifications; thus we still pair it with User Profile renumbering for non-current SIDs.
    //
    // Reference:
    // - https://learn.microsoft.com/en-us/windows/win32/tsf/installlayoutortipuserreg
    // - https://learn.microsoft.com/en-us/windows/win32/tsf/installlayoutortip
    using InstallLayoutOrTipUserRegFn = BOOL(WINAPI*)(
        LPCWSTR pszUserReg,
        LPCWSTR pszSystemReg,
        LPCWSTR pszSoftwareReg,
        LPCWSTR psz,
        DWORD dwFlags);

    HMODULE hInputDll = ::LoadLibraryExW(L"input.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!hInputDll) {
        return false;
    }

    BOOL result = FALSE;
    auto fn = reinterpret_cast<InstallLayoutOrTipUserRegFn>(
        ::GetProcAddress(hInputDll, "InstallLayoutOrTipUserReg"));
    if (fn) {
        result = fn(userRegKey, nullptr, nullptr, profileList, flags);
    }
    ::FreeLibrary(hInputDll);
    return result != FALSE;
}

std::vector<std::wstring> collectRegisteredLangProfiles(const CLSID& tipClsid) {
    std::vector<std::wstring> profiles;
    std::wstring clsidStr = guidToString(tipClsid);
    if (clsidStr.empty()) {
        return profiles;
    }

    std::wstring basePath = L"SOFTWARE\\Microsoft\\CTF\\TIP\\" + clsidStr + L"\\LanguageProfile";
    HKEY baseKey = NULL;
    if (::RegOpenKeyExW(HKEY_LOCAL_MACHINE, basePath.c_str(), 0, KEY_READ, &baseKey) != ERROR_SUCCESS) {
        return profiles;
    }

    wchar_t langSubkey[32] = {};
    for (DWORD iLang = 0; ; ++iLang) {
        DWORD langLen = static_cast<DWORD>(sizeof(langSubkey) / sizeof(wchar_t));
        if (::RegEnumKeyExW(baseKey, iLang, langSubkey, &langLen, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) {
            break;
        }
        unsigned long parsedLang = wcstoul(langSubkey, nullptr, 16);
        if (parsedLang == 0 || parsedLang > 0xFFFF) {
            continue;
        }
        LANGID langId = static_cast<LANGID>(parsedLang);

        HKEY langKey = NULL;
        if (::RegOpenKeyExW(baseKey, langSubkey, 0, KEY_READ, &langKey) != ERROR_SUCCESS) {
            continue;
        }
        wchar_t profileSubkey[64] = {};
        for (DWORD iProf = 0; ; ++iProf) {
            DWORD profLen = static_cast<DWORD>(sizeof(profileSubkey) / sizeof(wchar_t));
            if (::RegEnumKeyExW(langKey, iProf, profileSubkey, &profLen, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) {
                break;
            }
            GUID profileGuid = GUID_NULL;
            if (SUCCEEDED(::CLSIDFromString(profileSubkey, &profileGuid))) {
                std::wstring entry = formatTipProfileString(langId, tipClsid, profileGuid);
                if (!entry.empty()) {
                    profiles.push_back(std::move(entry));
                }
            }
        }
        ::RegCloseKey(langKey);
    }

    ::RegCloseKey(baseKey);
    return profiles;
}

HRESULT registerLangProfilesInRegistry(const CLSID& textServiceClsid, const LangProfileInfo* langs, int langsCount) {
    if (!::IsWindows8OrGreater()) {
        return S_OK;
    }

    std::wstring clsidStr = guidToString(textServiceClsid);
    if (clsidStr.empty()) {
        return E_FAIL;
    }

    std::wstring profileList = buildProfileListFromLangs(textServiceClsid, langs, langsCount);
    std::wstring currentSid = getCurrentProcessUserSid();
    bool currentUserAppliedViaApi = false;
    if (!profileList.empty() && isValidUserProfileSid(currentSid.c_str())) {
        currentUserAppliedViaApi = installLayoutOrTipUserReg(nullptr, profileList.c_str(), 0);
    }

    bool defaultHiveLoaded = loadDefaultUserRegistry(kDefaultUserHiveMountName);
    for (const auto& sid : enumUserHiveSubkeys()) {
        bool isDefaultHive = defaultHiveLoaded && _wcsicmp(sid.c_str(), kDefaultUserHiveMountName) == 0;
        if (!isValidUserProfileSid(sid.c_str()) && !isDefaultHive) {
            continue;
        }
        if (currentUserAppliedViaApi && _wcsicmp(sid.c_str(), currentSid.c_str()) == 0) {
            continue;
        }

        if (!profileList.empty()) {
            installLayoutOrTipUserReg(sid.c_str(), profileList.c_str(), kIlotNoApplyToCurrentSession);
        }
        writeUserProfileEntriesForHive(sid, textServiceClsid, langs, langsCount);
    }

    if (defaultHiveLoaded) {
        ::RegUnLoadKeyW(HKEY_USERS, kDefaultUserHiveMountName);
    }
    return S_OK;
}

HRESULT unregisterLangProfilesBeforeTipRemoval(const CLSID& textServiceClsid) {
    if (!::IsWindows8OrGreater()) {
        return S_OK;
    }

    std::wstring profileList = joinProfileStrings(collectRegisteredLangProfiles(textServiceClsid));
    if (profileList.empty()) {
        return S_OK;
    }

    std::wstring currentSid = getCurrentProcessUserSid();
    if (isValidUserProfileSid(currentSid.c_str())) {
        installLayoutOrTipUserReg(nullptr, profileList.c_str(), kIlotUninstall);
    }

    for (const auto& sid : enumUserHiveSubkeys()) {
        if (!isValidUserProfileSid(sid.c_str())) {
            continue;
        }
        if (_wcsicmp(sid.c_str(), currentSid.c_str()) == 0) {
            continue;
        }
        installLayoutOrTipUserReg(sid.c_str(), profileList.c_str(), kIlotUninstall | kIlotNoApplyToCurrentSession);
    }
    return S_OK;
}

HRESULT unregisterLangProfilesFromRegistry(const CLSID& textServiceClsid) {
    if (!::IsWindows8OrGreater()) {
        return S_OK;
    }

    std::wstring clsidStr = guidToString(textServiceClsid);
    if (clsidStr.empty()) {
        return E_FAIL;
    }

    bool defaultHiveLoaded = loadDefaultUserRegistry(kDefaultUserHiveMountName);
    for (const auto& sid : enumUserHiveSubkeys()) {
        // Clean up any bogus Control Panel entries mistakenly created under _Classes hives
        // by older libIME2 versions that did not filter out _Classes.
        if (wcsstr(sid.c_str(), kClassesSuffix) != nullptr) {
            std::wstring bogusPath = sid + L"\\Control Panel\\International\\User Profile";
            ::SHDeleteKeyW(HKEY_USERS, bogusPath.c_str());
            continue;
        }

        bool isDefaultHive = defaultHiveLoaded && _wcsicmp(sid.c_str(), kDefaultUserHiveMountName) == 0;
        if (!isValidUserProfileSid(sid.c_str()) && !isDefaultHive) {
            continue;
        }

        removeUserProfileEntriesForHive(sid, clsidStr);
    }

    if (defaultHiveLoaded) {
        ::RegUnLoadKeyW(HKEY_USERS, kDefaultUserHiveMountName);
    }
    return S_OK;
}

} // namespace Ime
