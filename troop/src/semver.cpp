// semver.cpp - SemVer 2.0.0 parsing, ordering, and requirement matching.
#include "troop/semver.h"

#include <charconv>
#include <sstream>
#include <algorithm>
#include <cctype>

namespace troop {

static std::string_view trim(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.remove_suffix(1);
    }
    return s;
}

static bool parseStrictUint32(std::string_view part, uint32_t& out) {
    if (part.empty()) return false;
    // SemVer 2.0.0 forbids leading zeroes in numeric identifiers.
    if (part.size() > 1 && part.front() == '0') return false;
    for (unsigned char c : part) {
        if (!std::isdigit(c)) return false;
    }
    auto [ptr, ec] = std::from_chars(part.data(), part.data() + part.size(), out);
    return ec == std::errc() && ptr == part.data() + part.size();
}

static bool isValidPreRelease(std::string_view pre) {
    if (pre.empty()) return false;
    size_t start = 0;
    while (start <= pre.size()) {
        auto dot = pre.find('.', start);
        std::string_view seg = (dot == std::string_view::npos) ? pre.substr(start) : pre.substr(start, dot - start);
        if (seg.empty()) return false;
        bool allDigits = true;
        for (unsigned char c : seg) {
            if (!std::isalnum(c) && c != '-') return false;
            if (!std::isdigit(c)) allDigits = false;
        }
        if (allDigits && seg.size() > 1 && seg.front() == '0') {
            return false;
        }
        if (dot == std::string_view::npos) break;
        start = dot + 1;
    }
    return true;
}

static bool isValidBuildMeta(std::string_view meta) {
    if (meta.empty()) return false;
    size_t start = 0;
    while (start <= meta.size()) {
        auto dot = meta.find('.', start);
        std::string_view seg = (dot == std::string_view::npos) ? meta.substr(start) : meta.substr(start, dot - start);
        if (seg.empty()) return false;
        for (unsigned char c : seg) {
            if (!std::isalnum(c) && c != '-') return false;
        }
        if (dot == std::string_view::npos) break;
        start = dot + 1;
    }
    return true;
}

// Accepts optional leading v/V and omitted minor/patch (defaulting to 0);
// outComponentCount records how many components were written for ^/~ bounds.
static std::optional<SemVer> parseSemVerWithComponents(std::string_view str, uint8_t& outComponentCount) {
    str = trim(str);
    if (str.empty()) return std::nullopt;
    if (str.front() == 'v' || str.front() == 'V') {
        str.remove_prefix(1);
    }
    if (str.empty()) return std::nullopt;

    SemVer res;

    // Build metadata (+meta) is validated and kept for formatting, but excluded
    // from SemVer equality and ordering comparisons.
    auto plusPos = str.find('+');
    if (plusPos != std::string_view::npos) {
        std::string_view meta = str.substr(plusPos + 1);
        if (!isValidBuildMeta(meta)) return std::nullopt;
        res.buildMeta = std::string(meta);
        str = str.substr(0, plusPos);
    }

    // Split pre-release if present (-)
    auto dashPos = str.find('-');
    if (dashPos != std::string_view::npos) {
        std::string_view pre = str.substr(dashPos + 1);
        if (!isValidPreRelease(pre)) return std::nullopt;
        res.preRelease = std::string(pre);
        str = str.substr(0, dashPos);
    }

    // Parse major[.minor[.patch]]
    auto firstDot = str.find('.');
    if (firstDot == std::string_view::npos) {
        if (!parseStrictUint32(str, res.major)) return std::nullopt;
        outComponentCount = 1;
        return res;
    }

    if (!parseStrictUint32(str.substr(0, firstDot), res.major)) return std::nullopt;

    auto rest = str.substr(firstDot + 1);
    auto secondDot = rest.find('.');
    if (secondDot == std::string_view::npos) {
        if (!parseStrictUint32(rest, res.minor)) return std::nullopt;
        outComponentCount = 2;
        return res;
    }

    if (!parseStrictUint32(rest.substr(0, secondDot), res.minor)) return std::nullopt;
    if (!parseStrictUint32(rest.substr(secondDot + 1), res.patch)) return std::nullopt;
    outComponentCount = 3;
    return res;
}

std::optional<SemVer> SemVer::parse(std::string_view str) {
    uint8_t comps = 0;
    return parseSemVerWithComponents(str, comps);
}

