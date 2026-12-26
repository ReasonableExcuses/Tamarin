// sema.cpp - Multi-module semantic analysis driver.

#include "tamarin/sema/sema.h"
#include <iostream>
#include "tamarin/sema/monomorphizer.h"
#include "tamarin/driver/module_graph.h"
#include <algorithm>
#include <set>

namespace tamarin::sema {

using namespace ast;

static bool returnsOnAllPaths(const ast::Stmt& stmt) {
    switch (stmt.kind) {
        case ast::StmtKind::Return:
            return true;
        case ast::StmtKind::Block: {
            auto& b = static_cast<const ast::BlockStmt&>(stmt);
            for (auto& s : b.stmts) {
                if (returnsOnAllPaths(*s)) {
                    return true;
                }
            }
            return false;
        }
        case ast::StmtKind::If: {
            auto& ifStmt = static_cast<const ast::IfStmt&>(stmt);
            if (!ifStmt.elseBlock) {
                return false;
            }
            return returnsOnAllPaths(*ifStmt.thenBlock) && returnsOnAllPaths(*ifStmt.elseBlock);
        }
        case ast::StmtKind::Region: {
            auto& r = static_cast<const ast::RegionStmt&>(stmt);
            return r.body ? returnsOnAllPaths(*r.body) : false;
        }
        case ast::StmtKind::TaskScope: {
            auto& ts = static_cast<const ast::TaskScopeStmt&>(stmt);
            return ts.body ? returnsOnAllPaths(*ts.body) : false;
        }
        case ast::StmtKind::Match: {
            auto& m = static_cast<const ast::MatchStmt&>(stmt);
            if (m.cases.empty()) return false;
            for (const auto& c : m.cases) {
                if (!c.body || !returnsOnAllPaths(*c.body)) return false;
            }
            return true;
        }
        case ast::StmtKind::Switch: {
            auto& sw = static_cast<const ast::SwitchStmt&>(stmt);
            bool hasDefault = false;
            for (const auto& c : sw.cases) {
                if (!c.value) hasDefault = true;
                bool caseReturns = false;
                for (const auto& s : c.body) {
                    if (s && returnsOnAllPaths(*s)) { caseReturns = true; break; }
                }
                if (!caseReturns) return false;
            }
            return hasDefault;
        }
        case ast::StmtKind::Select: {
            auto& sel = static_cast<const ast::SelectStmt&>(stmt);
            if (!sel.hasDefault) return false;
            for (const auto& c : sel.cases) {
                bool caseReturns = false;
                for (const auto& s : c.body) {
                    if (returnsOnAllPaths(*s)) { caseReturns = true; break; }
                }
                if (!caseReturns) return false;
            }
            bool defReturns = false;
            for (const auto& s : sel.defaultBody) {
                if (returnsOnAllPaths(*s)) { defReturns = true; break; }
            }
            return defReturns;
        }
        default:
            return false;
    }
}

static void collectStoredParamBorrows(const ast::Stmt& stmt, const TypeChecker& checker,
                                      std::vector<int>& out) {
    auto recordProv = [&](const ProvenanceSet& prov) {
        for (const auto& o : prov.origins) {
            if (o.kind == ProvenanceKind::ParameterBorrow) {
                int idx = static_cast<int>(o.identity);
                if (std::find(out.begin(), out.end(), idx) == out.end()) {
                    out.push_back(idx);
                }
            }
        }
    };
    auto visitExpr = [&](const ast::Expr* e) {
        if (!e) return;
        if (e->kind == ExprKind::Assign) {
            auto& ae = static_cast<const AssignExpr&>(*e);
            if (ae.target && ae.target->kind == ExprKind::Field) {
                auto& fe = static_cast<const FieldExpr&>(*ae.target);
                if (fe.object &&
                    (fe.object->kind == ExprKind::This ||
                     (fe.object->kind == ExprKind::Identifier &&
                      static_cast<const IdentifierExpr&>(*fe.object).name == "this")) &&
                    ae.value) {
                    recordProv(checker.getExprProvenance(ae.value.get()));
                }
            }
        }
    };
    switch (stmt.kind) {
        case StmtKind::Block:
            for (const auto& s : static_cast<const BlockStmt&>(stmt).stmts) {
                collectStoredParamBorrows(*s, checker, out);
            }
            break;
        case StmtKind::Expr:
            visitExpr(static_cast<const ExprStmt&>(stmt).expr.get());
            break;
        case StmtKind::If: {
            const auto& ifs = static_cast<const IfStmt&>(stmt);
            if (ifs.thenBlock) collectStoredParamBorrows(*ifs.thenBlock, checker, out);
            if (ifs.elseBlock) collectStoredParamBorrows(*ifs.elseBlock, checker, out);
            break;
        }
        case StmtKind::While: {
            const auto& ws = static_cast<const WhileStmt&>(stmt);
            if (ws.body) collectStoredParamBorrows(*ws.body, checker, out);
            break;
        }
        case StmtKind::For: {
            const auto& fs = static_cast<const ForStmt&>(stmt);
            if (fs.body) collectStoredParamBorrows(*fs.body, checker, out);
            break;
        }
        default:
            break;
    }
}

static void collectReturnProvenances(const ast::Stmt& stmt, const TypeChecker& checker, ProvenanceSet& outProv) {
    if (stmt.kind == StmtKind::Return) {
        auto& r = static_cast<const ReturnStmt&>(stmt);
        if (r.value) {
            outProv.merge(checker.getExprProvenance(r.value.get()));
            if (r.value->kind == ExprKind::Identifier) {
                auto& id = static_cast<const IdentifierExpr&>(*r.value);
                outProv.merge(checker.getVarProvenance(id.name));
            }
            auto lval = checker.resolveLValuePath(r.value.get());
            if (lval.isValid && lval.bindingId > 0) {
                outProv.merge(checker.getVarProvenance(lval.bindingId));
            }
        }
    } else if (stmt.kind == StmtKind::Block) {
        auto& b = static_cast<const BlockStmt&>(stmt);
        for (const auto& s : b.stmts) collectReturnProvenances(*s, checker, outProv);
    } else if (stmt.kind == StmtKind::If) {
        auto& i = static_cast<const IfStmt&>(stmt);
        if (i.thenBlock) collectReturnProvenances(*i.thenBlock, checker, outProv);
        if (i.elseBlock) collectReturnProvenances(*i.elseBlock, checker, outProv);
    } else if (stmt.kind == StmtKind::While) {
        auto& w = static_cast<const WhileStmt&>(stmt);
        if (w.body) collectReturnProvenances(*w.body, checker, outProv);
    } else if (stmt.kind == StmtKind::For) {
        auto& f = static_cast<const ForStmt&>(stmt);
        if (f.body) collectReturnProvenances(*f.body, checker, outProv);
    } else if (stmt.kind == StmtKind::Region) {
        auto& reg = static_cast<const RegionStmt&>(stmt);
        if (reg.body) collectReturnProvenances(*reg.body, checker, outProv);
    } else if (stmt.kind == StmtKind::TaskScope) {
        auto& ts = static_cast<const TaskScopeStmt&>(stmt);
        if (ts.body) collectReturnProvenances(*ts.body, checker, outProv);
    } else if (stmt.kind == StmtKind::Match) {
        auto& m = static_cast<const MatchStmt&>(stmt);
        for (const auto& c : m.cases) {
            if (c.body) collectReturnProvenances(*c.body, checker, outProv);
        }
    } else if (stmt.kind == StmtKind::Switch) {
        auto& sw = static_cast<const SwitchStmt&>(stmt);
        for (const auto& c : sw.cases) {
            for (const auto& s : c.body) {
                if (s) collectReturnProvenances(*s, checker, outProv);
            }
        }
    } else if (stmt.kind == StmtKind::ParallelFor) {
        auto& pf = static_cast<const ParallelForStmt&>(stmt);
        if (pf.body) collectReturnProvenances(*pf.body, checker, outProv);
    } else if (stmt.kind == StmtKind::Select) {
        auto& sel = static_cast<const SelectStmt&>(stmt);
        for (const auto& c : sel.cases) {
            for (const auto& s : c.body) collectReturnProvenances(*s, checker, outProv);
        }
        for (const auto& s : sel.defaultBody) collectReturnProvenances(*s, checker, outProv);
    }
}

Sema::Sema(DiagnosticEngine& diag)
    : diag_(diag), checker_(tc_, syms_, diag) {}

void Sema::pruneInactiveDeclarations(ast::Program& prog, const target::TargetTriple& triple) {
    prog.imports.erase(
        std::remove_if(prog.imports.begin(), prog.imports.end(),
                       [&](const ast::ImportDecl& imp) {
                           return imp.cfg && !imp.cfg->evaluate(triple);
                       }),
        prog.imports.end());

    prog.decls.erase(
        std::remove_if(prog.decls.begin(), prog.decls.end(),
                       [&](const ast::DeclPtr& d) {
                           return d && d->cfg && !d->cfg->evaluate(triple);
                       }),
        prog.decls.end());
}

bool Sema::analyze(ast::Program& prog) {
    pruneInactiveDeclarations(prog, targetTriple_);
    auto mod = std::make_shared<driver::Module>();
    mod->id.logicalName = "main";
    mod->id.canonicalPath = "main.tmn";
    mod->ast = std::unique_ptr<ast::Program>(&prog);
    std::vector<std::shared_ptr<driver::Module>> mods = { mod };
    bool res = analyzeModules(mods);
    mod->ast.release(); // release non-owning pointer
    return res;
}

bool Sema::analyzeModules(const std::vector<std::shared_ptr<driver::Module>>& modules) {
    if (modules.empty()) return true;

    for (const auto& mod : modules) {
        if (mod && mod->ast) {
            pruneInactiveDeclarations(*mod->ast, targetTriple_);
        }
    }

    auto entryMod = modules.back();

    // Initialize ModuleScope records with mangled prefixes for non-main modules.
    for (const auto& mod : modules) {
        auto scope = std::make_unique<ModuleScope>();
        scope->logicalName = mod->id.logicalName;
        scope->isMainModule = (mod->id.logicalName == "main");
        if (scope->isMainModule) {
            scope->mangledPrefix = "";
        } else {
            std::string pfx = mod->id.logicalName;
            std::replace(pfx.begin(), pfx.end(), '.', '_');
            scope->mangledPrefix = pfx + "_";
        }
        checker_.registerModuleScope(mod->id.logicalName, scope.get());
        moduleScopes_[mod->id.logicalName] = std::move(scope);
    }

    // Wire imported module aliases to their resolved target ModuleScopes.
    for (const auto& mod : modules) {
        auto* modScope = moduleScopes_[mod->id.logicalName].get();
        for (const auto& [alias, targetLogical] : mod->aliasToLogicalName) {
            auto it = moduleScopes_.find(targetLogical);
            if (it != moduleScopes_.end()) {
                modScope->aliasToModule[alias] = it->second.get();
                modScope->aliasToLogicalName[alias] = targetLogical;
            }
        }
    }

    std::unordered_map<std::string, ModuleScope*> traitModules;
    std::unordered_map<std::string, std::pair<StructDecl*, ModuleScope*>> concreteStructs;
    std::unordered_map<std::string, std::pair<EnumDecl*, ModuleScope*>> concreteEnums;
    std::vector<std::string> recordAndEnumOrder;
    std::unordered_set<const Decl*> skippedDecls;

    // Multi-pass ordering across modules:
    //   Pass 1   : register traits and forward-declare types so cross-module references resolve.
    //   Pass 1.5 : attach trait impl methods/defaults using canonical mangled target names.
    //   Pass 1.8 : pre-evaluate scalar consts so struct/global fixed-array sizes can reference them.
    //   Pass 2   : link base classes and reject inheritance cycles before layout.
    //   Pass 3   : topo-sort by-value record/enum deps, reject cycles, and finalize layouts.
    //   Pass 4   : register function signatures, consts, and globals with final types.
    //   Pass 5   : type-check global initializers and function/method bodies per module.
    //   Pass 6   : validate entry point (`main`) in the root module.
    //
    // Pass 1: Register traits & forward-declare all struct/class/interface/enum types across modules
    for (const auto& mod : modules) {
        if (!mod || !mod->ast) continue;
        auto* modScope = moduleScopes_[mod->id.logicalName].get();
        checker_.setCurrentModuleScope(modScope);
        for (auto& decl : mod->ast->decls) {
            if (decl->kind == DeclKind::Trait) {
                auto& td = static_cast<TraitDecl&>(*decl);
                if (checker_.findTrait(td.name)) {
                    diag_.report(td.loc, Severity::Error, "redefinition of trait '" + td.name + "'");
                    skippedDecls.insert(decl.get());
                    continue;
                }
                checker_.registerTrait(td.name, &td);
                traitModules[td.name] = modScope;
            } else if (decl->kind == DeclKind::Struct) {
                auto& sd = static_cast<StructDecl&>(*decl);
                std::string origName = sd.name;
                if (modScope->types.count(origName) ||
                    modScope->genericStructs.count(origName) ||
                    modScope->genericEnums.count(origName)) {
                    diag_.report(sd.loc, Severity::Error, "redefinition of type '" + origName + "'");
                    skippedDecls.insert(decl.get());
                    continue;
                }
                if (!sd.typeParams.empty()) {
                    checker_.registerGenericStruct(origName, &sd);
                    modScope->genericStructs[origName] = &sd;
                    if (sd.isPublic) {
                        modScope->exportedGenericStructs[origName] = &sd;
                    }
                    continue;
                }
                std::string canonicalName = modScope->isMainModule ? origName : (modScope->mangledPrefix + origName);
                sd.name = canonicalName;

                auto recTy = tc_.getClass(canonicalName, {}, static_cast<int>(sd.layout),
                                          sd.baseClasses.empty() ? "" : sd.baseClasses[0].name,
                                          sd.isClass, sd.isInterface);
                modScope->types[origName] = recTy;
                if (sd.isPublic) {
                    modScope->exportedTypes[origName] = recTy;
                }
                concreteStructs[canonicalName] = { &sd, modScope };
                recordAndEnumOrder.push_back(canonicalName);
            } else if (decl->kind == DeclKind::Enum) {
                auto& ed = static_cast<EnumDecl&>(*decl);
                std::string origName = ed.name;
                if (modScope->types.count(origName) ||
                    modScope->genericStructs.count(origName) ||
                    modScope->genericEnums.count(origName)) {
                    diag_.report(ed.loc, Severity::Error, "redefinition of type '" + origName + "'");
                    skippedDecls.insert(decl.get());
                    continue;
                }
                if (!ed.typeParams.empty()) {
                    checker_.registerGenericEnum(origName, &ed);
                    modScope->genericEnums[origName] = &ed;
                    if (ed.isPublic) {
                        modScope->exportedGenericEnums[origName] = &ed;
                    }
                    continue;
                }
                std::string canonicalName = modScope->isMainModule ? origName : (modScope->mangledPrefix + origName);
                ed.name = canonicalName;

                // Forward-declare empty variants first; full payload layout computed in topological Pass 3
                auto enumTy = tc_.getEnum(canonicalName, {});
                modScope->types[origName] = enumTy;
                if (ed.isPublic) {
                    modScope->exportedTypes[origName] = enumTy;
                }
                concreteEnums[canonicalName] = { &ed, modScope };
                recordAndEnumOrder.push_back(canonicalName);
            }
        }
    }

    // Pass 1.5: Process trait impl blocks using canonical mangled target names & validate signatures
    for (const auto& mod : modules) {
        if (!mod || !mod->ast) continue;
        auto* modScope = moduleScopes_[mod->id.logicalName].get();
        for (auto& decl : mod->ast->decls) {
            if (decl->kind != DeclKind::Impl || skippedDecls.count(decl.get())) continue;
            auto& id = static_cast<ImplDecl&>(*decl);
            auto tr = checker_.findTrait(id.traitName);
            if (!tr) {
                diag_.report(id.loc, Severity::Error, "unknown trait '" + id.traitName + "' in impl block");
                continue;
            }
            if (!id.typeParams.empty()) {
                diag_.report(id.loc, Severity::Error, "generic impl blocks are not yet supported");
                continue;
            }
            checker_.setCurrentModuleScope(modScope);
            const Type* targetTy = id.targetType ? checker_.resolveType(*id.targetType) : nullptr;
            if (!targetTy || !targetTy->isRecord()) {
                diag_.report(id.loc, Severity::Error, "impl target must be a named record type");
                continue;
            }
            std::string canonicalTarget = targetTy->structName;
            checker_.registerTraitImpl(canonicalTarget, id.traitName);

            auto structIt = concreteStructs.find(canonicalTarget);
            StructDecl* targetSd = (structIt != concreteStructs.end()) ? structIt->second.first : nullptr;
            ModuleScope* traitScope = traitModules.count(id.traitName) ? traitModules[id.traitName] : modScope;

            // Validate implemented methods' signatures against TraitMethod definitions
            for (const auto& im : id.methods) {
                const TraitMethod* matchingTm = nullptr;
                for (const auto& tm : tr->methods) {
                    if (tm.name == im.name) { matchingTm = &tm; break; }
                }
                if (!matchingTm) continue;
                if (im.params.size() != matchingTm->params.size()) {
                    diag_.report(im.loc, Severity::Error,
                        "method '" + im.name + "' in impl of trait '" + id.traitName + "' for '" +
                        canonicalTarget + "' has " + std::to_string(im.params.size()) +
                        " parameters, expected " + std::to_string(matchingTm->params.size()));
                    continue;
                }
                checker_.setCurrentModuleScope(modScope);
                const Type* imRet = im.returnType ? checker_.resolveType(*im.returnType) : tc_.getVoid();
                checker_.setCurrentModuleScope(traitScope);
                const Type* tmRet = matchingTm->returnType ? checker_.resolveType(*matchingTm->returnType) : tc_.getVoid();
                if (imRet && tmRet && *imRet != *tmRet) {
                    diag_.report(im.loc, Severity::Error,
                        "method '" + im.name + "' return type '" + imRet->toString() +
                        "' does not match trait method return type '" + tmRet->toString() + "'");
                }
                for (size_t pi = 0; pi < im.params.size(); ++pi) {
                    checker_.setCurrentModuleScope(modScope);
                    const Type* imParam = im.params[pi].type ? checker_.resolveType(*im.params[pi].type) : tc_.getVoid();
                    if (im.params[pi].isArray) imParam = tc_.getArrayView(imParam, im.params[pi].isConst);
                    checker_.setCurrentModuleScope(traitScope);
                    const Type* tmParam = matchingTm->params[pi].type ? checker_.resolveType(*matchingTm->params[pi].type) : tc_.getVoid();
                    if (matchingTm->params[pi].isArray) tmParam = tc_.getArrayView(tmParam, matchingTm->params[pi].isConst);
                    if (imParam && tmParam && *imParam != *tmParam) {
                        diag_.report(im.params[pi].loc, Severity::Error,
                            "parameter " + std::to_string(pi + 1) + " of method '" + im.name +
                            "' has type '" + imParam->toString() + "', expected '" + tmParam->toString() + "'");
                    }
                }
            }

            auto cloneTraitParams = [](const std::vector<ParamDecl>& src) {
                std::vector<ParamDecl> cloned;
                for (const auto& p : src) {
                    auto pTy = Monomorphizer::substituteType(p.type.get(), {});
                    auto pSz = Monomorphizer::substituteExpr(p.arraySize.get(), {});
                    auto pDef = p.defaultValue ? Monomorphizer::substituteExpr(p.defaultValue.get(), {}) : nullptr;
                    cloned.push_back(ParamDecl{
                        std::move(pTy), p.name, p.isConst, p.isArray, std::move(pSz), p.loc, std::move(pDef)
                    });
                }
                return cloned;
            };

            // Verify required methods & attach default trait bodies where omitted
            for (const auto& tm : tr->methods) {
                bool foundInImpl = false;
                for (const auto& im : id.methods) {
                    if (im.name == tm.name) { foundInImpl = true; break; }
                }
                if (!foundInImpl) {
                    if (tm.defaultBody) {
                        if (targetSd) {
                            bool alreadyHas = false;
                            for (const auto& sm : targetSd->methods) {
                                if (sm.name == tm.name) { alreadyHas = true; break; }
                            }
                            if (!alreadyHas) {
                                auto clonedRet = Monomorphizer::substituteType(tm.returnType.get(), {});
                                auto clonedParams = cloneTraitParams(tm.params);
                                auto clonedBody = std::unique_ptr<BlockStmt>(
                                    static_cast<BlockStmt*>(Monomorphizer::substituteStmt(tm.defaultBody.get(), {}).release()));
                                MethodDecl md{
                                    std::move(clonedRet), tm.name, std::move(clonedParams), std::move(clonedBody),
                                    false, false, false, false, false, AccessSpecifier::Public, tm.loc
                                };
                                targetSd->methods.push_back(std::move(md));
                            }
                        }
                    } else {
                        diag_.report(id.loc, Severity::Error,
                            "type '" + canonicalTarget + "' does not implement required method '" +
                            tm.name + "' of trait '" + id.traitName + "'");
                    }
                }
            }

            // Attach methods from impl to target struct declaration
            if (targetSd) {
                for (const auto& im : id.methods) {
                    bool alreadyHas = false;
                    for (const auto& sm : targetSd->methods) {
                        if (sm.name == im.name) { alreadyHas = true; break; }
                    }
                    if (!alreadyHas) {
                        auto clonedRet = Monomorphizer::substituteType(im.returnType.get(), {});
                        auto clonedParams = cloneTraitParams(im.params);
                        std::unique_ptr<BlockStmt> clonedBody;
                        if (im.body) {
                            clonedBody = std::unique_ptr<BlockStmt>(
                                static_cast<BlockStmt*>(Monomorphizer::substituteStmt(im.body.get(), {}).release()));
                        }
                        MethodDecl md{
                            std::move(clonedRet), im.name, std::move(clonedParams), std::move(clonedBody),
                            im.isConst, im.isVirtual, im.isOverride, im.isPureVirtual, im.isOperator, im.access, im.loc
                        };
                        md.isAsync = im.isAsync;
                        md.isUnsafe = im.isUnsafe;
                        targetSd->methods.push_back(std::move(md));
                    }
                }
            }
        }
    }

    // Pass 1.8: Pre-populate scalar ConstDecl symbols in ModuleScopes so fixed-size arrays
    // inside StructDecl/GlobalVarDecl can reference constants declared in the same or imported module.
    for (int iter = 0; iter < 2; ++iter) {
        for (const auto& mod : modules) {
            if (!mod || !mod->ast) continue;
            auto* modScope = moduleScopes_[mod->id.logicalName].get();
            checker_.setCurrentModuleScope(modScope);
            for (auto& decl : mod->ast->decls) {
                if (decl->kind != DeclKind::Const || skippedDecls.count(decl.get())) continue;
                auto& cd = static_cast<ConstDecl&>(*decl);
                if (!cd.value) continue;
                auto eval = checker_.evalIntConstExpr(*cd.value);
                if (eval.isConst && !eval.divByZero && !eval.overflow) {
                    modScope->symbols[cd.name].name = cd.name;
                    modScope->symbols[cd.name].isConst = true;
                    modScope->symbols[cd.name].constIntValue = eval.value;
                    if (cd.isPublic) {
                        modScope->exportedSymbols[cd.name] = modScope->symbols[cd.name];
                    }
                }
            }
        }
    }

    // Pass 2: Base class hierarchy & inheritance cycle detection
    for (const auto& mod : modules) {
        if (!mod || !mod->ast) continue;
        auto* modScope = moduleScopes_[mod->id.logicalName].get();
        checker_.setCurrentModuleScope(modScope);
        for (auto& decl : mod->ast->decls) {
            if (decl->kind == DeclKind::Struct && !skippedDecls.count(decl.get())) {
                auto& sd = static_cast<StructDecl&>(*decl);
                if (!sd.typeParams.empty()) continue;
                if (!sd.baseClasses.empty()) {
                    const auto& baseName = sd.baseClasses[0].name;
                    auto baseTy = checker_.resolveNamedType(baseName, sd.baseClasses[0].loc);
                    if (!baseTy || !baseTy->isRecord()) {
                        diag_.report(sd.baseClasses[0].loc, Severity::Error,
                                     "base class '" + baseName + "' not found");
                    } else {
                        bool hasCycle = false;
                        const Type* cur = baseTy;
                        while (cur) {
                            if (cur->structName == sd.name) {
                                diag_.report(sd.baseClasses[0].loc, Severity::Error,
                                             "inheritance cycle detected involving '" + sd.name + "'");
                                hasCycle = true;
                                break;
                            }
                            cur = cur->baseClass;
                        }
                        if (!hasCycle) {
                            auto thisTy = const_cast<Type*>(tc_.findRecord(sd.name));
                            if (thisTy) thisTy->baseClass = baseTy;
                        }
                    }
                }
            }
        }
    }

    // Pass 3: Mutual struct/enum by-value cycle detection & topological ordering
    std::unordered_map<std::string, int> visitState; // 0=White, 1=Gray, 2=Black
    std::unordered_set<std::string> cyclicNodes;
    std::vector<std::string> topoOrder;

    auto collectNodeDeps = [&](const std::string& nodeName) -> std::vector<std::string> {
        std::vector<std::string> deps;
        auto sit = concreteStructs.find(nodeName);
        if (sit != concreteStructs.end()) {
            StructDecl* sd = sit->second.first;
            ModuleScope* ms = sit->second.second;
            auto thisTy = tc_.findRecord(nodeName);
            if (thisTy && thisTy->baseClass) {
                deps.push_back(thisTy->baseClass->structName);
            }
            for (const auto& f : sd->fields) {
                checker_.collectByValueRecordDeps(f.type.get(), ms, deps);
            }
            return deps;
        }
        auto eit = concreteEnums.find(nodeName);
        if (eit != concreteEnums.end()) {
            EnumDecl* ed = eit->second.first;
            ModuleScope* ms = eit->second.second;
            for (const auto& v : ed->variants) {
                for (const auto& pTyNode : v.payloadTypes) {
                    checker_.collectByValueRecordDeps(pTyNode.get(), ms, deps);
                }
            }
        }
        return deps;
    };

    auto reportCycleLoc = [&](const std::string& nodeName) -> SourceLocation {
        auto sit = concreteStructs.find(nodeName);
        if (sit != concreteStructs.end()) return sit->second.first->loc;
        auto eit = concreteEnums.find(nodeName);
        if (eit != concreteEnums.end()) return eit->second.first->loc;
        return SourceLocation{};
    };

    auto dfsTopo = [&](auto& self, const std::string& name) -> void {
        int& state = visitState[name];
        if (state == 2) return;
        if (state == 1) {
            if (!cyclicNodes.count(name)) {
                cyclicNodes.insert(name);
                diag_.report(reportCycleLoc(name), Severity::Error,
                             "recursive struct definition: by-value containment cycle involving '" + name + "'");
            }
            return;
        }
        state = 1; // Gray
        for (const auto& dep : collectNodeDeps(name)) {
            if (concreteStructs.count(dep) || concreteEnums.count(dep)) {
                self(self, dep);
            }
        }
        state = 2; // Black
        topoOrder.push_back(name);
    };

    for (const auto& name : recordAndEnumOrder) {
        if (visitState[name] == 0) {
            dfsTopo(dfsTopo, name);
        }
    }

    // Finalize structs and enums in topological dependency order (base/field types before containers)
    for (const auto& name : topoOrder) {
        auto sit = concreteStructs.find(name);
        if (sit != concreteStructs.end()) {
            StructDecl* sd = sit->second.first;
            ModuleScope* ms = sit->second.second;
            checker_.setCurrentModuleScope(ms);
            checker_.finalizeRecordType(*sd);
            continue;
        }
        auto eit = concreteEnums.find(name);
        if (eit != concreteEnums.end()) {
            EnumDecl* ed = eit->second.first;
            ModuleScope* ms = eit->second.second;
            checker_.setCurrentModuleScope(ms);
            std::vector<EnumVariantType> variants;
            std::unordered_set<std::string> seenVariants;
            for (int32_t i = 0; i < static_cast<int32_t>(ed->variants.size()); ++i) {
                const auto& v = ed->variants[i];
                if (!seenVariants.insert(v.name).second) {
                    diag_.report(v.loc, Severity::Error,
                                 "duplicate variant '" + v.name + "' in enum '" + ed->name + "'");
                }
                std::vector<const Type*> payloadTys;
                for (const auto& pTyNode : v.payloadTypes) {
                    auto pTy = checker_.resolveType(*pTyNode);
                    if (pTy && pTy->isVoid()) {
                        diag_.report(pTyNode->loc, Severity::Error,
                                     "enum variant '" + v.name + "' payload cannot be of type 'void'");
                    }
                    payloadTys.push_back(pTy);
                }
                variants.push_back(EnumVariantType{v.name, i, std::move(payloadTys)});
            }
            tc_.getEnum(ed->name, std::move(variants));
        }
    }

    // Clear Pass 1.8 temporary const entries so Pass 4 validates duplicates cleanly while
    // retaining pre-evaluated const values inside ConstDecl processing.
    for (const auto& mod : modules) {
        if (!mod || !mod->ast) continue;
        auto* modScope = moduleScopes_[mod->id.logicalName].get();
        for (auto& decl : mod->ast->decls) {
            if (decl->kind == DeclKind::Const && !skippedDecls.count(decl.get())) {
                auto& cd = static_cast<ConstDecl&>(*decl);
                modScope->symbols.erase(cd.name);
                modScope->exportedSymbols.erase(cd.name);
            }
        }
    }

    // Pass 4: Functions, constants, and global variables
    struct PendingGlobalConst { ConstDecl* decl; ModuleScope* scope; };
    struct PendingGlobalVar { GlobalVarDecl* decl; ModuleScope* scope; };
    std::vector<PendingGlobalConst> pendingConsts;
    std::vector<PendingGlobalVar> pendingGlobals;

    for (const auto& mod : modules) {
        if (!mod || !mod->ast) continue;
        auto* modScope = moduleScopes_[mod->id.logicalName].get();
        checker_.setCurrentModuleScope(modScope);
        for (auto& decl : mod->ast->decls) {
            if (skippedDecls.count(decl.get())) continue;
            if (decl->kind == DeclKind::Function) {
                auto& fn = static_cast<FunctionDecl&>(*decl);
                checker_.checkFunctionCAbi(fn);
                std::string origName = fn.name;
                if (!fn.typeParams.empty()) {
                    if (modScope->genericFunctions.count(origName) || modScope->symbols.count(origName)) {
                        diag_.report(fn.loc, Severity::Error, "redefinition of function '" + origName + "'");
                        skippedDecls.insert(decl.get());
                        continue;
                    }
                    checker_.registerGenericFunction(origName, &fn);
                    modScope->genericFunctions[origName] = &fn;
                    if (fn.isPublic) {
                        modScope->exportedGenericFunctions[origName] = &fn;
                    }
                    continue;
                }
                if (modScope->symbols.count(origName) || modScope->genericFunctions.count(origName)) {
                    const auto& existingSym = modScope->symbols[origName];
                    // Allow harmless duplicate extern forward prototype only if existing is extern too
                    bool allowDuplicateExtern = (!fn.body && existingSym.isFunction);
                    if (!allowDuplicateExtern) {
                        diag_.report(fn.loc, Severity::Error, "redefinition of function '" + origName + "'");
                        skippedDecls.insert(decl.get());
                        continue;
                    }
                }
                auto retTy = checker_.resolveType(*fn.returnType);
                if (retTy && retTy->hasResourceOwningClass()) {
                    diag_.report(fn.loc, Severity::Error,
                                 "cannot return resource-owning class '" +
                                 retTy->structName +
                                 "' by value; return/move semantics are not supported in this release");
                }

                std::vector<const Type*> paramTypes;
                std::vector<const ast::Expr*> defaultArgs;
                bool seenDefault = false;
                for (auto& p : fn.params) {
                    auto elemTy = checker_.resolveType(*p.type);
                    if (elemTy && elemTy->isVoid()) {
                        diag_.report(p.loc, Severity::Error,
                                     "parameter '" + p.name + "' cannot be of type 'void'");
                    }
                    if (elemTy && elemTy->hasResourceOwningClass()) {
                        diag_.report(p.loc, Severity::Error,
                                     "cannot pass resource-owning class '" +
                                     elemTy->structName + "' by value; pass by reference instead");
                    }
                    if (p.defaultValue) {
                        seenDefault = true;
                        defaultArgs.push_back(p.defaultValue.get());
                    } else {
                        if (seenDefault) {
                            diag_.report(p.loc, Severity::Error,
                                "parameter without default argument cannot follow parameter with default argument");
                        }
                        defaultArgs.push_back(nullptr);
                    }
                    if (p.isArray) {
                        paramTypes.push_back(tc_.getArrayView(elemTy, p.isConst));
                    } else {
                        paramTypes.push_back(elemTy);
                    }
                }

                auto fnTy = tc_.getFunction(retTy, std::move(paramTypes), std::move(defaultArgs), fn.isVariadic);
                origName = fn.name;
                std::string mangledName = (modScope->isMainModule || fn.name == "main" || fn.isExtern)
                    ? origName
                    : (modScope->mangledPrefix + origName);
                fn.name = mangledName;

                Symbol sym{
                    .name = origName,
                    .mangledName = mangledName,
                    .type = fnTy,
                    .isConst = true,
                    .isFunction = true,
                    .isParameter = false,
                    .isPublic = fn.isPublic,
                    .isAsync = fn.isAsync,
                    .isUnsafe = fn.isUnsafe,
                    .loc = fn.loc,
                };
                modScope->symbols[origName] = sym;
                if (fn.isPublic || fn.isExtern) {
                    modScope->exportedSymbols[origName] = sym;
                }
                FunctionBorrowSummary summary;
                summary.functionName = mangledName;
                summary.hasBody = (fn.body != nullptr);
                summary.isExternal = (fn.body == nullptr);
                summary.isBuiltin = false;
                summary.parameterEffects.resize(fn.params.size(), summary.isExternal ? BorrowEffect::Unknown : BorrowEffect::NoEscape);
                summary.receiverEffect = summary.isExternal ? BorrowEffect::Unknown : BorrowEffect::NoEscape;
                checker_.registerFunctionSummary(mangledName, summary);
                checker_.registerGlobalFunction(mangledName, fnTy);
                if (mangledName != origName) {
                    // Do not overwrite unmangled main-module or extern "C" symbols
                    // (e.g., std.file::remove vs extern "C" remove in std.fs).
                    if (!checker_.getFunctionSummary(origName)) {
                        checker_.registerFunctionSummary(origName, summary);
                    }
                    if (!checker_.findGlobalFunction(origName)) {
                        checker_.registerGlobalFunction(origName, fnTy);
                    }
                }
            } else if (decl->kind == DeclKind::Const) {
                auto& cd = static_cast<ConstDecl&>(*decl);
                std::string origName = cd.name;
                if (modScope->symbols.count(origName) || modScope->genericFunctions.count(origName)) {
                    diag_.report(cd.loc, Severity::Error, "redefinition of constant '" + origName + "'");
                    skippedDecls.insert(decl.get());
                    continue;
                }
                auto ty = checker_.resolveType(*cd.type);
                if (ty && ty->isVoid()) {
                    diag_.report(cd.loc, Severity::Error, "constant '" + origName + "' cannot be of type 'void'");
                }
                std::string mangledName = modScope->isMainModule
                    ? origName
                    : (modScope->mangledPrefix + origName);
                cd.name = mangledName;
                std::optional<int64_t> evalVal;
                if (cd.value) {
                    auto eval = checker_.evalIntConstExpr(*cd.value);
                    if (eval.divByZero) {
                        diag_.report(cd.loc, Severity::Error,
                                     "division by zero in constant expression for '" + origName + "'");
                    } else if (eval.overflow) {
                        diag_.report(cd.loc, Severity::Error,
                                     "integer overflow in constant expression for '" + origName + "'");
                    } else if (eval.isConst) {
                        evalVal = eval.value;
                        if (modScope->isMainModule) {
                            checker_.setConstValue(origName, eval.value);
                        }
                        checker_.setConstValue(mangledName, eval.value);
                    }
                }
                ProvenanceSet cProv(ProvenanceKind::StaticStorage, 0, origName);
                Symbol sym{
                    .name = origName,
                    .mangledName = mangledName,
                    .type = ty,
                    .isConst = true,
                    .isFunction = false,
                    .isParameter = false,
                    .isPublic = cd.isPublic,
                    .regionId = 0,
                    .provenance = cProv,
                    .constIntValue = evalVal,
                    .loc = cd.loc,
                };
                modScope->symbols[origName] = sym;
                modScope->symbols[mangledName] = sym;
                if (cd.isPublic) {
                    modScope->exportedSymbols[origName] = sym;
                }
                checker_.setVarProvenance(origName, cProv);
                checker_.setVarProvenance(mangledName, cProv);
                pendingConsts.push_back({ &cd, modScope });
            } else if (decl->kind == DeclKind::Var) {
                auto& gv = static_cast<GlobalVarDecl&>(*decl);
                std::string origName = gv.name;
                if (modScope->symbols.count(origName) || modScope->genericFunctions.count(origName)) {
                    diag_.report(gv.loc, Severity::Error, "redefinition of variable '" + origName + "'");
                    skippedDecls.insert(decl.get());
                    continue;
                }
                auto elemTy = checker_.resolveType(*gv.type);
                if (elemTy && elemTy->isVoid()) {
                    diag_.report(gv.loc, Severity::Error, "variable '" + origName + "' cannot be of type 'void'");
                }
                const Type* varTy = elemTy;
                if (gv.isArray) {
                    if (gv.arraySize) {
                        auto eval = checker_.evalIntConstExpr(*gv.arraySize);
                        if (eval.isConst && !eval.overflow && !eval.divByZero && eval.value >= 0) {
                            gv.evaluatedArraySize = eval.value;
                            varTy = tc_.getArray(elemTy, eval.value, gv.isConst);
                        } else {
                            if (eval.divByZero || eval.overflow) {
                                diag_.report(gv.loc, Severity::Error, "invalid array size constant expression for '" + origName + "'");
                            } else {
                                diag_.report(gv.loc, Severity::Error, "global array '" + origName + "' size must be a non-negative constant expression");
                            }
                            varTy = tc_.getArray(elemTy, 0, gv.isConst);
                        }
                    } else {
                        varTy = tc_.getArrayView(elemTy, gv.isConst);
                    }
                }
                std::string mangledName = modScope->isMainModule ? origName : (modScope->mangledPrefix + origName);
                gv.name = mangledName;

                ProvenanceSet gProv(ProvenanceKind::StaticStorage, 0, origName);
                Symbol sym{
                    .name = origName,
                    .mangledName = mangledName,
                    .type = varTy,
                    .isConst = gv.isConst,
                    .isFunction = false,
                    .isParameter = false,
                    .isPublic = gv.isPublic,
                    .regionId = 0,
                    .provenance = gProv,
                    .loc = gv.loc,
                };
                modScope->symbols[origName] = sym;
                if (gv.isPublic) {
                    modScope->exportedSymbols[origName] = sym;
                }
                checker_.setVarProvenance(origName, gProv);
                checker_.setVarProvenance(mangledName, gProv);
                pendingGlobals.push_back({ &gv, modScope });

                MemoryReportEntry rep;
                rep.name = origName;
                rep.typeName = varTy ? varTy->toString() : "unknown";
                rep.size = varTy ? varTy->size() : 0;
                rep.align = varTy ? varTy->alignment() : 0;
                rep.storageClass = "Global";
                rep.storageRegion = "-";
                rep.lifetime = "Static";
                rep.dtorKind = (varTy && varTy->hasNonTrivialDestructor()) ? "Direct RAII" : "None";
                rep.hasNonTrivialDestructor = varTy ? varTy->hasNonTrivialDestructor() : false;
                rep.requiresSidecar = false;
                rep.containsReferencesOrViews = varTy ? varTy->canContainBorrow() : false;
                rep.hasExternalBorrow = false;
                rep.containsBorrows = rep.containsReferencesOrViews;
                rep.payloadContribution = rep.size;
                checker_.addMemoryReportEntry(std::move(rep));
            }
        }
    }

    if (entryMod && entryMod->ast) {
        checker_.flushMonomorphizedDecls(*entryMod->ast);
    }

    // Pass 4.5: Transitive fixed-point interprocedural effect & disjointness analysis
    // across all modules (Bugs #8, #10, #11). Runs before checkFunctionBodies so forward
    // references, helpers, and recursive cycles converge fail-closed.
    {
        struct CallableInfo {
            std::string key;
            std::string altKey;
            const FunctionDecl* fn = nullptr;
            std::vector<std::string> paramNames;
            std::vector<const Type*> paramTypes;
            const std::unordered_set<std::string>* globals = nullptr;
            bool isExtern = false;
            bool writesGlobals = false;
            bool callsUnknownExternal = false;
            std::set<int> mutatesParams;
            std::set<int> readsSliceParams;
            std::set<std::pair<int, int>> requiresDisjointParams;
        };

        auto isPureEffectFn = [](const std::string& n) {
            size_t pos = n.rfind("::");
            std::string base = (pos == std::string::npos) ? n : n.substr(pos + 2);
            static const std::unordered_set<std::string> kPure = {
                "sqrt", "sqrtf", "sin", "sinf", "cos", "cosf", "tan", "tanf",
                "asin", "asinf", "acos", "acosf", "atan", "atanf", "atan2", "atan2f",
                "pow", "powf", "exp", "expf", "log", "logf", "log10", "log10f",
                "floor", "floorf", "ceil", "ceilf", "round", "roundf", "trunc", "truncf",
                "fabs", "fabsf", "fabsd", "fma", "fmaf", "min", "max", "fmin", "fmax", "abs",
                "ctz", "__builtin_ctz", "clz", "__builtin_clz", "popcount", "popcnt",
                "bitrev", "bitreverse", "bswap", "__builtin_hash", "hash",
                "reduce_add", "dot_product", "len", "length", "move"
            };
            return kPure.count(base) > 0;
        };

        std::unordered_map<std::string, std::unordered_set<std::string>> modGlobals;
        std::vector<CallableInfo> callables;
        std::unordered_map<std::string, size_t> nameToIdx;

        for (const auto& mod : modules) {
            if (!mod || !mod->ast) continue;
            auto* modScope = moduleScopes_[mod->id.logicalName].get();
            auto& gSet = modGlobals[mod->id.logicalName];
            for (const auto& decl : mod->ast->decls) {
                if (decl->kind == DeclKind::Var) {
                    const auto& gv = static_cast<const GlobalVarDecl&>(*decl);
                    if (!gv.isConst) gSet.insert(gv.name);
                }
            }
            for (const auto& decl : mod->ast->decls) {
                if (decl->kind != DeclKind::Function) continue;
                const auto& fn = static_cast<const FunctionDecl&>(*decl);
                if (!fn.typeParams.empty()) continue;
                CallableInfo ci;
                ci.key = fn.name;
                auto sit = modScope->symbols.find(fn.name);
                if (sit != modScope->symbols.end() && sit->second.type) {
                    ci.paramTypes = sit->second.type->paramTypes;
                    if (!sit->second.mangledName.empty()) ci.altKey = sit->second.mangledName;
                }
                for (const auto& p : fn.params) ci.paramNames.push_back(p.name);
                ci.fn = &fn;
                ci.globals = &gSet;
                ci.isExtern = fn.isExtern || !fn.body;
                // Direct mutual-exclusion contract for any function with >= 2 mutable ref params.
                for (size_t i = 0; i < ci.paramTypes.size(); ++i) {
                    if (!ci.paramTypes[i] || !ci.paramTypes[i]->isReference() || ci.paramTypes[i]->isConstRef) continue;
                    for (size_t j = i + 1; j < ci.paramTypes.size(); ++j) {
                        if (ci.paramTypes[j] && ci.paramTypes[j]->isReference() && !ci.paramTypes[j]->isConstRef) {
                            ci.requiresDisjointParams.insert({static_cast<int>(i), static_cast<int>(j)});
                        }
                    }
                }
                size_t idx = callables.size();
                if (!ci.altKey.empty()) nameToIdx[ci.altKey] = idx;
                if (!nameToIdx.count(ci.key)) nameToIdx[ci.key] = idx;
                callables.push_back(std::move(ci));
            }
        }

        auto resolveCallee = [&](const std::string& rawName) -> int {
            auto it = nameToIdx.find(rawName);
            if (it != nameToIdx.end()) return static_cast<int>(it->second);
            size_t pos = rawName.rfind("::");
            if (pos != std::string::npos) {
                std::string tail = rawName.substr(pos + 2);
                auto it2 = nameToIdx.find(tail);
                if (it2 != nameToIdx.end()) return static_cast<int>(it2->second);
            }
            return -1;
        };

        bool changed = true;
        int outerIters = 0;
        while (changed && outerIters++ < 64) {
            changed = false;
            for (size_t ciIdx = 0; ciIdx < callables.size(); ++ciIdx) {
                auto& ci = callables[ciIdx];
                if (ci.isExtern || !ci.fn || !ci.fn->body) continue;

                std::unordered_map<std::string, std::set<int>> varToParams;
                std::unordered_map<std::string, bool> varIsGlobal;
                std::unordered_set<std::string> localNames;
                for (size_t pi = 0; pi < ci.paramNames.size(); ++pi) {
                    const Type* pTy = (pi < ci.paramTypes.size()) ? ci.paramTypes[pi] : nullptr;
                    localNames.insert(ci.paramNames[pi]);
                    if (!pTy || pTy->isReference() || pTy->isArrayView() || pTy->isPointer() || pTy->isArray() || pTy->canContainBorrow()) {
                        varToParams[ci.paramNames[pi]].insert(static_cast<int>(pi));
                    }
                }

                auto gatherOrigins = [&](const ast::Expr* e, std::set<int>& pOut, bool& gOut) {
                    std::function<void(const ast::Expr*)> go = [&](const ast::Expr* cur) {
                        if (!cur) return;
                        switch (cur->kind) {
                            case ExprKind::Identifier: {
                                const std::string& n = static_cast<const IdentifierExpr*>(cur)->name;
                                auto itP = varToParams.find(n);
                                if (itP != varToParams.end()) pOut.insert(itP->second.begin(), itP->second.end());
                                if (varIsGlobal[n] || (!localNames.count(n) && ci.globals && ci.globals->count(n))) {
                                    gOut = true;
                                }
                                break;
                            }
                            case ExprKind::Index:
                                go(static_cast<const IndexExpr*>(cur)->array.get());
                                break;
                            case ExprKind::Field:
                                go(static_cast<const FieldExpr*>(cur)->object.get());
                                break;
                            case ExprKind::TupleIndex:
                                go(static_cast<const TupleIndexExpr*>(cur)->tuple.get());
                                break;
                            case ExprKind::Unary: {
                                auto& u = static_cast<const UnaryExpr&>(*cur);
                                if (u.op == UnaryOp::AddrOf || u.op == UnaryOp::Deref) go(u.operand.get());
                                break;
                            }
                            case ExprKind::Cast:
                                go(static_cast<const CastExpr*>(cur)->operand.get());
                                break;
                            case ExprKind::Ternary: {
                                auto& t = static_cast<const TernaryExpr&>(*cur);
                                go(t.thenExpr.get());
                                go(t.elseExpr.get());
                                break;
                            }
                            case ExprKind::Binary: {
                                auto& b = static_cast<const BinaryExpr&>(*cur);
                                if (b.op == BinaryOp::Add || b.op == BinaryOp::Sub) {
                                    go(b.lhs.get());
                                    go(b.rhs.get());
                                }
                                break;
                            }
                            case ExprKind::Call: {
                                auto& c = static_cast<const CallExpr&>(*cur);
                                if (c.callee == "move" && c.args.size() == 1) go(c.args[0].get());
                                break;
                            }
                            default:
                                break;
                        }
                    };
                    go(e);
                };

                auto markWrite = [&](const ast::Expr* target) {
                    if (!target) return;
                    std::set<int> pSet;
                    bool gHit = false;
                    gatherOrigins(target, pSet, gHit);
                    if (gHit && !ci.writesGlobals) { ci.writesGlobals = true; changed = true; }
                    for (int p : pSet) {
                        if (ci.mutatesParams.insert(p).second) changed = true;
                    }
                };
                auto markRead = [&](const ast::Expr* expr) {
                    if (!expr) return;
                    std::set<int> pSet;
                    bool gHit = false;
                    gatherOrigins(expr, pSet, gHit);
                    for (int p : pSet) {
                        if (ci.readsSliceParams.insert(p).second) changed = true;
                    }
                };

                bool localChanged = true;
                int localIters = 0;
                std::function<void(const ast::Expr*)> walkExpr = [&](const ast::Expr* e) {
                    if (!e) return;
                    switch (e->kind) {
                        case ExprKind::Assign: {
                            auto& ae = static_cast<const AssignExpr&>(*e);
                            markWrite(ae.target.get());
                            walkExpr(ae.value.get());
                            if (ae.target && ae.target->kind == ExprKind::Identifier) {
                                const std::string& lName = static_cast<const IdentifierExpr*>(ae.target.get())->name;
                                std::set<int> rP; bool rG = false;
                                gatherOrigins(ae.value.get(), rP, rG);
                                if (!rP.empty()) {
                                    auto& slot = varToParams[lName];
                                    size_t before = slot.size();
                                    slot.insert(rP.begin(), rP.end());
                                    if (slot.size() > before) localChanged = true;
                                }
                                if (rG && !varIsGlobal[lName]) { varIsGlobal[lName] = true; localChanged = true; }
                            }
                            break;
                        }
                        case ExprKind::Unary: {
                            auto& u = static_cast<const UnaryExpr&>(*e);
                            if (u.op == UnaryOp::PreInc || u.op == UnaryOp::PreDec ||
                                u.op == UnaryOp::PostInc || u.op == UnaryOp::PostDec) {
                                markWrite(u.operand.get());
                            }
                            walkExpr(u.operand.get());
                            break;
                        }
                        case ExprKind::Index: {
                            auto& ix = static_cast<const IndexExpr&>(*e);
                            markRead(ix.array.get());
                            walkExpr(ix.array.get());
                            walkExpr(ix.index.get());
                            break;
                        }
                        case ExprKind::Call: {
                            auto& ce = static_cast<const CallExpr&>(*e);
                            for (const auto& a : ce.args) walkExpr(a.get());
                            if (ce.calleeExpr) {
                                if (!ci.callsUnknownExternal) { ci.callsUnknownExternal = true; changed = true; }
                                for (const auto& a : ce.args) { markWrite(a.get()); markRead(a.get()); }
                                break;
                            }
                            if (isPureEffectFn(ce.callee)) break;
                            if (ce.callee == "__builtin_memcpy" || ce.callee == "__builtin_memmove" ||
                                ce.callee == "mem::copy" || ce.callee == "mem::move") {
                                if (!ce.args.empty()) markWrite(ce.args[0].get());
                                if (ce.args.size() >= 3) markRead(ce.args[2].get());
                                break;
                            }
                            if (ce.callee == "__builtin_memset" || ce.callee == "mem::set" ||
                                ce.callee == "__builtin_set_unchecked") {
                                if (!ce.args.empty()) markWrite(ce.args[0].get());
                                break;
                            }
                            if (ce.callee == "__builtin_get_unchecked") {
                                if (!ce.args.empty()) markRead(ce.args[0].get());
                                break;
                            }
                            int calleeIdx = resolveCallee(ce.callee);
                            if (calleeIdx < 0) {
                                if (!ci.callsUnknownExternal) { ci.callsUnknownExternal = true; changed = true; }
                                for (const auto& a : ce.args) { markWrite(a.get()); markRead(a.get()); }
                            } else {
                                const auto& callee = callables[static_cast<size_t>(calleeIdx)];
                                if (callee.isExtern && !ci.callsUnknownExternal) {
                                    ci.callsUnknownExternal = true;
                                    changed = true;
                                }
                                if (callee.writesGlobals && !ci.writesGlobals) { ci.writesGlobals = true; changed = true; }
                                if (callee.callsUnknownExternal && !ci.callsUnknownExternal) { ci.callsUnknownExternal = true; changed = true; }
                                for (int mp : callee.mutatesParams) {
                                    if (mp >= 0 && mp < static_cast<int>(ce.args.size())) markWrite(ce.args[mp].get());
                                }
                                for (int rp : callee.readsSliceParams) {
                                    if (rp >= 0 && rp < static_cast<int>(ce.args.size())) markRead(ce.args[rp].get());
                                }
                                for (auto [da, db] : callee.requiresDisjointParams) {
                                    if (da < 0 || db < 0 || da >= static_cast<int>(ce.args.size()) || db >= static_cast<int>(ce.args.size())) continue;
                                    std::set<int> pa, pb; bool ga = false, gb = false;
                                    gatherOrigins(ce.args[da].get(), pa, ga);
                                    gatherOrigins(ce.args[db].get(), pb, gb);
                                    for (int x : pa) for (int y : pb) {
                                        if (x == y) continue;
                                        auto pr = std::make_pair(std::min(x, y), std::max(x, y));
                                        if (ci.requiresDisjointParams.insert(pr).second) changed = true;
                                    }
                                }
                            }
                            break;
                        }
                        case ExprKind::MethodCall: {
                            auto& mc = static_cast<const MethodCallExpr&>(*e);
                            walkExpr(mc.object.get());
                            for (const auto& a : mc.args) walkExpr(a.get());
                            if (mc.methodName != "len" && mc.methodName != "length" && mc.methodName != "size" &&
                                mc.methodName != "is_empty" && mc.methodName != "get" && mc.methodName != "view" &&
                                mc.methodName != "as_slice") {
                                markWrite(mc.object.get());
                            }
                            break;
                        }
                        case ExprKind::Binary:
                            walkExpr(static_cast<const BinaryExpr*>(e)->lhs.get());
                            walkExpr(static_cast<const BinaryExpr*>(e)->rhs.get());
                            break;
                        case ExprKind::Field:
                            walkExpr(static_cast<const FieldExpr*>(e)->object.get());
                            break;
                        case ExprKind::TupleIndex:
                            walkExpr(static_cast<const TupleIndexExpr*>(e)->tuple.get());
                            break;
                        case ExprKind::Cast:
                            walkExpr(static_cast<const CastExpr*>(e)->operand.get());
                            break;
                        case ExprKind::Ternary:
                            walkExpr(static_cast<const TernaryExpr*>(e)->condition.get());
                            walkExpr(static_cast<const TernaryExpr*>(e)->thenExpr.get());
                            walkExpr(static_cast<const TernaryExpr*>(e)->elseExpr.get());
                            break;
                        case ExprKind::ArrayInit:
                            for (const auto& el : static_cast<const ArrayInitExpr*>(e)->elements) walkExpr(el.get());
                            break;
                        case ExprKind::Tuple:
                            for (const auto& el : static_cast<const TupleExpr*>(e)->elements) walkExpr(el.get());
                            break;
                        case ExprKind::CompoundInit:
                            for (const auto& f : static_cast<const CompoundInitExpr*>(e)->fields) walkExpr(f.value.get());
                            break;
                        default:
                            break;
                    }
                };
                std::function<void(const ast::Stmt&)> walkStmt = [&](const ast::Stmt& st) {
                    switch (st.kind) {
                        case StmtKind::Block:
                            for (const auto& ch : static_cast<const BlockStmt&>(st).stmts) walkStmt(*ch);
                            break;
                        case StmtKind::VarDecl: {
                            auto& vd = static_cast<const VarDeclStmt&>(st);
                            localNames.insert(vd.name);
                            walkExpr(vd.initializer.get());
                            if (vd.initializer) {
                                std::set<int> pSet; bool gHit = false;
                                gatherOrigins(vd.initializer.get(), pSet, gHit);
                                if (!pSet.empty()) {
                                    auto& slot = varToParams[vd.name];
                                    size_t before = slot.size();
                                    slot.insert(pSet.begin(), pSet.end());
                                    if (slot.size() > before) localChanged = true;
                                }
                                if (gHit && !varIsGlobal[vd.name]) { varIsGlobal[vd.name] = true; localChanged = true; }
                            }
                            break;
                        }
                        case StmtKind::Expr:
                            walkExpr(static_cast<const ExprStmt&>(st).expr.get());
                            break;
                        case StmtKind::Return:
                            walkExpr(static_cast<const ReturnStmt&>(st).value.get());
                            break;
                        case StmtKind::If: {
                            auto& ifs = static_cast<const IfStmt&>(st);
                            walkExpr(ifs.condition.get());
                            if (ifs.thenBlock) walkStmt(*ifs.thenBlock);
                            if (ifs.elseBlock) walkStmt(*ifs.elseBlock);
                            break;
                        }
                        case StmtKind::While: {
                            auto& ws = static_cast<const WhileStmt&>(st);
                            walkExpr(ws.condition.get());
                            if (ws.body) walkStmt(*ws.body);
                            break;
                        }
                        case StmtKind::For: {
                            auto& fs = static_cast<const ForStmt&>(st);
                            if (fs.init) walkStmt(*fs.init);
                            walkExpr(fs.condition.get());
                            walkExpr(fs.increment.get());
                            if (fs.body) walkStmt(*fs.body);
                            break;
                        }
                        case StmtKind::ParallelFor: {
                            auto& pf = static_cast<const ParallelForStmt&>(st);
                            if (pf.init) walkStmt(*pf.init);
                            walkExpr(pf.condition.get());
                            walkExpr(pf.increment.get());
                            if (pf.body) walkStmt(*pf.body);
                            break;
                        }
                        case StmtKind::Switch: {
                            auto& sw = static_cast<const SwitchStmt&>(st);
                            walkExpr(sw.condition.get());
                            for (const auto& c : sw.cases)
                                for (const auto& cs : c.body) walkStmt(*cs);
                            break;
                        }
                        case StmtKind::Match: {
                            auto& ms = static_cast<const MatchStmt&>(st);
                            walkExpr(ms.expr.get());
                            for (const auto& arm : ms.cases)
                                if (arm.body) walkStmt(*arm.body);
                            break;
                        }
                        case StmtKind::Defer:
                            if (static_cast<const DeferStmt&>(st).body) walkStmt(*static_cast<const DeferStmt&>(st).body);
                            break;
                        case StmtKind::Region:
                            if (static_cast<const RegionStmt&>(st).body) walkStmt(*static_cast<const RegionStmt&>(st).body);
                            break;
                        default:
                            break;
                    }
                };
                while (localChanged && localIters++ < 16) {
                    localChanged = false;
                    walkStmt(*ci.fn->body);
                }
            }
        }

        for (const auto& ci : callables) {
            if (ci.isExtern) continue;
            auto registerEffects = [&](const std::string& name) {
                FunctionBorrowSummary s;
                if (auto* existing = checker_.getFunctionSummary(name)) s = *existing;
                s.functionName = name;
                s.effectsComputed = true;
                s.writesGlobals = ci.writesGlobals;
                s.callsUnknownExternal = ci.callsUnknownExternal;
                s.mutatesParams.assign(ci.mutatesParams.begin(), ci.mutatesParams.end());
                s.readsSliceParams.assign(ci.readsSliceParams.begin(), ci.readsSliceParams.end());
                s.requiresDisjointParams.assign(ci.requiresDisjointParams.begin(), ci.requiresDisjointParams.end());
                checker_.registerFunctionSummary(name, std::move(s));
            };
            registerEffects(ci.key);
            if (!ci.altKey.empty() && ci.altKey != ci.key) registerEffects(ci.altKey);
        }
    }

    // Pass 5: Check global constant/variable initializers and function bodies per module.
    for (const auto& mod : modules) {
        if (!mod || !mod->ast) continue;
        auto* modScope = moduleScopes_[mod->id.logicalName].get();
        checker_.setCurrentModuleScope(modScope);

        while (syms_.depth() > 0) syms_.popScope();
        syms_.pushScope();
        for (const auto& [name, sym] : modScope->symbols) {
            syms_.declare(name, sym);
            if (!sym.mangledName.empty() && sym.mangledName != name) {
                syms_.declare(sym.mangledName, sym);
            }
        }

        for (auto& pc : pendingConsts) {
            if (pc.scope == modScope) {
                checker_.checkGlobalConstDecl(*pc.decl, modScope);
            }
        }
        for (auto& pg : pendingGlobals) {
            if (pg.scope == modScope) {
                checker_.checkGlobalVarDecl(*pg.decl, modScope);
            }
        }

        checkFunctionBodies(*mod->ast);
    }

    if (entryMod && entryMod->ast) {
        checker_.flushMonomorphizedDecls(*entryMod->ast);
    }

    // Pass 6: Validate `main` in the entry module.
    validateMain(*entryMod->ast);

    return !diag_.hasErrors();
}

void Sema::checkFunctionBodies(ast::Program& prog) {
    checker_.setActiveProgram(&prog);
    for (size_t dIdx = 0; dIdx < prog.decls.size(); ++dIdx) {
        auto& decl = prog.decls[dIdx];
        if (decl->kind == DeclKind::Function) {
            auto& fn = static_cast<FunctionDecl&>(*decl);
            if (!fn.typeParams.empty()) continue; // Skip unmonomorphized generic template
            auto fnSymPtr = syms_.lookup(fn.name);
            if (!fnSymPtr) continue;
            auto fnSym = *fnSymPtr; // Copy symbol to avoid dangling pointer on pushScope

            auto retTy = fnSym.type->returnType;
            checker_.setCurrentFunction(fn.name);

            // Push function scope and register parameters
            syms_.pushScope();
            checker_.pushScope();
            for (size_t i = 0; i < fn.params.size(); ++i) {
                auto& p = fn.params[i];
                auto paramTy = fnSym.type->paramTypes[i];

                if (fn.isAsync && paramTy && (paramTy->isReference() || paramTy->isArrayView())) {
                    diag_.report(p.loc, Severity::Error,
                                 "async function '" + fn.name + "' cannot take reference or slice parameter '" +
                                 p.name + "' (lifetimes across suspension points are not yet verified)");
                }

                ProvenanceSet pProv;
                if (paramTy && (paramTy->isReference() || paramTy->isArrayView() || paramTy->canContainBorrow())) {
                    pProv = ProvenanceSet(ProvenanceKind::ParameterBorrow, i, p.name);
                }

                Symbol pSym{
                    .name        = p.name,
                    .type        = paramTy,
                    .isConst     = p.isConst,
                    .isFunction  = false,
                    .isParameter = true,
                    .regionId    = 0,
                    .provenance  = pProv,
                    .loc         = p.loc,
                };

                if (!syms_.declare(p.name, std::move(pSym))) {
                    diag_.report(p.loc, Severity::Error,
                                 "duplicate parameter name '" + p.name + "'");
                }
                checker_.markAssigned(p.name);
                checker_.setVarProvenance(p.name, pProv);
                if (p.defaultValue) {
                    auto defTy = checker_.checkExpr(*p.defaultValue);
                    bool isNullToPtr = paramTy && paramTy->isPointer() && p.defaultValue->kind == ExprKind::IntLiteral &&
                                       static_cast<const IntLiteralExpr&>(*p.defaultValue).value == 0;
                    if (defTy && paramTy && !isNullToPtr && !defTy->isImplicitlyConvertibleTo(*paramTy)) {
                        diag_.report(p.defaultValue->loc, Severity::Error,
                                     "default argument type mismatch for parameter '" + p.name + "': expected " +
                                     paramTy->toString() + ", got " + defTy->toString());
                    }
                }
            }

            if (fn.body) {
                if (fn.isUnsafe) checker_.enterUnsafeScope();
                checker_.checkBlockStatements(fn.body->stmts, retTy);
                if (fn.isUnsafe) checker_.exitUnsafeScope();

                FunctionBorrowSummary summary;
                summary.functionName = fn.name;
                summary.hasBody = true;
                summary.isExternal = false;
                summary.isBuiltin = false;
                summary.parameterEffects.resize(fn.params.size(), BorrowEffect::NoEscape);
                summary.receiverEffect = BorrowEffect::NoEscape;

                ProvenanceSet retOrigins;
                collectReturnProvenances(*fn.body, checker_, retOrigins);
                for (const auto& o : retOrigins.origins) {
                    if (o.kind == ProvenanceKind::ParameterBorrow) {
                        summary.returnBorrowsFromParam.push_back(static_cast<int>(o.identity));
                    }
                }
                checker_.registerFunctionSummary(fn.name, summary);

                // Non-void functions must return a value on all reachable paths
                if (!retTy->isVoid() && !returnsOnAllPaths(*fn.body)) {
                    diag_.report(fn.loc, Severity::Error,
                                 "control reaches end of non-void function '" + fn.name + "'");
                }
            } else if (fn.isExtern) {
                FunctionBorrowSummary summary;
                summary.functionName = fn.name;
                summary.hasBody = false;
                summary.isExternal = true;
                summary.isBuiltin = false;
                summary.parameterEffects.resize(fn.params.size(), BorrowEffect::Unknown);
                summary.receiverEffect = BorrowEffect::Unknown;
                checker_.registerFunctionSummary(fn.name, summary);
            } else if (!retTy->isVoid()) {
                diag_.report(fn.loc, Severity::Error,
                             "non-void function '" + fn.name + "' has no body");
            }

            checker_.popScope();
            syms_.popScope();
        }
    }

    // Record constructors, destructors, and member methods.
    for (size_t sIdx = 0; sIdx < prog.decls.size(); ++sIdx) {
        auto& decl = prog.decls[sIdx];
        if (decl->kind == DeclKind::Struct) {
            auto& sd = static_cast<StructDecl&>(*decl);
            if (!sd.typeParams.empty()) continue; // Skip unmonomorphized template
            auto recTy = tc_.findRecord(sd.name);
            if (!recTy) continue;

            // Constructors
            for (auto& c : sd.constructors) {
                if (!c.body) continue;
                checker_.setCurrentRecord(recTy, false);
                syms_.pushScope();
                checker_.pushScope();

                ProvenanceSet thisProv(ProvenanceKind::ThisBorrow, 0, "this");
                Symbol thisSym{
                    .name        = "this",
                    .type        = tc_.getReference(recTy, false),
                    .isConst     = false,
                    .isFunction  = false,
                    .isParameter = true,
                    .regionId    = 0,
                    .provenance  = thisProv,
                    .loc         = c.loc,
                };
                syms_.declare("this", std::move(thisSym));
                checker_.markAssigned("this");
                checker_.setVarProvenance("this", thisProv);

                for (size_t i = 0; i < c.params.size(); ++i) {
                    auto& p = c.params[i];
                    auto pTy = checker_.resolveType(*p.type);
                    if (p.isArray) pTy = tc_.getArrayView(pTy, p.isConst);
                    ProvenanceSet pProv;
                    if (pTy && (pTy->isReference() || pTy->isArrayView() || pTy->canContainBorrow())) {
                        pProv = ProvenanceSet(ProvenanceKind::ParameterBorrow, i, p.name);
                    }
                    Symbol pSym{
                        .name        = p.name,
                        .type        = pTy,
                        .isConst     = p.isConst,
                        .isFunction  = false,
                        .isParameter = true,
                        .regionId    = 0,
                        .provenance  = pProv,
                        .loc         = p.loc,
                    };
                    if (!syms_.declare(p.name, std::move(pSym))) {
                        diag_.report(p.loc, Severity::Error,
                                     "duplicate parameter name '" + p.name + "'");
                    }
                    checker_.markAssigned(p.name);
                    checker_.setVarProvenance(p.name, pProv);
                    if (p.defaultValue) {
                        auto defTy = checker_.checkExpr(*p.defaultValue);
                        bool isNullToPtr = pTy && pTy->isPointer() && p.defaultValue->kind == ExprKind::IntLiteral &&
                                           static_cast<const IntLiteralExpr&>(*p.defaultValue).value == 0;
                        if (defTy && pTy && !isNullToPtr && !defTy->isImplicitlyConvertibleTo(*pTy)) {
                            diag_.report(p.defaultValue->loc, Severity::Error,
                                         "default argument type mismatch for parameter '" + p.name + "': expected " +
                                         pTy->toString() + ", got " + defTy->toString());
                        }
                    }
                }

                for (auto& s : c.body->stmts) {
                    checker_.checkStmt(*s, tc_.getVoid());
                }

                checker_.popScope();
                syms_.popScope();
                checker_.setCurrentRecord(nullptr);
            }

            // Destructors
            if (sd.destructor && sd.destructor->body) {
                checker_.setCurrentRecord(recTy, false);
                syms_.pushScope();
                checker_.pushScope();

                ProvenanceSet thisProv(ProvenanceKind::ThisBorrow, 0, "this");
                Symbol thisSym{
                    .name        = "this",
                    .type        = tc_.getReference(recTy, false),
                    .isConst     = false,
                    .isFunction  = false,
                    .isParameter = true,
                    .regionId    = 0,
                    .provenance  = thisProv,
                    .loc         = sd.destructor->loc,
                };
                syms_.declare("this", std::move(thisSym));
                checker_.markAssigned("this");
                checker_.setVarProvenance("this", thisProv);

                for (auto& s : sd.destructor->body->stmts) {
                    checker_.checkStmt(*s, tc_.getVoid());
                }

                checker_.popScope();
                syms_.popScope();
                checker_.setCurrentRecord(nullptr);
            }

            // Member Methods
            const bool isMonomorphizedRecord = (sd.name.find("__") != std::string::npos);
            for (auto& m : sd.methods) {
                if (!m.body) continue;
                size_t diagCheckpoint = 0;
                if (isMonomorphizedRecord) {
                    diagCheckpoint = diag_.beginBuffer();
                }
                std::string methodMangled = sd.name + "_" + m.name;
                checker_.setCurrentFunction(methodMangled);
                checker_.setCurrentRecord(recTy, m.isConst);
                syms_.pushScope();
                checker_.pushScope();

                ProvenanceSet thisProv(ProvenanceKind::ThisBorrow, 0, "this");
                Symbol thisSym{
                    .name        = "this",
                    .type        = tc_.getReference(recTy, m.isConst),
                    .isConst     = m.isConst,
                    .isFunction  = false,
                    .isParameter = true,
                    .regionId    = 0,
                    .provenance  = thisProv,
                    .loc         = m.loc,
                };
                syms_.declare("this", std::move(thisSym));
                checker_.markAssigned("this");
                checker_.setVarProvenance("this", thisProv);

                auto retTy = checker_.resolveType(*m.returnType);

                for (size_t i = 0; i < m.params.size(); ++i) {
                    auto& p = m.params[i];
                    auto pTy = checker_.resolveType(*p.type);
                    if (p.isArray) pTy = tc_.getArrayView(pTy, p.isConst);
                    ProvenanceSet pProv;
                    if (pTy && (pTy->isReference() || pTy->isArrayView() || pTy->canContainBorrow())) {
                        pProv = ProvenanceSet(ProvenanceKind::ParameterBorrow, i, p.name);
                    }
                    Symbol pSym{
                        .name        = p.name,
                        .type        = pTy,
                        .isConst     = p.isConst,
                        .isFunction  = false,
                        .isParameter = true,
                        .regionId    = 0,
                        .provenance  = pProv,
                        .loc         = p.loc,
                    };
                    if (!syms_.declare(p.name, std::move(pSym))) {
                        diag_.report(p.loc, Severity::Error,
                                     "duplicate parameter name '" + p.name + "'");
                    }
                    checker_.markAssigned(p.name);
                    checker_.setVarProvenance(p.name, pProv);
                    if (p.defaultValue) {
                        auto defTy = checker_.checkExpr(*p.defaultValue);
                        bool isNullToPtr = pTy && pTy->isPointer() && p.defaultValue->kind == ExprKind::IntLiteral &&
                                           static_cast<const IntLiteralExpr&>(*p.defaultValue).value == 0;
                        if (defTy && pTy && !isNullToPtr && !defTy->isImplicitlyConvertibleTo(*pTy)) {
                            diag_.report(p.defaultValue->loc, Severity::Error,
                                         "default argument type mismatch for parameter '" + p.name + "': expected " +
                                         pTy->toString() + ", got " + defTy->toString());
                        }
                    }
                }

                if (m.isUnsafe) checker_.enterUnsafeScope();
                checker_.checkBlockStatements(m.body->stmts, retTy);
                if (m.isUnsafe) checker_.exitUnsafeScope();

                FunctionBorrowSummary mSummary;
                mSummary.functionName = methodMangled;
                mSummary.hasBody = true;
                mSummary.isExternal = false;
                mSummary.isBuiltin = false;
                mSummary.parameterEffects.resize(m.params.size(), BorrowEffect::NoEscape);
                mSummary.receiverEffect = BorrowEffect::NoEscape;

                ProvenanceSet retOrigins;
                collectReturnProvenances(*m.body, checker_, retOrigins);
                for (const auto& o : retOrigins.origins) {
                    if (o.kind == ProvenanceKind::ParameterBorrow) {
                        mSummary.returnBorrowsFromParam.push_back(static_cast<int>(o.identity));
                    } else if (o.kind == ProvenanceKind::ThisBorrow) {
                        mSummary.returnBorrowsFromThis = true;
                    }
                }
                if (!m.isConst) {
                    if (auto mt = recTy->findMethod(m.name)) {
                        for (int pi : mt->paramBorrowsStoredInThis) {
                            if (std::find(mSummary.paramBorrowsStoredInThis.begin(),
                                          mSummary.paramBorrowsStoredInThis.end(), pi) ==
                                mSummary.paramBorrowsStoredInThis.end()) {
                                mSummary.paramBorrowsStoredInThis.push_back(pi);
                            }
                        }
                    }
                    collectStoredParamBorrows(*m.body, checker_, mSummary.paramBorrowsStoredInThis);
                }
                checker_.registerFunctionSummary(methodMangled, mSummary);
                checker_.registerFunctionSummary(m.name, mSummary);

                if (!retTy->isVoid() && !returnsOnAllPaths(*m.body)) {
                    diag_.report(m.loc, Severity::Error,
                                 "control reaches end of non-void method '" + m.name + "'");
                }

                if (isMonomorphizedRecord) {
                    const auto& diags = diag_.getDiagnostics();
                    bool hasErr = false;
                    bool allCopyOnly = true;
                    std::string firstErr;
                    for (size_t di = diagCheckpoint; di < diags.size(); ++di) {
                        if (diags[di].severity == Severity::Error) {
                            hasErr = true;
                            const std::string& msg = diags[di].message;
                            if (firstErr.empty()) firstErr = msg;
                            if (msg.find("cannot copy") == std::string::npos &&
                                msg.find("cannot return non-owned resource expression") == std::string::npos &&
                                msg.find("cannot pass resource-owning") == std::string::npos) {
                                allCopyOnly = false;
                                break;
                            }
                        }
                    }
                    if (hasErr && allCopyOnly && !checker_.wasMethodCalled(sd.name, m.name)) {
                        // Defer copy-only errors on uncalled monomorphized generic methods
                        // (e.g., Vec<Vec<T>>::get) until a caller actually invokes the method.
                        diag_.rollbackBuffer(diagCheckpoint);
                        m.hasDeferredError = true;
                        if (auto* mt = const_cast<MethodType*>(recTy->findMethod(m.name))) {
                            mt->deferredError = firstErr;
                        }
                    } else {
                        diag_.commitBuffer(diagCheckpoint);
                    }
                }

                checker_.popScope();
                syms_.popScope();
                checker_.setCurrentRecord(nullptr);
            }
        }
    }
}

void Sema::validateMain(const ast::Program& prog) {
    auto mainSym = syms_.lookup("main");
    if (!mainSym) {
        if (isLibraryMode_) {
            return;
        }
        for (const auto& decl : prog.decls) {
            if (decl->kind == DeclKind::Function) {
                auto& fn = static_cast<FunctionDecl&>(*decl);
                if (fn.isExported) {
                    return; // Exported module / shared library does not require main()
                }
            }
        }
        diag_.report(Severity::Error, "program requires a 'main' function");
        return;
    }

    if (!mainSym->isFunction) {
        diag_.report(mainSym->loc, Severity::Error, "'main' must be a function");
        return;
    }

    if (!mainSym->type->returnType->isInteger()) {
        diag_.report(mainSym->loc, Severity::Error,
                     "'main' must return 'int', got " +
                     mainSym->type->returnType->toString());
    }
}

} // namespace tamarin::sema

