#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <msi.h>
#include <msiquery.h>
#include <shellapi.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cwctype>
#include <string>
#include <vector>

namespace {

std::wstring getMsiProperty(MSIHANDLE hInstall, const wchar_t* name) {
    DWORD len = 0;
    UINT rc = MsiGetPropertyW(hInstall, name, L"", &len);
    if (rc != ERROR_MORE_DATA) {
        return L"";
    }
    std::wstring buf(len + 1, L'\0');
    DWORD bufLen = len + 1;
    rc = MsiGetPropertyW(hInstall, name, &buf[0], &bufLen);
    if (rc != ERROR_SUCCESS) {
        return L"";
    }
    buf.resize(bufLen);
    return buf;
}

void setMsiProperty(MSIHANDLE hInstall, const wchar_t* name, const std::wstring& value) {
    MsiSetPropertyW(hInstall, name, value.c_str());
}

void logMsiMessage(MSIHANDLE hInstall, const std::wstring& msg) {
    PMSIHANDLE hRec = MsiCreateRecord(1);
    if (!hRec) {
        return;
    }
    std::wstring formatted = L"NaikMsiHelper: " + msg;
    MsiRecordSetStringW(hRec, 0, formatted.c_str());
    MsiProcessMessage(hInstall, INSTALLMESSAGE_INFO, hRec);
}

std::wstring toUpper(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towupper(c)); });
    return s;
}

std::wstring toLower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return s;
}

std::wstring trimSpaces(const std::wstring& s) {
    size_t start = 0;
    while (start < s.size() && std::iswspace(s[start])) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::iswspace(s[end - 1])) {
        --end;
    }
    return s.substr(start, end - start);
}

std::wstring ensureTrailingBackslash(std::wstring path) {
    if (!path.empty() && path.back() != L'\\' && path.back() != L'/') {
        path.push_back(L'\\');
    }
    return path;
}

bool isValidGuidBraced(const std::wstring& s) {
    if (s.size() != 38 || s.front() != L'{' || s.back() != L'}') {
        return false;
    }
    for (size_t i = 1; i < 37; ++i) {
        if (i == 9 || i == 14 || i == 19 || i == 24) {
            if (s[i] != L'-') {
                return false;
            }
        } else if (!std::iswxdigit(s[i])) {
            return false;
        }
    }
    return true;
}

bool parseVersionTriplet(const std::wstring& ver, uint32_t& maj, uint32_t& min, uint32_t& pat) {
    maj = 0;
    min = 0;
    pat = 0;
    if (ver.empty()) {
        return false;
    }
    std::array<uint32_t, 3> parts{0, 0, 0};
    size_t partIdx = 0;
    bool hasDigit = false;
    for (wchar_t ch : ver) {
        if (ch >= L'0' && ch <= L'9') {
            hasDigit = true;
            if (partIdx < 3) {
                parts[partIdx] = parts[partIdx] * 10u + static_cast<uint32_t>(ch - L'0');
            }
        } else if (ch == L'.') {
            if (!hasDigit) {
                return false;
            }
            ++partIdx;
            if (partIdx >= 3) {
                break; // Windows Installer ignores 4th component in version comparisons
            }
            hasDigit = false;
        } else {
            break;
        }
    }
    if (!hasDigit && partIdx == 0) {
        return false;
    }
    maj = parts[0];
    min = parts[1];
    pat = parts[2];
    return true;
}

int compareVersions(const std::wstring& lhs, const std::wstring& rhs) {
    uint32_t lMaj = 0, lMin = 0, lPat = 0;
    uint32_t rMaj = 0, rMin = 0, rPat = 0;
    bool lOk = parseVersionTriplet(lhs, lMaj, lMin, lPat);
    bool rOk = parseVersionTriplet(rhs, rMaj, rMin, rPat);
    if (!lOk && !rOk) {
        return 0;
    }
    if (!lOk) {
        return -1;
    }
    if (!rOk) {
        return 1;
    }
    if (lMaj != rMaj) return (lMaj < rMaj) ? -1 : 1;
    if (lMin != rMin) return (lMin < rMin) ? -1 : 1;
    if (lPat != rPat) return (lPat < rPat) ? -1 : 1;
    return 0;
}