std::string SemVer::toString() const {
    std::ostringstream ss;
    ss << major << "." << minor << "." << patch;
    if (!preRelease.empty()) {
        ss << "-" << preRelease;
    }
    if (!buildMeta.empty()) {
        ss << "+" << buildMeta;
    }
    return ss.str();
}

bool VersionPredicate::matches(const SemVer& ver) const {
    // SemVer / Cargo pre-release rule:
    // A pre-release version only satisfies a comparator if the comparator explicitly
    // specifies a pre-release on the exact same major.minor.patch tuple.
    if (!ver.preRelease.empty()) {
        if (target.preRelease.empty() ||
            ver.major != target.major ||
            ver.minor != target.minor ||
            ver.patch != target.patch) {
            return false;
        }
    }

    switch (op) {
        case VersionOp::Exact:
            return ver == target;

        case VersionOp::Caret: {
            // Caret locks the left-most non-zero component (or the last given component for 0/0.0):
            // ^1.2.3 := >=1.2.3, <2.0.0; ^0.2.3 := >=0.2.3, <0.3.0; ^0.0.3 := >=0.0.3, <0.0.4;
            // ^0 := >=0.0.0, <1.0.0; ^0.0 := >=0.0.0, <0.1.0.
            if (ver < target) return false;
            if (target.major > 0) {
                return ver.major == target.major;
            }
            if (componentCount == 1) {
                return ver.major == 0;
            }
            if (target.minor > 0) {
                return ver.major == 0 && ver.minor == target.minor;
            }
            if (componentCount == 2) {
                return ver.major == 0 && ver.minor == 0;
            }
            return ver.major == 0 && ver.minor == 0 && ver.patch == target.patch;
        }

        case VersionOp::Tilde: {
            // ~1 := >=1.0.0, <2.0.0
            // ~1.2 := >=1.2.0, <1.3.0
            // ~1.2.3 := >=1.2.3, <1.3.0
            if (ver < target) return false;
            if (componentCount == 1) {
                return ver.major == target.major;
            }
            return ver.major == target.major && ver.minor == target.minor;
        }

        case VersionOp::GreaterThan:
            return ver > target;

        case VersionOp::GreaterThanOrEqual:
            return ver >= target;

        case VersionOp::LessThan:
            return ver < target;

        case VersionOp::LessThanOrEqual:
            return ver <= target;

        case VersionOp::Wildcard: {
            // Only "*" (depth 0), "N.*" (depth 1), and "N.M.*" (depth 2) are accepted.
            if (wildcardDepth == 0) return true; // "*"
            if (wildcardDepth == 1) return ver.major == target.major; // "1.*"
            if (wildcardDepth == 2) return ver.major == target.major && ver.minor == target.minor; // "1.2.*"
            return false;
        }
    }
    return false;
}

