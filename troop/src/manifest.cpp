// manifest.cpp - troop.toml TOML subset parser and serializer.
#include "troop/manifest.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <fstream>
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
// (\n, \t, \r, \b, \f, \\, \") without \uXXXX or triple-quoted multi-line support.
static std::string stripQuotes(std::string_view s) {
    s = trim(s);
    if (s.size() >= 2 && s.front() == '\'' && s.back() == '\'') {
        // TOML literal string: no escape processing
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
    int bracketDepth = 0;
    int braceDepth = 0;
    for (size_t i = start; i < s.size(); ++i) {
        char c = s[i];
        if ((c == '"' || c == '\'') && (!inQuotes || quoteChar == '\'' || !isEscapedQuote(s, i))) {
            if (!inQuotes) {
                inQuotes = true;
                quoteChar = c;
            } else if (c == quoteChar) {
                inQuotes = false;
            }
        } else if (!inQuotes) {
            if (c == '[') bracketDepth++;
            else if (c == ']' && bracketDepth > 0) bracketDepth--;
            else if (c == '{') braceDepth++;
            else if (c == '}' && braceDepth > 0) braceDepth--;
            else if (c == ',' && bracketDepth == 0 && braceDepth == 0) {
                return i;
            }
        }
    }
    return std::string_view::npos;
}

static size_t findNextEqualsOutsideQuotes(std::string_view s, size_t start) {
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
        } else if (c == '=' && !inQuotes) {
            return i;
        }
    }
    return std::string_view::npos;
}

static std::vector<std::string> parseStringArray(std::string_view s) {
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

static std::map<std::string, std::string> parseInlineTableRaw(std::string_view s) {
    std::map<std::string, std::string> out;
    s = trim(s);
    if (s.starts_with('{') && s.ends_with('}')) {
        s.remove_prefix(1);
        s.remove_suffix(1);
    }
    size_t start = 0;
    while (start < s.size()) {
        auto comma = findNextCommaOutsideQuotes(s, start);
        std::string_view piece = (comma == std::string_view::npos) ? s.substr(start) : s.substr(start, comma - start);
        piece = trim(piece);
        if (!piece.empty()) {
            auto eq = findNextEqualsOutsideQuotes(piece, 0);
            if (eq != std::string_view::npos) {
                std::string k = std::string(trim(piece.substr(0, eq)));
                std::string v = std::string(trim(piece.substr(eq + 1)));
                out[k] = v;
            }
        }
        if (comma == std::string_view::npos) break;
        start = comma + 1;
    }
    return out;
}

static bool parseStrictInt(std::string_view s, int& outVal) {
    s = trim(s);
    if (s.empty()) return false;
    auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), outVal);
    return ec == std::errc() && ptr == s.data() + s.size();
}

static void appendFeaturesArray(std::ostringstream& ss, const std::vector<std::string>& features) {
    ss << "[";
    for (size_t i = 0; i < features.size(); ++i) {
        if (i > 0) ss << ", ";
        ss << "\"" << escapeTomlString(features[i]) << "\"";
    }
    ss << "]";
}

std::string DependencySpec::toTomlString() const {
    std::ostringstream ss;
    if (sourceKind == DependencySourceKind::Path) {
        ss << "{ path = \"" << escapeTomlString(path) << "\"";
        if (!versionReq.predicates().empty()) {
            ss << ", version = \"" << escapeTomlString(versionReq.toString()) << "\"";
        }
        if (optional) {
            ss << ", optional = true";
        }
        if (!features.empty()) {
            ss << ", features = ";
            appendFeaturesArray(ss, features);
        }
        ss << " }";
        return ss.str();
    }
    if (sourceKind == DependencySourceKind::Git) {
        ss << "{ git = \"" << escapeTomlString(gitUrl) << "\"";
        if (!gitTag.empty()) ss << ", tag = \"" << escapeTomlString(gitTag) << "\"";
        if (!gitBranch.empty()) ss << ", branch = \"" << escapeTomlString(gitBranch) << "\"";
        if (!versionReq.predicates().empty()) {
            ss << ", version = \"" << escapeTomlString(versionReq.toString()) << "\"";
        }
        if (optional) {
            ss << ", optional = true";
        }
        if (!features.empty()) {
            ss << ", features = ";
            appendFeaturesArray(ss, features);
        }
        ss << " }";
        return ss.str();
    }
    std::string vStr = versionReq.toString();
    if (vStr.empty()) vStr = "*";
    if (!optional && features.empty()) {
        return "\"" + escapeTomlString(vStr) + "\"";
    }
    ss << "{ version = \"" << escapeTomlString(vStr) << "\"";
    if (optional) ss << ", optional = true";
    if (!features.empty()) {
        ss << ", features = ";
        appendFeaturesArray(ss, features);
    }
    ss << " }";
    return ss.str();
}