std::wstring getMsiProductInfo(const std::wstring& productCode, const wchar_t* prop) {
    DWORD len = 0;
    UINT rc = MsiGetProductInfoW(productCode.c_str(), prop, nullptr, &len);
    if (rc != ERROR_SUCCESS && rc != ERROR_MORE_DATA) {
        return L"";
    }
    std::wstring buf(len + 1, L'\0');
    DWORD bufLen = len + 1;
    rc = MsiGetProductInfoW(productCode.c_str(), prop, &buf[0], &bufLen);
    if (rc != ERROR_SUCCESS) {
        return L"";
    }
    buf.resize(bufLen);
    return buf;
}

std::wstring readRegString(HKEY root, const wchar_t* subKey, const wchar_t* valueName, REGSAM extraSam) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(root, subKey, 0, KEY_READ | extraSam, &hKey) != ERROR_SUCCESS) {
        return L"";
    }
    DWORD type = 0;
    DWORD sizeBytes = 0;
    LSTATUS rc = RegQueryValueExW(hKey, valueName, nullptr, &type, nullptr, &sizeBytes);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) || sizeBytes == 0) {
        RegCloseKey(hKey);
        return L"";
    }
    std::wstring buf(sizeBytes / sizeof(wchar_t) + 1, L'\0');
    rc = RegQueryValueExW(hKey, valueName, nullptr, &type, reinterpret_cast<LPBYTE>(&buf[0]), &sizeBytes);
    RegCloseKey(hKey);
    if (rc != ERROR_SUCCESS) {
        return L"";
    }
    size_t wcharCount = sizeBytes / sizeof(wchar_t);
    while (wcharCount > 0 && buf[wcharCount - 1] == L'\0') {
        --wcharCount;
    }
    buf.resize(wcharCount);
    return buf;
}

bool isNaikDisplayName(const std::wstring& displayName) {
    std::wstring lower = toLower(trimSpaces(displayName));
    return lower == L"naikavplayer" || lower.rfind(L"naikavplayer ", 0) == 0;
}

bool fileExistsNonEmpty(const std::wstring& fullPath) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(fullPath.c_str(), GetFileExInfoStandard, &fad)) {
        return false;
    }
    if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return false;
    }
    return fad.nFileSizeHigh > 0 || fad.nFileSizeLow > 0;
}

bool fileHasMzHeader(const std::wstring& fullPath) {
    HANDLE hFile = CreateFileW(fullPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }
    char sig[2]{};
    DWORD bytesRead = 0;
    BOOL ok = ReadFile(hFile, sig, 2, &bytesRead, nullptr);
    CloseHandle(hFile);
    return ok && bytesRead == 2 && sig[0] == 'M' && sig[1] == 'Z';
}

bool isInstallationCorrupted(const std::wstring& installDir) {
    if (installDir.empty()) {
        return true;
    }
    std::wstring base = ensureTrailingBackslash(installDir);
    if (!fileHasMzHeader(base + L"NaikAVPlayer.exe")) {
        return true;
    }
    static constexpr const wchar_t* kRequiredFiles[] = {
        L"NaikAVPlayer.exe",
        L"installed.flag",
        L"SDL3.dll",
        L"avcodec-62.dll",
        L"avformat-62.dll",
        L"avutil-60.dll",
        L"avfilter-11.dll",
        L"swresample-6.dll",
        L"swscale-9.dll",
        L"assets\\fonts\\NotoSans-Regular.ttf",
        L"assets\\fonts\\NotoSans-Bold.ttf",
    };
    for (const wchar_t* rel : kRequiredFiles) {
        if (!fileExistsNonEmpty(base + rel)) {
            return true;
        }
    }
    return false;
}

struct InstalledEntry {
    std::wstring productCode;
    std::wstring version;
    std::wstring installLocation;
    bool matchesUpgradeCode = false;
};

void addOrUpdateEntry(std::vector<InstalledEntry>& entries,
                      const std::wstring& rawCode,
                      const std::wstring& version,
                      const std::wstring& installLoc,
                      bool matchesUpgrade) {
    std::wstring code = toUpper(trimSpaces(rawCode));
    if (!isValidGuidBraced(code)) {
        return;
    }
    for (auto& e : entries) {
        if (e.productCode == code) {
            if (e.version.empty() && !version.empty()) e.version = version;
            if (e.installLocation.empty() && !installLoc.empty()) e.installLocation = installLoc;
            if (matchesUpgrade) e.matchesUpgradeCode = true;
            return;
        }
    }
    entries.push_back(InstalledEntry{code, version, installLoc, matchesUpgrade});
}

