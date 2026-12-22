// semver.h - SemVer 2.0.0 parsing, ordering, and requirement matching.
#pragma once

#include <string>
#include <string_view>
#include <vector>
#include <optional>
#include <cctype>
#include <cstdint>
#include <compare>
#include <charconv>
#include <algorithm>

namespace troop {

/// Parsed Semantic Versioning 2.0.0 tuple.
/// Build metadata is retained for formatting but ignored by equality and ordering.
struct SemVer {
    uint32_t major = 0;
    uint32_t minor = 0;
    uint32_t patch = 0;
    std::string preRelease;
    std::string buildMeta;

    /// Parses `[v]major[.minor[.patch]][-prerelease][+build]` with strict numeric rules.
    static std::optional<SemVer> parse(std::string_view str);

    /// Formats this version as `major.minor.patch[-prerelease][+build]`.
    std::string toString() const;

    auto operator<=>(const SemVer& other) const {
        if (auto cmp = major <=> other.major; cmp != 0) return cmp;
        if (auto cmp = minor <=> other.minor; cmp != 0) return cmp;
        if (auto cmp = patch <=> other.patch; cmp != 0) return cmp;

        // Pre-release versions have lower precedence than normal versions
        if (preRelease.empty() && !other.preRelease.empty()) return std::strong_ordering::greater;
        if (!preRelease.empty() && other.preRelease.empty()) return std::strong_ordering::less;
        if (preRelease.empty() && other.preRelease.empty()) return std::strong_ordering::equal;

        // SemVer 2.0.0 Section 11 segment comparison
        auto split = [](std::string_view s) {
            std::vector<std::string_view> parts;
            size_t start = 0;
            while (start < s.size()) {
                size_t dot = s.find('.', start);
                if (dot == std::string_view::npos) {
                    parts.push_back(s.substr(start));
                    break;
                }
                parts.push_back(s.substr(start, dot - start));
                start = dot + 1;
            }
            return parts;
        };

        auto aParts = split(preRelease);
        auto bParts = split(other.preRelease);
        size_t n = std::min(aParts.size(), bParts.size());
        for (size_t i = 0; i < n; ++i) {
            auto pA = aParts[i];
            auto pB = bParts[i];
            if (pA == pB) continue;
            bool aIsNum = !pA.empty() && std::all_of(pA.begin(), pA.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
            bool bIsNum = !pB.empty() && std::all_of(pB.begin(), pB.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
            if (aIsNum && bIsNum) {
                uint64_t vA = 0, vB = 0;
                std::from_chars(pA.data(), pA.data() + pA.size(), vA);
                std::from_chars(pB.data(), pB.data() + pB.size(), vB);
                if (auto cmp = vA <=> vB; cmp != 0) return cmp;
            } else if (aIsNum && !bIsNum) {
                return std::strong_ordering::less;
            } else if (!aIsNum && bIsNum) {
                return std::strong_ordering::greater;
            } else {
                if (auto cmp = pA <=> pB; cmp != 0) return cmp;
            }
        }
        return aParts.size() <=> bParts.size();
    }

    bool operator==(const SemVer& other) const {
        return major == other.major &&
               minor == other.minor &&
               patch == other.patch &&
               preRelease == other.preRelease;
    }
};

/// Comparison operator used in a single version requirement clause.
enum class VersionOp {
    Exact,               // "=1.2.3" or "1.2.3"
    Caret,               // "^1.2.3" (Rust/Cargo compatible)
    Tilde,               // "~1.2.3" (patch updates only)
    GreaterThan,         // ">1.2.3"
    GreaterThanOrEqual,  // ">=1.2.3"
    LessThan,            // "<1.2.3"
    LessThanOrEqual,     // "<=1.2.3"
    Wildcard             // "*" or "1.*"
};

/// Single comparator clause within a `VersionReq`.
struct VersionPredicate {
    VersionOp op = VersionOp::Exact;
    SemVer target;
    uint32_t wildcardDepth = 0; // 0 = "*", 1 = "1.*", 2 = "1.2.*"
    uint8_t componentCount = 3; // 1 = "1", 2 = "1.2", 3 = "1.2.3"

    /// Returns true if `ver` satisfies this clause under SemVer/Cargo pre-release rules.
    bool matches(const SemVer& ver) const;
};

/// Conjunction of comma-separated `VersionPredicate` clauses (e.g. `">=1.0, <2.0"`).
class VersionReq {
public:
    VersionReq() = default;

    /// Parses one or more comma-separated clauses; bare versions default to caret (`^`).
    static std::optional<VersionReq> parse(std::string_view str);

    /// Returns true if `ver` satisfies every predicate (or is non-prerelease when empty).
    bool matches(const SemVer& ver) const;

    /// Returns the original requirement string, or formats the predicates if unset.
    std::string toString() const;

    /// Returns true for an unconstrained `"*"` or empty requirement.
    bool isWildcard() const { return predicates_.empty() || (predicates_.size() == 1 && predicates_[0].op == VersionOp::Wildcard && predicates_[0].wildcardDepth == 0); }

    /// Returns the parsed comparator clauses.
    const std::vector<VersionPredicate>& predicates() const { return predicates_; }

private:
    std::vector<VersionPredicate> predicates_;
    std::string rawString_;
};

} // namespace troop
