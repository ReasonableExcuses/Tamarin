// provenance.h - Provenance and escape analysis representation.
#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <algorithm>

namespace tamarin::sema {

/// Storage origin lattice element used for lifetime and escape checking.
/// Join (ProvenanceSet::merge) forms the union of all reachable origins; a value
/// can escape only if every origin in its set outlives the destination.
/// Ordering: StaticStorage outlives all regions/frames; LocalRegion(id) outlives
/// region d iff id is an ancestor of d (or id == d); LocalStack, ParameterBorrow,
/// ThisBorrow, and Unknown never escape to static/global storage.
enum class ProvenanceKind {
    None,            // Untracked or primitive value (no region or borrow tracking).
    StaticStorage,   // Global or static storage; outlives all frames and regions.
    LocalRegion,     // Allocated in the lexical region identified by `identity`.
    ParameterBorrow, // Borrowed from function parameter at index `identity`.
    ThisBorrow,      // Borrowed from method receiver `this`.
    LocalStack,      // Points into a local stack slot; `identity` holds scope depth.
    Unknown          // Indeterminate origin; conservatively forbidden from escaping.
};

/// Single origin entry inside a ProvenanceSet. Equality ignores `detail`, which
/// exists solely for source-located diagnostics.
struct ProvenanceOrigin {
    ProvenanceKind kind = ProvenanceKind::None;
    uint64_t identity = 0; // regionId for LocalRegion, paramIndex for ParameterBorrow, 0 otherwise
    std::string detail;    // Parameter or variable name for source-located diagnostics

    bool operator==(const ProvenanceOrigin& other) const {
        return kind == other.kind && identity == other.identity;
    }
    bool operator!=(const ProvenanceOrigin& other) const {
        return !(*this == other);
    }

    [[nodiscard]] bool isRegion() const noexcept {
        return kind == ProvenanceKind::LocalRegion;
    }
    [[nodiscard]] bool isBorrow() const noexcept {
        return kind == ProvenanceKind::ParameterBorrow || kind == ProvenanceKind::ThisBorrow;
    }
    [[nodiscard]] bool isStack() const noexcept {
        return kind == ProvenanceKind::LocalStack;
    }
    [[nodiscard]] bool isStatic() const noexcept {
        return kind == ProvenanceKind::StaticStorage;
    }

    [[nodiscard]] std::string toString() const {
        switch (kind) {
            case ProvenanceKind::None: return "none";
            case ProvenanceKind::StaticStorage: return "static storage";
            case ProvenanceKind::LocalRegion: return "region #" + std::to_string(identity);
            case ProvenanceKind::ParameterBorrow:
                return "borrowed parameter" + (detail.empty() ? (" #" + std::to_string(identity)) : (" '" + detail + "'"));
            case ProvenanceKind::ThisBorrow: return "borrowed 'this' receiver";
            case ProvenanceKind::LocalStack:
                return "local stack variable" + (detail.empty() ? "" : (" '" + detail + "'"));
            case ProvenanceKind::Unknown: return "unknown provenance";
        }
        return "unknown";
    }
};

/// Join-semilattice element representing the deduplicated union of origins.
/// `None` is the bottom (identity) element and is never stored.
struct ProvenanceSet {
    std::vector<ProvenanceOrigin> origins;

    ProvenanceSet() = default;
    ProvenanceSet(ProvenanceKind kind, uint64_t id = 0, std::string detail = "") {
        if (kind != ProvenanceKind::None) {
            origins.push_back(ProvenanceOrigin{kind, id, std::move(detail)});
        }
    }
    ProvenanceSet(ProvenanceOrigin origin) {
        if (origin.kind != ProvenanceKind::None) {
            origins.push_back(std::move(origin));
        }
    }

    void add(const ProvenanceOrigin& origin) {
        if (origin.kind == ProvenanceKind::None) return;
        for (const auto& o : origins) {
            if (o == origin) return;
        }
        origins.push_back(origin);
    }

    void merge(const ProvenanceSet& other) {
        for (const auto& o : other.origins) {
            add(o);
        }
    }