void scanUninstallRegistry(HKEY root, REGSAM extraSam, std::vector<InstalledEntry>& entries) {
    static constexpr const wchar_t* kUninstallSubKey = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall";
    HKEY hUninstall = nullptr;
    if (RegOpenKeyExW(root, kUninstallSubKey, 0, KEY_READ | extraSam, &hUninstall) != ERROR_SUCCESS) {
        return;
    }

    for (DWORD idx = 0;; ++idx) {
        wchar_t subKeyName[256]{};
        DWORD nameLen = 256;
        LSTATUS rc = RegEnumKeyExW(hUninstall, idx, subKeyName, &nameLen, nullptr, nullptr, nullptr, nullptr);
        if (rc == ERROR_NO_MORE_ITEMS) {
            break;
        }
        if (rc != ERROR_SUCCESS) {
            continue;
        }

        std::wstring code(subKeyName, nameLen);
        if (!isValidGuidBraced(code)) {
            continue;
        }

        std::wstring fullSubKey = std::wstring(kUninstallSubKey) + L"\\" + code;
        std::wstring displayName = readRegString(root, fullSubKey.c_str(), L"DisplayName", extraSam);
        if (!isNaikDisplayName(displayName)) {
            continue;
        }

        if (MsiQueryProductStateW(code.c_str()) != INSTALLSTATE_DEFAULT) {
            continue;
        }

        std::wstring ver = getMsiProductInfo(code, INSTALLPROPERTY_VERSIONSTRING);
        if (ver.empty()) {
            ver = readRegString(root, fullSubKey.c_str(), L"DisplayVersion", extraSam);
        }
        std::wstring loc = getMsiProductInfo(code, INSTALLPROPERTY_INSTALLLOCATION);
        if (loc.empty()) {
            loc = readRegString(root, fullSubKey.c_str(), L"InstallLocation", extraSam);
        }
        addOrUpdateEntry(entries, code, ver, loc, false);
    }

    RegCloseKey(hUninstall);
}

std::vector<std::wstring> splitSemicolonList(const std::wstring& raw) {
    std::vector<std::wstring> out;
    size_t start = 0;
    while (start < raw.size()) {
        size_t sep = raw.find(L';', start);
        std::wstring item = (sep == std::wstring::npos) ? raw.substr(start) : raw.substr(start, sep - start);
        item = trimSpaces(item);
        if (!item.empty()) {
            out.push_back(item);
        }
        if (sep == std::wstring::npos) {
            break;
        }
        start = sep + 1;
    }
    return out;
}

std::wstring joinSemicolonList(const std::vector<std::wstring>& items) {
    std::wstring joined;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i > 0) joined.push_back(L';');
        joined += items[i];
    }
    return joined;
}

bool isProcessElevated() {
    HANDLE hToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken)) {
        return false;
    }
    TOKEN_ELEVATION elev{};
    DWORD retLen = 0;
    bool elevated = false;
    if (GetTokenInformation(hToken, TokenElevation, &elev, sizeof(elev), &retLen)) {
        elevated = (elev.TokenIsElevated != 0);
    }
    CloseHandle(hToken);
    return elevated;
}

