// lockfile.cpp - troop.lock parser, canonical serializer, and FNV-1a checksums.
#include "troop/lockfile.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <sstream>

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

static bool isEscapedQuote(std::string_view s, size_t idx) {
    size_t bs = 0;
    while (idx > bs && s[idx - 1 - bs] == '\\') {
        ++bs;
    }
    return (bs % 2) == 1;
}

static std::string escapeTomlString(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '\\': out.append("\\\\"); break;
            case '"':  out.append("\\\""); break;
            case '\n': out.append("\\n"); break;
            case '\r': out.append("\\r"); break;
            case '\t': out.append("\\t"); break;
            case '\b': out.append("\\b"); break;
            case '\f': out.append("\\f"); break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
                    out.append(buf);
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

// Literal '...' strings disable escaping; basic "..." strings decode common escapes
// (\n, \t, \r, \b, \f, \\, \") but do not decode \uXXXX sequences.
static std::string stripQuotes(std::string_view s) {
    s = trim(s);
    if (s.size() >= 2 && s.front() == '\'' && s.back() == '\'') {
        s.remove_prefix(1);
        s.remove_suffix(1);
        return std::string(s);
    }
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        s.remove_prefix(1);
        s.remove_suffix(1);
    }
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char next = s[++i];
            if (next == 'n') out.push_back('\n');
            else if (next == 't') out.push_back('\t');
            else if (next == 'r') out.push_back('\r');
            else if (next == 'b') out.push_back('\b');
            else if (next == 'f') out.push_back('\f');
            else if (next == '\\') out.push_back('\\');
            else if (next == '"') out.push_back('"');
            else out.push_back(next);
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

static size_t findNextCommaOutsideQuotes(std::string_view s, size_t start) {
    bool inQuotes = false;
    char quoteChar = 0;
    for (size_t i = start; i < s.size(); ++i) {
        char c = s[i];
        if ((c == '"' || c == '\'') && (!inQuotes || quoteChar == '\'' || !isEscapedQuote(s, i))) {
            if (!inQuotes) {
                inQuotes = true;
                quoteChar = c;
            } else if (c == quoteChar) {
                inQuotes = false;
            }
        } else if (c == ',' && !inQuotes) {
            return i;
        }
    }
    return std::string_view::npos;
}

static bool containsCloseBracketOutsideQuotes(std::string_view s) {
    bool inQuotes = false;
    char quoteChar = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if ((c == '"' || c == '\'') && (!inQuotes || quoteChar == '\'' || !isEscapedQuote(s, i))) {
            if (!inQuotes) {
                inQuotes = true;
                quoteChar = c;
            } else if (c == quoteChar) {
                inQuotes = false;
            }
        } else if (c == ']' && !inQuotes) {
            return true;
        }
    }
    return false;
}

static std::vector<std::string> parseArray(std::string_view s) {
    std::vector<std::string> out;
    s = trim(s);
    if (s.starts_with('[') && s.ends_with(']')) {
        s.remove_prefix(1);
        s.remove_suffix(1);
    }
    size_t start = 0;
    while (start < s.size()) {
        auto comma = findNextCommaOutsideQuotes(s, start);
        std::string_view piece = (comma == std::string_view::npos) ? s.substr(start) : s.substr(start, comma - start);
        piece = trim(piece);
        if (!piece.empty()) {
            out.push_back(stripQuotes(piece));
        }
        if (comma == std::string_view::npos) break;
        start = comma + 1;
    }
    return out;
}

std::optional<Lockfile> Lockfile::loadFromFile(const std::filesystem::path& path, std::string& errorMsg) {
    std::ifstream file(path);
    if (!file.is_open()) {
        errorMsg = "cannot open lockfile: " + path.string();
        return std::nullopt;
    }
    std::stringstream buffer;
    buffer << file.rdbuf();
    return parseString(buffer.str(), errorMsg);
}

// TOML subset parser: accepts top-level `version`, `[[package]]` tables, flat key/value
// pairs, and single- or multi-line string arrays; unknown keys and inline tables are ignored.
std::optional<Lockfile> Lockfile::parseString(std::string_view content, std::string& errorMsg) {
    Lockfile lock;
    std::istringstream stream{std::string(content)};
    std::string line;
    LockedPackage* currentPkg = nullptr;
    bool inArray = false;
    std::string arrayBuf;
    int lineNum = 0;

    while (std::getline(stream, line)) {
        lineNum++;
        std::string_view sv = trim(line);
        if (sv.starts_with('#') || sv.empty()) continue;

        if (inArray) {
            arrayBuf += " ";
            arrayBuf += sv;
            if (containsCloseBracketOutsideQuotes(sv)) {
                inArray = false;
                if (currentPkg) {
                    currentPkg->dependencies = parseArray(arrayBuf);
                }
                arrayBuf.clear();
            }
            continue;
        }

        if (sv == "[[package]]") {
            lock.packages.emplace_back();
            currentPkg = &lock.packages.back();
            continue;
        }

        auto eqPos = sv.find('=');
        if (eqPos == std::string_view::npos) continue;

        std::string key = std::string(trim(sv.substr(0, eqPos)));
        std::string_view rawVal = trim(sv.substr(eqPos + 1));

        if (key == "version" && currentPkg == nullptr) {
            int ver = 0;
            auto [ptr, ec] = std::from_chars(rawVal.data(), rawVal.data() + rawVal.size(), ver);
            if (ec != std::errc() || ptr != rawVal.data() + rawVal.size() || ver < 1) {
                errorMsg = "line " + std::to_string(lineNum) + ": invalid lockfile version '" + std::string(rawVal) + "'";
                return std::nullopt;
            }
            lock.version = ver;
            continue;
        }

        if (currentPkg) {
            if (key == "name") {
                currentPkg->name = stripQuotes(rawVal);
            } else if (key == "version") {
                auto v = SemVer::parse(stripQuotes(rawVal));
                if (!v) {
                    errorMsg = "line " + std::to_string(lineNum) + ": invalid semver in lockfile: " + std::string(rawVal);
                    return std::nullopt;
                }
                currentPkg->version = *v;
            } else if (key == "source") {
                currentPkg->source = stripQuotes(rawVal);
            } else if (key == "checksum") {
                currentPkg->checksum = stripQuotes(rawVal);
            } else if (key == "dependencies") {
                if (rawVal.starts_with('[') && !containsCloseBracketOutsideQuotes(rawVal)) {
                    inArray = true;
                    arrayBuf = std::string(rawVal);
                } else {
                    currentPkg->dependencies = parseArray(rawVal);
                }
            }
        }
    }

    if (inArray) {
        errorMsg = "unterminated dependencies array in lockfile";
        return std::nullopt;
    }

    return lock;
}