std::optional<Manifest> Manifest::loadFromFile(const std::filesystem::path& path, std::string& errorMsg) {
    std::ifstream file(path);
    if (!file.is_open()) {
        errorMsg = "cannot open manifest file: " + path.string();
        return std::nullopt;
    }
    std::stringstream buffer;
    buffer << file.rdbuf();
    return parseString(buffer.str(), path, errorMsg);
}

static std::string stripCommentOutsideQuotes(std::string_view sv) {
    bool inQuotes = false;
    char quoteChar = 0;
    for (size_t i = 0; i < sv.size(); ++i) {
        char c = sv[i];
        if ((c == '"' || c == '\'') && (!inQuotes || quoteChar == '\'' || !isEscapedQuote(sv, i))) {
            if (!inQuotes) {
                inQuotes = true;
                quoteChar = c;
            } else if (c == quoteChar) {
                inQuotes = false;
            }
        } else if (c == '#' && !inQuotes) {
            sv = sv.substr(0, i);
            break;
        }
    }
    return std::string(trim(sv));
}

static void updateDelimiterDepth(std::string_view sv, int& bracketDepth, int& braceDepth) {
    bool inQuotes = false;
    char quoteChar = 0;
    for (size_t i = 0; i < sv.size(); ++i) {
        char c = sv[i];
        if ((c == '"' || c == '\'') && (!inQuotes || quoteChar == '\'' || !isEscapedQuote(sv, i))) {
            if (!inQuotes) {
                inQuotes = true;
                quoteChar = c;
            } else if (c == quoteChar) {
                inQuotes = false;
            }
        } else if (!inQuotes) {
            if (c == '[') bracketDepth++;
            else if (c == ']') bracketDepth--;
            else if (c == '{') braceDepth++;
            else if (c == '}') braceDepth--;
        }
    }
}