UINT uninstallProductCodes(MSIHANDLE hInstall, const std::vector<std::wstring>& codes, bool interactiveUi) {
    const bool elevated = isProcessElevated();
    for (const auto& code : codes) {
        if (!isValidGuidBraced(code)) {
            continue;
        }
        std::wstring params = L"/x " + code + (interactiveUi ? L" /qr" : L" /qn") + L" REBOOT=ReallySuppress";
        logMsiMessage(hInstall, L"Launching msiexec.exe " + params);

        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
        sei.lpVerb = elevated ? L"open" : L"runas";
        sei.lpFile = L"msiexec.exe";
        sei.lpParameters = params.c_str();
        sei.nShow = SW_SHOWNORMAL;

        if (!ShellExecuteExW(&sei) || !sei.hProcess) {
            DWORD err = GetLastError();
            logMsiMessage(hInstall, L"ShellExecuteExW failed for " + code + L" (GetLastError=" + std::to_wstring(err) + L")");
            return (err == ERROR_CANCELLED) ? ERROR_INSTALL_USEREXIT : ERROR_INSTALL_FAILURE;
        }

        WaitForSingleObject(sei.hProcess, INFINITE);
        DWORD exitCode = ERROR_INSTALL_FAILURE;
        GetExitCodeProcess(sei.hProcess, &exitCode);
        CloseHandle(sei.hProcess);

        logMsiMessage(hInstall, L"msiexec /x " + code + L" exited with code " + std::to_wstring(exitCode));
        if (exitCode == ERROR_INSTALL_USEREXIT) {
            return ERROR_INSTALL_USEREXIT;
        }
        if (exitCode != ERROR_SUCCESS &&
            exitCode != ERROR_SUCCESS_REBOOT_REQUIRED &&
            exitCode != ERROR_UNKNOWN_PRODUCT) {
            return ERROR_INSTALL_FAILURE;
        }
        if (MsiQueryProductStateW(code.c_str()) == INSTALLSTATE_DEFAULT) {
            logMsiMessage(hInstall, L"Product " + code + L" still reports installed after msiexec /x.");
            return ERROR_INSTALL_FAILURE;
        }
    }
    return ERROR_SUCCESS;
}

} // namespace

