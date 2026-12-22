// dependency_resolver.h - Dependency graph resolution and topological ordering.
#pragma once

#include "troop/manifest.h"
#include "troop/lockfile.h"

#include <string>
#include <vector>
#include <map>
#include <set>
#include <filesystem>

namespace troop {

/// Resolved package metadata, checkout location, and direct edges.
struct ResolvedDependency {
    std::string name;
    SemVer version;
    std::filesystem::path rootDir;
    std::filesystem::path srcDir;
    std::filesystem::path manifestPath;
    std::string source;
    std::string checksum;
    std::vector<std::string> directDeps;
    Manifest manifest;
};

/// Output of resolving a root manifest's dependency DAG.
struct ResolutionResult {
    bool success = false;
    std::string error;
    std::vector<ResolvedDependency> buildOrder; // Topological order (leaves first)
    std::map<std::string, ResolvedDependency> packages;
    std::vector<std::filesystem::path> includePaths;
    Lockfile lockfile;
};

/// Resolves path and git dependencies into a cycle-free, leaves-first build order.
class DependencyResolver {
public:
    DependencyResolver() = default;

    /// Resolves the transitive graph starting from `rootManifest`.
    /// When `includeDev` is true, also includes the root's `[dev-dependencies]`.
    ResolutionResult resolve(const Manifest& rootManifest, bool includeDev = false);

private:
    bool resolveRecursive(const Manifest& current,
                          const std::filesystem::path& baseDir,
                          const std::filesystem::path& cacheRootDir,
                          bool includeDev,
                          std::vector<std::string>& activeChain,
                          std::set<std::string>& visited,
                          ResolutionResult& result);
};

} // namespace troop