// Minimal TOML subset: supports flat [section] headers ([[section]] treated identically),
// inline tables without nested tables, and multi-line arrays/tables matched by bracket/brace
// depth outside quotes. Dotted keys and literal triple-quoted strings are not supported.
std::optional<Manifest> Manifest::parseString(std::string_view content, const std::filesystem::path& manifestPath, std::string& errorMsg) {
    Manifest m;
    m.manifestPath = manifestPath;

    std::string section;
    std::istringstream stream{std::string(content)};
    std::string physLine;
    int lineNum = 0;
    int logicalStartLine = 0;
    std::string logicalLine;
    int bracketDepth = 0;
    int braceDepth = 0;

    auto processLogicalLine = [&](std::string_view sv, int errLine) -> bool {
        if (sv.empty()) return true;

        // Check for section header [section] or [[section]]
        if (sv.front() == '[' && sv.back() == ']') {
            if (sv.size() >= 4 && sv.starts_with("[[") && sv.ends_with("]]")) {
                section = std::string(trim(sv.substr(2, sv.size() - 4)));
            } else {
                section = std::string(trim(sv.substr(1, sv.size() - 2)));
            }
            return true;
        }

        auto eqPos = findNextEqualsOutsideQuotes(sv, 0);
        if (eqPos == std::string_view::npos) {
            errorMsg = "line " + std::to_string(errLine) + ": syntax error, expected 'key = value'";
            return false;
        }

        std::string key = stripQuotes(trim(sv.substr(0, eqPos)));
        std::string_view rawVal = trim(sv.substr(eqPos + 1));

        if (section == "package") {
            if (key == "name") {
                m.package.name = stripQuotes(rawVal);
            } else if (key == "version") {
                auto v = SemVer::parse(stripQuotes(rawVal));
                if (!v) {
                    errorMsg = "line " + std::to_string(errLine) + ": invalid semver: " + std::string(rawVal);
                    return false;
                }
                m.package.version = *v;
            } else if (key == "edition") {
                m.package.edition = stripQuotes(rawVal);
            } else if (key == "authors") {
                m.package.authors = parseStringArray(rawVal);
            } else if (key == "description") {
                m.package.description = stripQuotes(rawVal);
            } else if (key == "license") {
                m.package.license = stripQuotes(rawVal);
            } else if (key == "kind") {
                m.package.kind = stripQuotes(rawVal);
            } else if (key == "entry") {
                m.package.entryPoint = stripQuotes(rawVal);
            } else if (key == "links") {
                m.package.links = parseStringArray(rawVal);
            } else if (key == "lib-dirs" || key == "lib_dirs") {
                m.package.libDirs = parseStringArray(rawVal);
            }
        } else if (section == "dependencies" || section == "dev-dependencies") {
            DependencySpec spec;
            spec.name = key;
            if (rawVal.starts_with('{')) {
                auto tbl = parseInlineTableRaw(rawVal);
                if (tbl.count("path")) {
                    spec.sourceKind = DependencySourceKind::Path;
                    spec.path = stripQuotes(tbl["path"]);
                } else if (tbl.count("git")) {
                    spec.sourceKind = DependencySourceKind::Git;
                    spec.gitUrl = stripQuotes(tbl["git"]);
                    if (tbl.count("tag")) spec.gitTag = stripQuotes(tbl["tag"]);
                    if (tbl.count("branch")) spec.gitBranch = stripQuotes(tbl["branch"]);
                }
                if (tbl.count("version")) {
                    std::string vStr = stripQuotes(tbl["version"]);
                    auto req = VersionReq::parse(vStr);
                    if (req) {
                        spec.versionReq = *req;
                    } else {
                        errorMsg = "line " + std::to_string(errLine) + ": invalid version requirement '" + vStr + "'";
                        return false;
                    }
                }
                if (tbl.count("optional")) {
                    spec.optional = (trim(tbl["optional"]) == "true");
                }
                if (tbl.count("features")) {
                    spec.features = parseStringArray(tbl["features"]);
                }
            } else {
                spec.sourceKind = DependencySourceKind::Registry;
                std::string reqStr = stripQuotes(rawVal);
                auto req = VersionReq::parse(reqStr);
                if (req) {
                    spec.versionReq = *req;
                } else {
                    errorMsg = "line " + std::to_string(errLine) + ": invalid version requirement '" + reqStr + "'";
                    return false;
                }
            }
            if (section == "dependencies") {
                m.dependencies[key] = spec;
            } else {
                m.devDependencies[key] = spec;
            }
        } else if (section.starts_with("dependencies.") || section.starts_with("dev-dependencies.")) {
            bool isDev = section.starts_with("dev-dependencies.");
            std::string depName = isDev ? section.substr(17) : section.substr(13);
            auto& depMap = isDev ? m.devDependencies : m.dependencies;
            auto& spec = depMap[depName];
            spec.name = depName;
            if (key == "path") {
                spec.sourceKind = DependencySourceKind::Path;
                spec.path = stripQuotes(rawVal);
            } else if (key == "git") {
                spec.sourceKind = DependencySourceKind::Git;
                spec.gitUrl = stripQuotes(rawVal);
            } else if (key == "tag") {
                spec.gitTag = stripQuotes(rawVal);
            } else if (key == "branch") {
                spec.gitBranch = stripQuotes(rawVal);
            } else if (key == "version") {
                std::string vStr = stripQuotes(rawVal);
                auto req = VersionReq::parse(vStr);
                if (!req) {
                    errorMsg = "line " + std::to_string(errLine) + ": invalid version requirement '" + vStr + "'";
                    return false;
                }
                spec.versionReq = *req;
            } else if (key == "optional") {
                spec.optional = (trim(rawVal) == "true");
            } else if (key == "features") {
                spec.features = parseStringArray(rawVal);
            }
        } else if (section == "profile.dev") {
            if (key == "opt_level") {
                int lvl = 0;
                if (!parseStrictInt(rawVal, lvl)) {
                    errorMsg = "line " + std::to_string(errLine) + ": invalid integer for opt_level: '" + std::string(rawVal) + "'";
                    return false;
                }
                m.profileDev.optLevel = std::clamp(lvl, 0, 3);
            } else if (key == "fast_math") {
                m.profileDev.fastMath = (rawVal == "true");
            } else if (key == "crt") {
                m.profileDev.crt = stripQuotes(rawVal);
            } else if (key == "lto") {
                m.profileDev.lto = (rawVal == "true");
            }
        } else if (section == "profile.release") {
            if (key == "opt_level") {
                int lvl = 0;
                if (!parseStrictInt(rawVal, lvl)) {
                    errorMsg = "line " + std::to_string(errLine) + ": invalid integer for opt_level: '" + std::string(rawVal) + "'";
                    return false;
                }
                m.profileRelease.optLevel = std::clamp(lvl, 0, 3);
            } else if (key == "fast_math") {
                m.profileRelease.fastMath = (rawVal == "true");
            } else if (key == "crt") {
                m.profileRelease.crt = stripQuotes(rawVal);
            } else if (key == "lto") {
                m.profileRelease.lto = (rawVal == "true");
            }
        } else if (section == "workspace") {
            if (key == "members") {
                m.workspace.members = parseStringArray(rawVal);
            }
        } else if (section.starts_with("target.")) {
            std::string tgt = section.substr(7);
            if (key == "links") {
                m.targetConfigs[tgt].links = parseStringArray(rawVal);
            } else if (key == "lib-dirs" || key == "lib_dirs") {
                m.targetConfigs[tgt].libDirs = parseStringArray(rawVal);
            }
        }
        return true;
    };

    while (std::getline(stream, physLine)) {
        lineNum++;
        std::string cleaned = stripCommentOutsideQuotes(physLine);
        if (cleaned.empty()) continue;

        if (logicalLine.empty()) {
            logicalStartLine = lineNum;
            logicalLine = cleaned;
            // Section headers [foo] have balanced '[' and ']' on a single line; handle immediately
            if (cleaned.front() == '[' && cleaned.back() == ']') {
                if (!processLogicalLine(logicalLine, logicalStartLine)) return std::nullopt;
                logicalLine.clear();
                continue;
            }
        } else {
            logicalLine.push_back(' ');
            logicalLine.append(cleaned);
        }

        updateDelimiterDepth(cleaned, bracketDepth, braceDepth);
        if (bracketDepth < 0 || braceDepth < 0) {
            errorMsg = "line " + std::to_string(lineNum) + ": unmatched closing ']' or '}'";
            return std::nullopt;
        }
        if (bracketDepth == 0 && braceDepth == 0) {
            if (!processLogicalLine(logicalLine, logicalStartLine)) return std::nullopt;
            logicalLine.clear();
        }
    }

    if (bracketDepth != 0 || braceDepth != 0 || !logicalLine.empty()) {
        errorMsg = "line " + std::to_string(logicalStartLine > 0 ? logicalStartLine : lineNum) + ": unclosed '[' or '{' in manifest";
        return std::nullopt;
    }

    if (m.package.name.empty() && !m.workspace.isWorkspace()) {
        errorMsg = "manifest missing [package] name";
        return std::nullopt;
    }

    return m;
}