/// Detects installed NaikAVPlayer products (matching UpgradeCode, current
/// ProductCode, and any legacy/duplicate ARP entries), resolves version and
/// install directory, checks payload integrity, and populates UI/execute properties.
extern "C" UINT __stdcall DetectExistingInstallations(MSIHANDLE hInstall) {
    const std::wstring upgradeCode = getMsiProperty(hInstall, L"UpgradeCode");
    const std::wstring currentProductCode = toUpper(getMsiProperty(hInstall, L"ProductCode"));
    const std::wstring installerVersion = getMsiProperty(hInstall, L"ProductVersion");
    const std::wstring installedProp = getMsiProperty(hInstall, L"Installed");
    const std::wstring existingRegPath = getMsiProperty(hInstall, L"EXISTING_INSTALLPATH");
    const std::wstring existingRegVer = getMsiProperty(hInstall, L"REG_INSTALLED_VERSION");
    const std::wstring cliInstallFolder = getMsiProperty(hInstall, L"INSTALLFOLDER");

    // Detect if caller explicitly supplied INSTALLFOLDER on the command line
    // before CostFinalize populates the directory table property.
    if (!cliInstallFolder.empty() && getMsiProperty(hInstall, L"USER_SET_INSTALLFOLDER").empty()) {
        setMsiProperty(hInstall, L"USER_SET_INSTALLFOLDER", L"1");
    }

    std::vector<InstalledEntry> entries;

    // 1. Enumerate all products sharing our UpgradeCode natively via msi.dll.
    if (isValidGuidBraced(upgradeCode)) {
        for (DWORD idx = 0;; ++idx) {
            wchar_t prodBuf[39]{};
            UINT rc = MsiEnumRelatedProductsW(upgradeCode.c_str(), 0, idx, prodBuf);
            if (rc == ERROR_NO_MORE_ITEMS) {
                break;
            }
            if (rc != ERROR_SUCCESS) {
                continue;
            }
            std::wstring pc(prodBuf);
            if (MsiQueryProductStateW(pc.c_str()) != INSTALLSTATE_DEFAULT) {
                continue;
            }
            std::wstring ver = getMsiProductInfo(pc, INSTALLPROPERTY_VERSIONSTRING);
            std::wstring loc = getMsiProductInfo(pc, INSTALLPROPERTY_INSTALLLOCATION);
            addOrUpdateEntry(entries, pc, ver, loc, true);
        }
    }

    // 2. Ensure current ProductCode is accounted for if Windows Installer reports Installed.
    if (!installedProp.empty() && isValidGuidBraced(currentProductCode)) {
        std::wstring ver = getMsiProductInfo(currentProductCode, INSTALLPROPERTY_VERSIONSTRING);
        if (ver.empty()) ver = installerVersion;
        std::wstring loc = getMsiProductInfo(currentProductCode, INSTALLPROPERTY_INSTALLLOCATION);
        addOrUpdateEntry(entries, currentProductCode, ver, loc, true);
    }

    // 3. Scan Uninstall registry keys to catch legacy installs with inconsistent UpgradeCodes.
    scanUninstallRegistry(HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY, entries);
    scanUninstallRegistry(HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY, entries);
    scanUninstallRegistry(HKEY_CURRENT_USER, 0, entries);

    // Fill fallback version / location from NaikAVPlayer registry keys when ARP omitted them.
    for (auto& e : entries) {
        if (e.version.empty() && !existingRegVer.empty()) {
            e.version = existingRegVer;
        }
        if (e.installLocation.empty() && !existingRegPath.empty()) {
            e.installLocation = existingRegPath;
        }
    }

    if (entries.empty()) {
        setMsiProperty(hInstall, L"EXISTING_INSTALL_DETECTED", L"");
        setMsiProperty(hInstall, L"INSTALLED_VERSION", L"");
        setMsiProperty(hInstall, L"INSTALL_SCENARIO", L"NONE");
        setMsiProperty(hInstall, L"CORRUPTED_INSTALL_DETECTED", L"");
        setMsiProperty(hInstall, L"DUPLICATE_INSTALL_COUNT", L"0");
        setMsiProperty(hInstall, L"DUPLICATE_INSTALL_DETECTED", L"");
        setMsiProperty(hInstall, L"ALL_EXISTING_PRODUCT_CODES", L"");
        setMsiProperty(hInstall, L"LEGACY_INCONSISTENT_CODES", L"");
        setMsiProperty(hInstall, L"INSTALL_STATUS_MSG", L"");
        logMsiMessage(hInstall, L"No existing NaikAVPlayer installation detected.");
        return ERROR_SUCCESS;
    }

    bool hasNewer = false;
    bool hasSame = false;
    bool hasOlder = false;
    std::wstring highestNewer;
    std::wstring highestOlder;
    std::wstring resolvedInstallDir;
    std::vector<std::wstring> allCodes;
    std::vector<std::wstring> legacyCodes;

    for (const auto& e : entries) {
        allCodes.push_back(e.productCode);
        if (!e.matchesUpgradeCode && e.productCode != currentProductCode) {
            legacyCodes.push_back(e.productCode);
        }
        if (resolvedInstallDir.empty() && !e.installLocation.empty()) {
            resolvedInstallDir = e.installLocation;
        }
        if (e.version.empty()) {
            hasOlder = true;
            if (highestOlder.empty()) highestOlder = L"Unknown";
            continue;
        }
        int cmp = compareVersions(e.version, installerVersion);
        if (cmp > 0) {
            hasNewer = true;
            if (highestNewer.empty() || compareVersions(e.version, highestNewer) > 0) {
                highestNewer = e.version;
            }
        } else if (cmp == 0) {
            hasSame = true;
        } else {
            hasOlder = true;
            if (highestOlder.empty() || highestOlder == L"Unknown" || compareVersions(e.version, highestOlder) > 0) {
                highestOlder = e.version;
            }
        }
    }

    if (resolvedInstallDir.empty() && !existingRegPath.empty()) {
        resolvedInstallDir = existingRegPath;
    }

    std::wstring scenario = L"OLDER";
    std::wstring displayVersion = highestOlder.empty() ? L"Unknown" : highestOlder;
    if (hasNewer) {
        scenario = L"NEWER";
        displayVersion = highestNewer;
    } else if (hasSame) {
        scenario = L"SAME";
        displayVersion = installerVersion;
    }

    const bool corrupted = isInstallationCorrupted(resolvedInstallDir);
    const bool hasDuplicates = entries.size() > 1;

    std::wstring statusMsg;
    if (scenario == L"NEWER") {
        statusMsg = L"A newer version (" + displayVersion +
                    L") is already installed. Downgrading to " + installerVersion +
                    L" is blocked to protect your installation.";
    } else if (corrupted) {
        statusMsg = L"One or more application files are missing or corrupted in the installed folder. "
                    L"Select Repair or Reinstall to restore NaikAVPlayer while preserving your settings.";
    } else if (scenario == L"SAME") {
        statusMsg = L"The same version is currently installed. Select Repair, Reinstall, or Uninstall below.";
    } else {
        statusMsg = L"An older version is currently installed. Click Upgrade to update to " +
                    installerVersion + L" while preserving your settings and playlists.";
    }

    if (hasDuplicates) {
        statusMsg += L" Note: " + std::to_wstring(entries.size()) +
                     L" existing installations were found and will be consolidated into a single entry.";
    }
    if (getMsiProperty(hInstall, L"UNINSTALL_RESULT") == L"ERROR") {
        statusMsg = L"Uninstallation failed or was blocked. Close any running NaikAVPlayer windows and approve Administrator privileges to retry. " + statusMsg;
    }

    setMsiProperty(hInstall, L"EXISTING_INSTALL_DETECTED", L"1");
    setMsiProperty(hInstall, L"INSTALLED_VERSION", displayVersion);
    setMsiProperty(hInstall, L"INSTALL_SCENARIO", scenario);
    setMsiProperty(hInstall, L"CORRUPTED_INSTALL_DETECTED", corrupted ? L"1" : L"");
    setMsiProperty(hInstall, L"DUPLICATE_INSTALL_COUNT", std::to_wstring(entries.size()));
    setMsiProperty(hInstall, L"DUPLICATE_INSTALL_DETECTED", hasDuplicates ? L"1" : L"");
    setMsiProperty(hInstall, L"ALL_EXISTING_PRODUCT_CODES", joinSemicolonList(allCodes));
    setMsiProperty(hInstall, L"LEGACY_INCONSISTENT_CODES", joinSemicolonList(legacyCodes));
    setMsiProperty(hInstall, L"INSTALL_STATUS_MSG", statusMsg);

    if (!resolvedInstallDir.empty() && existingRegPath.empty()) {
        setMsiProperty(hInstall, L"EXISTING_INSTALLPATH", ensureTrailingBackslash(resolvedInstallDir));
    }

    logMsiMessage(hInstall,
                  L"Detected scenario=" + scenario +
                      L", installedVersion=" + displayVersion +
                      L", installerVersion=" + installerVersion +
                      L", count=" + std::to_wstring(entries.size()) +
                      L", corrupted=" + std::wstring(corrupted ? L"1" : L"0") +
                      L", codes=" + joinSemicolonList(allCodes) +
                      L", legacyCodes=" + joinSemicolonList(legacyCodes));
    return ERROR_SUCCESS;
}

