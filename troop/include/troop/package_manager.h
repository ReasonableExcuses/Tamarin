// package_manager.h - Troop package lifecycle operations.
#pragma once

#include "troop/manifest.h"
#include "troop/dependency_resolver.h"

#include <string>
#include <vector>
#include <optional>
#include <filesystem>

namespace troop {

/// Implements scaffolding, building, checking, running, testing, and manifest edits.
class PackageManager {
public:
    PackageManager() = default;

    /// Walks upward from `startDir` to locate the nearest `troop.toml`.
    static std::optional<std::filesystem::path> findManifest(const std::filesystem::path& startDir = std::filesystem::current_path());

    /// Creates a new package directory at `targetDir`, optionally using a template.
    bool newPackage(const std::filesystem::path& targetDir, const std::string& name, bool isLib, std::string& errorMsg, const std::string& templateName = "");

    /// Initializes `troop.toml` and starter files inside an existing directory.
    bool initPackage(const std::filesystem::path& targetDir, bool isLib, std::string& errorMsg, const std::string& templateName = "");

    /// Resolves dependencies, compiles the target into `bin/`, and updates `troop.lock` unless `locked`.
    int buildPackage(const std::filesystem::path& manifestPath, bool isRelease, const std::string& targetTriple = "", const std::vector<std::string>& extraArgs = {}, bool locked = false);

    /// Runs compiler syntax and type checking without code generation or linking.
    int checkPackage(const std::filesystem::path& manifestPath, const std::string& targetTriple = "", const std::vector<std::string>& extraArgs = {});

    /// Builds a binary package and executes it with `runArgs`.
    int runPackage(const std::filesystem::path& manifestPath, bool isRelease, const std::vector<std::string>& runArgs = {}, const std::string& targetTriple = "");

    /// Compiles and runs discovered test executables under `tests/`.
    int testPackage(const std::filesystem::path& manifestPath, bool isRelease, bool locked = false);

    /// Inserts or updates a dependency entry in `troop.toml` and refreshes `troop.lock` if resolvable.
    bool addDependency(const std::filesystem::path& manifestPath, const std::string& depName, const DependencySpec& spec, std::string& errorMsg, bool isDev = false);

    /// Removes a dependency from `[dependencies]` or `[dev-dependencies]` and refreshes `troop.lock`.
    bool removeDependency(const std::filesystem::path& manifestPath, const std::string& depName, std::string& errorMsg);

    /// Prints an ASCII dependency tree marking repeated diamond nodes with `(*)`.
    int printTree(const std::filesystem::path& manifestPath);

    /// Deletes `bin/`, `build/`, and `.troop/` under the package root.
    bool clean(const std::filesystem::path& manifestPath, std::string& errorMsg);

    /// Resolves the Tamarin compiler path via `TAMARIN_EXE`, sibling directories, or `PATH`.
    static std::filesystem::path getCompilerExecutable();
};

} // namespace troop
