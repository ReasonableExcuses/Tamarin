// Document analyzer, multi-file import resolver, and diagnostic converter.

#include "lsp/analyzer.h"
#include "tamarin/lexer/lexer.h"
#include "tamarin/parser/parser.h"
#include "tamarin/diagnostics/diagnostic_engine.h"
#include "tamarin/driver/module_graph.h"
#include "tamarin/target/target_triple.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <unordered_set>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <unistd.h>
#else
#include <unistd.h>
#endif

namespace tamarin::lsp {

namespace {

std::filesystem::path getSelfExeDir() {
#ifdef _WIN32
    wchar_t exeBuf[MAX_PATH];
    if (GetModuleFileNameW(nullptr, exeBuf, MAX_PATH) > 0) {
        return std::filesystem::path(exeBuf).parent_path();
    }
#elif defined(__APPLE__)
    char pathBuf[1024];
    uint32_t size = sizeof(pathBuf);
    if (_NSGetExecutablePath(pathBuf, &size) == 0) {
        std::error_code ec;
        return std::filesystem::canonical(pathBuf, ec).parent_path();
    }
#else
    char pathBuf[1024];
    ssize_t len = readlink("/proc/self/exe", pathBuf, sizeof(pathBuf) - 1);
    if (len > 0) {
        pathBuf[len] = '\0';
        std::error_code ec;
        return std::filesystem::canonical(pathBuf, ec).parent_path();
    }
#endif
    return std::filesystem::current_path();
}

void addUniqueRoot(std::vector<std::string>& roots, std::unordered_set<std::string>& seen,
                    const std::filesystem::path& p, bool mustBeDir = true) {
    std::error_code ec;
    if (mustBeDir) {
        if (!std::filesystem::exists(p, ec) || !std::filesystem::is_directory(p, ec)) return;
    }
    auto can = std::filesystem::weakly_canonical(p, ec);
    std::string s = ec ? p.string() : can.string();
    if (!s.empty() && seen.insert(s).second) {
        roots.push_back(std::move(s));
    }
}

std::string_view trimWs(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
    return sv;
}

void collectTroopPathDeps(const std::filesystem::path& manifestPath,
                          std::vector<std::string>& roots,
                          std::unordered_set<std::string>& seenRoots,
                          std::unordered_set<std::string>& visitedManifests) {
    std::error_code ec;
    auto canManifest = std::filesystem::weakly_canonical(manifestPath, ec);
    std::string key = ec ? manifestPath.string() : canManifest.string();
    if (!visitedManifests.insert(key).second) return;

    auto pkgRoot = manifestPath.parent_path();
    addUniqueRoot(roots, seenRoots, pkgRoot / "src", true);
    addUniqueRoot(roots, seenRoots, pkgRoot, true);

    std::ifstream in(manifestPath);
    if (!in.is_open()) return;

    std::string line;
    std::string section;
    while (std::getline(in, line)) {
        // Strip '#' comments outside quotes before scanning TOML sections and `path = "..."` entries.
        bool inQuotes = false;
        char q = 0;
        for (size_t i = 0; i < line.size(); ++i) {
            char c = line[i];
            if ((c == '"' || c == '\'') && (i == 0 || line[i - 1] != '\\')) {
                if (!inQuotes) { inQuotes = true; q = c; }
                else if (c == q) { inQuotes = false; }
            } else if (c == '#' && !inQuotes) {
                line.resize(i);
                break;
            }
        }
        auto sv = trimWs(line);
        if (sv.empty()) continue;
        if (sv.front() == '[' && sv.back() == ']') {
            section = std::string(trimWs(sv.substr(1, sv.size() - 2)));
            continue;
        }
        if (section != "dependencies" && section != "dev-dependencies" &&
            !section.starts_with("dependencies.") && !section.starts_with("dev-dependencies.")) {
            continue;
        }

        // Look for `path = "..."` on this line
        auto pos = sv.find("path");
        while (pos != std::string_view::npos) {
            bool leftOk = (pos == 0 || !std::isalnum(static_cast<unsigned char>(sv[pos - 1])));
            size_t after = pos + 4;
            if (leftOk && after < sv.size() && (sv[after] == ' ' || sv[after] == '\t' || sv[after] == '=')) {
                auto eq = sv.find('=', after);
                if (eq != std::string_view::npos) {
                    auto val = trimWs(sv.substr(eq + 1));
                    if (!val.empty() && (val.front() == '"' || val.front() == '\'')) {
                        char quote = val.front();
                        val.remove_prefix(1);
                        size_t endQ = val.find(quote);
                        if (endQ != std::string_view::npos) {
                            std::string depPathStr(val.substr(0, endQ));
                            std::filesystem::path depRoot = pkgRoot / depPathStr;
                            auto childManifest = depRoot / "troop.toml";
                            if (std::filesystem::exists(childManifest, ec)) {
                                collectTroopPathDeps(childManifest, roots, seenRoots, visitedManifests);
                            } else {
                                addUniqueRoot(roots, seenRoots, depRoot / "src", true);
                                addUniqueRoot(roots, seenRoots, depRoot, true);
                            }
                        }
                    }
                }
                break;
            }
            pos = sv.find("path", pos + 4);
        }
    }
}

std::vector<std::string> discoverSearchRoots(const std::string& mainPath) {
    std::vector<std::string> roots;
    std::unordered_set<std::string> seen;
    std::error_code ec;

    std::filesystem::path inputPath(mainPath);
    std::filesystem::path parentDir;
    if (inputPath.has_parent_path() && std::filesystem::exists(inputPath.parent_path(), ec)) {
        parentDir = inputPath.parent_path();
        addUniqueRoot(roots, seen, parentDir, true);
    } else {
        addUniqueRoot(roots, seen, std::filesystem::current_path(), true);
    }

    // Walk up from the document directory (bounded) to locate troop.toml and its path dependencies.
    if (!parentDir.empty()) {
        std::filesystem::path cur = std::filesystem::weakly_canonical(parentDir, ec);
        if (ec) cur = parentDir;
        std::unordered_set<std::string> visitedManifests;
        for (int depth = 0; depth < 12; ++depth) {
            auto manifest = cur / "troop.toml";
            if (std::filesystem::exists(manifest, ec) && std::filesystem::is_regular_file(manifest, ec)) {
                collectTroopPathDeps(manifest, roots, seen, visitedManifests);
                break;
            }
            if (!cur.has_parent_path() || cur.parent_path() == cur) break;
            cur = cur.parent_path();
        }
    }

    // TAMARIN_PATH
    if (const char* envPath = std::getenv("TAMARIN_PATH")) {
#ifdef _WIN32
        constexpr char kPathSep = ';';
#else
        constexpr char kPathSep = ':';
#endif
        std::string envStr(envPath);
        std::string item;
        for (char c : envStr) {
            if (c == kPathSep) {
                if (!item.empty()) {
                    addUniqueRoot(roots, seen, item, true);
                    item.clear();
                }
            } else {
                item.push_back(c);
            }
        }
        if (!item.empty()) addUniqueRoot(roots, seen, item, true);
    }

    // Standard library search roots
    if (const char* envLib = std::getenv("TAMARIN_STDLIB_DIR")) {
        addUniqueRoot(roots, seen, envLib, true);
    }
    addUniqueRoot(roots, seen, std::filesystem::current_path() / "lib", true);
    if (!parentDir.empty()) {
        std::filesystem::path cur = parentDir;
        for (int i = 0; i < 6; ++i) {
            addUniqueRoot(roots, seen, cur / "lib", true);
            if (!cur.has_parent_path() || cur.parent_path() == cur) break;
            cur = cur.parent_path();
        }
    }
    auto exeDir = getSelfExeDir();
    addUniqueRoot(roots, seen, exeDir / "lib", true);
    addUniqueRoot(roots, seen, exeDir.parent_path() / "lib", true);
    addUniqueRoot(roots, seen, exeDir.parent_path().parent_path() / "lib", true);

    // Source-tree fallback when running from out-of-tree build directories
    std::filesystem::path srcRoot = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
    addUniqueRoot(roots, seen, srcRoot / "lib", true);

    return roots;
}

bool isSameDocumentFile(std::string_view diagFilename, const std::string& mainPath,
                        const std::string& normTargetUri) {
    if (diagFilename.empty()) return true;
    if (diagFilename == mainPath) return true;
    if (normalizeUri(pathToUri(std::string(diagFilename))) == normTargetUri) {
        return true;
    }
    std::error_code ec1, ec2;
    auto cDiag = std::filesystem::weakly_canonical(std::filesystem::path(diagFilename), ec1);
    auto cMain = std::filesystem::weakly_canonical(std::filesystem::path(mainPath), ec2);
    if (!ec1 && !ec2 && !cDiag.empty() && !cMain.empty()) {
        return normalizeUri(pathToUri(cDiag.string())) == normalizeUri(pathToUri(cMain.string()));
    }
    return false;
}

} // namespace

AnalysisResult DocumentAnalyzer::analyze(const VfsDocument& doc, const Vfs* vfs) {
    AnalysisResult result;
    result.documentVersion = doc.version();

    std::string path = uriToPath(doc.uri());
    std::string normTargetUri = normalizeUri(doc.uri());
    std::ostringstream errs;

    // Quick-parse in isolation to discover imports before populating the shared SourceManager.
    ast::Program quickProg;
    {
        SourceManager quickSm;
        auto qId = quickSm.addSource(path, doc.text());
        DiagnosticEngine quickDiag(quickSm, errs);
        lexer::Lexer qLex(quickSm, qId, quickDiag);
        parser::Parser qParser(qLex, quickDiag);
        try {
            quickProg = qParser.parseProgram();
        } catch (...) {
        }
    }

    SourceManager sm;
    DiagnosticEngine diag(sm, errs);
    auto targetTriple = target::TargetTriple::getHost();

    if (quickProg.imports.empty()) {
        // Single-file fast path avoids ModuleGraph and filesystem root discovery.
        auto fileId = sm.addSource(path, doc.text());
        lexer::Lexer lex(sm, fileId, diag);
        parser::Parser parser(lex, diag);
        parser.setTargetTriple(targetTriple);
        try {
            result.program = parser.parseProgram();
        } catch (...) {
        }

        auto sema = std::make_shared<sema::Sema>(diag);
        sema->setTargetTriple(targetTriple);
        sema->setLibraryMode(true);
        try {
            sema->analyze(result.program);
        } catch (...) {
        }
        result.sema = sema;
    } else {
        // Multi-file path: resolve imports into ModuleGraph with VFS overlays taking precedence over disk.
        auto searchRoots = discoverSearchRoots(path);
        driver::ModuleGraph resolver(sm, diag, searchRoots);
        resolver.setTargetTriple(targetTriple);

        std::unordered_map<std::string, std::shared_ptr<driver::Module>> modulesByPath;
        std::unordered_map<std::string, std::shared_ptr<driver::Module>> modulesByName;
        std::vector<std::shared_ptr<driver::Module>> depTopoOrder;
        std::unordered_set<std::string> visiting;

        struct BufferedDiag {
            std::string filename;
            uint32_t line = 0;
            uint32_t column = 0;
            uint32_t offset = 0;
            Severity severity = Severity::Error;
            std::string message;
        };
        std::vector<BufferedDiag> bufferedMainErrors;

        std::function<std::shared_ptr<driver::Module>(const std::string&, const std::string&, SourceLocation)> loadDep;
        loadDep = [&](const std::string& canonicalPath,
                      const std::string& logicalName,
                      SourceLocation importLoc) -> std::shared_ptr<driver::Module> {
            auto existingIt = modulesByPath.find(canonicalPath);
            if (existingIt != modulesByPath.end()) {
                return existingIt->second;
            }
            if (visiting.count(canonicalPath)) {
                bufferedMainErrors.push_back({
                    path, importLoc.line, importLoc.column, importLoc.offset,
                    Severity::Error, "circular module dependency involving '" + logicalName + "'"
                });
                return nullptr;
            }
            visiting.insert(canonicalPath);

            // Prefer open VFS overlays over disk so diagnostics reflect unsaved edits across imports.
            SourceFileId fid{};
            bool loadedFromVfs = false;
            if (vfs) {
                auto openDoc = vfs->getDocument(pathToUri(canonicalPath));
                if (openDoc.has_value()) {
                    fid = sm.addSource(canonicalPath, openDoc->text());
                    loadedFromVfs = true;
                }
            }
            if (!loadedFromVfs) {
                auto fidOrErr = sm.loadFile(canonicalPath);
                if (!fidOrErr) {
                    visiting.erase(canonicalPath);
                    bufferedMainErrors.push_back({
                        path, importLoc.line, importLoc.column, importLoc.offset,
                        Severity::Error, "failed to open module '" + logicalName + "': " + fidOrErr.error()
                    });
                    return nullptr;
                }
                fid = *fidOrErr;
            }

            std::ostringstream depErrs;
            DiagnosticEngine depDiag(sm, depErrs);
            lexer::Lexer lex(sm, fid, depDiag);
            parser::Parser parser(lex, depDiag);
            parser.setTargetTriple(targetTriple);
            ast::Program depProg;
            try {
                depProg = parser.parseProgram();
            } catch (...) {
            }

            if (depDiag.hasErrors()) {
                std::string firstErr = depDiag.getDiagnostics().empty()
                    ? "parse error"
                    : depDiag.getDiagnostics().front().message;
                bufferedMainErrors.push_back({
                    path, importLoc.line, importLoc.column, importLoc.offset,
                    Severity::Error, "error in imported module '" + logicalName + "': " + firstErr
                });
            }

            auto mod = std::make_shared<driver::Module>();
            mod->id.canonicalPath = canonicalPath;
            mod->id.logicalName = logicalName;
            mod->fileId = fid;
            mod->ast = std::make_unique<ast::Program>(std::move(depProg));

            modulesByPath[canonicalPath] = mod;
            modulesByName[logicalName] = mod;

            for (const auto& imp : mod->ast->imports) {
                if (imp.cfg && !imp.cfg->evaluate(targetTriple)) continue;
                if (mod->aliasToLogicalName.count(imp.alias)) continue;

                DiagnosticEngine resDiag(sm, depErrs);
                driver::ModuleGraph localResolver(sm, resDiag, searchRoots);
                auto targetPath = localResolver.resolveModulePath(imp.modulePath, imp.loc);
                if (!targetPath) continue;

                auto targetMod = loadDep(*targetPath, imp.modulePath, imp.loc);
                if (!targetMod) continue;

                mod->imports.push_back(driver::ModuleImport{
                    .target = targetMod->id,
                    .alias = imp.alias,
                    .location = imp.loc
                });
                mod->aliasToLogicalName[imp.alias] = imp.modulePath;
                mod->aliasToModule[imp.alias] = targetMod.get();
            }

            visiting.erase(canonicalPath);
            depTopoOrder.push_back(mod);
            return mod;
        };

        // Resolve imports before adding main to SourceManager so buffer reallocation never invalidates main's locations.
        std::vector<driver::ModuleImport> mainImports;
        std::unordered_map<std::string, std::string> mainAliasToLogical;
        std::unordered_map<std::string, std::shared_ptr<driver::Module>> mainAliasToMod;

        for (const auto& imp : quickProg.imports) {
            if (imp.cfg && !imp.cfg->evaluate(targetTriple)) continue;
            if (mainAliasToLogical.count(imp.alias)) {
                if (mainAliasToLogical[imp.alias] != imp.modulePath) {
                    bufferedMainErrors.push_back({
                        path, imp.loc.line, imp.loc.column, imp.loc.offset,
                        Severity::Error,
                        "conflicting import alias '" + imp.alias + "' for module '" + imp.modulePath + "'"
                    });
                }
                continue;
            }
            std::ostringstream resErrs;
            DiagnosticEngine resDiag(sm, resErrs);
            driver::ModuleGraph localResolver(sm, resDiag, searchRoots);
            auto targetPath = localResolver.resolveModulePath(imp.modulePath, imp.loc);
            if (!targetPath) {
                std::string msg = resDiag.getDiagnostics().empty()
                    ? ("cannot find module '" + imp.modulePath + "'")
                    : resDiag.getDiagnostics().front().message;
                bufferedMainErrors.push_back({
                    path, imp.loc.line, imp.loc.column, imp.loc.offset,
                    Severity::Error, std::move(msg)
                });
                continue;
            }
            auto targetMod = loadDep(*targetPath, imp.modulePath, imp.loc);
            if (!targetMod) continue;

            mainImports.push_back(driver::ModuleImport{
                .target = targetMod->id,
                .alias = imp.alias,
                .location = imp.loc
            });
            mainAliasToLogical[imp.alias] = imp.modulePath;
            mainAliasToMod[imp.alias] = targetMod;
        }

        // Add main last and replay buffered import errors against its FileId.
        auto mainFileId = sm.addSource(path, doc.text());
        for (const auto& bd : bufferedMainErrors) {
            SourceLocation loc{sm.getFile(mainFileId).filename, bd.line, bd.column, bd.offset};
            diag.report(loc, bd.severity, bd.message);
        }

        lexer::Lexer mainLex(sm, mainFileId, diag);
        parser::Parser mainParser(mainLex, diag);
        mainParser.setTargetTriple(targetTriple);
        ast::Program mainProg;
        try {
            mainProg = mainParser.parseProgram();
        } catch (...) {
        }

        auto mainMod = std::make_shared<driver::Module>();
        mainMod->id.canonicalPath = path;
        mainMod->id.logicalName = "main";
        mainMod->fileId = mainFileId;
        mainMod->ast = std::make_unique<ast::Program>(std::move(mainProg));
        mainMod->imports = std::move(mainImports);
        mainMod->aliasToLogicalName = std::move(mainAliasToLogical);
        for (const auto& [al, tm] : mainAliasToMod) {
            mainMod->aliasToModule[al] = tm.get();
        }

        std::vector<std::shared_ptr<driver::Module>> fullTopo = depTopoOrder;
        fullTopo.push_back(mainMod);

        auto sema = std::make_shared<sema::Sema>(diag);
        sema->setTargetTriple(targetTriple);
        sema->setLibraryMode(true);
        try {
            sema->analyzeModules(fullTopo);
        } catch (...) {
        }
        result.sema = sema;
        result.importedModules = std::move(depTopoOrder);
        result.aliasToModule = std::move(mainAliasToMod);
        if (mainMod->ast) {
            result.program = std::move(*mainMod->ast);
        }
    }

    const auto& text = doc.text();
    for (const auto& d : diag.getDiagnostics()) {
        // Drop diagnostics belonging to other files so their byte offsets are never applied to this buffer.
        if (d.location.isValid() && !isSameDocumentFile(d.location.filename, path, normTargetUri)) {
            continue;
        }

        Diagnostic lspDiag;
        lspDiag.message = d.message;
        lspDiag.source = "tamarin";

        // LSP has no Note level; map compiler notes to Information.
        switch (d.severity) {
            case Severity::Error:
                lspDiag.severity = DiagnosticSeverity::Error;
                break;
            case Severity::Warning:
                lspDiag.severity = DiagnosticSeverity::Warning;
                break;
            case Severity::Note:
                lspDiag.severity = DiagnosticSeverity::Information;
                break;
        }

        if (d.location.isValid()) {
            Position startPos = doc.offsetToPosition(d.location.offset);
            size_t endOffset = d.location.offset;

            // Widen point locations to cover the full identifier (or one non-newline char) for visible squiggles.
            if (endOffset < text.size()) {
                if (std::isalnum(static_cast<unsigned char>(text[endOffset])) || text[endOffset] == '_') {
                    while (endOffset < text.size() &&
                           (std::isalnum(static_cast<unsigned char>(text[endOffset])) || text[endOffset] == '_')) {
                        endOffset++;
                    }
                } else if (text[endOffset] != '\n' && text[endOffset] != '\r') {
                    endOffset++;
                }
            }
            if (endOffset <= d.location.offset && endOffset < text.size()) {
                endOffset = d.location.offset + 1;
            }

            Position endPos = doc.offsetToPosition(endOffset);
            lspDiag.range = Range{startPos, endPos};
        } else {
            lspDiag.range = Range{Position{0, 0}, Position{0, 0}};
        }

        result.diagnostics.push_back(std::move(lspDiag));
    }

    return result;
}

// cache_ holds immutable shared_ptr<AnalysisResult> snapshots keyed by normalized URI under mutex_;
// callers may continue reading a returned snapshot safely after the lock is released.
void DocumentAnalyzer::updateCache(const std::string& uri, AnalysisResult result) {
    std::lock_guard<std::mutex> lock(mutex_);
    cache_[normalizeUri(uri)] = std::make_shared<AnalysisResult>(std::move(result));
}

std::shared_ptr<AnalysisResult> DocumentAnalyzer::getCached(const std::string& uri, int expectedVersion) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = cache_.find(normalizeUri(uri));
    if (it != cache_.end() && it->second) {
        if (expectedVersion >= 0 && it->second->documentVersion != expectedVersion) {
            return nullptr;
        }
        return it->second;
    }
    return nullptr;
}

void DocumentAnalyzer::evictCache(const std::string& uri) {
    std::lock_guard<std::mutex> lock(mutex_);
    cache_.erase(normalizeUri(uri));
}

void DocumentAnalyzer::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    cache_.clear();
}

} // namespace tamarin::lsp
