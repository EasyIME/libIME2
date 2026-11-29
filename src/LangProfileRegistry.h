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

#ifndef IME_LANG_PROFILE_REGISTRY_H
#define IME_LANG_PROFILE_REGISTRY_H

#include <Windows.h>
#include <string>
#include <vector>

namespace Ime {

struct LangProfileInfo;

// Represents a single keyboard layout or TSF profile entry under:
// HKEY_USERS\<sid>\Control Panel\International\User Profile\<locale>
struct ProfileOrderEntry {
    std::wstring name;
    DWORD order = 0;
    bool isNew = false;
};

// Flags for input.dll!InstallLayoutOrTip / InstallLayoutOrTipUserReg.
// Microsoft does not ship these constants in any public Windows SDK header.
// Reference: https://learn.microsoft.com/en-us/windows/win32/tsf/installlayoutortip
constexpr DWORD kIlotUninstall = 0x00000001;
constexpr DWORD kIlotNoApplyToCurrentSession = 0x00000020;

// Pure, unit-testable helpers.
bool isValidUserProfileSid(const wchar_t* sid);
std::wstring formatTipProfileString(LANGID langId, const CLSID& tipClsid, const GUID& profileGuid);
std::wstring joinProfileStrings(const std::vector<std::wstring>& profiles);
std::vector<ProfileOrderEntry> computeRenumberedOrders(std::vector<ProfileOrderEntry> profiles);

// Resolves a LangProfileInfo's locale (or fallbackLocale) to a Win32 LANGID, or 0 on failure.
LANGID resolveLangId(const LangProfileInfo& lang);

// Returns the SID string of the current process's user token, or empty on failure.
std::wstring getCurrentProcessUserSid();

// Returns true iff HKEY_USERS contains exactly one loaded valid user SID and it
// matches the current process user SID (no other users logged on, and not SYSTEM).
bool isOnlyCurrentUserLoggedOn();

// Dynamically loads input.dll from System32 and invokes InstallLayoutOrTipUserReg.
// See implementation comments for details on nullptr vs explicit userRegKey behavior.
bool installLayoutOrTipUserReg(const wchar_t* userRegKey, const wchar_t* profileList, DWORD flags);

// Enumerates all profiles currently registered for tipClsid under
// HKLM\SOFTWARE\Microsoft\CTF\TIP\{CLSID}\LanguageProfile.
std::vector<std::wstring> collectRegisteredLangProfiles(const CLSID& tipClsid);

// Applies per-user / Default User profile registration after HKLM TIP registration.
HRESULT registerLangProfilesInRegistry(const CLSID& textServiceClsid, const LangProfileInfo* langs, int langsCount);

// Disables registered profiles via input.dll BEFORE removing the TIP from HKLM so
// InputSwitch.dll cleanly transitions the active session away from the removed IME.
HRESULT unregisterLangProfilesBeforeTipRemoval(const CLSID& textServiceClsid);

// Cleans per-user / Default User User Profile entries, renumbers surviving layouts
// contiguously (1..N), and removes stale HKU\<sid>\SOFTWARE\Microsoft\CTF\TIP\{CLSID}.
HRESULT unregisterLangProfilesFromRegistry(const CLSID& textServiceClsid);

} // namespace Ime

#endif // IME_LANG_PROFILE_REGISTRY_H