Manifest Manifest::createDefault(const std::string& name, bool isLib) {
    Manifest m;
    m.package.name = name;
    m.package.version = SemVer{0, 1, 0, "", ""};
    m.package.edition = "2026";
    m.package.kind = isLib ? "lib" : "bin";
    m.package.entryPoint = isLib ? "src/lib.tam" : "src/main.tam";
    return m;
}

std::string Manifest::toToml() const {
    std::ostringstream ss;
    if (workspace.isWorkspace()) {
        ss << "[workspace]\nmembers = [";
        for (size_t i = 0; i < workspace.members.size(); ++i) {
            if (i > 0) ss << ", ";
            ss << "\"" << escapeTomlString(workspace.members[i]) << "\"";
        }
        ss << "]\n\n";
    }

    if (!package.name.empty() || !workspace.isWorkspace()) {
        ss << "[package]\n";
        ss << "name = \"" << escapeTomlString(package.name) << "\"\n";
        ss << "version = \"" << escapeTomlString(package.version.toString()) << "\"\n";
        ss << "edition = \"" << escapeTomlString(package.edition) << "\"\n";
        if (!package.authors.empty()) {
            ss << "authors = [";
            for (size_t i = 0; i < package.authors.size(); ++i) {
                if (i > 0) ss << ", ";
                ss << "\"" << escapeTomlString(package.authors[i]) << "\"";
            }
            ss << "]\n";
        }
        if (!package.description.empty()) {
            ss << "description = \"" << escapeTomlString(package.description) << "\"\n";
        }
        if (!package.license.empty()) {
            ss << "license = \"" << escapeTomlString(package.license) << "\"\n";
        }
        ss << "kind = \"" << escapeTomlString(package.kind) << "\"\n";
        if (!package.entryPoint.empty()) {
            ss << "entry = \"" << escapeTomlString(package.entryPoint) << "\"\n";
        }
        if (!package.links.empty()) {
            ss << "links = [";
            for (size_t i = 0; i < package.links.size(); ++i) {
                if (i > 0) ss << ", ";
                ss << "\"" << escapeTomlString(package.links[i]) << "\"";
            }
            ss << "]\n";
        }
        if (!package.libDirs.empty()) {
            ss << "lib-dirs = [";
            for (size_t i = 0; i < package.libDirs.size(); ++i) {
                if (i > 0) ss << ", ";
                ss << "\"" << escapeTomlString(package.libDirs[i]) << "\"";
            }
            ss << "]\n";
        }
        ss << "\n";
    }

    ss << "[dependencies]\n";
    for (const auto& [name, spec] : dependencies) {
        ss << name << " = " << spec.toTomlString() << "\n";
    }
    ss << "\n";

    if (!devDependencies.empty()) {
        ss << "[dev-dependencies]\n";
        for (const auto& [name, spec] : devDependencies) {
            ss << name << " = " << spec.toTomlString() << "\n";
        }
        ss << "\n";
    }

    ss << "[profile.dev]\n";
    ss << "opt_level = " << std::clamp(profileDev.optLevel, 0, 3) << "\n";
    ss << "fast_math = " << (profileDev.fastMath ? "true" : "false") << "\n";
    ss << "crt = \"" << escapeTomlString(profileDev.crt) << "\"\n";
    ss << "lto = " << (profileDev.lto ? "true" : "false") << "\n\n";

    ss << "[profile.release]\n";
    ss << "opt_level = " << std::clamp(profileRelease.optLevel, 0, 3) << "\n";
    ss << "fast_math = " << (profileRelease.fastMath ? "true" : "false") << "\n";
    ss << "crt = \"" << escapeTomlString(profileRelease.crt) << "\"\n";
    ss << "lto = " << (profileRelease.lto ? "true" : "false") << "\n";

    for (const auto& [tgt, cfg] : targetConfigs) {
        if (!cfg.links.empty() || !cfg.libDirs.empty()) {
            ss << "\n[target." << tgt << "]\n";
            if (!cfg.links.empty()) {
                ss << "links = [";
                for (size_t i = 0; i < cfg.links.size(); ++i) {
                    if (i > 0) ss << ", ";
                    ss << "\"" << escapeTomlString(cfg.links[i]) << "\"";
                }
                ss << "]\n";
            }
            if (!cfg.libDirs.empty()) {
                ss << "lib-dirs = [";
                for (size_t i = 0; i < cfg.libDirs.size(); ++i) {
                    if (i > 0) ss << ", ";
                    ss << "\"" << escapeTomlString(cfg.libDirs[i]) << "\"";
                }
                ss << "]\n";
            }
        }
    }

    return ss.str();
}