/// Removes legacy NaikAVPlayer MSI installations whose UpgradeCode did not
/// match the canonical UpgradeCode (run in InstallUISequence before ExecuteAction).
extern "C" UINT __stdcall CleanupLegacyInconsistentInstalls(MSIHANDLE hInstall) {
    std::vector<std::wstring> legacyCodes = splitSemicolonList(getMsiProperty(hInstall, L"LEGACY_INCONSISTENT_CODES"));
    if (legacyCodes.empty()) {
        setMsiProperty(hInstall, L"LEGACY_CLEANUP_RESULT", L"OK");
        return ERROR_SUCCESS;
    }
    UINT rc = uninstallProductCodes(hInstall, legacyCodes, false);
    if (rc == ERROR_SUCCESS) {
        setMsiProperty(hInstall, L"LEGACY_CLEANUP_RESULT", L"OK");
        setMsiProperty(hInstall, L"LEGACY_INCONSISTENT_CODES", L"");
    } else if (rc == ERROR_INSTALL_USEREXIT) {
        setMsiProperty(hInstall, L"LEGACY_CLEANUP_RESULT", L"CANCELED");
    } else {
        setMsiProperty(hInstall, L"LEGACY_CLEANUP_RESULT", L"ERROR");
    }
    return ERROR_SUCCESS;
}

/// Uninstalls all detected NaikAVPlayer MSI installations when the user clicks
/// Uninstall in the UI while running an MSI with a different ProductCode or
/// when consolidating duplicate installations.
extern "C" UINT __stdcall UninstallExistingInstallations(MSIHANDLE hInstall) {
    std::vector<std::wstring> codes = splitSemicolonList(getMsiProperty(hInstall, L"ALL_EXISTING_PRODUCT_CODES"));
    if (codes.empty()) {
        setMsiProperty(hInstall, L"UNINSTALL_RESULT", L"OK");
        return ERROR_SUCCESS;
    }
    UINT rc = uninstallProductCodes(hInstall, codes, true);
    if (rc == ERROR_SUCCESS) {
        setMsiProperty(hInstall, L"UNINSTALL_RESULT", L"OK");
    } else if (rc == ERROR_INSTALL_USEREXIT) {
        setMsiProperty(hInstall, L"UNINSTALL_RESULT", L"CANCELED");
    } else {
        setMsiProperty(hInstall, L"UNINSTALL_RESULT", L"ERROR");
    }
    return ERROR_SUCCESS;
}
