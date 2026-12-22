// manifest.h - troop.toml manifest model, parser, and serializer.
#pragma once

#include "troop/semver.h"

#include <string>
#include <vector>
#include <map>
#include <optional>
#include <filesystem>

namespace troop {

/// Metadata and native linking settings from the `[package]` table.
struct PackageInfo {
    std::string name;
    SemVer version;
    std::string edition = "2026";
    std::vector<std::string> authors;
    std::string description;
    std::string license;
    std::string kind = "bin"; // "bin" or "lib"
    std::string entryPoint;   // defaults to "src/main.tam" or "src/lib.tam"
    std::vector<std::string> links;   // Native libraries to link against, e.g. ["raylib"]
    std::vector<std::string> libDirs; // Native library search paths, e.g. ["lib/native"]
};

/// Platform-specific native link flags from `[target.<os>]`.
struct TargetConfig {
    std::vector<std::string> links;
    std::vector<std::string> libDirs;
};

/// Backing source for a declared dependency.
enum class DependencySourceKind {
    Registry,
    Path,
    Git
};

/// Single entry from `[dependencies]` or `[dev-dependencies]`.
struct DependencySpec {
    std::string name;
    DependencySourceKind sourceKind = DependencySourceKind::Registry;
    VersionReq versionReq;
    std::string path;         // for local path dependencies
    std::string gitUrl;       // for git dependencies
    std::string gitTag;
    std::string gitBranch;
    std::vector<std::string> features;
    bool optional = false;

    /// Formats this dependency as a TOML value or inline table.
    std::string toTomlString() const;
};

/// Compiler optimization and runtime settings from `[profile.<name>]`.
struct BuildProfile {
    int optLevel = 0;
    bool fastMath = false;
    std::string crt = "dynamic"; // "dynamic" or "static"
    bool lto = false;
};

/// Workspace member list from `[workspace]`.
struct WorkspaceConfig {
    std::vector<std::string> members;
    /// Returns true if at least one workspace member is declared.
    bool isWorkspace() const { return !members.empty(); }
};

/// Parsed representation of a `troop.toml` package manifest.
class Manifest {
public:
    Manifest() = default;

    PackageInfo package;
    std::map<std::string, DependencySpec> dependencies;
    std::map<std::string, DependencySpec> devDependencies;
    BuildProfile profileDev{0, false, "dynamic", false};
    BuildProfile profileRelease{3, false, "dynamic", false};
    WorkspaceConfig workspace;
    std::map<std::string, TargetConfig> targetConfigs;
    std::filesystem::path manifestPath;

    /// Loads and parses a `troop.toml` file from disk.
    static std::optional<Manifest> loadFromFile(const std::filesystem::path& path, std::string& errorMsg);
    /// Parses a TOML subset manifest string, recording `manifestPath` as its origin.
    static std::optional<Manifest> parseString(std::string_view content, const std::filesystem::path& manifestPath, std::string& errorMsg);
    /// Creates a minimal v0.1.0 manifest for a new binary or library package.
    static Manifest createDefault(const std::string& name, bool isLib);

    /// Serializes this manifest into canonical TOML text.
    std::string toToml() const;
    /// Writes `toToml()` output to `path`.
    bool saveToFile(const std::filesystem::path& path, std::string& errorMsg) const;

    /// Returns the package entry point path (prefers `.tmn` over `.tam` when unset).
    std::filesystem::path getEntryPointPath() const;

    /// Returns the directory containing `troop.toml`, or cwd if unset.
    std::filesystem::path getPackageRootDir() const;
};

} // namespace troop