bool Manifest::saveToFile(const std::filesystem::path& path, std::string& errorMsg) const {
    std::ofstream file(path);
    if (!file.is_open()) {
        errorMsg = "cannot write manifest file: " + path.string();
        return false;
    }
    file << toToml();
    file.flush();
    if (!file) {
        errorMsg = "failed while writing manifest file (disk full or write error): " + path.string();
        return false;
    }
    return true;
}

std::filesystem::path Manifest::getPackageRootDir() const {
    if (!manifestPath.empty()) {
        return manifestPath.parent_path();
    }
    return std::filesystem::current_path();
}

std::filesystem::path Manifest::getEntryPointPath() const {
    auto root = getPackageRootDir();
    if (!package.entryPoint.empty()) {
        return root / package.entryPoint;
    }
    // Prefer .tmn over legacy .tam when [package].entry is omitted.
    if (package.kind == "lib") {
        std::error_code ec;
        if (std::filesystem::exists(root / "src" / "lib.tmn", ec)) return root / "src" / "lib.tmn";
        return root / "src" / "lib.tam";
    }
    std::error_code ec;
    if (std::filesystem::exists(root / "src" / "main.tmn", ec)) return root / "src" / "main.tmn";
    return root / "src" / "main.tam";
}

} // namespace troop
