// dependency_resolver.cpp - Dependency graph resolution and topological ordering.
#include "troop/dependency_resolver.h"
#include "tamarin/target/process_util.h"

#include <algorithm>
#include <iomanip>
#include <sstream>

namespace troop {

// FNV-1a hash of (url, tag, branch) with 0xFF separators to prevent boundary collisions.
static std::string hashGitSpec(const std::string& url, const std::string& tag, const std::string& branch) {
    uint64_t hash = 14695981039346656037ULL;
    const uint64_t prime = 1099511628211ULL;
    auto feed = [&](std::string_view sv) {
        for (unsigned char c : sv) {
            hash ^= c;
            hash *= prime;
        }
        hash ^= 0xFF;
        hash *= prime;
    };
    feed(url);
    feed(tag);
    feed(branch);
    std::ostringstream ss;
    ss << std::hex << std::setfill('0') << std::setw(16) << hash;
    return ss.str();
}

static bool pathsEquivalent(const std::filesystem::path& a, const std::filesystem::path& b) {
    std::error_code ec;
    if (a == b) return true;
    auto canA = std::filesystem::weakly_canonical(a, ec);
    if (ec) canA = a.lexically_normal();
    auto canB = std::filesystem::weakly_canonical(b, ec);
    if (ec) canB = b.lexically_normal();
    if (canA == canB) return true;
    if (std::filesystem::exists(canA, ec) && std::filesystem::exists(canB, ec)) {
        return std::filesystem::equivalent(canA, canB, ec);
    }
    return false;
}

ResolutionResult DependencyResolver::resolve(const Manifest& rootManifest, bool includeDev) {
    ResolutionResult result;
    std::vector<std::string> activeChain;
    std::set<std::string> visited;

    std::error_code ec;
    auto rootDir = rootManifest.getPackageRootDir();
    auto canRoot = std::filesystem::weakly_canonical(rootDir, ec);
    if (!ec && !canRoot.empty()) {
        rootDir = canRoot;
    }

    ResolvedDependency rootDep;
    rootDep.name = rootManifest.package.name;
    rootDep.version = rootManifest.package.version;
    rootDep.rootDir = rootDir;
    rootDep.srcDir = rootDir / "src";
    rootDep.manifestPath = rootManifest.manifestPath;
    rootDep.source = "root";
    rootDep.checksum = Lockfile::computeChecksum(rootDir);
    for (const auto& [name, _] : rootManifest.dependencies) {
        rootDep.directDeps.push_back(name);
    }
    if (includeDev) {
        for (const auto& [name, _] : rootManifest.devDependencies) {
            if (!rootManifest.dependencies.count(name)) {
                rootDep.directDeps.push_back(name);
            }
        }
    }
    rootDep.manifest = rootManifest;

    result.packages[rootDep.name] = rootDep;
    activeChain.push_back(rootDep.name);

    if (!resolveRecursive(rootManifest, rootDir, rootDir, includeDev, activeChain, visited, result)) {
        result.success = false;
        return result;
    }

    // Include the root's own src directory
    if (std::filesystem::exists(rootDep.srcDir, ec)) {
        result.includePaths.push_back(rootDep.srcDir);
    }
    result.includePaths.push_back(rootDir);

    // Populate lockfile in post-order (leaves first), followed by the root package.
    result.lockfile.version = 1;
    for (const auto& dep : result.buildOrder) {
        LockedPackage lp;
        lp.name = dep.name;
        lp.version = dep.version;
        lp.source = dep.source;
        lp.checksum = dep.checksum;
        lp.dependencies = dep.directDeps;
        result.lockfile.addOrUpdatePackage(lp);
    }

    // Add root to lockfile
    LockedPackage rootLp;
    rootLp.name = rootDep.name;
    rootLp.version = rootDep.version;
    rootLp.source = "root";
    rootLp.checksum = rootDep.checksum;
    rootLp.dependencies = rootDep.directDeps;
    result.lockfile.addOrUpdatePackage(rootLp);

    result.success = true;
    return result;
}

bool DependencyResolver::resolveRecursive(const Manifest& current,
                                          const std::filesystem::path& baseDir,
                                          const std::filesystem::path& cacheRootDir,
                                          bool includeDev,
                                          std::vector<std::string>& activeChain,
                                          std::set<std::string>& visited,
                                          ResolutionResult& result) {
    std::vector<std::pair<std::string, DependencySpec>> depsToResolve;
    for (const auto& [depName, spec] : current.dependencies) {
        depsToResolve.emplace_back(depName, spec);
    }
    if (includeDev) {
        for (const auto& [depName, spec] : current.devDependencies) {
            if (!current.dependencies.count(depName)) {
                depsToResolve.emplace_back(depName, spec);
            }
        }
    }

    for (const auto& [depName, spec] : depsToResolve) {
        // activeChain holds the current DFS stack, so a hit indicates a dependency cycle.
        auto itChain = std::find(activeChain.begin(), activeChain.end(), depName);
        if (itChain != activeChain.end()) {
            std::ostringstream ss;
            ss << "cyclic dependency detected: ";
            for (auto it = itChain; it != activeChain.end(); ++it) {
                ss << *it << " -> ";
            }
            ss << depName;
            result.error = ss.str();
            return false;
        }

        if (visited.count(depName)) {
            // Single-version resolution: first-visited node must satisfy every diamond edge's
            // version constraint and source identity (no backtracking or multi-version graphs).
            const auto& existing = result.packages[depName];
            if (!spec.versionReq.matches(existing.version)) {
                result.error = "version mismatch for dependency '" + depName + "': requires " +
                               spec.versionReq.toString() + " but found " + existing.version.toString();
                return false;
            }
            if (spec.sourceKind == DependencySourceKind::Path) {
                std::error_code ec;
                auto candDir = std::filesystem::weakly_canonical(baseDir / spec.path, ec);
                if (ec) candDir = (baseDir / spec.path).lexically_normal();
                if (!pathsEquivalent(existing.rootDir, candDir)) {
                    result.error = "diamond dependency path conflict for '" + depName + "': '" +
                                   existing.rootDir.string() + "' vs '" + candDir.string() + "'";
                    return false;
                }
            } else if (spec.sourceKind == DependencySourceKind::Git) {
                std::string expectedSource = "git+" + spec.gitUrl;
                if (existing.source != expectedSource) {
                    result.error = "diamond dependency source conflict for '" + depName + "': '" +
                                   existing.source + "' vs '" + expectedSource + "'";
                    return false;
                }
            }
            continue;
        }

        if (spec.sourceKind == DependencySourceKind::Path) {
            std::error_code ec;
            std::filesystem::path childDir = std::filesystem::weakly_canonical(baseDir / spec.path, ec);
            if (ec) {
                childDir = (baseDir / spec.path).lexically_normal();
            }
            std::filesystem::path childManifestPath = childDir / "troop.toml";

            std::string loadErr;
            auto childManifest = Manifest::loadFromFile(childManifestPath, loadErr);
            if (!childManifest) {
                result.error = "failed to load path dependency '" + depName + "' at " + childManifestPath.string() + ": " + loadErr;
                return false;
            }

            if (childManifest->package.name != depName) {
                result.error = "path dependency at " + childDir.string() + " declares package name '" +
                               childManifest->package.name + "', expected '" + depName + "'";
                return false;
            }

            if (!spec.versionReq.matches(childManifest->package.version)) {
                result.error = "dependency '" + depName + "' version " + childManifest->package.version.toString() +
                               " does not satisfy requirement " + spec.versionReq.toString();
                return false;
            }

            ResolvedDependency resolved;
            resolved.name = depName;
            resolved.version = childManifest->package.version;
            resolved.rootDir = childDir;
            resolved.srcDir = childDir / "src";
            resolved.manifestPath = childManifestPath;
            resolved.source = "path+" + spec.path;
            resolved.checksum = Lockfile::computeChecksum(childDir);
            for (const auto& [subName, _] : childManifest->dependencies) {
                resolved.directDeps.push_back(subName);
            }
            resolved.manifest = *childManifest;

            result.packages[depName] = resolved;

            // Transitive dependencies never pull in their own [dev-dependencies].
            activeChain.push_back(depName);
            if (!resolveRecursive(*childManifest, childDir, cacheRootDir, false, activeChain, visited, result)) {
                return false;
            }
            activeChain.pop_back();

            // Post-order push yields leaves-first topological buildOrder.
            visited.insert(depName);
            result.buildOrder.push_back(resolved);

            if (std::filesystem::exists(resolved.srcDir, ec)) {
                result.includePaths.push_back(resolved.srcDir);
            }
            result.includePaths.push_back(resolved.rootDir);
        } else if (spec.sourceKind == DependencySourceKind::Git) {
            if (spec.gitUrl.empty()) {
                result.error = "git dependency '" + depName + "' is missing a repository URL";
                return false;
            }

            std::error_code ec;
            std::string cacheKey = depName + "-" + hashGitSpec(spec.gitUrl, spec.gitTag, spec.gitBranch);
            std::filesystem::path checkoutDir = cacheRootDir / ".troop" / "git" / cacheKey;
            std::filesystem::path childManifestPath = checkoutDir / "troop.toml";

            // Cache shallow clones under <root>/.troop/git/<name>-<hash> keyed by url/tag/branch.
            if (!std::filesystem::exists(childManifestPath, ec)) {
                std::filesystem::create_directories(checkoutDir.parent_path(), ec);
                std::filesystem::remove_all(checkoutDir, ec);

                std::vector<std::string> gitArgs = {"git", "clone", "--depth", "1"};
                if (!spec.gitBranch.empty()) {
                    gitArgs.push_back("--branch");
                    gitArgs.push_back(spec.gitBranch);
                } else if (!spec.gitTag.empty()) {
                    gitArgs.push_back("--branch");
                    gitArgs.push_back(spec.gitTag);
                }
                gitArgs.push_back(spec.gitUrl);
                gitArgs.push_back(checkoutDir.string());

                int gitExit = 0;
                std::string gitOut = tamarin::target::runProcessWithCapture(gitArgs, gitExit);
                if (gitExit != 0 || !std::filesystem::exists(childManifestPath, ec)) {
                    std::filesystem::remove_all(checkoutDir, ec);
                    result.error = "failed to fetch git dependency '" + depName + "' from '" + spec.gitUrl + "'";
                    if (!gitOut.empty()) {
                        result.error += ": " + gitOut;
                    }
                    return false;
                }
            }

            std::string loadErr;
            auto childManifest = Manifest::loadFromFile(childManifestPath, loadErr);
            if (!childManifest) {
                result.error = "failed to load git dependency '" + depName + "' manifest: " + loadErr;
                return false;
            }

            if (childManifest->package.name != depName) {
                result.error = "git dependency '" + depName + "' declares package name '" +
                               childManifest->package.name + "', expected '" + depName + "'";
                return false;
            }

            if (!spec.versionReq.matches(childManifest->package.version)) {
                result.error = "git dependency '" + depName + "' version " + childManifest->package.version.toString() +
                               " does not satisfy requirement " + spec.versionReq.toString();
                return false;
            }

            ResolvedDependency resolved;
            resolved.name = depName;
            resolved.version = childManifest->package.version;
            resolved.rootDir = checkoutDir;
            resolved.srcDir = checkoutDir / "src";
            resolved.manifestPath = childManifestPath;
            resolved.source = "git+" + spec.gitUrl;
            resolved.checksum = Lockfile::computeChecksum(checkoutDir);
            for (const auto& [subName, _] : childManifest->dependencies) {
                resolved.directDeps.push_back(subName);
            }
            resolved.manifest = *childManifest;

            result.packages[depName] = resolved;

            activeChain.push_back(depName);
            if (!resolveRecursive(*childManifest, checkoutDir, cacheRootDir, false, activeChain, visited, result)) {
                return false;
            }
            activeChain.pop_back();

            // Post-order push yields leaves-first topological buildOrder.
            visited.insert(depName);
            result.buildOrder.push_back(resolved);

            if (std::filesystem::exists(resolved.srcDir, ec)) {
                result.includePaths.push_back(resolved.srcDir);
            }
            result.includePaths.push_back(resolved.rootDir);
        } else {
            // No remote registry backend is configured yet; require explicit path or git sources.
            result.error = "registry dependency '" + depName + "' (" + spec.versionReq.toString() +
                           ") cannot be resolved: no package registry is configured; use a { path = \"...\" } or { git = \"...\" } dependency";
            return false;
        }
    }

    return true;
}

} // namespace troop
