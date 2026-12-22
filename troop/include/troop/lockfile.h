// lockfile.h - troop.lock model, serializer, and package checksumming.
#pragma once

#include "troop/semver.h"

#include <string>
#include <vector>
#include <optional>
#include <filesystem>

namespace troop {

/// Pinned record for a single package entry in `troop.lock`.
struct LockedPackage {
    std::string name;
    SemVer version;
    std::string source;
    std::string checksum;
    std::vector<std::string> dependencies;
};

/// Parsed representation of `troop.lock`.
class Lockfile {
public:
    Lockfile() = default;

    int version = 1;
    std::vector<LockedPackage> packages;

    /// Reads and parses a `troop.lock` file from disk.
    static std::optional<Lockfile> loadFromFile(const std::filesystem::path& path, std::string& errorMsg);
    /// Parses `troop.lock` TOML subset text into a `Lockfile`.
    static std::optional<Lockfile> parseString(std::string_view content, std::string& errorMsg);

    /// Writes `toToml()` output to `path`.
    bool saveToFile(const std::filesystem::path& path, std::string& errorMsg) const;
    /// Serializes locked packages in insertion order as canonical TOML.
    std::string toToml() const;

    /// Returns the locked record matching `name`, or null if absent.
    const LockedPackage* findPackage(const std::string& name) const;
    /// Replaces an existing entry with the same name or appends `pkg`.
    void addOrUpdatePackage(const LockedPackage& pkg);

    /// Computes a 64-bit FNV-1a hex digest for a file or package directory.
    static std::string computeChecksum(const std::filesystem::path& path);
};

} // namespace troop
