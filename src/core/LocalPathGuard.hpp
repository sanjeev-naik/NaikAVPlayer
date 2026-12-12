#pragma once

#include <cctype>
#include <string>

namespace naikav::core {

/// Returns true if `path` looks like a network URL, pipe pseudo-URI, Windows UNC
/// share, or Windows device namespace path that must be rejected in offline mode.
inline bool isNetworkOrRemotePath(const std::string& path) {
    if (path.empty()) {
        return false;
    }

    // Any URI scheme (http://, https://, rtsp://, smb://, file://, etc.).
    // Local Windows drive paths ("C:\...") use a colon without "//".
    if (path.find("://") != std::string::npos) {
        return true;
    }

    // Reject FFmpeg pipe: pseudo-protocol (case-insensitive).
    if (path.size() >= 5) {
        auto lowerEq = [&](size_t idx, char ch) {
            return static_cast<char>(std::tolower(static_cast<unsigned char>(path[idx]))) == ch;
        };
        if (lowerEq(0, 'p') && lowerEq(1, 'i') && lowerEq(2, 'p') &&
            lowerEq(3, 'e') && path[4] == ':') {
            return true;
        }
    }

    // Forward-slash network / UNC prefix (e.g. //server/share/file.mp4).
    if (path.size() >= 2 && path[0] == '/' && path[1] == '/') {
        return true;
    }

    // Backslash UNC or Win32 device namespace prefix (\\server\share, \\.\..., \\?\UNC\...).
    // Permit only extended local drive paths of the form \\?\X:\ or \\?\X:/ where X is A-Z.
    if (path.size() >= 2 && path[0] == '\\' && path[1] == '\\') {
        const bool isExtendedLocalDrive =
            path.size() >= 7 &&
            path[2] == '?' &&
            path[3] == '\\' &&
            std::isalpha(static_cast<unsigned char>(path[4])) != 0 &&
            path[5] == ':' &&
            (path[6] == '\\' || path[6] == '/');
        if (!isExtendedLocalDrive) {
            return true;
        }
    }

    return false;
}

/// Returns true only for non-empty local filesystem paths permitted under
/// NaikAVPlayer's strict offline policy.
inline bool isLocalMediaPathAllowed(const std::string& path) {
    return !path.empty() && !isNetworkOrRemotePath(path);
}

} // namespace naikav::core