std::optional<VersionReq> VersionReq::parse(std::string_view str) {
    str = trim(str);
    if (str.empty()) return std::nullopt;

    VersionReq req;
    req.rawString_ = std::string(str);

    // Comma-separated clauses are logically ANDed; e.g. ">=1.0.0, <2.0.0".
    size_t start = 0;
    while (start < str.size()) {
        auto commaPos = str.find(',', start);
        std::string_view piece = (commaPos == std::string_view::npos)
                                     ? str.substr(start)
                                     : str.substr(start, commaPos - start);
        piece = trim(piece);

        if (!piece.empty()) {
            VersionPredicate pred;
            uint8_t comps = 3;
            if (piece == "*") {
                pred.op = VersionOp::Wildcard;
                pred.wildcardDepth = 0;
            } else if (piece.starts_with(">=")) {
                pred.op = VersionOp::GreaterThanOrEqual;
                auto v = parseSemVerWithComponents(piece.substr(2), comps);
                if (!v) return std::nullopt;
                pred.target = *v;
                pred.componentCount = comps;
            } else if (piece.starts_with("<=")) {
                pred.op = VersionOp::LessThanOrEqual;
                auto v = parseSemVerWithComponents(piece.substr(2), comps);
                if (!v) return std::nullopt;
                pred.target = *v;
                pred.componentCount = comps;
            } else if (piece.starts_with('>')) {
                pred.op = VersionOp::GreaterThan;
                auto v = parseSemVerWithComponents(piece.substr(1), comps);
                if (!v) return std::nullopt;
                pred.target = *v;
                pred.componentCount = comps;
            } else if (piece.starts_with('<')) {
                pred.op = VersionOp::LessThan;
                auto v = parseSemVerWithComponents(piece.substr(1), comps);
                if (!v) return std::nullopt;
                pred.target = *v;
                pred.componentCount = comps;
            } else if (piece.starts_with('=')) {
                pred.op = VersionOp::Exact;
                auto v = parseSemVerWithComponents(piece.substr(1), comps);
                if (!v) return std::nullopt;
                pred.target = *v;
                pred.componentCount = comps;
            } else if (piece.starts_with('^')) {
                pred.op = VersionOp::Caret;
                auto v = parseSemVerWithComponents(piece.substr(1), comps);
                if (!v) return std::nullopt;
                pred.target = *v;
                pred.componentCount = comps;
            } else if (piece.starts_with('~')) {
                pred.op = VersionOp::Tilde;
                auto v = parseSemVerWithComponents(piece.substr(1), comps);
                if (!v) return std::nullopt;
                pred.target = *v;
                pred.componentCount = comps;
            } else if (piece.find('*') != std::string_view::npos) {
                pred.op = VersionOp::Wildcard;
                // Strictly accept only "*", "N.*", or "N.M.*"
                if (piece.ends_with(".*")) {
                    std::string_view prefix = piece.substr(0, piece.size() - 2);
                    if (prefix.find('*') != std::string_view::npos) return std::nullopt;
                    auto dot = prefix.find('.');
                    if (dot == std::string_view::npos) {
                        uint32_t maj = 0;
                        if (!parseStrictUint32(prefix, maj)) return std::nullopt;
                        pred.wildcardDepth = 1;
                        pred.target.major = maj;
                    } else {
                        auto secondDot = prefix.find('.', dot + 1);
                        if (secondDot != std::string_view::npos) return std::nullopt;
                        uint32_t maj = 0, min = 0;
                        if (!parseStrictUint32(prefix.substr(0, dot), maj)) return std::nullopt;
                        if (!parseStrictUint32(prefix.substr(dot + 1), min)) return std::nullopt;
                        pred.wildcardDepth = 2;
                        pred.target.major = maj;
                        pred.target.minor = min;
                    }
                } else {
                    return std::nullopt;
                }
            } else {
                // Default: caret requirement (like Cargo/Rust: "1.2.3" means "^1.2.3")
                pred.op = VersionOp::Caret;
                auto v = parseSemVerWithComponents(piece, comps);
                if (!v) return std::nullopt;
                pred.target = *v;
                pred.componentCount = comps;
            }
            req.predicates_.push_back(pred);
        }

        if (commaPos == std::string_view::npos) break;
        start = commaPos + 1;
    }

    if (req.predicates_.empty()) return std::nullopt;
    return req;
}

bool VersionReq::matches(const SemVer& ver) const {
    if (predicates_.empty()) {
        return ver.preRelease.empty();
    }
    for (const auto& pred : predicates_) {
        if (!pred.matches(ver)) return false;
    }
    return true;
}

std::string VersionReq::toString() const {
    if (!rawString_.empty()) return rawString_;
    if (predicates_.empty()) return "*";
    std::string out;
    for (size_t i = 0; i < predicates_.size(); ++i) {
        if (i > 0) out += ", ";
        const auto& p = predicates_[i];
        switch (p.op) {
            case VersionOp::Exact: out += "=" + p.target.toString(); break;
            case VersionOp::Caret: out += "^" + p.target.toString(); break;
            case VersionOp::Tilde: out += "~" + p.target.toString(); break;
            case VersionOp::GreaterThan: out += ">" + p.target.toString(); break;
            case VersionOp::GreaterThanOrEqual: out += ">=" + p.target.toString(); break;
            case VersionOp::LessThan: out += "<" + p.target.toString(); break;
            case VersionOp::LessThanOrEqual: out += "<=" + p.target.toString(); break;
            case VersionOp::Wildcard:
                if (p.wildcardDepth == 0) out += "*";
                else if (p.wildcardDepth == 1) out += std::to_string(p.target.major) + ".*";
                else out += std::to_string(p.target.major) + "." + std::to_string(p.target.minor) + ".*";
                break;
        }
    }
    return out;
}

} // namespace troop