    [[nodiscard]] bool empty() const noexcept {
        return origins.empty();
    }

    [[nodiscard]] bool hasRegion() const noexcept {
        for (const auto& o : origins) {
            if (o.isRegion()) return true;
        }
        return false;
    }

    [[nodiscard]] bool hasBorrow() const noexcept {
        for (const auto& o : origins) {
            if (o.isBorrow()) return true;
        }
        return false;
    }

    [[nodiscard]] bool hasParamBorrow() const noexcept {
        for (const auto& o : origins) {
            if (o.kind == ProvenanceKind::ParameterBorrow) return true;
        }
        return false;
    }

    [[nodiscard]] bool hasThisBorrow() const noexcept {
        for (const auto& o : origins) {
            if (o.kind == ProvenanceKind::ThisBorrow) return true;
        }
        return false;
    }

    [[nodiscard]] bool hasLocalStack() const noexcept {
        for (const auto& o : origins) {
            if (o.isStack()) return true;
        }
        return false;
    }

    [[nodiscard]] bool hasUnknown() const noexcept {
        for (const auto& o : origins) {
            if (o.kind == ProvenanceKind::Unknown) return true;
        }
        return false;
    }

    [[nodiscard]] bool hasStaticStorage() const noexcept {
        for (const auto& o : origins) {
            if (o.kind == ProvenanceKind::StaticStorage) return true;
        }
        return false;
    }

    /// True if any origin cannot safely escape to static/global storage.
    [[nodiscard]] bool hasNonStaticBorrowOrRegion() const noexcept {
        for (const auto& o : origins) {
            if (o.isRegion() || o.isBorrow() || o.isStack() || o.kind == ProvenanceKind::Unknown) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] uint64_t primaryRegionId() const noexcept {
        for (const auto& o : origins) {
            if (o.isRegion()) return o.identity;
        }
        return 0;
    }

    [[nodiscard]] std::string describe() const {
        if (origins.empty()) return "untracked storage";
        std::string s;
        for (size_t i = 0; i < origins.size(); ++i) {
            if (i > 0) s += ", ";
            s += origins[i].toString();
        }
        return s;
    }
};

/// Escape contract for a single parameter or receiver across a call boundary.
enum class BorrowEffect {
    NoEscape, // Proven not to escape the callee or caller lifetime.
    Escapes,  // May escape to static/global storage or an outer lifetime.
    Unknown   // External or unanalyzed; conservatively rejects borrows/stack args.
};

/// Per-callable borrow and return-aliasing summary used at call sites.
struct FunctionBorrowSummary {
    std::string functionName;
    std::vector<BorrowEffect> parameterEffects;
    BorrowEffect receiverEffect = BorrowEffect::NoEscape;
    std::vector<int> returnBorrowsFromParam; // indices of params returned by borrow
    std::vector<int> paramBorrowsStoredInThis; // indices of params stored into `this.<field>`
    bool returnBorrowsFromThis = false;
    bool hasBody = false;
    bool isExternal = false;
    bool isBuiltin = false;

    // Interprocedural effect and disjointness summaries (Pass 4.5 fixed-point).
    bool effectsComputed = false;
    bool writesGlobals = false;
    bool callsUnknownExternal = false;
    std::vector<int> mutatesParams;
    std::vector<int> readsSliceParams;
    std::vector<std::pair<int, int>> requiresDisjointParams;

    [[nodiscard]] bool paramEscapes(size_t i) const noexcept {
        if (i >= parameterEffects.size()) return false;
        return parameterEffects[i] == BorrowEffect::Escapes;
    }
    [[nodiscard]] bool isParamUnknown(size_t i) const noexcept {
        if (i >= parameterEffects.size()) return isExternal;
        return parameterEffects[i] == BorrowEffect::Unknown;
    }
    [[nodiscard]] bool thisEscapes() const noexcept {
        return receiverEffect == BorrowEffect::Escapes;
    }
    [[nodiscard]] bool isReceiverUnknown() const noexcept {
        return receiverEffect == BorrowEffect::Unknown;
    }
};

} // namespace tamarin::sema
