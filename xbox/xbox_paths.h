// xbox_paths.h -- pure path policy for the UWP shell (host-testable).
#pragma once

#include <cctype>
#include <string>
#include <utility>

namespace xbox::paths {

inline std::string NormalizePath(std::string path) {
    for (char& ch : path) {
        if (ch == '/') ch = '\\';
    }
    while (path.size() > 3 && path.back() == '\\') path.pop_back();
    return path;
}

inline std::string ParentPath(std::string path) {
    path = NormalizePath(std::move(path));
    if (path.size() <= 3) return {};
    const size_t sep = path.find_last_of('\\');
    if (sep == std::string::npos) return {};
    if (sep == 2 && path.size() >= 3 && path[1] == ':') return path.substr(0, 3);
    if (sep == 0) return path.substr(0, 1);
    return path.substr(0, sep);
}

inline std::string LowerAscii(std::string value) {
    for (char& ch : value)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return value;
}

inline bool EndsWithComponent(std::string const& path, char const* component) {
    const std::string lowered = LowerAscii(path);
    const std::string suffix = component;
    if (lowered.size() < suffix.size() ||
        lowered.compare(lowered.size() - suffix.size(), suffix.size(), suffix) != 0)
        return false;
    const size_t start = lowered.size() - suffix.size();
    return start == 0 || lowered[start - 1] == '\\';
}

/* Saves and virtual hard-drive data follow the selected game location when
 * one exists. The browser permits selecting either the disc root, PS3_GAME,
 * or USRDIR; peel the latter two known layout components so data is not
 * written inside the game's executable/assets directory. */
inline std::string StorageRootForSelection(std::string folder) {
    folder = NormalizePath(std::move(folder));
    if (EndsWithComponent(folder, "usrdir")) {
        folder = ParentPath(std::move(folder));
        if (EndsWithComponent(folder, "ps3_game"))
            folder = ParentPath(std::move(folder));
    } else if (EndsWithComponent(folder, "ps3_game")) {
        folder = ParentPath(std::move(folder));
    }
    return folder;
}

inline bool IsPathWithin(std::string root, std::string path) {
    root = NormalizePath(std::move(root));
    path = NormalizePath(std::move(path));
    if (root.empty() || path.empty() || root.size() > path.size()) return false;
    const std::string lowerRoot = LowerAscii(root);
    const std::string lowerPath = LowerAscii(path);
    if (lowerPath.compare(0, lowerRoot.size(), lowerRoot) != 0) return false;
    return root.back() == '\\' || path.size() == root.size() ||
           path[root.size()] == '\\';
}

/* Durable data follows the selected game location only when that location
 * actually contains the EBOOT being launched. A custom folder with no image
 * may fall back to auto-discovery; in that case use the matching discovered
 * USB root, or LocalState, rather than writing to an unrelated selection. */
inline std::string SelectStorageRootForEboot(std::string const& customFolder,
                                             std::string const& discoveredUsbRoot,
                                             std::string const& localStateRoot,
                                             std::string const& ebootPath) {
    if (!customFolder.empty() && IsPathWithin(customFolder, ebootPath))
        return StorageRootForSelection(customFolder);
    if (!discoveredUsbRoot.empty() && IsPathWithin(discoveredUsbRoot, ebootPath))
        return NormalizePath(discoveredUsbRoot);
    return NormalizePath(localStateRoot);
}

/* Map the actual EBOOT path back to its PS3 disc root. Prefer a PS3_GAME
 * component, otherwise a flattened USRDIR component; for a directly selected
 * EBOOT, use its containing folder. The input may use either slash style. */
inline std::string VfsRootForEboot(std::string ebootPath) {
    ebootPath = NormalizePath(std::move(ebootPath));
    const std::string lowered = LowerAscii(ebootPath);
    auto before_component = [&ebootPath](size_t componentStart) {
        if (componentStart == 0) return std::string("\\");
        std::string root = ebootPath.substr(0, componentStart - 1);
        if (root.size() == 2 && root[1] == ':') root += '\\';
        return root.empty() ? std::string("\\") : root;
    };

    size_t at = lowered.rfind("\\ps3_game\\");
    if (at != std::string::npos) return before_component(at + 1);
    if (lowered.compare(0, 9, "ps3_game\\") == 0) return ".";

    at = lowered.rfind("\\usrdir\\");
    if (at != std::string::npos) return before_component(at + 1);
    if (lowered.compare(0, 7, "usrdir\\") == 0) return ".";

    return ParentPath(ebootPath);
}

} // namespace xbox::paths