const LockedPackage* Lockfile::findPackage(const std::string& name) const {
    for (const auto& pkg : packages) {
        if (pkg.name == name) return &pkg;
    }
    return nullptr;
}

void Lockfile::addOrUpdatePackage(const LockedPackage& pkg) {
    for (auto& existing : packages) {
        if (existing.name == pkg.name) {
            existing = pkg;
            return;
        }
    }
    packages.push_back(pkg);
}

// Canonical format: generated header, integer `version`, then `[[package]]` records in
// insertion order (leaves-first from DependencyResolver, followed by root) with escaped
// strings and trailing-comma dependency arrays.
std::string Lockfile::toToml() const {
    std::ostringstream ss;
    ss << "# This file is automatically @generated by troop.\n";
    ss << "# It is not intended for manual editing.\n";
    ss << "version = " << version << "\n\n";

    for (const auto& pkg : packages) {
        ss << "[[package]]\n";
        ss << "name = \"" << escapeTomlString(pkg.name) << "\"\n";
        ss << "version = \"" << escapeTomlString(pkg.version.toString()) << "\"\n";
        if (!pkg.source.empty()) {
            ss << "source = \"" << escapeTomlString(pkg.source) << "\"\n";
        }
        if (!pkg.checksum.empty()) {
            ss << "checksum = \"" << escapeTomlString(pkg.checksum) << "\"\n";
        }
        if (!pkg.dependencies.empty()) {
            ss << "dependencies = [\n";
            for (const auto& dep : pkg.dependencies) {
                ss << "    \"" << escapeTomlString(dep) << "\",\n";
            }
            ss << "]\n";
        }
        ss << "\n";
    }

    return ss.str();
}

bool Lockfile::saveToFile(const std::filesystem::path& path, std::string& errorMsg) const {
    std::ofstream file(path);
    if (!file.is_open()) {
        errorMsg = "cannot write lockfile: " + path.string();
        return false;
    }
    file << toToml();
    file.flush();
    if (!file.good()) {
        errorMsg = "failed to flush lockfile: " + path.string();
        return false;
    }
    return true;
}

std::string Lockfile::computeChecksum(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return "";

    uint64_t hash = 14695981039346656037ULL; // FNV-1a 64-bit offset basis
    const uint64_t fnvPrime = 1099511628211ULL;

    auto hashBuffer = [&](const uint8_t* data, size_t size) {
        for (size_t i = 0; i < size; ++i) {
            hash ^= data[i];
            hash *= fnvPrime;
        }
    };

    auto hashSingleFile = [&](const std::filesystem::path& filePath, const std::string& label) {
        hashBuffer(reinterpret_cast<const uint8_t*>(label.data()), label.size());
        std::ifstream file(filePath, std::ios::binary);
        if (!file.is_open()) return;
        char buf[4096];
        while (file.read(buf, sizeof(buf)) || file.gcount() > 0) {
            hashBuffer(reinterpret_cast<const uint8_t*>(buf), static_cast<size_t>(file.gcount()));
        }
    };

    // Hash files in sorted relative-path order; label prefixes prevent cross-file collisions.
    auto hashDirectory = [&](const std::filesystem::path& dirPath, const std::string& prefix) {
        std::error_code dirEc;
        if (!std::filesystem::exists(dirPath, dirEc) || !std::filesystem::is_directory(dirPath, dirEc)) return;
        std::vector<std::filesystem::path> files;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(
                 dirPath, std::filesystem::directory_options::skip_permission_denied, dirEc)) {
            std::error_code fileEc;
            if (entry.is_regular_file(fileEc)) {
                files.push_back(entry.path());
            }
        }
        std::sort(files.begin(), files.end());
        for (const auto& filePath : files) {
            std::error_code relEc;
            std::string rel = std::filesystem::relative(filePath, dirPath, relEc).generic_string();
            if (relEc) rel = filePath.filename().generic_string();
            hashSingleFile(filePath, prefix + rel);
        }
    };

    if (std::filesystem::is_regular_file(path, ec)) {
        hashSingleFile(path, "");
    } else if (std::filesystem::is_directory(path, ec)) {
        auto manifestFile = path / "troop.toml";
        if (std::filesystem::exists(manifestFile, ec) && std::filesystem::is_regular_file(manifestFile, ec)) {
            // Package root: hash only troop.toml, src/, and native/ (excludes bin/, build/, .troop/).
            hashSingleFile(manifestFile, "troop.toml");
            hashDirectory(path / "src", "src/");
            hashDirectory(path / "native", "native/");
        } else {
            hashDirectory(path, "");
        }
    }

    std::ostringstream ss;
    ss << std::hex << std::setfill('0') << std::setw(16) << hash;
    return ss.str();
}

} // namespace troop
