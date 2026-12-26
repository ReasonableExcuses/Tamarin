// type_checker.cpp - Type checking, borrow/move checking, provenance, and generics.

#include "tamarin/sema/type_checker.h"
#include "tamarin/sema/monomorphizer.h"
#include <iostream>
#include <iomanip>
#include <algorithm>
#include <set>

namespace tamarin::sema {

using namespace ast;

namespace {

// Allowlist of libc/runtime functions verified not to retain caller stack pointers,
// references, or views after returning, exempting them from unknown-extern errors.
// Note: this contract covers pointer-retention/escape only, NOT semantic hazards:
//   - snprintf/vsnprintf: caller must ensure cap <= buffer length.
//   - printf: caller must not pass untrusted dynamic format strings.
//   - system/popen/_popen: execute shell commands.
//   - tamarin_fs_mmap_ro: does not protect against concurrent external file truncation.
//   - sprintf, sscanf, fprintf were intentionally excluded in v1.1.x.
bool isKnownNoEscapeLibcFn(std::string_view name) {
    static const std::unordered_set<std::string_view> kNoEscapeLibc = {
        "snprintf", "vsnprintf", "printf",
        "puts", "fputs", "strlen", "strnlen", "strcmp", "strncmp",
        "memcmp", "memset", "fwrite", "fread", "fopen", "fclose",
        "fflush", "remove", "rename", "popen", "_popen", "pclose", "_pclose",
        "system", "access", "_access", "mkdir", "_mkdir",
        "tamarin_tcp_listen", "tamarin_tcp_connect", "tamarin_tcp_send",
        "tamarin_tcp_recv", "tamarin_udp_bind", "tamarin_udp_send_to",
        "tamarin_udp_recv_from",
        "tamarin_fs_is_dir", "tamarin_fs_is_file", "tamarin_fs_file_size",
        "tamarin_fs_mtime_sec", "tamarin_fs_read_dir", "tamarin_fs_read_dir_typed", "tamarin_fs_sync",
        "tamarin_fs_mmap_ro", "tamarin_env_cwd", "tamarin_env_set_cwd",
        "tamarin_env_argv",
        "atoi", "atof", "strtol",
        "strtoul", "strtoll", "strtoull", "strtod"
    };
    return kNoEscapeLibc.count(name) > 0;
}

} // namespace

void TypeChecker::registerGenericFunction(const std::string& name, const ast::FunctionDecl* decl) {
    genericFunctions_[name] = decl;
    if (decl && currentModuleScope_) genericFuncModules_[decl] = currentModuleScope_;
}

const ast::FunctionDecl* TypeChecker::findGenericFunction(const std::string& name) const {
    if (name.find("::") != std::string::npos) {
        size_t colonPos = name.find("::");
        std::string prefix = name.substr(0, colonPos);
        std::string member = name.substr(colonPos + 2);
        if (currentModuleScope_) {
            auto it = currentModuleScope_->aliasToModule.find(prefix);
            if (it != currentModuleScope_->aliasToModule.end()) {
                const ModuleScope* targetMod = it->second;
                auto fnIt = targetMod->exportedGenericFunctions.find(member);
                if (fnIt != targetMod->exportedGenericFunctions.end()) {
                    return fnIt->second;
                }
            }
        }
    }
    if (currentModuleScope_) {
        auto fnIt = currentModuleScope_->genericFunctions.find(name);
        if (fnIt != currentModuleScope_->genericFunctions.end()) {
            return fnIt->second;
        }
    }
    auto it = genericFunctions_.find(name);
    return it != genericFunctions_.end() ? it->second : nullptr;
}

void TypeChecker::registerGenericStruct(const std::string& name, const ast::StructDecl* decl) {
    genericStructs_[name] = decl;
    if (decl && currentModuleScope_) genericStructModules_[decl] = currentModuleScope_;
}

const ast::StructDecl* TypeChecker::findGenericStruct(const std::string& name) const {
    if (name.find("::") != std::string::npos) {
        size_t colonPos = name.find("::");
        std::string prefix = name.substr(0, colonPos);
        std::string member = name.substr(colonPos + 2);
        if (currentModuleScope_) {
            auto it = currentModuleScope_->aliasToModule.find(prefix);
            if (it != currentModuleScope_->aliasToModule.end()) {
                const ModuleScope* targetMod = it->second;
                auto sIt = targetMod->exportedGenericStructs.find(member);
                if (sIt != targetMod->exportedGenericStructs.end()) {
                    return sIt->second;
                }
            }
        }
    }
    if (currentModuleScope_) {
        auto sIt = currentModuleScope_->genericStructs.find(name);
        if (sIt != currentModuleScope_->genericStructs.end()) {
            return sIt->second;
        }
    }
    auto it = genericStructs_.find(name);
    return it != genericStructs_.end() ? it->second : nullptr;
}

void TypeChecker::registerGenericEnum(const std::string& name, const ast::EnumDecl* decl) {
    genericEnums_[name] = decl;
    if (decl && currentModuleScope_) genericEnumModules_[decl] = currentModuleScope_;
}

const ast::EnumDecl* TypeChecker::findGenericEnum(const std::string& name) const {
    if (name.find("::") != std::string::npos) {
        size_t colonPos = name.find("::");
        std::string prefix = name.substr(0, colonPos);
        std::string member = name.substr(colonPos + 2);
        if (currentModuleScope_) {
            auto it = currentModuleScope_->aliasToModule.find(prefix);
            if (it != currentModuleScope_->aliasToModule.end()) {
                const ModuleScope* targetMod = it->second;
                auto eIt = targetMod->exportedGenericEnums.find(member);
                if (eIt != targetMod->exportedGenericEnums.end()) {
                    return eIt->second;
                }
            }
        }
    }
    if (currentModuleScope_) {
        auto it = currentModuleScope_->genericEnums.find(name);
        if (it != currentModuleScope_->genericEnums.end()) {
            return it->second;
        }
    }
    auto it = genericEnums_.find(name);
    return it != genericEnums_.end() ? it->second : nullptr;
}

void TypeChecker::registerTrait(const std::string& name, const ast::TraitDecl* decl) {
    traits_[name] = decl;
}

const ast::TraitDecl* TypeChecker::findTrait(const std::string& name) const {
    auto it = traits_.find(name);
    return it != traits_.end() ? it->second : nullptr;
}

void TypeChecker::registerTraitImpl(const std::string& targetTypeName, const std::string& traitName) {
    implementedTraits_[targetTypeName].insert(traitName);
}

bool TypeChecker::typeImplementsTrait(const std::string& targetTypeName, const std::string& traitName) const {
    auto it = implementedTraits_.find(targetTypeName);
    if (it != implementedTraits_.end() && it->second.count(traitName)) return true;
    return false;
}

static bool returnsOnAllPathsStmt(const ast::Stmt& stmt) {
    switch (stmt.kind) {
        case ast::StmtKind::Return:
            return true;
        case ast::StmtKind::Block: {
            auto& b = static_cast<const ast::BlockStmt&>(stmt);
            for (const auto& s : b.stmts) {
                if (s && returnsOnAllPathsStmt(*s)) return true;
            }
            return false;
        }
        case ast::StmtKind::If: {
            auto& i = static_cast<const ast::IfStmt&>(stmt);
            if (!i.elseBlock) return false;
            return returnsOnAllPathsStmt(*i.thenBlock) && returnsOnAllPathsStmt(*i.elseBlock);
        }
        case ast::StmtKind::Region: {
            auto& r = static_cast<const ast::RegionStmt&>(stmt);
            return r.body ? returnsOnAllPathsStmt(*r.body) : false;
        }
        case ast::StmtKind::TaskScope: {
            auto& ts = static_cast<const ast::TaskScopeStmt&>(stmt);
            return ts.body ? returnsOnAllPathsStmt(*ts.body) : false;
        }
        case ast::StmtKind::Match: {
            auto& m = static_cast<const ast::MatchStmt&>(stmt);
            if (m.cases.empty()) return false;
            for (const auto& c : m.cases) {
                if (!c.body || !returnsOnAllPathsStmt(*c.body)) return false;
            }
            return true;
        }
        case ast::StmtKind::Select: {
            auto& sel = static_cast<const ast::SelectStmt&>(stmt);
            if (!sel.hasDefault) return false;
            for (const auto& c : sel.cases) {
                bool cr = false;
                for (const auto& s : c.body) {
                    if (s && returnsOnAllPathsStmt(*s)) { cr = true; break; }
                }
                if (!cr) return false;
            }
            for (const auto& s : sel.defaultBody) {
                if (s && returnsOnAllPathsStmt(*s)) return true;
            }
            return false;
        }
        case ast::StmtKind::Switch: {
            auto& sw = static_cast<const ast::SwitchStmt&>(stmt);
            bool hasDefault = false;
            for (const auto& c : sw.cases) {
                if (!c.value) hasDefault = true;
                bool caseReturns = false;
                for (const auto& s : c.body) {
                    if (s && returnsOnAllPathsStmt(*s)) { caseReturns = true; break; }
                }
                if (!caseReturns) return false;
            }
            return hasDefault;
        }
        default:
            return false;
    }
}

static void collectReturnProvenancesLocal(const ast::Stmt& stmt, const TypeChecker& checker, ProvenanceSet& outProv) {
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
        for (const auto& s : static_cast<const BlockStmt&>(stmt).stmts) {
            if (s) collectReturnProvenancesLocal(*s, checker, outProv);
        }
    } else if (stmt.kind == StmtKind::If) {
        auto& i = static_cast<const IfStmt&>(stmt);
        if (i.thenBlock) collectReturnProvenancesLocal(*i.thenBlock, checker, outProv);
        if (i.elseBlock) collectReturnProvenancesLocal(*i.elseBlock, checker, outProv);
    } else if (stmt.kind == StmtKind::While) {
        auto& w = static_cast<const WhileStmt&>(stmt);
        if (w.body) collectReturnProvenancesLocal(*w.body, checker, outProv);
    } else if (stmt.kind == StmtKind::For) {
        auto& f = static_cast<const ForStmt&>(stmt);
        if (f.body) collectReturnProvenancesLocal(*f.body, checker, outProv);
    } else if (stmt.kind == StmtKind::Region) {
        auto& reg = static_cast<const RegionStmt&>(stmt);
        if (reg.body) collectReturnProvenancesLocal(*reg.body, checker, outProv);
    } else if (stmt.kind == StmtKind::TaskScope) {
        auto& ts = static_cast<const TaskScopeStmt&>(stmt);
        if (ts.body) collectReturnProvenancesLocal(*ts.body, checker, outProv);
    } else if (stmt.kind == StmtKind::Match) {
        auto& m = static_cast<const MatchStmt&>(stmt);
        for (const auto& c : m.cases) {
            if (c.body) collectReturnProvenancesLocal(*c.body, checker, outProv);
        }
    } else if (stmt.kind == StmtKind::ParallelFor) {
        auto& pf = static_cast<const ParallelForStmt&>(stmt);
        if (pf.body) collectReturnProvenancesLocal(*pf.body, checker, outProv);
    } else if (stmt.kind == StmtKind::Select) {
        auto& sel = static_cast<const SelectStmt&>(stmt);
        for (const auto& c : sel.cases) {
            for (const auto& s : c.body) if (s) collectReturnProvenancesLocal(*s, checker, outProv);
        }
        for (const auto& s : sel.defaultBody) if (s) collectReturnProvenancesLocal(*s, checker, outProv);
    }
}

void TypeChecker::collectByValueRecordDeps(const ast::TypeNode* node, const ModuleScope* modScope,
                                           std::vector<std::string>& outDeps) const {
    if (!node) return;
    switch (node->kind) {
        case TypeNodeKind::Reference:
        case TypeNodeKind::Handle:
        case TypeNodeKind::Slab:
        case TypeNodeKind::Task:
        case TypeNodeKind::Function:
        case TypeNodeKind::Primitive:
        case TypeNodeKind::Auto:
            return;
        case TypeNodeKind::Array: {
            auto& at = static_cast<const ArrayTypeNode&>(*node);
            if (!at.sizeExpr) return; // ArrayView slice does not embed elements by value
            collectByValueRecordDeps(at.elementType.get(), modScope, outDeps);
            return;
        }
        case TypeNodeKind::Tuple: {
            auto& tt = static_cast<const TupleTypeNode&>(*node);
            for (const auto& el : tt.elements) {
                collectByValueRecordDeps(el.get(), modScope, outDeps);
            }
            return;
        }
        case TypeNodeKind::Named: {
            auto& nt = static_cast<const NamedTypeNode&>(*node);
            if (nt.typeArgs.empty()) {
                const Type* ty = nullptr;
                if (nt.name.find("::") != std::string::npos && modScope) {
                    size_t colonPos = nt.name.find("::");
                    auto mit = modScope->aliasToModule.find(nt.name.substr(0, colonPos));
                    if (mit != modScope->aliasToModule.end()) {
                        auto tit = mit->second->exportedTypes.find(nt.name.substr(colonPos + 2));
                        if (tit != mit->second->exportedTypes.end()) ty = tit->second;
                    }
                } else {
                    if (modScope) {
                        auto tit = modScope->types.find(nt.name);
                        if (tit != modScope->types.end()) ty = tit->second;
                    }
                    if (!ty) ty = tc_.findRecord(nt.name);
                    if (!ty) ty = tc_.findEnum(nt.name);
                }
                if (ty) {
                    if (ty->isRecord()) outDeps.push_back(ty->structName);
                    else if (ty->isEnum()) outDeps.push_back(ty->enumName);
                }
            }
            return;
        }
    }
}

const Type* TypeChecker::finalizeRecordType(ast::StructDecl& sd) {
    checkStructCAbi(sd);
    auto thisTy = const_cast<Type*>(tc_.findRecord(sd.name));
    if (!thisTy) return nullptr;

    std::vector<StructFieldType> fieldTypes;
    if (thisTy->baseClass) {
        for (const auto& bf : thisTy->baseClass->structFields) {
            fieldTypes.push_back(bf);
        }
    }

    std::unordered_set<std::string> seenOwnFields;
    for (auto& f : sd.fields) {
        if (!seenOwnFields.insert(f.name).second) {
            diag_.report(f.loc, Severity::Error,
                         "duplicate field '" + f.name + "' in struct '" + sd.name + "'");
        }
        auto fTy = resolveType(*f.type);
        if (fTy && fTy->isVoid()) {
            diag_.report(f.loc, Severity::Error,
                         "field '" + f.name + "' cannot be of type 'void'");
        }
        if (fTy && fTy->isRecord() && fTy->structName == sd.name) {
            diag_.report(f.loc, Severity::Error,
                         "recursive struct definition: struct '" + sd.name +
                         "' cannot contain itself by value");
        }
        fieldTypes.push_back(StructFieldType{
            .name = f.name,
            .type = fTy,
            .isConst = f.isConst,
            .isCold = f.isCold,
            .access = static_cast<int>(f.access),
            .definingClass = sd.name,
        });
    }

    bool poly = (thisTy->baseClass && thisTy->baseClass->isPolymorphic);
    if (sd.destructor && sd.destructor->isVirtual) poly = true;
    for (const auto& m : sd.methods) {
        if (m.isVirtual || m.isOverride) poly = true;
    }
    thisTy->isPolymorphic = poly;

    if (poly && (!thisTy->baseClass || !thisTy->baseClass->isPolymorphic)) {
        StructFieldType vptr;
        vptr.name = "_vptr";
        vptr.definingClass = sd.name;
        vptr.type = tc_.getReference(tc_.getI8());
        vptr.offset = 0;
        vptr.size = 8;
        vptr.alignment = 8;
        vptr.isConst = false;
        vptr.isCold = false;
        vptr.access = 0;
        fieldTypes.insert(fieldTypes.begin(), vptr);
    }

    tc_.getClass(sd.name, std::move(fieldTypes), static_cast<int>(sd.layout),
                 sd.baseClasses.empty() ? "" : sd.baseClasses[0].name,
                 sd.isClass, sd.isInterface);

    thisTy->methods.clear();
    thisTy->constructors.clear();

    int nextVtableSlot = 0;
    if (thisTy->baseClass) {
        thisTy->vtable = thisTy->baseClass->vtable;
        nextVtableSlot = static_cast<int>(thisTy->vtable.size());
    }

    std::unordered_map<std::string, bool> pureVirtuals;
    if (thisTy->baseClass) {
        for (const auto& bm : thisTy->baseClass->methods) {
            if (bm.isPureVirtual) {
                pureVirtuals[bm.name] = true;
            }
        }
    }

    for (auto& m : sd.methods) {
        auto retTy = resolveType(*m.returnType);
        if (retTy && retTy->hasResourceOwningClass()) {
            diag_.report(m.loc, Severity::Error,
                         "cannot return resource-owning class '" +
                         retTy->structName +
                         "' by value; return/move semantics are not supported in this release");
        }
        std::vector<const Type*> paramTypes;
        std::vector<std::string> paramNames;
        std::vector<const ast::Expr*> defaultArgs;
        bool seenDefault = false;
        for (auto& p : m.params) {
            auto pTy = resolveType(*p.type);
            if (pTy && pTy->isVoid()) {
                diag_.report(p.loc, Severity::Error,
                             "parameter '" + p.name + "' cannot be of type 'void'");
            }
            if (p.isArray) pTy = tc_.getArrayView(pTy, p.isConst);
            if (pTy && pTy->hasResourceOwningClass()) {
                diag_.report(p.loc, Severity::Error,
                             "cannot pass resource-owning class '" +
                             pTy->structName + "' by value; pass by reference instead");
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
            paramTypes.push_back(pTy);
            paramNames.push_back(p.name);
        }

        int vSlot = -1;
        bool isVirt = m.isVirtual;

        const MethodType* baseMethod = thisTy->baseClass ? thisTy->baseClass->findMethod(m.name) : nullptr;
        if (m.isOverride) {
            if (!baseMethod || !baseMethod->isVirtual) {
                diag_.report(m.loc, Severity::Error,
                             "method '" + m.name + "' marked 'override' does not override any virtual base class method");
            } else {
                isVirt = true;
                vSlot = baseMethod->vtableSlot;
                pureVirtuals.erase(m.name);
            }
        } else if (baseMethod && baseMethod->isVirtual) {
            isVirt = true;
            vSlot = baseMethod->vtableSlot;
            pureVirtuals.erase(m.name);
        } else if (isVirt) {
            vSlot = nextVtableSlot++;
        }

        if (m.isPureVirtual) {
            pureVirtuals[m.name] = true;
            thisTy->isAbstract = true;
        }

        if (isVirt && vSlot >= 0) {
            if (vSlot >= static_cast<int>(thisTy->vtable.size())) {
                thisTy->vtable.resize(vSlot + 1);
            }
            thisTy->vtable[vSlot] = m.isPureVirtual ? "" : mangleMethodName(sd.name, m.name, m.params.size());
        }

        thisTy->methods.push_back(MethodType{
            .name = m.name,
            .definingClass = sd.name,
            .returnType = retTy,
            .paramTypes = std::move(paramTypes),
            .paramNames = std::move(paramNames),
            .defaultArgs = std::move(defaultArgs),
            .isConst = m.isConst,
            .isVirtual = isVirt,
            .isOverride = m.isOverride,
            .isPureVirtual = m.isPureVirtual,
            .isAsync = m.isAsync,
            .isUnsafe = m.isUnsafe,
            .vtableSlot = vSlot,
            .access = static_cast<int>(m.access),
            .paramBorrowsStoredInThis = {},
        });
    }

    // Transitive, fail-closed fixed-point inference of `paramBorrowsStoredInThis`
    // across local copies, branches, loops, and `this.<helper>(...)` calls (Bugs #2–#4).
    {
        auto isBorrowableParamTy = [](const Type* t) {
            return t && (t->isReference() || t->isArrayView() || t->isPointer() || t->canContainBorrow());
        };
        auto isThisExpr = [](const ast::Expr* e) {
            if (!e) return false;
            if (e->kind == ExprKind::This) return true;
            if (e->kind == ExprKind::Identifier && static_cast<const IdentifierExpr*>(e)->name == "this") return true;
            if (e->kind == ExprKind::Unary && static_cast<const UnaryExpr*>(e)->op == UnaryOp::Deref) {
                const auto* op = static_cast<const UnaryExpr*>(e)->operand.get();
                return op && (op->kind == ExprKind::This ||
                              (op->kind == ExprKind::Identifier && static_cast<const IdentifierExpr*>(op)->name == "this"));
            }
            return false;
        };
        auto isThisTarget = [&](const ast::Expr* e) {
            const ast::Expr* cur = e;
            while (cur) {
                if (cur->kind == ExprKind::Field) cur = static_cast<const FieldExpr*>(cur)->object.get();
                else if (cur->kind == ExprKind::Index) cur = static_cast<const IndexExpr*>(cur)->array.get();
                else if (cur->kind == ExprKind::TupleIndex) cur = static_cast<const TupleIndexExpr*>(cur)->tuple.get();
                else break;
            }
            return isThisExpr(cur);
        };
        auto isThisFieldTarget = [&](const ast::Expr* e) {
            return e && (e->kind == ExprKind::Field || e->kind == ExprKind::Index || e->kind == ExprKind::TupleIndex) &&
                   isThisTarget(e);
        };

        std::vector<size_t> mIndices;
        mIndices.reserve(sd.methods.size());
        for (size_t i = 0; i < sd.methods.size(); ++i) {
            size_t found = thisTy->methods.size();
            for (size_t j = thisTy->methods.size(); j > 0; --j) {
                auto& mt = thisTy->methods[j - 1];
                if (mt.definingClass == sd.name && mt.name == sd.methods[i].name &&
                    mt.paramTypes.size() == sd.methods[i].params.size()) {
                    found = j - 1;
                    break;
                }
            }
            mIndices.push_back(found);
        }

        std::vector<std::set<int>> storedSets(sd.methods.size());
        auto collectHelperParams = [&](const std::string& hName, size_t argCount) -> std::set<int> {
            std::set<int> res;
            bool matchedAny = false;
            bool unknownOrOpaque = false;
            for (size_t k = 0; k < sd.methods.size(); ++k) {
                if (sd.methods[k].name != hName) continue;
                matchedAny = true;
                if (!sd.methods[k].body || sd.methods[k].isPureVirtual) {
                    unknownOrOpaque = true;
                    continue;
                }
                if (sd.methods[k].params.size() == argCount) {
                    for (int p : storedSets[k]) res.insert(p);
                }
            }
            if (!matchedAny || unknownOrOpaque) {
                // Fail closed on opaque/external/pure-virtual helper calls on `this`.
                for (size_t a = 0; a < argCount; ++a) res.insert(static_cast<int>(a));
            }
            return res;
        };

        bool changed = true;
        int outerIters = 0;
        while (changed && outerIters++ < 64) {
            changed = false;
            for (size_t mi = 0; mi < sd.methods.size(); ++mi) {
                const auto& m = sd.methods[mi];
                size_t mtIdx = mIndices[mi];
                if (m.isConst || !m.body || mtIdx >= thisTy->methods.size()) continue;
                const auto& mt = thisTy->methods[mtIdx];

                std::unordered_map<std::string, std::set<int>> varToParams;
                for (size_t pi = 0; pi < mt.paramNames.size(); ++pi) {
                    const Type* pTy = (pi < mt.paramTypes.size()) ? mt.paramTypes[pi] : nullptr;
                    if (isBorrowableParamTy(pTy)) {
                        varToParams[mt.paramNames[pi]].insert(static_cast<int>(pi));
                    }
                }

                std::function<void(const ast::Expr*, std::set<int>&)> gatherExprParams =
                    [&](const ast::Expr* e, std::set<int>& out) {
                    if (!e) return;
                    switch (e->kind) {
                        case ExprKind::Identifier: {
                            auto it = varToParams.find(static_cast<const IdentifierExpr*>(e)->name);
                            if (it != varToParams.end()) out.insert(it->second.begin(), it->second.end());
                            break;
                        }
                        case ExprKind::Index: {
                            auto& ix = static_cast<const IndexExpr*>(e)->array;
                            gatherExprParams(ix.get(), out);
                            break;
                        }
                        case ExprKind::Field:
                            gatherExprParams(static_cast<const FieldExpr*>(e)->object.get(), out);
                            break;
                        case ExprKind::TupleIndex:
                            gatherExprParams(static_cast<const TupleIndexExpr*>(e)->tuple.get(), out);
                            break;
                        case ExprKind::Unary: {
                            auto& u = static_cast<const UnaryExpr&>(*e);
                            if (u.op == UnaryOp::AddrOf || u.op == UnaryOp::Deref) {
                                gatherExprParams(u.operand.get(), out);
                            }
                            break;
                        }
                        case ExprKind::Cast:
                            gatherExprParams(static_cast<const CastExpr*>(e)->operand.get(), out);
                            break;
                        case ExprKind::Ternary: {
                            auto& t = static_cast<const TernaryExpr&>(*e);
                            gatherExprParams(t.thenExpr.get(), out);
                            gatherExprParams(t.elseExpr.get(), out);
                            break;
                        }
                        case ExprKind::CompoundInit:
                            for (const auto& f : static_cast<const CompoundInitExpr*>(e)->fields)
                                gatherExprParams(f.value.get(), out);
                            break;
                        case ExprKind::ArrayInit:
                            for (const auto& el : static_cast<const ArrayInitExpr*>(e)->elements)
                                gatherExprParams(el.get(), out);
                            break;
                        case ExprKind::Tuple:
                            for (const auto& el : static_cast<const TupleExpr*>(e)->elements)
                                gatherExprParams(el.get(), out);
                            break;
                        case ExprKind::Binary: {
                            auto& b = static_cast<const BinaryExpr&>(*e);
                            if (b.op == BinaryOp::Add || b.op == BinaryOp::Sub) {
                                gatherExprParams(b.lhs.get(), out);
                                gatherExprParams(b.rhs.get(), out);
                            }
                            break;
                        }
                        case ExprKind::MethodCall: {
                            auto& mc = static_cast<const MethodCallExpr&>(*e);
                            gatherExprParams(mc.object.get(), out);
                            for (const auto& a : mc.args) gatherExprParams(a.get(), out);
                            break;
                        }
                        case ExprKind::Call: {
                            auto& c = static_cast<const CallExpr&>(*e);
                            for (const auto& a : c.args) gatherExprParams(a.get(), out);
                            break;
                        }
                        default:
                            break;
                    }
                };

                bool localChanged = true;
                int localIters = 0;
                std::function<void(const ast::Stmt&)> scanStmt = [&](const ast::Stmt& st) {
                    auto handleExprSideEffects = [&](const ast::Expr* e) {
                        if (!e) return;
                        if (e->kind == ExprKind::Assign) {
                            const auto& ae = static_cast<const AssignExpr&>(*e);
                            std::set<int> rhsP;
                            gatherExprParams(ae.value.get(), rhsP);
                            if (isThisFieldTarget(ae.target.get())) {
                                for (int p : rhsP) {
                                    if (storedSets[mi].insert(p).second) changed = true;
                                }
                            } else if (ae.target && ae.target->kind == ExprKind::Identifier) {
                                const std::string& lName = static_cast<const IdentifierExpr&>(*ae.target).name;
                                auto& slot = varToParams[lName];
                                size_t before = slot.size();
                                slot.insert(rhsP.begin(), rhsP.end());
                                if (slot.size() > before) localChanged = true;
                            } else if (ae.target && (ae.target->kind == ExprKind::Field || ae.target->kind == ExprKind::Index)) {
                                // Propagate alias flows into local struct/array fields conservatively.
                                const ast::Expr* root = ae.target.get();
                                while (root) {
                                    if (root->kind == ExprKind::Field) root = static_cast<const FieldExpr*>(root)->object.get();
                                    else if (root->kind == ExprKind::Index) root = static_cast<const IndexExpr*>(root)->array.get();
                                    else break;
                                }
                                if (root && root->kind == ExprKind::Identifier) {
                                    auto& slot = varToParams[static_cast<const IdentifierExpr*>(root)->name];
                                    size_t before = slot.size();
                                    slot.insert(rhsP.begin(), rhsP.end());
                                    if (slot.size() > before) localChanged = true;
                                }
                            }
                        } else if (e->kind == ExprKind::MethodCall) {
                            const auto& mc = static_cast<const MethodCallExpr&>(*e);
                            if (isThisExpr(mc.object.get())) {
                                auto hParams = collectHelperParams(mc.methodName, mc.args.size());
                                for (int hp : hParams) {
                                    if (hp >= 0 && hp < static_cast<int>(mc.args.size())) {
                                        std::set<int> aP;
                                        gatherExprParams(mc.args[hp].get(), aP);
                                        for (int p : aP) {
                                            if (storedSets[mi].insert(p).second) changed = true;
                                        }
                                    }
                                }
                            }
                            for (const auto& a : mc.args) {
                                if (a && (a->kind == ExprKind::Assign || a->kind == ExprKind::MethodCall || a->kind == ExprKind::Call)) {
                                    // Nested side effects are handled defensively below by recursion.
                                }
                            }
                        } else if (e->kind == ExprKind::Call) {
                            const auto& ce = static_cast<const CallExpr&>(*e);
                            bool passesThis = false;
                            for (const auto& a : ce.args) {
                                if (isThisExpr(a.get()) ||
                                    (a && a->kind == ExprKind::Unary &&
                                     static_cast<const UnaryExpr*>(a.get())->op == UnaryOp::AddrOf &&
                                     isThisTarget(static_cast<const UnaryExpr*>(a.get())->operand.get()))) {
                                    passesThis = true;
                                    break;
                                }
                            }
                            if (passesThis) {
                                // Fail closed: free function receiving `this` may store any borrowable arg into `this`.
                                for (const auto& a : ce.args) {
                                    if (isThisExpr(a.get())) continue;
                                    std::set<int> aP;
                                    gatherExprParams(a.get(), aP);
                                    for (int p : aP) {
                                        if (storedSets[mi].insert(p).second) changed = true;
                                    }
                                }
                            }
                        }
                    };
                    std::function<void(const ast::Expr*)> walkExpr = [&](const ast::Expr* e) {
                        if (!e) return;
                        handleExprSideEffects(e);
                        switch (e->kind) {
                            case ExprKind::Binary:
                                walkExpr(static_cast<const BinaryExpr*>(e)->lhs.get());
                                walkExpr(static_cast<const BinaryExpr*>(e)->rhs.get());
                                break;
                            case ExprKind::Unary:
                                walkExpr(static_cast<const UnaryExpr*>(e)->operand.get());
                                break;
                            case ExprKind::Assign:
                                walkExpr(static_cast<const AssignExpr*>(e)->value.get());
                                break;
                            case ExprKind::Call:
                                for (const auto& a : static_cast<const CallExpr*>(e)->args) walkExpr(a.get());
                                break;
                            case ExprKind::MethodCall:
                                walkExpr(static_cast<const MethodCallExpr*>(e)->object.get());
                                for (const auto& a : static_cast<const MethodCallExpr*>(e)->args) walkExpr(a.get());
                                break;
                            case ExprKind::Ternary:
                                walkExpr(static_cast<const TernaryExpr*>(e)->condition.get());
                                walkExpr(static_cast<const TernaryExpr*>(e)->thenExpr.get());
                                walkExpr(static_cast<const TernaryExpr*>(e)->elseExpr.get());
                                break;
                            default:
                                break;
                        }
                    };
                    switch (st.kind) {
                        case StmtKind::Block:
                            for (const auto& ch : static_cast<const BlockStmt&>(st).stmts) scanStmt(*ch);
                            break;
                        case StmtKind::VarDecl: {
                            const auto& vd = static_cast<const VarDeclStmt&>(st);
                            walkExpr(vd.initializer.get());
                            std::set<int> initP;
                            gatherExprParams(vd.initializer.get(), initP);
                            if (!initP.empty()) {
                                auto& slot = varToParams[vd.name];
                                size_t before = slot.size();
                                slot.insert(initP.begin(), initP.end());
                                if (slot.size() > before) localChanged = true;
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
                            const auto& ifs = static_cast<const IfStmt&>(st);
                            walkExpr(ifs.condition.get());
                            if (ifs.thenBlock) scanStmt(*ifs.thenBlock);
                            if (ifs.elseBlock) scanStmt(*ifs.elseBlock);
                            break;
                        }
                        case StmtKind::While: {
                            const auto& ws = static_cast<const WhileStmt&>(st);
                            walkExpr(ws.condition.get());
                            if (ws.body) scanStmt(*ws.body);
                            break;
                        }
                        case StmtKind::For: {
                            const auto& fs = static_cast<const ForStmt&>(st);
                            if (fs.init) scanStmt(*fs.init);
                            walkExpr(fs.condition.get());
                            walkExpr(fs.increment.get());
                            if (fs.body) scanStmt(*fs.body);
                            break;
                        }
                        case StmtKind::Switch: {
                            const auto& sw = static_cast<const SwitchStmt&>(st);
                            walkExpr(sw.condition.get());
                            for (const auto& c : sw.cases)
                                for (const auto& cs : c.body) scanStmt(*cs);
                            break;
                        }
                        case StmtKind::Match: {
                            const auto& ms = static_cast<const MatchStmt&>(st);
                            walkExpr(ms.expr.get());
                            for (const auto& arm : ms.cases)
                                if (arm.body) scanStmt(*arm.body);
                            break;
                        }
                        case StmtKind::Defer:
                            if (static_cast<const DeferStmt&>(st).body)
                                scanStmt(*static_cast<const DeferStmt&>(st).body);
                            break;
                        case StmtKind::Region:
                            if (static_cast<const RegionStmt&>(st).body)
                                scanStmt(*static_cast<const RegionStmt&>(st).body);
                            break;
                        default:
                            break;
                    }
                };
                while (localChanged && localIters++ < 16) {
                    localChanged = false;
                    scanStmt(*m.body);
                }
            }
        }
        for (size_t mi = 0; mi < sd.methods.size(); ++mi) {
            size_t mtIdx = mIndices[mi];
            if (mtIdx < thisTy->methods.size() && !storedSets[mi].empty()) {
                thisTy->methods[mtIdx].paramBorrowsStoredInThis.assign(storedSets[mi].begin(), storedSets[mi].end());
            }
        }
    }

    if (!pureVirtuals.empty()) {
        thisTy->isAbstract = true;
    }

    for (auto& c : sd.constructors) {
        std::vector<const Type*> cParamTypes;
        std::vector<std::string> cParamNames;
        for (auto& p : c.params) {
            auto pTy = resolveType(*p.type);
            if (pTy && pTy->isVoid()) {
                diag_.report(p.loc, Severity::Error,
                             "parameter '" + p.name + "' cannot be of type 'void'");
            }
            if (p.isArray) pTy = tc_.getArrayView(pTy, p.isConst);
            if (pTy && pTy->hasResourceOwningClass()) {
                diag_.report(p.loc, Severity::Error,
                             "cannot pass resource-owning class '" +
                             pTy->structName + "' by value; pass by reference instead");
            }
            cParamTypes.push_back(pTy);
            cParamNames.push_back(p.name);
        }
        thisTy->constructors.push_back(ConstructorType{
            .paramTypes = std::move(cParamTypes),
            .paramNames = std::move(cParamNames),
            .access = static_cast<int>(c.access),
        });
    }

    if (sd.destructor) {
        thisTy->destructor = std::make_unique<DestructorType>(DestructorType{
            .isVirtual = sd.destructor->isVirtual,
            .access = static_cast<int>(sd.destructor->access),
        });
    }

    return thisTy;
}

void TypeChecker::checkGlobalConstDecl(ast::ConstDecl& cd, const ModuleScope* /*modScope*/) {
    auto ty = resolveType(*cd.type);
    if (!cd.value) {
        diag_.report(cd.loc, Severity::Error, "constant '" + cd.name + "' requires an initializer");
        return;
    }
    if (ty && ty->isStruct() && cd.value->kind == ExprKind::CompoundInit) {
        auto& cie = static_cast<CompoundInitExpr&>(*cd.value);
        if (!cie.type) setExprType(&cie, ty);
    }
    const Type* valTy = checkExpr(*cd.value);
    if (!valTy || !ty) return;
    adaptOptionOrResultExpr(cd.value.get(), valTy, ty);
    bool isNullToPtr = ty->isPointer() && cd.value->kind == ExprKind::IntLiteral &&
                       static_cast<const IntLiteralExpr&>(*cd.value).value == 0;
    bool ok = (*valTy == *ty || valTy->isImplicitlyConvertibleTo(*ty) || isNullToPtr);
    if (!ok && ty->isArray() && valTy->isArray() && *ty->elementType == *valTy->elementType &&
        (ty->arraySize < 0 || valTy->arraySize <= ty->arraySize)) {
        ok = true;
    }
    if (!ok) {
        diag_.report(cd.value->loc, Severity::Error,
                     "cannot initialize constant " + ty->toString() + " with " + valTy->toString());
    }
    ProvenanceSet valProv = getExprProvenance(cd.value.get());
    std::string reason;
    if (!canAssignProvenance(valProv, 0, /*isDestGlobal=*/true, reason)) {
        diag_.report(cd.value->loc, Severity::Error, reason);
    }
}

void TypeChecker::checkGlobalVarDecl(ast::GlobalVarDecl& gv, const ModuleScope* /*modScope*/) {
    const Symbol* sym = syms_.lookup(gv.name);
    const Type* varTy = sym ? sym->type : resolveType(*gv.type);
    if (!varTy || !gv.initializer) return;
    if (varTy->hasNonTrivialDestructor() && !isRValue(gv.initializer.get())) {
        std::string typeName = varTy->isEnum() ? varTy->enumName : varTy->structName;
        std::string srcName = (gv.initializer->kind == ExprKind::Identifier) ? static_cast<IdentifierExpr&>(*gv.initializer).name : "value";
        diag_.report(gv.loc, Severity::Error,
                     "cannot copy resource-owning class '" + typeName + "'; use 'move(" + srcName + ")' to transfer ownership");
    }
    if (varTy->isStruct() && gv.initializer->kind == ExprKind::CompoundInit) {
        auto& cie = static_cast<CompoundInitExpr&>(*gv.initializer);
        if (!cie.type) setExprType(&cie, varTy);
    }
    const Type* initTy = checkExpr(*gv.initializer);
    if (!initTy) return;
    adaptOptionOrResultExpr(gv.initializer.get(), initTy, varTy);
    bool isNullToPtr = varTy->isPointer() && gv.initializer->kind == ExprKind::IntLiteral &&
                       static_cast<const IntLiteralExpr&>(*gv.initializer).value == 0;
    bool canInit = initTy->isImplicitlyConvertibleTo(*varTy) || isNullToPtr;
    if (!canInit && varTy->isArray() && initTy->isArrayView() &&
        varTy->elementType && initTy->elementType && *varTy->elementType == *initTy->elementType &&
        (!initTy->isConst || varTy->isConst ||
         (gv.initializer->kind == ExprKind::StringLiteral &&
          (varTy->elementType->kind == TypeKind::U8 || varTy->elementType->kind == TypeKind::I8)))) {
        canInit = true;
    }
    if (!canInit && varTy->isSlab() && gv.initializer->kind == ExprKind::Construct) {
        canInit = true;
    }
    if (!canInit) {
        diag_.report(gv.initializer->loc, Severity::Error,
                     "cannot initialize " + varTy->toString() + " with " + initTy->toString());
    }
    if (varTy->isArray() && gv.initializer->kind == ExprKind::ArrayInit) {
        auto* aInit = static_cast<const ArrayInitExpr*>(gv.initializer.get());
        if (varTy->arraySize >= 0 && static_cast<int64_t>(aInit->elements.size()) > varTy->arraySize) {
            diag_.report(gv.initializer->loc, Severity::Error,
                         "excess elements in array initializer: expected at most " +
                         std::to_string(varTy->arraySize) + ", got " + std::to_string(aInit->elements.size()));
        }
    }
    ProvenanceSet initProv = getExprProvenance(gv.initializer.get());
    std::string reason;
    if (!canAssignProvenance(initProv, 0, /*isDestGlobal=*/true, reason)) {
        diag_.report(gv.initializer->loc, Severity::Error, reason);
    }
}

const Type* TypeChecker::instantiateGenericStruct(
    const ast::StructDecl& tmpl,
    const std::vector<const Type*>& typeArgs,
    SourceLocation loc) {

    if (++genericInstDepth_ > MAX_GENERIC_DEPTH) {
        diag_.report(loc, Severity::Error,
                     "generic struct instantiation depth exceeded maximum limit (" +
                     std::to_string(MAX_GENERIC_DEPTH) + ") involving '" + tmpl.name + "'");
        --genericInstDepth_;
        return tc_.getI32();
    }
    struct InstDepthGuard { int& d; ~InstDepthGuard() { --d; } } depthGuard{genericInstDepth_};

    if (typeArgs.size() != tmpl.typeParams.size()) {
        diag_.report(loc, Severity::Error,
            "generic struct '" + tmpl.name + "' expects " +
            std::to_string(tmpl.typeParams.size()) + " type arguments, got " +
            std::to_string(typeArgs.size()));
        return tc_.getI32();
    }

    // Validate trait bounds on type parameters
    for (const auto& bound : tmpl.traitBounds) {
        auto it = std::find(tmpl.typeParams.begin(), tmpl.typeParams.end(), bound.first);
        if (it != tmpl.typeParams.end()) {
            size_t idx = std::distance(tmpl.typeParams.begin(), it);
            const Type* argTy = typeArgs[idx];
            std::string argName = argTy ? (argTy->isRecord() ? argTy->structName : argTy->toString()) : "";
            if (!typeImplementsTrait(argName, bound.second)) {
                diag_.report(loc, Severity::Error,
                    "type '" + argName + "' does not satisfy trait bound '" + bound.second +
                    "' required by struct '" + tmpl.name + "'");
            }
        }
    }

    // Reuse cached specialization before cloning; MAX_GENERIC_DEPTH guards recursive templates.
    std::string mangledName = Monomorphizer::mangleSpecialization(tmpl.name, typeArgs);
    auto existing = tc_.findRecord(mangledName);
    if (existing) return existing;

    const ModuleScope* savedModScope = currentModuleScope_;
    const Type* savedRec = currentRecord_;
    bool savedConstMethod = isCurrentMethodConst_;
    auto modIt = genericStructModules_.find(&tmpl);
    if (modIt != genericStructModules_.end() && modIt->second) {
        currentModuleScope_ = modIt->second;
    }
    currentRecord_ = nullptr;
    isCurrentMethodConst_ = false;

    TypeSubstMap subst;
    std::vector<TypePtr> ownedNodes;
    for (size_t i = 0; i < tmpl.typeParams.size(); ++i) {
        auto node = Monomorphizer::typeToASTTypeNode(typeArgs[i], loc);
        subst[tmpl.typeParams[i]] = node.get();
        ownedNodes.push_back(std::move(node));
    }

    auto specializedStruct = Monomorphizer::monomorphizeStruct(tmpl, mangledName, subst);
    std::string baseClassName = specializedStruct->baseClasses.empty() ? "" : specializedStruct->baseClasses[0].name;

    tc_.getClass(mangledName, {}, static_cast<int>(specializedStruct->layout),
                 baseClassName, specializedStruct->isClass, specializedStruct->isInterface);

    auto mutRecTy = const_cast<Type*>(tc_.findRecord(mangledName));
    if (!baseClassName.empty() && mutRecTy) {
        mutRecTy->baseClass = tc_.findRecord(baseClassName);
        if (!mutRecTy->baseClass) {
            mutRecTy->baseClass = resolveNamedType(baseClassName, specializedStruct->baseClasses[0].loc);
        }
    }

    const Type* recTy = finalizeRecordType(*specializedStruct);

    currentModuleScope_ = savedModScope;
    currentRecord_ = savedRec;
    isCurrentMethodConst_ = savedConstMethod;

    if (activeProgram_) {
        activeProgram_->decls.push_back(std::move(specializedStruct));
    } else {
        ownedMonomorphizedStructs_.push_back(std::move(specializedStruct));
    }

    instantiatedStructTypes_[mangledName] = recTy;
    return recTy;
}

const Type* TypeChecker::instantiateGenericFunction(
    const ast::FunctionDecl& tmpl,
    const std::vector<const Type*>& typeArgs,
    SourceLocation loc,
    std::string& outMangledName) {

    if (++genericInstDepth_ > MAX_GENERIC_DEPTH) {
        diag_.report(loc, Severity::Error,
                     "generic function instantiation depth exceeded maximum limit (" +
                     std::to_string(MAX_GENERIC_DEPTH) + ") involving '" + tmpl.name + "'");
        --genericInstDepth_;
        return tc_.getI32();
    }
    struct InstDepthGuard { int& d; ~InstDepthGuard() { --d; } } depthGuard{genericInstDepth_};

    if (typeArgs.size() != tmpl.typeParams.size()) {
        diag_.report(loc, Severity::Error,
            "generic function '" + tmpl.name + "' expects " +
            std::to_string(tmpl.typeParams.size()) + " type arguments, got " +
            std::to_string(typeArgs.size()));
        return tc_.getI32();
    }

    // Validate trait bounds
    for (const auto& bound : tmpl.traitBounds) {
        auto it = std::find(tmpl.typeParams.begin(), tmpl.typeParams.end(), bound.first);
        if (it != tmpl.typeParams.end()) {
            size_t idx = std::distance(tmpl.typeParams.begin(), it);
            const Type* argTy = typeArgs[idx];
            std::string argName = argTy ? (argTy->isRecord() ? argTy->structName : argTy->toString()) : "";
            if (!typeImplementsTrait(argName, bound.second)) {
                diag_.report(loc, Severity::Error,
                    "type '" + argName + "' does not satisfy trait bound '" + bound.second +
                    "' required by function '" + tmpl.name + "'");
            }
        }
    }

    std::string mangledName = Monomorphizer::mangleSpecialization(tmpl.name, typeArgs);
    outMangledName = mangledName;

    // Return cached signature immediately, re-declaring the global symbol if a new
    // module's symbol table does not yet contain the specialization.
    auto it = instantiatedFunctionTypes_.find(mangledName);
    if (it != instantiatedFunctionTypes_.end()) {
        if (!syms_.lookup(mangledName)) {
            Symbol cachedSym{
                .name = mangledName,
                .mangledName = mangledName,
                .type = it->second,
                .isConst = true,
                .isFunction = true,
                .isParameter = false,
                .isPublic = tmpl.isPublic,
                .isGlobal = true,
                .isAsync = tmpl.isAsync,
                .isUnsafe = tmpl.isUnsafe,
                .loc = loc,
            };
            syms_.declareGlobal(mangledName, std::move(cachedSym));
        }
        return it->second;
    }

    // Save & isolate caller context while instantiating generic template body in its own module
    const ModuleScope* savedModScope = currentModuleScope_;
    auto savedFunc = currentFunctionName_;
    auto savedRet = currentFuncReturnType_;
    const Type* savedRec = currentRecord_;
    bool savedConstMethod = isCurrentMethodConst_;
    int savedLoopDepth = loopDepth_;
    int savedSwitchDepth = switchDepth_;
    auto savedLoopEntryDepths = loopEntryDepths_;
    size_t savedPforDepth = parallelLoopScopeDepth_;
    int savedTaskDepth = taskScopeDepth_;
    auto savedActiveRegions = activeRegionIds_;
    auto savedLambdas = std::move(activeLambdaStack_);
    auto savedRedVars = activeReductionVars_;
    auto savedIndVars = parallelLoopInductionVars_;
    auto savedPforWrites = parallelLoopWrittenArrays_;
    auto savedPforReads = parallelLoopReadArrays_;
    auto savedPforBaseReads = parallelLoopBaseReadOwner_;
    auto savedPforBaseWrites = parallelLoopBaseWriteOwner_;
    auto savedPforDisjointSlices = parallelLoopDisjointSliceRoot_;
    auto savedTaskScopes = std::move(taskScopeStack_);

    auto modIt = genericFuncModules_.find(&tmpl);
    if (modIt != genericFuncModules_.end() && modIt->second) {
        currentModuleScope_ = modIt->second;
    }
    currentRecord_ = nullptr;
    isCurrentMethodConst_ = false;
    loopDepth_ = 0;
    switchDepth_ = 0;
    loopEntryDepths_.clear();
    parallelLoopScopeDepth_ = 0;
    taskScopeDepth_ = 0;
    activeRegionIds_.clear();
    activeLambdaStack_.clear();
    activeReductionVars_.clear();
    parallelLoopInductionVars_.clear();
    parallelLoopWrittenArrays_.clear();
    parallelLoopReadArrays_.clear();
    parallelLoopBaseReadOwner_.clear();
    parallelLoopBaseWriteOwner_.clear();
    parallelLoopDisjointSliceRoot_.clear();
    taskScopeStack_.clear();

    TypeSubstMap subst;
    std::vector<TypePtr> ownedNodes;
    for (size_t i = 0; i < tmpl.typeParams.size(); ++i) {
        auto node = Monomorphizer::typeToASTTypeNode(typeArgs[i], loc);
        subst[tmpl.typeParams[i]] = node.get();
        ownedNodes.push_back(std::move(node));
    }

    auto specializedFn = Monomorphizer::monomorphizeFunction(tmpl, mangledName, subst);
    checkFunctionCAbi(*specializedFn);

    auto retTy = resolveType(*specializedFn->returnType);
    if (retTy && retTy->hasResourceOwningClass()) {
        diag_.report(specializedFn->loc, Severity::Error,
                     "cannot return resource-owning class '" +
                     retTy->structName +
                     "' by value; return/move semantics are not supported in this release");
    }

    std::vector<const Type*> paramTys;
    std::vector<const ast::Expr*> defaultArgs;
    bool seenDefault = false;
    for (auto& p : specializedFn->params) {
        auto pTy = resolveType(*p.type);
        if (pTy && pTy->isVoid()) {
            diag_.report(p.loc, Severity::Error,
                         "parameter '" + p.name + "' cannot be of type 'void'");
        }
        if (pTy && pTy->hasResourceOwningClass()) {
            diag_.report(p.loc, Severity::Error,
                         "cannot pass resource-owning class '" +
                         pTy->structName + "' by value; pass by reference instead");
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
        if (p.isArray) pTy = tc_.getArrayView(pTy, p.isConst);
        paramTys.push_back(pTy);
    }
    auto fnTy = tc_.getFunction(retTy, std::move(paramTys), std::move(defaultArgs));

    Symbol sym{
        .name = mangledName,
        .mangledName = mangledName,
        .type = fnTy,
        .isConst = true,
        .isFunction = true,
        .isParameter = false,
        .isPublic = specializedFn->isPublic,
        .isAsync = specializedFn->isAsync,
        .isUnsafe = specializedFn->isUnsafe,
        .loc = loc,
    };
    syms_.declareGlobal(mangledName, sym);
    registerGlobalFunction(mangledName, fnTy);
    instantiatedFunctionTypes_[mangledName] = fnTy;

    FunctionBorrowSummary summary;
    summary.functionName = mangledName;
    summary.hasBody = (specializedFn->body != nullptr);
    summary.isExternal = (specializedFn->body == nullptr && specializedFn->isExtern);
    summary.isBuiltin = false;
    summary.parameterEffects.resize(specializedFn->params.size(), summary.isExternal ? BorrowEffect::Unknown : BorrowEffect::NoEscape);
    summary.receiverEffect = summary.isExternal ? BorrowEffect::Unknown : BorrowEffect::NoEscape;
    registerFunctionSummary(mangledName, summary);

    // Type check function body
    if (specializedFn->body) {
        syms_.pushScope();
        pushScope();
        currentFunctionName_ = mangledName;
        currentFuncReturnType_ = retTy;

        for (size_t i = 0; i < specializedFn->params.size(); ++i) {
            const auto& p = specializedFn->params[i];
            const auto* pTy = fnTy->paramTypes[i];
            ProvenanceSet paramProv;
            if (pTy && (pTy->isReference() || pTy->isArrayView() || pTy->canContainBorrow())) {
                paramProv = ProvenanceSet(ProvenanceKind::ParameterBorrow, i, p.name);
            }
            Symbol pSym{
                .name = p.name,
                .mangledName = p.name,
                .type = pTy,
                .isConst = p.isConst,
                .isFunction = false,
                .isParameter = true,
                .isPublic = false,
                .regionId = 0,
                .provenance = paramProv,
                .loc = p.loc,
            };
            if (!syms_.declare(p.name, pSym)) {
                diag_.report(p.loc, Severity::Error,
                             "duplicate parameter name '" + p.name + "'");
            }
            setVarProvenance(p.name, paramProv);
            markAssigned(p.name);
        }

        if (specializedFn->isUnsafe) enterUnsafeScope();
        for (auto& s : specializedFn->body->stmts) {
            checkStmt(*s, retTy);
        }
        if (specializedFn->isUnsafe) exitUnsafeScope();

        ProvenanceSet retOrigins;
        collectReturnProvenancesLocal(*specializedFn->body, *this, retOrigins);
        for (const auto& o : retOrigins.origins) {
            if (o.kind == ProvenanceKind::ParameterBorrow) {
                summary.returnBorrowsFromParam.push_back(static_cast<int>(o.identity));
            }
        }
        registerFunctionSummary(mangledName, summary);

        if (!retTy->isVoid() && !returnsOnAllPathsStmt(*specializedFn->body)) {
            diag_.report(specializedFn->loc, Severity::Error,
                         "control reaches end of non-void function '" + mangledName + "'");
        }

        popScope();
        syms_.popScope();
    } else if (!specializedFn->isExtern && !retTy->isVoid()) {
        diag_.report(specializedFn->loc, Severity::Error,
                     "non-void function '" + mangledName + "' has no body");
    }

    currentModuleScope_ = savedModScope;
    currentFunctionName_ = savedFunc;
    currentFuncReturnType_ = savedRet;
    currentRecord_ = savedRec;
    isCurrentMethodConst_ = savedConstMethod;
    loopDepth_ = savedLoopDepth;
    switchDepth_ = savedSwitchDepth;
    loopEntryDepths_ = std::move(savedLoopEntryDepths);
    parallelLoopScopeDepth_ = savedPforDepth;
    taskScopeDepth_ = savedTaskDepth;
    activeRegionIds_ = std::move(savedActiveRegions);
    activeLambdaStack_ = std::move(savedLambdas);
    activeReductionVars_ = std::move(savedRedVars);
    parallelLoopInductionVars_ = std::move(savedIndVars);
    parallelLoopWrittenArrays_ = std::move(savedPforWrites);
    parallelLoopReadArrays_ = std::move(savedPforReads);
    parallelLoopBaseReadOwner_ = std::move(savedPforBaseReads);
    parallelLoopBaseWriteOwner_ = std::move(savedPforBaseWrites);
    parallelLoopDisjointSliceRoot_ = std::move(savedPforDisjointSlices);
    taskScopeStack_ = std::move(savedTaskScopes);

    if (activeProgram_) {
        activeProgram_->decls.push_back(std::move(specializedFn));
    } else {
        ownedMonomorphizedFunctions_.push_back(std::move(specializedFn));
    }

    return fnTy;
}

const Type* TypeChecker::instantiateGenericEnum(
    const ast::EnumDecl& tmpl,
    const std::vector<const Type*>& typeArgs,
    SourceLocation loc) {

    if (++genericInstDepth_ > MAX_GENERIC_DEPTH) {
        diag_.report(loc, Severity::Error,
                     "generic enum instantiation depth exceeded maximum limit (" +
                     std::to_string(MAX_GENERIC_DEPTH) + ") involving '" + tmpl.name + "'");
        --genericInstDepth_;
        return tc_.getI32();
    }
    struct InstDepthGuard { int& d; ~InstDepthGuard() { --d; } } depthGuard{genericInstDepth_};

    if (typeArgs.size() != tmpl.typeParams.size()) {
        diag_.report(loc, Severity::Error,
            "generic enum '" + tmpl.name + "' expects " +
            std::to_string(tmpl.typeParams.size()) + " type arguments, got " +
            std::to_string(typeArgs.size()));
        return tc_.getI32();
    }

    std::string mangledName = Monomorphizer::mangleSpecialization(tmpl.name, typeArgs);
    auto existing = tc_.findEnum(mangledName);
    if (existing) return existing;

    const ModuleScope* savedModScope = currentModuleScope_;
    auto modIt = genericEnumModules_.find(&tmpl);
    if (modIt != genericEnumModules_.end() && modIt->second) {
        currentModuleScope_ = modIt->second;
    }

    TypeSubstMap subst;
    std::vector<TypePtr> ownedNodes;
    for (size_t i = 0; i < tmpl.typeParams.size(); ++i) {
        auto node = Monomorphizer::typeToASTTypeNode(typeArgs[i], loc);
        subst[tmpl.typeParams[i]] = node.get();
        ownedNodes.push_back(std::move(node));
    }

    auto specializedEnum = Monomorphizer::monomorphizeEnum(tmpl, mangledName, subst);

    std::vector<EnumVariantType> variants;
    for (int32_t i = 0; i < static_cast<int32_t>(specializedEnum->variants.size()); ++i) {
        const auto& v = specializedEnum->variants[i];
        std::vector<const Type*> payloadTys;
        for (const auto& pTyNode : v.payloadTypes) {
            auto pTy = resolveType(*pTyNode);
            if (pTy && pTy->isVoid()) {
                diag_.report(pTyNode->loc, Severity::Error,
                             "enum variant '" + v.name + "' payload cannot be of type 'void'");
            }
            payloadTys.push_back(pTy);
        }
        variants.push_back(EnumVariantType{v.name, i, std::move(payloadTys)});
    }

    currentModuleScope_ = savedModScope;

    bool isNiche = false;
    if (variants.size() == 2) {
        bool v0EmptyHandle1 = variants[0].payloadTypes.empty() &&
                              variants[1].payloadTypes.size() == 1 &&
                              variants[1].payloadTypes[0] && variants[1].payloadTypes[0]->isHandle();
        bool v1EmptyHandle0 = variants[1].payloadTypes.empty() &&
                              variants[0].payloadTypes.size() == 1 &&
                              variants[0].payloadTypes[0] && variants[0].payloadTypes[0]->isHandle();
        if (v0EmptyHandle1 || v1EmptyHandle0) {
            isNiche = true;
        }
    }

    auto enumTy = tc_.getEnum(mangledName, std::move(variants), isNiche);
    instantiatedEnumTypes_[mangledName] = enumTy;

    if (activeProgram_) {
        activeProgram_->decls.push_back(std::move(specializedEnum));
    } else {
        ownedMonomorphizedEnums_.push_back(std::move(specializedEnum));
    }

    return enumTy;
}

void TypeChecker::flushMonomorphizedDecls(ast::Program& prog) {
    for (auto& s : ownedMonomorphizedStructs_) {
        prog.decls.push_back(std::move(s));
    }
    ownedMonomorphizedStructs_.clear();
    for (auto& f : ownedMonomorphizedFunctions_) {
        prog.decls.push_back(std::move(f));
    }
    ownedMonomorphizedFunctions_.clear();
    for (auto& e : ownedMonomorphizedEnums_) {
        prog.decls.push_back(std::move(e));
    }
    ownedMonomorphizedEnums_.clear();
}

TypeChecker::TypeChecker(TypeContext& tc, SymbolTable& syms, DiagnosticEngine& diag)
    : tc_(tc), syms_(syms), diag_(diag) {}

const Type* TypeChecker::getExprType(const ast::Expr* expr) const {
    auto it = exprTypes_.find(expr);
    return it != exprTypes_.end() ? it->second : nullptr;
}

void TypeChecker::setExprType(const ast::Expr* expr, const Type* type) {
    exprTypes_[expr] = type;
}

uint64_t TypeChecker::getExprRegionProvenance(const ast::Expr* expr) const {
    if (!expr) return 0;
    auto it = exprProvenance_.find(expr);
    if (it != exprProvenance_.end()) {
        return it->second.primaryRegionId();
    }
    return 0;
}

void TypeChecker::setExprRegionProvenance(const ast::Expr* expr, uint64_t regionId) {
    if (expr && regionId > 0) {
        exprProvenance_[expr].add(ProvenanceOrigin{ProvenanceKind::LocalRegion, regionId, ""});
    }
}

ProvenanceSet TypeChecker::getExprProvenance(const ast::Expr* expr) const {
    if (!expr) return {};
    auto it = exprProvenance_.find(expr);
    if (it != exprProvenance_.end()) {
        return it->second;
    }
    return {};
}

void TypeChecker::setExprProvenance(const ast::Expr* expr, ProvenanceSet prov) {
    if (expr) {
        exprProvenance_[expr] = std::move(prov);
    }
}

void TypeChecker::setVarProvenance(uint64_t bindingId, ProvenanceSet prov) {
    bindingProvenance_[bindingId] = std::move(prov);
}

void TypeChecker::setVarProvenance(const std::string& name, ProvenanceSet prov) {
    auto sym = syms_.lookup(name);
    if (sym) {
        bindingProvenance_[sym->bindingId] = std::move(prov);
    } else {
        varProvenanceFallback_[name] = std::move(prov);
    }
}

ProvenanceSet TypeChecker::getVarProvenance(uint64_t bindingId) const {
    auto it = bindingProvenance_.find(bindingId);
    if (it != bindingProvenance_.end()) return it->second;
    auto sym = syms_.lookupBinding(bindingId);
    if (sym) {
        if (!sym->provenance.empty()) return sym->provenance;
        if (sym->regionId > 0) return ProvenanceSet(ProvenanceKind::LocalRegion, sym->regionId);
    }
    return {};
}

ProvenanceSet TypeChecker::getVarProvenance(const std::string& name) const {
    auto sym = syms_.lookup(name);
    if (sym) {
        auto it = bindingProvenance_.find(sym->bindingId);
        if (it != bindingProvenance_.end()) return it->second;
        if (!sym->provenance.empty()) return sym->provenance;
        if (sym->regionId > 0) return ProvenanceSet(ProvenanceKind::LocalRegion, sym->regionId);
    }
    auto it = varProvenanceFallback_.find(name);
    if (it != varProvenanceFallback_.end()) return it->second;
    return {};
}

void TypeChecker::setFieldProvenance(uint64_t bindingId, const std::string& fieldPath, ProvenanceSet prov) {
    bindingFieldProvenance_[bindingId][fieldPath] = prov;
    bindingProvenance_[bindingId].merge(prov);
}

void TypeChecker::setFieldProvenance(const std::string& varName, const std::string& fieldName, ProvenanceSet prov) {
    auto sym = syms_.lookup(varName);
    if (sym) {
        setFieldProvenance(sym->bindingId, fieldName, std::move(prov));
    } else {
        varFieldProvenanceFallback_[varName][fieldName] = std::move(prov);
    }
}

ProvenanceSet TypeChecker::getFieldProvenance(uint64_t bindingId, const std::string& fieldPath) const {
    auto it = bindingFieldProvenance_.find(bindingId);
    if (it != bindingFieldProvenance_.end()) {
        auto fit = it->second.find(fieldPath);
        if (fit != it->second.end()) return fit->second;
        auto dotPos = fieldPath.rfind('.');
        if (dotPos != std::string::npos) {
            std::string prefix = fieldPath.substr(0, dotPos);
            auto pit = it->second.find(prefix);
            if (pit != it->second.end()) return pit->second;
        }
    }
    return getVarProvenance(bindingId);
}

ProvenanceSet TypeChecker::getFieldProvenance(const std::string& varName, const std::string& fieldName) const {
    auto sym = syms_.lookup(varName);
    if (sym) {
        return getFieldProvenance(sym->bindingId, fieldName);
    }
    auto it = varFieldProvenanceFallback_.find(varName);
    if (it != varFieldProvenanceFallback_.end()) {
        auto fit = it->second.find(fieldName);
        if (fit != it->second.end()) return fit->second;
    }
    return getVarProvenance(varName);
}

TypeChecker::LValuePath TypeChecker::resolveLValuePath(const ast::Expr* expr) const {
    if (!expr) return {};

    if (expr->kind == ExprKind::Identifier) {
        auto& id = static_cast<const IdentifierExpr&>(*expr);
        auto sym = syms_.lookup(id.name);
        if (sym) {
            bool isGlob = sym->isGlobal || sym->provenance.hasStaticStorage();
            if (currentModuleScope_ && currentModuleScope_->symbols.count(id.name) > 0) {
                isGlob = true;
            }
            return LValuePath{
                .rootSymbol = sym,
                .bindingId = sym->bindingId,
                .path = "",
                .isValid = true,
                .isGlobal = isGlob
            };
        }
        return {};
    }

    if (expr->kind == ExprKind::Field) {
        auto& fe = static_cast<const FieldExpr&>(*expr);
        auto objPath = resolveLValuePath(fe.object.get());
        if (objPath.isValid) {
            std::string sub = objPath.path.empty() ? fe.fieldName : (objPath.path + "." + fe.fieldName);
            return LValuePath{
                .rootSymbol = objPath.rootSymbol,
                .bindingId = objPath.bindingId,
                .path = std::move(sub),
                .isValid = true,
                .isGlobal = objPath.isGlobal
            };
        }
        return {};
    }

    if (expr->kind == ExprKind::Index) {
        auto& idx = static_cast<const IndexExpr&>(*expr);
        auto arrPath = resolveLValuePath(idx.array.get());
        if (arrPath.isValid) {
            std::string sub = arrPath.path + "[]";
            return LValuePath{
                .rootSymbol = arrPath.rootSymbol,
                .bindingId = arrPath.bindingId,
                .path = std::move(sub),
                .isValid = true,
                .isGlobal = arrPath.isGlobal
            };
        }
        return {};
    }

    return {};
}

bool TypeChecker::isRegionAncestor(uint64_t ancestor, uint64_t descendant) const {
    if (ancestor == 0 || descendant == 0) return false;
    if (ancestor == descendant) return true;
    uint64_t cur = descendant;
    while (cur > 0) {
        auto it = regionParent_.find(cur);
        if (it == regionParent_.end()) break;
        cur = it->second;
        if (cur == ancestor) return true;
    }
    return false;
}

// Region ancestor ordering: region 0 denotes non-region (stack/global) storage;
// a local region outlives `destRegion` iff it is an ancestor of `destRegion`.
bool TypeChecker::doesRegionOutlive(uint64_t srcRegion, uint64_t destRegion) const {
    if (srcRegion == 0) return true;
    if (destRegion == 0) return false;
    return isRegionAncestor(srcRegion, destRegion);
}

void TypeChecker::registerFunctionSummary(const std::string& name, FunctionBorrowSummary summary) {
    if (!summary.effectsComputed) {
        auto it = functionSummaries_.find(name);
        if (it != functionSummaries_.end() && it->second.effectsComputed) {
            summary.effectsComputed = true;
            summary.writesGlobals = it->second.writesGlobals;
            summary.callsUnknownExternal = it->second.callsUnknownExternal;
            summary.mutatesParams = it->second.mutatesParams;
            summary.readsSliceParams = it->second.readsSliceParams;
            summary.requiresDisjointParams = it->second.requiresDisjointParams;
        }
    }
    functionSummaries_[name] = std::move(summary);
}

const FunctionBorrowSummary* TypeChecker::getFunctionSummary(const std::string& name) const {
    auto it = functionSummaries_.find(name);
    return it != functionSummaries_.end() ? &it->second : nullptr;
}

bool TypeChecker::canAssignProvenance(const ProvenanceSet& srcProv, uint64_t destRegionId,
                                      bool isDestGlobal, std::string& outReason) const {
    if (srcProv.empty()) return true;

    for (const auto& o : srcProv.origins) {
        if (o.kind == ProvenanceKind::None || o.kind == ProvenanceKind::StaticStorage) {
            continue;
        }
        if (isDestGlobal) {
            if (o.kind == ProvenanceKind::LocalRegion) {
                outReason = "cannot assign region-backed reference or view to global storage";
                return false;
            }
            if (o.kind == ProvenanceKind::ParameterBorrow) {
                outReason = "cannot assign borrowed parameter" + (o.detail.empty() ? "" : (" '" + o.detail + "'")) + " to static or global storage";
                return false;
            }
            if (o.kind == ProvenanceKind::ThisBorrow) {
                outReason = "cannot assign borrowed 'this' receiver to static or global storage";
                return false;
            }
            if (o.kind == ProvenanceKind::Unknown) {
                outReason = "cannot assign unknown provenance to static or global storage";
                return false;
            }
        }
        if (o.kind == ProvenanceKind::LocalRegion) {
            if (!doesRegionOutlive(o.identity, destRegionId)) {
                outReason = "cannot assign region-backed reference or view to an outer lifetime";
                return false;
            }
        }
    if (o.kind == ProvenanceKind::Unknown) {
            outReason = "cannot escape indeterminate provenance to outer lifetime";
            return false;
        }
    }
    return true;
}

bool TypeChecker::adaptOptionOrResultExpr(ast::Expr* expr, const Type*& exprTy, const Type* targetTy) {
    if (!expr || !exprTy || !targetTy || !targetTy->isEnum()) return false;
    if (*exprTy == *targetTy) return true;

    if (targetTy->enumName.rfind("Option<", 0) == 0 && !targetTy->enumVariants.empty()) {
        const Type* innerTarget = (!targetTy->enumVariants[0].payloadTypes.empty())
                                      ? targetTy->enumVariants[0].payloadTypes[0]
                                      : nullptr;
        if (expr->kind == ExprKind::Identifier &&
            static_cast<const IdentifierExpr&>(*expr).name == "Option::None") {
            setExprType(expr, targetTy);
            exprTy = targetTy;
            return true;
        }
        if (expr->kind == ExprKind::Call && innerTarget) {
            auto& ce = static_cast<CallExpr&>(*expr);
            if (ce.callee == "Option::Some" && ce.args.size() == 1) {
                const Type* argTy = getExprType(ce.args[0].get());
                if (argTy) {
                    adaptOptionOrResultExpr(ce.args[0].get(), argTy, innerTarget);
                    bool isNullToPtr = innerTarget->isPointer() && ce.args[0]->kind == ExprKind::IntLiteral &&
                                       static_cast<const IntLiteralExpr&>(*ce.args[0]).value == 0;
                    if (*argTy == *innerTarget || argTy->isImplicitlyConvertibleTo(*innerTarget) || isNullToPtr) {
                        setExprType(expr, targetTy);
                        exprTy = targetTy;
                        return true;
                    }
                }
            }
        }
        if (expr->kind == ExprKind::Ternary) {
            auto& te = static_cast<TernaryExpr&>(*expr);
            const Type* tTy = getExprType(te.thenExpr.get());
            const Type* eTy = getExprType(te.elseExpr.get());
            bool okT = tTy && (*tTy == *targetTy || adaptOptionOrResultExpr(te.thenExpr.get(), tTy, targetTy));
            bool okE = eTy && (*eTy == *targetTy || adaptOptionOrResultExpr(te.elseExpr.get(), eTy, targetTy));
            if (okT && okE) {
                setExprType(expr, targetTy);
                exprTy = targetTy;
                return true;
            }
        }
        return false;
    }

    if (targetTy->enumName.rfind("Result<", 0) == 0 && targetTy->enumVariants.size() == 2) {
        const Type* okTarget = (!targetTy->enumVariants[0].payloadTypes.empty())
                                   ? targetTy->enumVariants[0].payloadTypes[0]
                                   : nullptr;
        const Type* errTarget = (!targetTy->enumVariants[1].payloadTypes.empty())
                                    ? targetTy->enumVariants[1].payloadTypes[0]
                                    : nullptr;
        if (expr->kind == ExprKind::Call) {
            auto& ce = static_cast<CallExpr&>(*expr);
            if (ce.callee == "Result::Ok" && ce.args.size() == 1 && okTarget) {
                const Type* argTy = getExprType(ce.args[0].get());
                if (argTy) {
                    adaptOptionOrResultExpr(ce.args[0].get(), argTy, okTarget);
                    bool isNullToPtr = okTarget->isPointer() && ce.args[0]->kind == ExprKind::IntLiteral &&
                                       static_cast<const IntLiteralExpr&>(*ce.args[0]).value == 0;
                    if (*argTy == *okTarget || argTy->isImplicitlyConvertibleTo(*okTarget) || isNullToPtr) {
                        setExprType(expr, targetTy);
                        exprTy = targetTy;
                        return true;
                    }
                }
            } else if (ce.callee == "Result::Err" && ce.args.size() == 1 && errTarget) {
                const Type* argTy = getExprType(ce.args[0].get());
                if (argTy) {
                    adaptOptionOrResultExpr(ce.args[0].get(), argTy, errTarget);
                    bool isNullToPtr = errTarget->isPointer() && ce.args[0]->kind == ExprKind::IntLiteral &&
                                       static_cast<const IntLiteralExpr&>(*ce.args[0]).value == 0;
                    if (*argTy == *errTarget || argTy->isImplicitlyConvertibleTo(*errTarget) || isNullToPtr) {
                        setExprType(expr, targetTy);
                        exprTy = targetTy;
                        return true;
                    }
                }
            }
        }
        if (expr->kind == ExprKind::Ternary) {
            auto& te = static_cast<TernaryExpr&>(*expr);
            const Type* tTy = getExprType(te.thenExpr.get());
            const Type* eTy = getExprType(te.elseExpr.get());
            bool okT = tTy && (*tTy == *targetTy || adaptOptionOrResultExpr(te.thenExpr.get(), tTy, targetTy));
            bool okE = eTy && (*eTy == *targetTy || adaptOptionOrResultExpr(te.elseExpr.get(), eTy, targetTy));
            if (okT && okE) {
                setExprType(expr, targetTy);
                exprTy = targetTy;
                return true;
            }
        }
    }
    return false;
}

bool TypeChecker::isExprConstLValue(const ast::Expr* expr, std::string* outReason) const {
    if (!expr) return false;
    switch (expr->kind) {
        case ExprKind::This:
            if (isCurrentMethodConst_) {
                if (outReason) *outReason = "cannot modify member in const method";
                return true;
            }
            return false;
        case ExprKind::Identifier: {
            auto& id = static_cast<const IdentifierExpr&>(*expr);
            auto sym = syms_.lookup(id.name);
            if (!sym && currentRecord_) {
                auto f = currentRecord_->findField(id.name);
                if (f) {
                    if (isCurrentMethodConst_) {
                        if (outReason) *outReason = "cannot modify field '" + id.name + "' in const method";
                        return true;
                    }
                    if (f->isConst) {
                        if (outReason) *outReason = "cannot assign to const field '" + id.name + "'";
                        return true;
                    }
                }
                return false;
            }
            if (sym) {
                if (sym->isConst) {
                    if (outReason) *outReason = "cannot modify const variable '" + id.name + "'";
                    return true;
                }
                if (sym->type && ((sym->type->isReference() && sym->type->isConstRef) || sym->type->isConst)) {
                    if (outReason) *outReason = "cannot modify const reference or view '" + id.name + "'";
                    return true;
                }
            }
            return false;
        }
        case ExprKind::Field: {
            auto& fe = static_cast<const FieldExpr&>(*expr);
            const Type* rawObjTy = getExprType(fe.object.get());
            const Type* baseTy = rawObjTy;
            if (baseTy && baseTy->isReference()) baseTy = baseTy->elementType;
            if (baseTy && baseTy->isRecord()) {
                auto f = baseTy->findField(fe.fieldName);
                if (f && f->isConst && (!f->type || !f->type->isArrayView())) {
                    if (outReason) *outReason = "cannot modify const field '" + fe.fieldName + "'";
                    return true;
                }
            }
            if (rawObjTy && rawObjTy->isReference()) {
                if (rawObjTy->isConstRef) {
                    if (outReason) *outReason = "cannot modify field '" + fe.fieldName + "' through const pointer or reference";
                    return true;
                }
                return false;
            }
            return isExprConstLValue(fe.object.get(), outReason);
        }
        case ExprKind::Index: {
            auto& idx = static_cast<const IndexExpr&>(*expr);
            if (idx.array->kind == ExprKind::StringLiteral) {
                if (outReason) *outReason = "cannot modify string literal";
                return true;
            }
            const Type* arrTy = getExprType(idx.array.get());
            if (arrTy) {
                if (arrTy->isPointer() && arrTy->isConstRef) {
                    if (outReason) *outReason = "cannot modify element through const pointer";
                    return true;
                }
                if (arrTy->isRef()) {
                    if (arrTy->isConstRef || (arrTy->elementType && arrTy->elementType->isConst)) {
                        if (outReason) *outReason = "cannot modify element of const array or view";
                        return true;
                    }
                }
                if (arrTy->isConst) {
                    if (outReason) *outReason = "cannot modify element of const array or string literal view";
                    return true;
                }
                if (arrTy->isArray() || arrTy->isArrayView()) {
                    return isExprConstLValue(idx.array.get(), outReason);
                }
            }
            return false;
        }
        case ExprKind::TupleIndex: {
            auto& ti = static_cast<const TupleIndexExpr&>(*expr);
            const Type* tupTy = getExprType(ti.tuple.get());
            if (tupTy && (tupTy->isConst || (tupTy->isReference() && tupTy->isConstRef))) {
                if (outReason) *outReason = "cannot modify element of const tuple";
                return true;
            }
            return isExprConstLValue(ti.tuple.get(), outReason);
        }
        case ExprKind::Unary: {
            auto& un = static_cast<const UnaryExpr&>(*expr);
            if (un.op == UnaryOp::Deref) {
                const Type* ptrTy = getExprType(un.operand.get());
                if (ptrTy && ptrTy->isReference() && ptrTy->isConstRef) {
                    if (outReason) *outReason = "cannot modify through pointer/reference to const";
                    return true;
                }
            }
            return false;
        }
        default: {
            const Type* ty = getExprType(expr);
            if (ty && ty->isReference() && ty->isConstRef) {
                if (outReason) *outReason = "cannot modify const reference";
                return true;
            }
            return false;
        }
    }
}

bool TypeChecker::canAccessMember(const std::string& definingClass, int access) const {
    if (access == 0 /* Public */) return true;
    if (definingClass.empty()) return true;
    const Type* ownerTy = tc_.findRecord(definingClass);
    if (!currentRecord_) return false;
    if (access == 1 /* Private */) {
        return currentRecord_ == ownerTy || currentRecord_->structName == definingClass;
    }
    if (access == 2 /* Protected */) {
        if (currentRecord_ == ownerTy || currentRecord_->structName == definingClass) return true;
        return ownerTy && currentRecord_->inheritsFrom(ownerTy);
    }
    return true;
}

// Move eligibility check: reject references, actively borrowed values, double moves,
// uninitialized reads, and moves of outer-scope bindings inside a loop body.
bool TypeChecker::validateMoveVar(const std::string& varName, const std::string& /*typeName*/, SourceLocation loc) {
    auto sym = syms_.lookup(varName);
    if (!sym) {
        diag_.report(loc, Severity::Error, "use of undeclared identifier '" + varName + "'");
        return false;
    }
    if (sym->type && sym->type->isReference()) {
        diag_.report(loc, Severity::Error,
                     "cannot move through reference or pointer '" + varName + "'; value must be owned directly");
        return false;
    }
    if (!checkBorrowMove(varName, loc)) {
        return false;
    }
    if (isMoved(varName)) {
        diag_.report(loc, Severity::Error, "use of moved variable '" + varName + "'");
        return false;
    }
    if (!sym->isParameter && !isAssigned(varName)) {
        diag_.report(loc, Severity::Error, "variable '" + varName + "' is used before being initialized");
        return false;
    }
    if (!loopEntryDepths_.empty()) {
        size_t declDepth = syms_.lookupScopeDepth(varName);
        if (declDepth > 0 && declDepth <= loopEntryDepths_.back()) {
            diag_.report(loc, Severity::Error, "use of moved variable '" + varName + "' inside loop");
            return false;
        }
    }
    markMoved(varName);
    return true;
}

static bool isThreadSafeConcurrentType(const Type* ty) {
    if (!ty) return false;
    if (ty->isReference()) ty = ty->elementType;
    if (!ty || !ty->isRecord()) return false;
    const std::string& n = ty->structName;
    return n.find("Channel") != std::string::npos ||
           n.find("Mutex") != std::string::npos ||
           n.find("RwLock") != std::string::npos ||
           n.find("Atomic") != std::string::npos;
}

static std::string buildSpawnAccessKey(const ast::Expr* expr, const SymbolTable& syms, uint64_t& outBid, std::string& outRootName) {
    outBid = 0;
    outRootName.clear();
    if (!expr) return "";
    if (expr->kind == ExprKind::Identifier) {
        outRootName = static_cast<const IdentifierExpr&>(*expr).name;
        if (auto sym = syms.lookup(outRootName)) outBid = sym->bindingId;
        return outRootName;
    }
    if (expr->kind == ExprKind::Field) {
        auto& fe = static_cast<const FieldExpr&>(*expr);
        std::string inner = buildSpawnAccessKey(fe.object.get(), syms, outBid, outRootName);
        return inner.empty() ? fe.fieldName : (inner + "." + fe.fieldName);
    }
    if (expr->kind == ExprKind::TupleIndex) {
        auto& ti = static_cast<const TupleIndexExpr&>(*expr);
        std::string inner = buildSpawnAccessKey(ti.tuple.get(), syms, outBid, outRootName);
        return (inner.empty() ? "tuple" : inner) + "." + std::to_string(ti.index);
    }
    if (expr->kind == ExprKind::Index) {
        auto& idx = static_cast<const IndexExpr&>(*expr);
        std::string inner = buildSpawnAccessKey(idx.array.get(), syms, outBid, outRootName);
        std::string idxStr = "?";
        if (idx.index && idx.index->kind == ExprKind::IntLiteral) {
            idxStr = std::to_string(static_cast<const IntLiteralExpr&>(*idx.index).value);
        }
        return (inner.empty() ? "arr" : inner) + "[" + idxStr + "]";
    }
    if (expr->kind == ExprKind::Unary && static_cast<const UnaryExpr&>(*expr).op == UnaryOp::Deref) {
        return buildSpawnAccessKey(static_cast<const UnaryExpr&>(*expr).operand.get(), syms, outBid, outRootName);
    }
    return "";
}

static bool spawnKeysConflict(const std::string& a, const std::string& b) {
    if (a == b) return true;
    // One accesses whole aggregate/prefix while the other accesses field/element
    if (a.size() < b.size() && b.compare(0, a.size(), a) == 0 && (b[a.size()] == '.' || b[a.size()] == '[')) return true;
    if (b.size() < a.size() && a.compare(0, b.size(), b) == 0 && (a[b.size()] == '.' || a[b.size()] == '[')) return true;
    // Dynamic index arr[?] conflicts with any arr[...]
    auto bracketWildA = a.find("[?]");
    if (bracketWildA != std::string::npos) {
        std::string pfx = a.substr(0, bracketWildA + 1);
        if (b.compare(0, pfx.size(), pfx) == 0) return true;
    }
    auto bracketWildB = b.find("[?]");
    if (bracketWildB != std::string::npos) {
        std::string pfx = b.substr(0, bracketWildB + 1);
        if (a.compare(0, pfx.size(), pfx) == 0) return true;
    }
    return false;
}

static bool isPureLValueChain(const ast::Expr* expr) {
    while (expr) {
        if (expr->kind == ExprKind::Identifier || expr->kind == ExprKind::This) return true;
        if (expr->kind == ExprKind::Field) expr = static_cast<const FieldExpr*>(expr)->object.get();
        else if (expr->kind == ExprKind::TupleIndex) expr = static_cast<const TupleIndexExpr*>(expr)->tuple.get();
        else if (expr->kind == ExprKind::Index) expr = static_cast<const IndexExpr*>(expr)->array.get();
        else if (expr->kind == ExprKind::Unary && static_cast<const UnaryExpr*>(expr)->op == UnaryOp::Deref)
            expr = static_cast<const UnaryExpr*>(expr)->operand.get();
        else return false;
    }
    return false;
}

void TypeChecker::collectSpawnStmtEffects(const ast::Stmt* stmt, SpawnEffects& outFx,
                                          std::unordered_set<std::string>& spawnLocals) const {
    if (!stmt || taskScopeStack_.empty()) return;

    auto recordAccess = [&](const ast::Expr* e, bool isWrite, SourceLocation loc) {
        if (!e) return;
        uint64_t bid = 0;
        std::string rootName;
        std::string key = buildSpawnAccessKey(e, syms_, bid, rootName);
        if (key.empty() || rootName.empty()) return;
        if (spawnLocals.count(rootName)) return;
        auto sym = syms_.lookup(rootName);
        if (!sym || sym->isFunction || sym->isConst) return;
        if (isThreadSafeConcurrentType(sym->type)) return;
        if (sym->isGlobal || syms_.lookupScopeDepth(rootName) == 1) {
            bid = (bid > 0) ? bid : 1;
        }
        uint64_t kHash = bid ^ (std::hash<std::string>{}(key) + 0x9e3779b97f4a7c15ULL + (bid << 6) + (bid >> 2));
        if (isWrite) {
            outFx.writes[kHash] = key;
            outFx.writeLocs[kHash] = loc;
        } else {
            outFx.reads[kHash] = key;
            outFx.readLocs[kHash] = loc;
        }
    };

    std::function<void(const ast::Expr*, bool)> walkExpr;
    std::function<void(const ast::Stmt*)> walkStmt;

    auto walkLValueIndices = [&](const ast::Expr* e) {
        while (e) {
            if (e->kind == ExprKind::Index) {
                auto& idx = static_cast<const IndexExpr&>(*e);
                if (idx.index) walkExpr(idx.index.get(), /*inLValRoot=*/false);
                e = idx.array.get();
            } else if (e->kind == ExprKind::Field) {
                e = static_cast<const FieldExpr&>(*e).object.get();
            } else if (e->kind == ExprKind::TupleIndex) {
                e = static_cast<const TupleIndexExpr&>(*e).tuple.get();
            } else if (e->kind == ExprKind::Unary && static_cast<const UnaryExpr&>(*e).op == UnaryOp::Deref) {
                e = static_cast<const UnaryExpr&>(*e).operand.get();
            } else {
                if (e->kind != ExprKind::Identifier && e->kind != ExprKind::This) {
                    walkExpr(e, false);
                }
                break;
            }
        }
    };

    walkExpr = [&](const ast::Expr* e, bool /*unused*/) {
        if (!e) return;
        switch (e->kind) {
            case ExprKind::Identifier: {
                recordAccess(e, false, e->loc);
                break;
            }
            case ExprKind::Field:
            case ExprKind::TupleIndex: {
                if (isPureLValueChain(e)) {
                    recordAccess(e, false, e->loc);
                    walkLValueIndices(e);
                } else if (e->kind == ExprKind::Field) {
                    walkExpr(static_cast<const FieldExpr&>(*e).object.get(), false);
                } else {
                    walkExpr(static_cast<const TupleIndexExpr&>(*e).tuple.get(), false);
                }
                break;
            }
            case ExprKind::Index: {
                auto& idx = static_cast<const IndexExpr&>(*e);
                if (isPureLValueChain(e)) {
                    recordAccess(e, false, e->loc);
                    walkLValueIndices(e);
                } else {
                    walkExpr(idx.array.get(), false);
                    if (idx.index) walkExpr(idx.index.get(), false);
                }
                break;
            }
            case ExprKind::Unary: {
                auto& un = static_cast<const UnaryExpr&>(*e);
                if (un.op == UnaryOp::PreInc || un.op == UnaryOp::PreDec ||
                    un.op == UnaryOp::PostInc || un.op == UnaryOp::PostDec) {
                    if (isPureLValueChain(un.operand.get())) {
                        recordAccess(un.operand.get(), true, e->loc);
                        walkLValueIndices(un.operand.get());
                    } else {
                        walkExpr(un.operand.get(), false);
                    }
                } else if (un.op == UnaryOp::AddrOf) {
                    bool isConstL = isExprConstLValue(un.operand.get());
                    if (isPureLValueChain(un.operand.get())) {
                        recordAccess(un.operand.get(), !isConstL, e->loc);
                        walkLValueIndices(un.operand.get());
                    } else {
                        walkExpr(un.operand.get(), false);
                    }
                } else if (un.op == UnaryOp::Deref) {
                    if (isPureLValueChain(e)) {
                        recordAccess(e, false, e->loc);
                        walkLValueIndices(e);
                    } else {
                        walkExpr(un.operand.get(), false);
                    }
                } else {
                    walkExpr(un.operand.get(), false);
                }
                break;
            }
            case ExprKind::Binary: {
                auto& bin = static_cast<const BinaryExpr&>(*e);
                walkExpr(bin.lhs.get(), false);
                walkExpr(bin.rhs.get(), false);
                break;
            }
            case ExprKind::Assign: {
                auto& as = static_cast<const AssignExpr&>(*e);
                if (isPureLValueChain(as.target.get())) {
                    recordAccess(as.target.get(), true, e->loc);
                    walkLValueIndices(as.target.get());
                } else {
                    walkExpr(as.target.get(), false);
                }
                walkExpr(as.value.get(), false);
                break;
            }
            case ExprKind::MethodCall: {
                auto& mc = static_cast<const MethodCallExpr&>(*e);
                const Type* objTy = getExprType(mc.object.get());
                const Type* baseTy = (objTy && objTy->isReference()) ? objTy->elementType : objTy;
                if (isThreadSafeConcurrentType(baseTy)) {
                    for (const auto& a : mc.args) walkExpr(a.get(), false);
                    break;
                }
                bool isMut = true;
                if (baseTy && baseTy->isSlab()) {
                    isMut = (mc.methodName == "insert" || mc.methodName == "remove" || mc.methodName == "clear");
                } else if (baseTy && baseTy->isRecord()) {
                    if (auto m = baseTy->findMethod(mc.methodName)) isMut = !m->isConst;
                } else if (baseTy && baseTy->isHandle()) {
                    isMut = false;
                }
                if (isPureLValueChain(mc.object.get())) {
                    recordAccess(mc.object.get(), isMut, e->loc);
                    walkLValueIndices(mc.object.get());
                } else {
                    walkExpr(mc.object.get(), false);
                }
                if (baseTy && baseTy->isSlab() && mc.methodName == "try_get" && mc.args.size() >= 2) {
                    walkExpr(mc.args[0].get(), false);
                    if (isPureLValueChain(mc.args[1].get())) {
                        recordAccess(mc.args[1].get(), true, mc.args[1]->loc);
                        walkLValueIndices(mc.args[1].get());
                    } else {
                        walkExpr(mc.args[1].get(), false);
                    }
                } else {
                    for (const auto& a : mc.args) walkExpr(a.get(), false);
                }
                break;
            }
            case ExprKind::Call: {
                auto& ce = static_cast<const CallExpr&>(*e);
                bool isAtomic = ce.callee.rfind("__builtin_atomic_", 0) == 0;
                if (isAtomic) {
                    if (!ce.args.empty()) walkLValueIndices(ce.args[0].get());
                    for (size_t i = 1; i < ce.args.size(); ++i) walkExpr(ce.args[i].get(), false);
                    break;
                }
                bool firstIsMut = (ce.callee == "move" || ce.callee == "__builtin_free" || ce.callee == "mem::free" ||
                                   ce.callee == "__builtin_realloc" || ce.callee == "mem::realloc" ||
                                   ce.callee == "__builtin_memcpy" || ce.callee == "mem::copy" ||
                                   ce.callee == "__builtin_memmove" || ce.callee == "mem::move" ||
                                   ce.callee == "__builtin_memset" || ce.callee == "mem::set" ||
                                   ce.callee == "__builtin_set_unchecked" || ce.callee == "mem::set_unchecked" ||
                                   ce.callee == "getInput" || ce.callee == "readLine");
                for (size_t i = 0; i < ce.args.size(); ++i) {
                    bool argMut = (i == 0 && firstIsMut);
                    if (!argMut && i == 0) { /* regular args checked below */ }
                    if (argMut && isPureLValueChain(ce.args[i].get())) {
                        recordAccess(ce.args[i].get(), true, ce.args[i]->loc);
                        walkLValueIndices(ce.args[i].get());
                    } else {
                        walkExpr(ce.args[i].get(), false);
                    }
                }
                break;
            }
            case ExprKind::Cast:
                walkExpr(static_cast<const CastExpr&>(*e).operand.get(), false);
                break;
            case ExprKind::ArrayInit:
                for (const auto& el : static_cast<const ArrayInitExpr&>(*e).elements) walkExpr(el.get(), false);
                break;
            case ExprKind::CompoundInit:
                for (const auto& f : static_cast<const CompoundInitExpr&>(*e).fields) walkExpr(f.value.get(), false);
                break;
            case ExprKind::Construct:
                for (const auto& a : static_cast<const ConstructExpr&>(*e).args) walkExpr(a.get(), false);
                break;
            case ExprKind::Tuple:
                for (const auto& el : static_cast<const TupleExpr&>(*e).elements) walkExpr(el.get(), false);
                break;
            case ExprKind::Ternary: {
                auto& te = static_cast<const TernaryExpr&>(*e);
                walkExpr(te.condition.get(), false);
                walkExpr(te.thenExpr.get(), false);
                walkExpr(te.elseExpr.get(), false);
                break;
            }
            case ExprKind::Await:
                walkExpr(static_cast<const AwaitExpr&>(*e).operand.get(), false);
                break;
            case ExprKind::Sizeof: {
                auto& se = static_cast<const SizeofExpr&>(*e);
                if (se.targetExpr) walkExpr(se.targetExpr.get(), false);
                break;
            }
            case ExprKind::Try:
                walkExpr(static_cast<const TryExpr&>(*e).operand.get(), false);
                break;
            case ExprKind::Match: {
                auto& me = static_cast<const MatchExpr&>(*e);
                walkExpr(me.expr.get(), false);
                for (const auto& c : me.cases) {
                    if (c.guard) walkExpr(c.guard.get(), false);
                    if (c.body) walkStmt(c.body.get());
                }
                break;
            }
            case ExprKind::Lambda: {
                auto& le = static_cast<const LambdaExpr&>(*e);
                std::vector<std::string> added;
                for (const auto& p : le.params) {
                    if (spawnLocals.insert(p.name).second) added.push_back(p.name);
                }
                if (le.exprBody) walkExpr(le.exprBody.get(), false);
                if (le.blockBody) walkStmt(le.blockBody.get());
                for (const auto& n : added) spawnLocals.erase(n);
                break;
            }
            default:
                break;
        }
    };

    walkStmt = [&](const ast::Stmt* s) {
        if (!s) return;
        switch (s->kind) {
            case StmtKind::Block:
                for (const auto& st : static_cast<const BlockStmt&>(*s).stmts) walkStmt(st.get());
                break;
            case StmtKind::VarDecl: {
                auto& v = static_cast<const VarDeclStmt&>(*s);
                if (v.initializer) walkExpr(v.initializer.get(), false);
                spawnLocals.insert(v.name);
                break;
            }
            case StmtKind::DestructureVarDecl: {
                auto& ds = static_cast<const DestructureVarDeclStmt&>(*s);
                if (ds.initializer) walkExpr(ds.initializer.get(), false);
                for (const auto& n : ds.names) spawnLocals.insert(n);
                break;
            }
            case StmtKind::Expr:
                walkExpr(static_cast<const ExprStmt&>(*s).expr.get(), false);
                break;
            case StmtKind::Return:
                walkExpr(static_cast<const ReturnStmt&>(*s).value.get(), false);
                break;
            case StmtKind::If: {
                auto& i = static_cast<const IfStmt&>(*s);
                walkExpr(i.condition.get(), false);
                walkStmt(i.thenBlock.get());
                walkStmt(i.elseBlock.get());
                break;
            }
            case StmtKind::While: {
                auto& w = static_cast<const WhileStmt&>(*s);
                walkExpr(w.condition.get(), false);
                walkStmt(w.body.get());
                break;
            }
            case StmtKind::For: {
                auto& f = static_cast<const ForStmt&>(*s);
                walkStmt(f.init.get());
                walkExpr(f.condition.get(), false);
                walkExpr(f.increment.get(), false);
                walkStmt(f.body.get());
                break;
            }
            case StmtKind::Match: {
                auto& m = static_cast<const MatchStmt&>(*s);
                walkExpr(m.expr.get(), false);
                for (const auto& c : m.cases) {
                    std::vector<std::string> added;
                    for (const auto& b : c.pattern.bindings) {
                        if (spawnLocals.insert(b).second) added.push_back(b);
                    }
                    if (c.guard) walkExpr(c.guard.get(), false);
                    walkStmt(c.body.get());
                    for (const auto& b : added) spawnLocals.erase(b);
                }
                break;
            }
            case StmtKind::Region:
                walkStmt(static_cast<const RegionStmt&>(*s).body.get());
                break;
            case StmtKind::TaskScope:
                walkStmt(static_cast<const TaskScopeStmt&>(*s).body.get());
                break;
            case StmtKind::Spawn:
                walkStmt(static_cast<const SpawnStmt&>(*s).body.get());
                break;
            default:
                break;
        }
    };

    walkStmt(stmt);
}

void TypeChecker::checkSpawnConflict(const SpawnEffects& newFx, bool isInLoop, SourceLocation defaultLoc) {
    if (taskScopeStack_.empty()) return;
    auto& tracker = taskScopeStack_.back();
    if (isInLoop) {
        for (const auto& [wh, wKey] : newFx.writes) {
            if (wKey.find("[?]") == std::string::npos) {
                SourceLocation wLoc = newFx.writeLocs.count(wh) ? newFx.writeLocs.at(wh) : defaultLoc;
                diag_.report(wLoc, Severity::Error,
                             "data-race safety violation: spawned task inside loop mutates shared variable '" + wKey + "'");
            }
        }
    }
    for (const auto& prev : tracker.spawns) {
        for (const auto& [wh, wKey] : newFx.writes) {
            SourceLocation wLoc = newFx.writeLocs.count(wh) ? newFx.writeLocs.at(wh) : defaultLoc;
            for (const auto& [pw, pwKey] : prev.writes) {
                (void)pw;
                if (spawnKeysConflict(wKey, pwKey)) {
                    diag_.report(wLoc, Severity::Error,
                                 "data-race safety violation: concurrent writes to '" + wKey +
                                 "' across spawned tasks inside task_scope");
                }
            }
            for (const auto& [pr, prKey] : prev.reads) {
                (void)pr;
                if (spawnKeysConflict(wKey, prKey)) {
                    diag_.report(wLoc, Severity::Error,
                                 "data-race safety violation: write to '" + wKey +
                                 "' races with concurrent read of '" + prKey + "' in spawned task");
                }
            }
        }
        for (const auto& [rh, rKey] : newFx.reads) {
            SourceLocation rLoc = newFx.readLocs.count(rh) ? newFx.readLocs.at(rh) : defaultLoc;
            for (const auto& [pw, pwKey] : prev.writes) {
                (void)pw;
                if (spawnKeysConflict(rKey, pwKey)) {
                    diag_.report(rLoc, Severity::Error,
                                 "data-race safety violation: read of '" + rKey +
                                 "' races with concurrent write to '" + pwKey + "' in spawned task");
                }
            }
        }
    }
}

bool TypeChecker::isDisjointParallelSliceRange(const ast::Expr* rangeExpr) const {
    if (!rangeExpr || rangeExpr->kind != ExprKind::Range) return false;
    auto& re = static_cast<const RangeExpr&>(*rangeExpr);
    if (!re.start || !re.end) return false;
    auto getConstIntVal = [&](const ast::Expr* e, int64_t& out) -> bool {
        if (!e) return false;
        if (e->kind == ExprKind::IntLiteral) {
            out = static_cast<int64_t>(static_cast<const IntLiteralExpr*>(e)->value);
            return true;
        }
        if (e->kind == ExprKind::Identifier) {
            auto s = syms_.lookup(static_cast<const IdentifierExpr*>(e)->name);
            if (s && s->isConst && s->constIntValue.has_value()) {
                out = *s->constIntValue;
                return true;
            }
        }
        return false;
    };
    auto isIndMulK = [&](const ast::Expr* e, std::string& indOut, int64_t& kOut) -> bool {
        if (!e) return false;
        if (e->kind == ExprKind::Identifier) {
            const std::string& n = static_cast<const IdentifierExpr*>(e)->name;
            if (parallelLoopInductionVars_.count(n)) { indOut = n; kOut = 1; return true; }
            return false;
        }
        if (e->kind == ExprKind::Binary && static_cast<const BinaryExpr*>(e)->op == BinaryOp::Mul) {
            auto& b = static_cast<const BinaryExpr&>(*e);
            int64_t k = 0;
            if (b.lhs && b.lhs->kind == ExprKind::Identifier &&
                parallelLoopInductionVars_.count(static_cast<const IdentifierExpr*>(b.lhs.get())->name) &&
                getConstIntVal(b.rhs.get(), k) && k > 0) {
                indOut = static_cast<const IdentifierExpr*>(b.lhs.get())->name;
                kOut = k;
                return true;
            }
            if (b.rhs && b.rhs->kind == ExprKind::Identifier &&
                parallelLoopInductionVars_.count(static_cast<const IdentifierExpr*>(b.rhs.get())->name) &&
                getConstIntVal(b.lhs.get(), k) && k > 0) {
                indOut = static_cast<const IdentifierExpr*>(b.rhs.get())->name;
                kOut = k;
                return true;
            }
        }
        return false;
    };
    std::string ind;
    int64_t k = 0;
    if (!isIndMulK(re.start.get(), ind, k)) return false;
    if (re.end->kind == ExprKind::Binary) {
        auto& eb = static_cast<const BinaryExpr&>(*re.end);
        int64_t c = 0;
        if (eb.op == BinaryOp::Add && getConstIntVal(eb.rhs.get(), c) && c == k) {
            std::string ind2; int64_t k2 = 0;
            if (isIndMulK(eb.lhs.get(), ind2, k2) && ind2 == ind && k2 == k) return true;
        }
        if (eb.op == BinaryOp::Mul) {
            int64_t k2 = 0;
            auto checkIndPlus1 = [&](const ast::Expr* p) {
                if (!p || p->kind != ExprKind::Binary || static_cast<const BinaryExpr*>(p)->op != BinaryOp::Add) return false;
                auto& pb = static_cast<const BinaryExpr&>(*p);
                int64_t one = 0;
                return pb.lhs && pb.lhs->kind == ExprKind::Identifier &&
                       static_cast<const IdentifierExpr*>(pb.lhs.get())->name == ind &&
                       getConstIntVal(pb.rhs.get(), one) && one == 1;
            };
            if (checkIndPlus1(eb.lhs.get()) && getConstIntVal(eb.rhs.get(), k2) && k2 == k) return true;
            if (checkIndPlus1(eb.rhs.get()) && getConstIntVal(eb.lhs.get(), k2) && k2 == k) return true;
        }
    }
    return false;
}

void TypeChecker::recordParallelRead(const ast::Expr* expr) {
    if (parallelLoopScopeDepth_ == 0 || !expr || expr->kind != ExprKind::Index) return;
    auto& idx = static_cast<const IndexExpr&>(*expr);
    if (!idx.array || idx.array->kind != ExprKind::Identifier) return;
    auto arrName = static_cast<const IdentifierExpr&>(*idx.array).name;
    size_t arrDepth = syms_.lookupScopeDepth(arrName);
    if (arrDepth == 0 || arrDepth >= parallelLoopScopeDepth_) return;

    bool exactIndVar = false;
    if (idx.index && idx.index->kind == ExprKind::Identifier) {
        if (parallelLoopInductionVars_.count(static_cast<const IdentifierExpr&>(*idx.index).name)) {
            exactIndVar = true;
        }
    }
    if (!exactIndVar) {
        // Non-diagonal / shifted index read (e.g. arr[i - 1], arr[0], arr[k]) may cross iteration boundaries.
        parallelLoopReadArrays_.insert(arrName);
        if (parallelLoopWrittenArrays_.count(arrName)) {
            diag_.report(expr->loc, Severity::Error,
                         "data-race safety violation: loop-carried dependency on array '" + arrName +
                         "' in parallel loop; iterations read and write across iteration boundaries");
        }
    }
    // Track slice root provenance so overlapping views (e.g. data[0..8] and data[1..9]) conflict,
    // while diagonal read+write through the SAME slice (e.g. s[i] = s[i] + x) remains allowed.
    auto checkBaseRead = [&](const std::string& base, const std::string& accessName) {
        auto wit = parallelLoopBaseWriteOwner_.find(base);
        if (wit != parallelLoopBaseWriteOwner_.end() && wit->second != accessName) {
            diag_.report(expr->loc, Severity::Error,
                         "data-race safety violation: parallel loop reads slice '" + accessName +
                         "' aliasing written base storage '" + base + "'");
        }
        auto rit = parallelLoopBaseReadOwner_.find(base);
        if (rit == parallelLoopBaseReadOwner_.end()) {
            parallelLoopBaseReadOwner_[base] = accessName;
        }
    };
    checkBaseRead(arrName, arrName);
    ProvenanceSet rProv = getVarProvenance(arrName);
    for (const auto& o : rProv.origins) {
        if (o.isStack() && !o.detail.empty() && o.detail != arrName) {
            checkBaseRead(o.detail, arrName);
        }
    }
}

void TypeChecker::validateMutationAccess(const ast::Expr* targetExpr, const std::string& actionDesc,
                                         SourceLocation loc, bool /*isAddressTaken*/) {
    if (!targetExpr) return;
    std::string constReason;
    if (isExprConstLValue(targetExpr, &constReason)) {
        diag_.report(loc, Severity::Error, constReason.empty() ? ("cannot " + actionDesc + " const value") : constReason);
    }

    // Parallel loop race checks across arbitrary lvalue chains
    if (parallelLoopScopeDepth_ > 0) {
        const ast::Expr* root = targetExpr;
        int indexCount = 0;
        const IndexExpr* rootIdx = nullptr;
        bool hasDeref = false;
        while (root) {
            if (root->kind == ExprKind::Field) {
                auto& fe = static_cast<const FieldExpr&>(*root);
                if (fe.isArrow) hasDeref = true;
                root = fe.object.get();
            } else if (root->kind == ExprKind::TupleIndex) {
                root = static_cast<const TupleIndexExpr&>(*root).tuple.get();
            } else if (root->kind == ExprKind::Index) {
                rootIdx = static_cast<const IndexExpr*>(root);
                ++indexCount;
                root = rootIdx->array.get();
            } else if (root->kind == ExprKind::Unary && static_cast<const UnaryExpr&>(*root).op == UnaryOp::Deref) {
                hasDeref = true;
                break;
            } else {
                break;
            }
        }
        if (hasDeref) {
            diag_.report(loc, Severity::Error,
                         "data-race safety violation: mutation through pointer dereference inside parallel loop is disallowed");
        } else if (root && root->kind == ExprKind::Identifier) {
            const std::string& rName = static_cast<const IdentifierExpr&>(*root).name;
            size_t rDepth = syms_.lookupScopeDepth(rName);
            if (rDepth > 0 && rDepth < parallelLoopScopeDepth_) {
                if (indexCount == 0) {
                    if (!parallelLoopInductionVars_.count(rName) && !activeReductionVars_.count(rName)) {
                        diag_.report(loc, Severity::Error,
                                     "data-race safety violation: mutation of outer scalar or aggregate '" + rName +
                                     "' is disallowed inside parallel loop; use a parallel reduction or lane-local variable");
                    }
                } else {
                    bool isDisjoint = false;
                    // Prove injectivity conservatively: only single-dimension affine indexing
                    // over a loop induction var (arr[i], arr[i +- c], arr[c + i]) is treated as disjoint.
                    const ast::Expr* outerIdxBase = rootIdx->array.get();
                    if (indexCount == 1 && outerIdxBase && outerIdxBase->kind == ExprKind::Identifier && rootIdx->index) {
                        for (const auto& indVar : parallelLoopInductionVars_) {
                            if (rootIdx->index->kind == ExprKind::Identifier &&
                                static_cast<const IdentifierExpr&>(*rootIdx->index).name == indVar) {
                                isDisjoint = true;
                                break;
                            } else if (rootIdx->index->kind == ExprKind::Binary) {
                                auto& bin = static_cast<const BinaryExpr&>(*rootIdx->index);
                                if ((bin.op == BinaryOp::Add || bin.op == BinaryOp::Sub) &&
                                    bin.lhs->kind == ExprKind::Identifier &&
                                    static_cast<const IdentifierExpr&>(*bin.lhs).name == indVar &&
                                    bin.rhs->kind == ExprKind::IntLiteral) {
                                    isDisjoint = true;
                                    break;
                                }
                                if (bin.op == BinaryOp::Add &&
                                    bin.rhs->kind == ExprKind::Identifier &&
                                    static_cast<const IdentifierExpr&>(*bin.rhs).name == indVar &&
                                    bin.lhs->kind == ExprKind::IntLiteral) {
                                    isDisjoint = true;
                                    break;
                                }
                            }
                        }
                    }
                    parallelLoopWrittenArrays_.insert(rName);
                    auto checkBaseWrite = [&](const std::string& base, const std::string& accessName) {
                        auto wit = parallelLoopBaseWriteOwner_.find(base);
                        auto rit = parallelLoopBaseReadOwner_.find(base);
                        if ((wit != parallelLoopBaseWriteOwner_.end() && wit->second != accessName) ||
                            (rit != parallelLoopBaseReadOwner_.end() && rit->second != accessName)) {
                            diag_.report(loc, Severity::Error,
                                         "data-race safety violation: parallel loop writes slice '" + accessName +
                                         "' aliasing base storage '" + base + "'");
                        }
                        if (wit == parallelLoopBaseWriteOwner_.end()) {
                            parallelLoopBaseWriteOwner_[base] = accessName;
                        }
                    };
                    checkBaseWrite(rName, rName);
                    ProvenanceSet wProv = getVarProvenance(rName);
                    for (const auto& o : wProv.origins) {
                        if (o.isStack() && !o.detail.empty() && o.detail != rName) {
                            checkBaseWrite(o.detail, rName);
                        }
                    }
                    if (!isDisjoint) {
                        diag_.report(loc, Severity::Error,
                                     "data-race safety violation: array write index in parallel loop is non-disjoint and may cause concurrent writes to the same element");
                    } else if (parallelLoopReadArrays_.count(rName)) {
                        diag_.report(loc, Severity::Error,
                                     "data-race safety violation: loop-carried dependency on array '" + rName +
                                     "' in parallel loop; iterations read and write across iteration boundaries");
                    }
                }
            }
        }
    }
}

static std::pair<std::string, std::string> extractBorrowTargetImpl(
    const ast::Expr* expr,
    const SymbolTable& syms,
    const std::vector<std::vector<TypeChecker::ActiveBorrow>>* activeBorrows);

void TypeChecker::registerBorrowsInInitializer(const std::string& borrowerBase, const Type* targetTy,
                                               const ast::Expr* initExpr, size_t scopeDepth, SourceLocation loc) {
    if (!initExpr || !targetTy) return;
    if (initExpr->kind == ExprKind::MethodCall && (targetTy->isArrayView() || targetTy->isReference())) {
        auto& mc = static_cast<const MethodCallExpr&>(*initExpr);
        auto [tStr, rTarget] = extractBorrowTargetImpl(mc.object.get(), syms_, &activeBorrowsStack_);
        if (!tStr.empty()) {
            registerBorrow(borrowerBase, tStr, rTarget, /*isMutable=*/false, scopeDepth, loc);
        }
        return;
    }
    if (initExpr->kind == ExprKind::Unary && static_cast<const UnaryExpr&>(*initExpr).op == UnaryOp::AddrOf) {
        auto& un = static_cast<const UnaryExpr&>(*initExpr);
        auto [tStr, rTarget] = extractBorrowTargetImpl(un.operand.get(), syms_, &activeBorrowsStack_);
        if (tStr.empty()) {
            uint64_t bid = 0;
            std::string rk;
            tStr = buildSpawnAccessKey(un.operand.get(), syms_, bid, rk);
            rTarget = rk;
        }
        if (!tStr.empty()) {
            bool isMut = targetTy->isReference() ? !targetTy->isConstRef : true;
            registerBorrow(borrowerBase, tStr, rTarget, isMut, scopeDepth, loc);
        }
        return;
    }
    if (initExpr->kind == ExprKind::CompoundInit && targetTy->isRecord()) {
        auto& cie = static_cast<const CompoundInitExpr&>(*initExpr);
        for (size_t i = 0; i < cie.fields.size(); ++i) {
            const StructFieldType* sft = cie.fields[i].fieldName.empty()
                ? (i < targetTy->structFields.size() ? &targetTy->structFields[i] : nullptr)
                : targetTy->findField(cie.fields[i].fieldName);
            if (sft && sft->type) {
                registerBorrowsInInitializer(borrowerBase + "." + sft->name, sft->type, cie.fields[i].value.get(), scopeDepth, loc);
            }
        }
        return;
    }
    if (initExpr->kind == ExprKind::ArrayInit && (targetTy->isArray() || targetTy->isArrayView())) {
        auto& aie = static_cast<const ArrayInitExpr&>(*initExpr);
        if (targetTy->elementType) {
            for (size_t i = 0; i < aie.elements.size(); ++i) {
                registerBorrowsInInitializer(borrowerBase + "[" + std::to_string(i) + "]",
                                             targetTy->elementType, aie.elements[i].get(), scopeDepth, loc);
            }
        }
        return;
    }
    if (initExpr->kind == ExprKind::Tuple && targetTy->isTuple()) {
        auto& te = static_cast<const TupleExpr&>(*initExpr);
        for (size_t i = 0; i < te.elements.size() && i < targetTy->tupleElements.size(); ++i) {
            registerBorrowsInInitializer(borrowerBase + "." + std::to_string(i),
                                         targetTy->tupleElements[i], te.elements[i].get(), scopeDepth, loc);
        }
    }
}

ProvenanceSet TypeChecker::computeAddrOfProvenance(const ast::Expr& targetExpr) const {
    if (targetExpr.kind == ExprKind::Identifier) {
        const std::string& name = static_cast<const IdentifierExpr&>(targetExpr).name;
        auto sym = syms_.lookup(name);
        if (!sym && currentRecord_) {
            return ProvenanceSet(ProvenanceKind::ThisBorrow, 0, "this");
        }
        if (sym) {
            size_t sDepth = syms_.lookupScopeDepth(name);
            if (sym->type && sym->type->isRef()) {
                // Address of a Tamarin reference alias &r refers to r's underlying target
                ProvenanceSet p = getVarProvenance(name);
                if (p.empty()) p = sym->provenance;
                if (!p.empty()) return p;
            }
            if (sym->regionId > 0) return ProvenanceSet(ProvenanceKind::LocalRegion, sym->regionId, name);
            if (sDepth == 1 || sym->isGlobal || sym->provenance.hasStaticStorage()) {
                return ProvenanceSet(ProvenanceKind::StaticStorage, 0, name);
            }
            // By-value parameters and stack locals live in the callee stack frame
            return ProvenanceSet(ProvenanceKind::LocalStack, sDepth > 0 ? sDepth : syms_.depth(), name);
        }
    } else if (targetExpr.kind == ExprKind::Field) {
        auto& fe = static_cast<const FieldExpr&>(targetExpr);
        const Type* objTy = getExprType(fe.object.get());
        if (fe.isArrow || (objTy && objTy->isReference())) {
            ProvenanceSet opProv = getExprProvenance(fe.object.get());
            if (!opProv.empty()) return opProv;
            uint64_t objRid = getExprRegionProvenance(fe.object.get());
            if (objRid > 0) return ProvenanceSet(ProvenanceKind::LocalRegion, objRid);
        }
        return computeAddrOfProvenance(*fe.object);
    } else if (targetExpr.kind == ExprKind::Index) {
        auto& idx = static_cast<const IndexExpr&>(targetExpr);
        const Type* arrTy = getExprType(idx.array.get());
        if (arrTy && (arrTy->isArrayView() || arrTy->isPointer() || arrTy->isRef())) {
            ProvenanceSet arrProv = getExprProvenance(idx.array.get());
            if (!arrProv.empty()) return arrProv;
            uint64_t arrRid = getExprRegionProvenance(idx.array.get());
            if (arrRid > 0) return ProvenanceSet(ProvenanceKind::LocalRegion, arrRid);
        }
        return computeAddrOfProvenance(*idx.array);
    } else if (targetExpr.kind == ExprKind::TupleIndex) {
        return computeAddrOfProvenance(*static_cast<const TupleIndexExpr&>(targetExpr).tuple);
    } else if (targetExpr.kind == ExprKind::Unary && static_cast<const UnaryExpr&>(targetExpr).op == UnaryOp::Deref) {
        const auto* inner = static_cast<const UnaryExpr&>(targetExpr).operand.get();
        ProvenanceSet p = getExprProvenance(inner);
        if (!p.empty()) return p;
        uint64_t rid = getExprRegionProvenance(inner);
        if (rid > 0) return ProvenanceSet(ProvenanceKind::LocalRegion, rid);
    }
    ProvenanceSet opProv = getExprProvenance(&targetExpr);
    if (!opProv.empty()) return opProv;
    uint64_t opRid = getExprRegionProvenance(&targetExpr);
    if (opRid > 0) return ProvenanceSet(ProvenanceKind::LocalRegion, opRid);
    return {};
}

TypeChecker::ConstEvalResult TypeChecker::evalIntConstExpr(const ast::Expr& expr) const {
    return evalIntConstExprImpl(expr, 0);
}

TypeChecker::ConstEvalResult TypeChecker::evalIntConstExprImpl(const ast::Expr& expr, int depth) const {
    ConstEvalResult res;
    if (depth > MAX_TYPE_DEPTH) return res;
    switch (expr.kind) {
        case ExprKind::IntLiteral: {
            auto& lit = static_cast<const IntLiteralExpr&>(expr);
            res.isConst = true;
            res.value = lit.value;
            return res;
        }
        case ExprKind::Sizeof: {
            auto& se = static_cast<const SizeofExpr&>(expr);
            if (se.evaluatedSize > 0) {
                res.isConst = true;
                res.value = static_cast<int64_t>(se.evaluatedSize);
                return res;
            }
            if (se.targetType) {
                auto* ty = const_cast<TypeChecker*>(this)->resolveType(*se.targetType);
                if (ty && !ty->isVoid()) {
                    res.isConst = true;
                    res.value = static_cast<int64_t>(ty->size());
                    return res;
                }
            } else if (se.targetExpr) {
                if (const Type* ty = getExprType(se.targetExpr.get())) {
                    if (!ty->isVoid()) {
                        res.isConst = true;
                        res.value = static_cast<int64_t>(ty->size());
                        return res;
                    }
                }
            }
            return res;
        }
        case ExprKind::BoolLiteral: {
            auto& lit = static_cast<const BoolLiteralExpr&>(expr);
            res.isConst = true;
            res.value = lit.value ? 1 : 0;
            return res;
        }
        case ExprKind::Cast: {
            auto& c = static_cast<const CastExpr&>(expr);
            auto opRes = evalIntConstExprImpl(*c.operand, depth + 1);
            if (!opRes.isConst) return res;
            if (opRes.overflow || opRes.divByZero) return opRes;
            int64_t val = opRes.value;
            if (c.targetType && c.targetType->kind == TypeNodeKind::Primitive) {
                auto pk = static_cast<const PrimitiveTypeNode&>(*c.targetType).primKind;
                switch (pk) {
                    case PrimitiveKind::Bool:          val = (val != 0) ? 1 : 0; break;
                    case PrimitiveKind::I8:            val = static_cast<int8_t>(val); break;
                    case PrimitiveKind::U8:
                    case PrimitiveKind::Char:
                    case PrimitiveKind::Byte:
                    case PrimitiveKind::UnsignedChar:  val = static_cast<uint8_t>(val); break;
                    case PrimitiveKind::I16:
                    case PrimitiveKind::Short:         val = static_cast<int16_t>(val); break;
                    case PrimitiveKind::U16:
                    case PrimitiveKind::UnsignedShort: val = static_cast<uint16_t>(val); break;
                    case PrimitiveKind::I32:
                    case PrimitiveKind::Int:           val = static_cast<int32_t>(val); break;
                    case PrimitiveKind::U32:
                    case PrimitiveKind::UnsignedInt:   val = static_cast<int64_t>(static_cast<uint32_t>(val)); break;
                    default: break;
                }
            }
            res.isConst = true;
            res.value = val;
            return res;
        }
        case ExprKind::Identifier: {
            auto& id = static_cast<const IdentifierExpr&>(expr);
            size_t colonPos = id.name.find("::");
            if (colonPos != std::string::npos && currentModuleScope_) {
                std::string prefix = id.name.substr(0, colonPos);
                std::string member = id.name.substr(colonPos + 2);
                auto ait = currentModuleScope_->aliasToModule.find(prefix);
                if (ait != currentModuleScope_->aliasToModule.end()) {
                    const ModuleScope* targetMod = ait->second;
                    auto sit = targetMod->exportedSymbols.find(member);
                    if (sit != targetMod->exportedSymbols.end() && sit->second.isConst) {
                        if (sit->second.constIntValue.has_value()) {
                            res.isConst = true;
                            res.value = *sit->second.constIntValue;
                            return res;
                        }
                        auto mVal = getConstValue(sit->second.mangledName);
                        if (mVal.has_value()) {
                            res.isConst = true;
                            res.value = *mVal;
                            return res;
                        }
                    }
                }
                return res;
            }
            if (auto sym = syms_.lookup(id.name)) {
                if (sym->isConst) {
                    if (sym->constIntValue.has_value()) {
                        res.isConst = true;
                        res.value = *sym->constIntValue;
                        return res;
                    }
                    auto sVal = getConstValue(sym->mangledName.empty() ? sym->name : sym->mangledName);
                    if (sVal.has_value()) {
                        res.isConst = true;
                        res.value = *sVal;
                        return res;
                    }
                }
                // Found in current lexical scope, do not fall back to shadowed global constants
                return res;
            }
            if (currentModuleScope_) {
                auto it = currentModuleScope_->symbols.find(id.name);
                if (it != currentModuleScope_->symbols.end() && it->second.isConst) {
                    if (it->second.constIntValue.has_value()) {
                        res.isConst = true;
                        res.value = *it->second.constIntValue;
                        return res;
                    }
                    auto mVal = getConstValue(it->second.mangledName.empty() ? it->second.name : it->second.mangledName);
                    if (mVal.has_value()) {
                        res.isConst = true;
                        res.value = *mVal;
                        return res;
                    }
                }
                return res;
            }
            auto val = getConstValue(id.name);
            if (val.has_value()) {
                res.isConst = true;
                res.value = *val;
                return res;
            }
            return res;
        }
        case ExprKind::Ternary: {
            auto& t = static_cast<const TernaryExpr&>(expr);
            auto cond = evalIntConstExprImpl(*t.condition, depth + 1);
            if (!cond.isConst) return res;
            if (cond.overflow || cond.divByZero) return cond;
            if (cond.value != 0) {
                return evalIntConstExprImpl(*t.thenExpr, depth + 1);
            } else {
                return evalIntConstExprImpl(*t.elseExpr, depth + 1);
            }
        }
        case ExprKind::Unary: {
            auto& u = static_cast<const UnaryExpr&>(expr);
            auto opRes = evalIntConstExprImpl(*u.operand, depth + 1);
            if (!opRes.isConst) return res;
            if (opRes.overflow || opRes.divByZero) return opRes;
            res.isConst = true;
            if (u.op == UnaryOp::Neg) {
                if (opRes.value == INT64_MIN) {
                    res.overflow = true;
                } else {
                    res.value = -opRes.value;
                }
            } else if (u.op == UnaryOp::BitNot) {
                res.value = ~opRes.value;
            } else if (u.op == UnaryOp::Not) {
                res.value = (opRes.value == 0) ? 1 : 0;
            } else {
                res.isConst = false;
            }
            return res;
        }
        case ExprKind::Binary: {
            auto& b = static_cast<const BinaryExpr&>(expr);
            auto left = evalIntConstExprImpl(*b.lhs, depth + 1);
            if (!left.isConst) return res;
            if (left.overflow || left.divByZero) return left;
            if (b.op == BinaryOp::And) {
                if (left.value == 0) {
                    res.isConst = true;
                    res.value = 0;
                    return res;
                }
                auto right = evalIntConstExprImpl(*b.rhs, depth + 1);
                if (!right.isConst) return res;
                if (right.overflow || right.divByZero) return right;
                res.isConst = true;
                res.value = (right.value != 0) ? 1 : 0;
                return res;
            }
            if (b.op == BinaryOp::Or) {
                if (left.value != 0) {
                    res.isConst = true;
                    res.value = 1;
                    return res;
                }
                auto right = evalIntConstExprImpl(*b.rhs, depth + 1);
                if (!right.isConst) return res;
                if (right.overflow || right.divByZero) return right;
                res.isConst = true;
                res.value = (right.value != 0) ? 1 : 0;
                return res;
            }
            auto right = evalIntConstExprImpl(*b.rhs, depth + 1);
            if (!right.isConst) return res;
            if (right.overflow || right.divByZero) return right;
            if (left.divByZero || right.divByZero) {
                res.isConst = true;
                res.divByZero = true;
                return res;
            }
            res.isConst = true;
            int64_t lhs = left.value;
            int64_t rhs = right.value;
            switch (b.op) {
                case BinaryOp::Add: {
                    if ((rhs > 0 && lhs > INT64_MAX - rhs) || (rhs < 0 && lhs < INT64_MIN - rhs)) {
                        res.overflow = true;
                    } else {
                        res.value = lhs + rhs;
                    }
                    break;
                }
                case BinaryOp::Sub: {
                    if ((rhs < 0 && lhs > INT64_MAX + rhs) || (rhs > 0 && lhs < INT64_MIN + rhs)) {
                        res.overflow = true;
                    } else {
                        res.value = lhs - rhs;
                    }
                    break;
                }
                case BinaryOp::Mul: {
                    if (lhs > 0) {
                        if (rhs > 0) {
                            if (lhs > INT64_MAX / rhs) res.overflow = true;
                            else res.value = lhs * rhs;
                        } else if (rhs < 0) {
                            if (rhs < INT64_MIN / lhs) res.overflow = true;
                            else res.value = lhs * rhs;
                        } else {
                            res.value = 0;
                        }
                    } else if (lhs < 0) {
                        if (rhs > 0) {
                            if (lhs < INT64_MIN / rhs) res.overflow = true;
                            else res.value = lhs * rhs;
                        } else if (rhs < 0) {
                            if (lhs <= INT64_MIN || rhs <= INT64_MIN || -lhs > INT64_MAX / (-rhs)) res.overflow = true;
                            else res.value = lhs * rhs;
                        } else {
                            res.value = 0;
                        }
                    } else {
                        res.value = 0;
                    }
                    break;
                }
                case BinaryOp::Div: {
                    if (rhs == 0) {
                        res.divByZero = true;
                    } else if (lhs == INT64_MIN && rhs == -1) {
                        res.overflow = true;
                    } else {
                        res.value = lhs / rhs;
                    }
                    break;
                }
                case BinaryOp::Mod: {
                    if (rhs == 0) {
                        res.divByZero = true;
                    } else if (lhs == INT64_MIN && rhs == -1) {
                        res.value = 0;
                    } else {
                        res.value = lhs % rhs;
                    }
                    break;
                }
                case BinaryOp::Shl: {
                    if (rhs < 0 || rhs >= 64) {
                        res.overflow = true;
                    } else if (lhs < 0 || (lhs > (INT64_MAX >> rhs))) {
                        res.overflow = true;
                    } else {
                        res.value = lhs << rhs;
                    }
                    break;
                }
                case BinaryOp::Shr: {
                    if (rhs < 0 || rhs >= 64) {
                        res.overflow = true;
                    } else {
                        res.value = lhs >> rhs;
                    }
                    break;
                }
                case BinaryOp::BitAnd: {
                    res.value = lhs & rhs;
                    break;
                }
                case BinaryOp::BitOr: {
                    res.value = lhs | rhs;
                    break;
                }
                case BinaryOp::BitXor: {
                    res.value = lhs ^ rhs;
                    break;
                }
                case BinaryOp::EqEq: {
                    res.value = (lhs == rhs) ? 1 : 0;
                    break;
                }
                case BinaryOp::NotEq: {
                    res.value = (lhs != rhs) ? 1 : 0;
                    break;
                }
                case BinaryOp::Lt: {
                    res.value = (lhs < rhs) ? 1 : 0;
                    break;
                }
                case BinaryOp::LtEq: {
                    res.value = (lhs <= rhs) ? 1 : 0;
                    break;
                }
                case BinaryOp::Gt: {
                    res.value = (lhs > rhs) ? 1 : 0;
                    break;
                }
                case BinaryOp::GtEq: {
                    res.value = (lhs >= rhs) ? 1 : 0;
                    break;
                }
                default:
                    res.isConst = false;
                    break;
            }
            return res;
        }
        default:
            return res;
    }
}

void TypeChecker::pushScope() {
    assignedStack_.emplace_back();
    movedStack_.emplace_back();
    uninitFieldsStack_.emplace_back();
    initializedResourceFieldsStack_.emplace_back();
    uninitArrayElementsStack_.emplace_back();
    activeBorrowsStack_.emplace_back();
}

// Pop per-block definite-init, move-state, and active-borrow frames on lexical exit.
void TypeChecker::popScope() {
    if (!assignedStack_.empty()) {
        assignedStack_.pop_back();
    }
    if (!movedStack_.empty()) {
        movedStack_.pop_back();
    }
    if (!uninitFieldsStack_.empty()) {
        uninitFieldsStack_.pop_back();
    }
    if (!initializedResourceFieldsStack_.empty()) {
        initializedResourceFieldsStack_.pop_back();
    }
    if (!uninitArrayElementsStack_.empty()) {
        uninitArrayElementsStack_.pop_back();
    }
    if (!activeBorrowsStack_.empty()) {
        activeBorrowsStack_.pop_back();
    }
}

static std::string findActiveBorrowerRoot(
    const ast::Expr* expr,
    const std::vector<std::vector<TypeChecker::ActiveBorrow>>& activeBorrows) {
    const ast::Expr* rootE = expr;
    while (rootE) {
        if (rootE->kind == ast::ExprKind::Field) rootE = static_cast<const ast::FieldExpr*>(rootE)->object.get();
        else if (rootE->kind == ast::ExprKind::TupleIndex) rootE = static_cast<const ast::TupleIndexExpr*>(rootE)->tuple.get();
        else if (rootE->kind == ast::ExprKind::Index) rootE = static_cast<const ast::IndexExpr*>(rootE)->array.get();
        else if (rootE->kind == ast::ExprKind::Unary && static_cast<const ast::UnaryExpr*>(rootE)->op == ast::UnaryOp::Deref)
            rootE = static_cast<const ast::UnaryExpr*>(rootE)->operand.get();
        else break;
    }
    if (rootE && rootE->kind == ast::ExprKind::Identifier) {
        const std::string& cand = static_cast<const ast::IdentifierExpr&>(*rootE).name;
        for (const auto& frame : activeBorrows) {
            for (const auto& b : frame) {
                if (b.borrower == cand) return cand;
            }
        }
    }
    return "";
}

// Unwrap field/index/deref chains to (targetPath, rootTarget); follow existing
// ActiveBorrow records so reborrows inherit the underlying owner's target/root.
static std::pair<std::string, std::string> extractBorrowTargetImpl(
    const ast::Expr* expr,
    const SymbolTable& syms,
    const std::vector<std::vector<TypeChecker::ActiveBorrow>>* activeBorrows) {
    if (!expr) return {"", ""};
    if (expr->kind == ast::ExprKind::Identifier) {
        std::string n = static_cast<const ast::IdentifierExpr*>(expr)->name;
        if (activeBorrows) {
            auto sym = syms.lookup(n);
            if (sym && sym->type && sym->type->isReference()) {
                for (const auto& frame : *activeBorrows) {
                    for (const auto& b : frame) {
                        if (b.borrower == n) {
                            return {b.target, b.rootTarget};
                        }
                    }
                }
            }
        }
        return {n, n};
    }
    if (expr->kind == ast::ExprKind::Field) {
        auto& fe = static_cast<const ast::FieldExpr&>(*expr);
        auto [innerTarget, root] = extractBorrowTargetImpl(fe.object.get(), syms, activeBorrows);
        std::string t = innerTarget.empty() ? fe.fieldName : (innerTarget + "." + fe.fieldName);
        return {t, root.empty() ? innerTarget : root};
    }
    if (expr->kind == ast::ExprKind::Index) {
        auto& idx = static_cast<const ast::IndexExpr&>(*expr);
        auto [innerTarget, root] = extractBorrowTargetImpl(idx.array.get(), syms, activeBorrows);
        std::string idxStr = "?";
        if (idx.index->kind == ast::ExprKind::IntLiteral) {
            idxStr = std::to_string(static_cast<const ast::IntLiteralExpr&>(*idx.index).value);
        } else if (idx.index->kind == ast::ExprKind::Identifier) {
            idxStr = static_cast<const ast::IdentifierExpr&>(*idx.index).name;
        }
        std::string t = (innerTarget.empty() ? "arr" : innerTarget) + "[" + idxStr + "]";
        return {t, root.empty() ? innerTarget : root};
    }
    if (expr->kind == ast::ExprKind::Unary &&
        static_cast<const ast::UnaryExpr&>(*expr).op == ast::UnaryOp::Deref) {
        return extractBorrowTargetImpl(static_cast<const ast::UnaryExpr&>(*expr).operand.get(), syms, activeBorrows);
    }
    return {"", ""};
}

static bool isPureDigits(const std::string& s) {
    if (s.empty()) return false;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

static std::vector<std::string> splitBorrowPath(const std::string& path) {
    std::vector<std::string> segs;
    size_t i = 0;
    while (i < path.size()) {
        if (path[i] == '.') {
            ++i;
            size_t start = i;
            while (i < path.size() && path[i] != '.' && path[i] != '[') ++i;
            if (i > start) segs.push_back("." + path.substr(start, i - start));
        } else if (path[i] == '[') {
            size_t close = path.find(']', i + 1);
            if (close == std::string::npos) {
                segs.push_back(path.substr(i));
                break;
            }
            segs.push_back(path.substr(i, close - i + 1));
            i = close + 1;
        } else {
            size_t start = i;
            while (i < path.size() && path[i] != '.' && path[i] != '[') ++i;
            if (i > start) segs.push_back(path.substr(start, i - start));
        }
    }
    return segs;
}

// Returns true if two borrow targets on potentially overlapping storage may alias.
// Distinct field names (.a vs .b) and distinct constant integer indices ([0] vs [1])
// under the same root are disjoint; dynamic indices ([i], [?]) or prefix overlaps conflict.
static bool borrowTargetsConflict(const std::string& targetA, const std::string& rootA,
                                  const std::string& targetB, const std::string& rootB) {
    if (targetA.empty() && rootA.empty()) return false;
    if (targetB.empty() && rootB.empty()) return false;
    if (!targetA.empty() && targetA == targetB) return true;
    if (!targetA.empty() && targetA == rootB) return true;
    if (!targetB.empty() && targetB == rootA) return true;
    if (rootA.empty() || rootB.empty() || rootA != rootB) return false;

    auto segA = splitBorrowPath(targetA);
    auto segB = splitBorrowPath(targetB);
    size_t minLen = std::min(segA.size(), segB.size());
    for (size_t i = 0; i < minLen; ++i) {
        if (segA[i] == segB[i]) continue;
        if (!segA[i].empty() && segA[i][0] == '.' && !segB[i].empty() && segB[i][0] == '.') {
            return false;
        }
        if (segA[i].size() >= 3 && segA[i].front() == '[' && segA[i].back() == ']' &&
            segB[i].size() >= 3 && segB[i].front() == '[' && segB[i].back() == ']') {
            std::string idxA = segA[i].substr(1, segA[i].size() - 2);
            std::string idxB = segB[i].substr(1, segB[i].size() - 2);
            if (isPureDigits(idxA) && isPureDigits(idxB)) {
                return false;
            }
        }
        return true;
    }
    return true;
}

bool TypeChecker::registerBorrow(const std::string& borrower, const std::string& target, const std::string& rootTarget,
                                 bool isMutable, size_t scopeDepth, SourceLocation loc,
                                 bool accumulate) {
    if (activeBorrowsStack_.empty()) return true;

    // Enforce aliasing rules: reject overlapping (mut, mut), (mut, imm), and (imm, mut)
    // borrows; distinct field paths and distinct constant integer indices are disjoint.
    for (const auto& frame : activeBorrowsStack_) {
        for (const auto& b : frame) {
            if (b.borrower == borrower) continue;
            bool targetMatch = borrowTargetsConflict(b.target, b.rootTarget, target, rootTarget);
            if (targetMatch) {
                if (isMutable && b.isMutable) {
                    diag_.report(loc, Severity::Error,
                                 "cannot borrow '" + target + "' as mutable more than once at a time; already borrowed by '" + b.borrower + "'");
                    return false;
                } else if (isMutable && !b.isMutable) {
                    diag_.report(loc, Severity::Error,
                                 "cannot borrow '" + target + "' as mutable while also borrowed as immutable by '" + b.borrower + "'");
                    return false;
                } else if (!isMutable && b.isMutable) {
                    diag_.report(loc, Severity::Error,
                                 "cannot borrow '" + target + "' as immutable while also borrowed as mutable by '" + b.borrower + "'");
                    return false;
                }
            }
        }
    }

    if (!borrower.empty()) {
        for (auto& frame : activeBorrowsStack_) {
            for (auto& b : frame) {
                if (b.borrower == borrower) {
                    if (accumulate) {
                        if (b.target == target && b.rootTarget == rootTarget) {
                            b.isMutable = b.isMutable || isMutable;
                            b.scopeDepth = std::max(b.scopeDepth, scopeDepth);
                            b.loc = loc;
                            return true;
                        }
                        continue;
                    }
                    b.target = target;
                    b.rootTarget = rootTarget;
                    b.isMutable = isMutable;
                    b.scopeDepth = scopeDepth;
                    b.loc = loc;
                    return true;
                }
            }
        }
    }

    activeBorrowsStack_.back().push_back(ActiveBorrow{
        .borrower = borrower,
        .target = target,
        .rootTarget = rootTarget,
        .isMutable = isMutable,
        .scopeDepth = scopeDepth,
        .loc = loc
    });
    return true;
}

void TypeChecker::checkCallSiteBorrowSafety(const std::string& calleeName,
                                            const std::vector<ast::ExprPtr>& args,
                                            const std::vector<const Type*>& paramTypes,
                                            SourceLocation loc,
                                            const ast::Expr* receiverExpr) {
    (void)loc;
    std::vector<ActiveBorrow> tempBorrows;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i]->kind == ExprKind::Lambda) {
            auto* caps = getLambdaCaptures(static_cast<const LambdaExpr*>(args[i].get()));
            if (caps) {
                for (const auto& cap : *caps) {
                    if (cap.isMutable) {
                        tempBorrows.push_back(ActiveBorrow{
                            .borrower = "closure_arg",
                            .target = cap.name,
                            .rootTarget = cap.name,
                            .isMutable = true,
                            .scopeDepth = syms_.depth(),
                            .loc = args[i]->loc
                        });
                    }
                }
            }
        }
    }
    if (!activeBorrowsStack_.empty()) {
        for (const auto& tb : tempBorrows) {
            activeBorrowsStack_.back().push_back(tb);
        }
    }

    struct CallMutBorrow {
        std::string target;
        std::string root;
        std::string baseStorage;
    };
    auto resolveBaseStorage = [&](const std::string& root) -> std::string {
        if (root.empty()) return "";
        ProvenanceSet p = getVarProvenance(root);
        for (const auto& o : p.origins) {
            if (o.isStack() && !o.detail.empty() && o.detail != root) {
                return o.detail;
            }
        }
        return root;
    };
    std::vector<CallMutBorrow> callMutBorrows;
    // Include implicit mutable `this` receiver so `s.bad_swap(s.x)` cannot alias `this`.
    if (receiverExpr) {
        auto [recvT, recvR] = extractBorrowTargetImpl(receiverExpr, syms_, &activeBorrowsStack_);
        if (!recvR.empty()) {
            callMutBorrows.push_back({recvT.empty() ? recvR : recvT, recvR, resolveBaseStorage(recvR)});
        }
    }
    for (size_t i = 0; i < args.size(); ++i) {
        if (i < paramTypes.size() && paramTypes[i]) {
            auto paramTy = paramTypes[i];
            if (paramTy->isReference() && !paramTy->isConstRef) {
                std::string tStr, rTarget;
                const ast::Expr* argRoot = args[i].get();
                // Unwrap pointer arithmetic (e.g. &x + 0, p + 1) to trace underlying target
                while (argRoot && argRoot->kind == ExprKind::Binary) {
                    auto& bin = static_cast<const BinaryExpr&>(*argRoot);
                    const Type* lTy = getExprType(bin.lhs.get());
                    const Type* rTy = getExprType(bin.rhs.get());
                    if (lTy && (lTy->isPointer() || lTy->isReference())) {
                        argRoot = bin.lhs.get();
                    } else if (rTy && (rTy->isPointer() || rTy->isReference())) {
                        argRoot = bin.rhs.get();
                    } else {
                        break;
                    }
                }
                if (argRoot && argRoot->kind == ExprKind::Unary &&
                    static_cast<const UnaryExpr&>(*argRoot).op == UnaryOp::AddrOf) {
                    auto& un = static_cast<const UnaryExpr&>(*argRoot);
                    std::tie(tStr, rTarget) = extractBorrowTargetImpl(un.operand.get(), syms_, &activeBorrowsStack_);
                } else if (argRoot && argRoot->kind == ExprKind::Identifier) {
                    auto idName = static_cast<const IdentifierExpr&>(*argRoot).name;
                    auto idSym = syms_.lookup(idName);
                    if (idSym && idSym->type && (idSym->type->isReference() || idSym->type->isArrayView())) {
                        for (const auto& frame : activeBorrowsStack_) {
                            for (const auto& b : frame) {
                                if (b.borrower == idName) {
                                    tStr = b.target;
                                    rTarget = b.rootTarget;
                                    break;
                                }
                            }
                            if (!tStr.empty()) break;
                        }
                    }
                    if (tStr.empty()) {
                        tStr = idName;
                        rTarget = idName;
                    }
                } else if (argRoot && (argRoot->kind == ExprKind::Field || argRoot->kind == ExprKind::Index ||
                                       (argRoot->kind == ExprKind::Unary &&
                                        static_cast<const UnaryExpr&>(*argRoot).op == UnaryOp::Deref))) {
                    std::tie(tStr, rTarget) = extractBorrowTargetImpl(argRoot, syms_, &activeBorrowsStack_);
                } else if (argRoot) {
                    ProvenanceSet argProv = getExprProvenance(argRoot);
                    for (const auto& o : argProv.origins) {
                        if ((o.kind == ProvenanceKind::LocalStack || o.kind == ProvenanceKind::ParameterBorrow) &&
                            !o.detail.empty()) {
                            tStr = o.detail;
                            rTarget = o.detail;
                            break;
                        }
                    }
                }

                if (!rTarget.empty()) {
                    // Reject mutable borrows of outer variables inside parallel loops.
                    if (parallelLoopScopeDepth_ > 0) {
                        size_t targetDepth = syms_.lookupScopeDepth(rTarget);
                        if (targetDepth > 0 && targetDepth < parallelLoopScopeDepth_) {
                            diag_.report(args[i]->loc, Severity::Error,
                                         "data-race safety violation: passing mutable pointer or reference to outer variable '" +
                                         rTarget + "' inside parallel loop is disallowed");
                        }
                    }

                    // Reject aliasing mutable arguments within the same call, while allowing
                    // provably disjoint field paths (s.a, s.b) and constant indices (arr[0], arr[1]).
                    // Two distinct slices sharing a base storage root conflict conservatively.
                    std::string baseStorage = resolveBaseStorage(rTarget);
                    for (const auto& prev : callMutBorrows) {
                        bool sameRootConflict = borrowTargetsConflict(prev.target, prev.root, tStr, rTarget);
                        bool sharedSliceBaseConflict = (prev.root != rTarget &&
                                                        !baseStorage.empty() && baseStorage == prev.baseStorage);
                        if (sameRootConflict || sharedSliceBaseConflict) {
                            diag_.report(args[i]->loc, Severity::Error,
                                         "cannot borrow '" + rTarget + "' as mutable more than once at a time in call to '" +
                                         calleeName + "'");
                            break;
                        }
                    }

                    // Reject conflicts with live borrows (mutable or immutable) from enclosing statements.
                    for (const auto& frame : activeBorrowsStack_) {
                        for (const auto& b : frame) {
                            if (b.isMutable && args[i]->kind == ExprKind::Identifier &&
                                static_cast<const IdentifierExpr&>(*args[i]).name == b.borrower) {
                                continue;
                            }
                            if (borrowTargetsConflict(b.target, b.rootTarget, tStr, rTarget)) {
                                if (b.isMutable) {
                                    diag_.report(args[i]->loc, Severity::Error,
                                                 "cannot borrow '" + rTarget + "' as mutable more than once at a time; already borrowed by '" +
                                                 b.borrower + "'");
                                } else {
                                    diag_.report(args[i]->loc, Severity::Error,
                                                 "cannot borrow '" + rTarget + "' as mutable while also borrowed as immutable by '" +
                                                 b.borrower + "'");
                                }
                                break;
                            }
                        }
                    }

                    callMutBorrows.push_back({tStr, rTarget, baseStorage});
                }
            }
        }

        // Check closure arguments
        if (args[i]->kind == ExprKind::Lambda) {
            auto* caps = getLambdaCaptures(static_cast<const LambdaExpr*>(args[i].get()));
            if (caps) {
                for (const auto& cap : *caps) {
                    if (cap.isMutable) {
                        if (parallelLoopScopeDepth_ > 0 && cap.scopeDepth < parallelLoopScopeDepth_) {
                            diag_.report(args[i]->loc, Severity::Error,
                                         "data-race safety violation: closure with mutable captures cannot be used inside parallel loop; outer variable '" +
                                         cap.name + "' is captured as mutable");
                        }
                        for (const auto& prev : callMutBorrows) {
                            if (borrowTargetsConflict(prev.target, prev.root, cap.name, cap.name)) {
                                diag_.report(args[i]->loc, Severity::Error,
                                             "cannot borrow '" + cap.name + "' as mutable more than once at a time in call to '" +
                                             calleeName + "'");
                                break;
                            }
                        }
                        for (const auto& frame : activeBorrowsStack_) {
                            for (const auto& b : frame) {
                                if (b.borrower == "closure_arg") continue;
                                if (b.isMutable && borrowTargetsConflict(b.target, b.rootTarget, cap.name, cap.name)) {
                                    diag_.report(args[i]->loc, Severity::Error,
                                                 "cannot borrow '" + cap.name + "' as mutable more than once at a time; already borrowed by '" +
                                                 b.borrower + "'");
                                    break;
                                }
                            }
                        }
                        callMutBorrows.push_back({cap.name, cap.name, resolveBaseStorage(cap.name)});
                    }
                }
            }
        } else if (args[i]->kind == ExprKind::Identifier) {
            auto idName = static_cast<IdentifierExpr&>(*args[i]).name;
            for (const auto& frame : activeBorrowsStack_) {
                for (const auto& b : frame) {
                    if (b.borrower == idName && b.isMutable) {
                        if (parallelLoopScopeDepth_ > 0) {
                            size_t targetDepth = syms_.lookupScopeDepth(b.rootTarget);
                            if (targetDepth > 0 && targetDepth < parallelLoopScopeDepth_) {
                                diag_.report(args[i]->loc, Severity::Error,
                                             "data-race safety violation: closure with mutable captures cannot be used inside parallel loop; outer variable '" +
                                             b.rootTarget + "' is captured as mutable");
                            }
                        }
                        for (const auto& prev : callMutBorrows) {
                            if (borrowTargetsConflict(prev.target, prev.root, b.target, b.rootTarget)) {
                                diag_.report(args[i]->loc, Severity::Error,
                                             "cannot borrow '" + b.rootTarget + "' as mutable more than once at a time in call to '" +
                                             calleeName + "'");
                                break;
                            }
                        }
                        callMutBorrows.push_back({b.target, b.rootTarget, resolveBaseStorage(b.rootTarget)});
                    }
                }
            }
        }
    }

    // Group C: Enforce transitive interprocedural disjoint-parameter contracts (Bug #8).
    if (const auto* fnSum = getFunctionSummary(calleeName);
        fnSum && !fnSum->requiresDisjointParams.empty()) {
        auto extractArgStorage = [&](const ast::Expr* arg) -> CallMutBorrow {
            std::string tStr, rTarget;
            std::tie(tStr, rTarget) = extractBorrowTargetImpl(arg, syms_, &activeBorrowsStack_);
            if (rTarget.empty()) {
                ProvenanceSet ap = getExprProvenance(arg);
                for (const auto& o : ap.origins) {
                    if ((o.kind == ProvenanceKind::LocalStack || o.kind == ProvenanceKind::ParameterBorrow) && !o.detail.empty()) {
                        tStr = o.detail;
                        rTarget = o.detail;
                        break;
                    }
                }
            }
            return {tStr.empty() ? rTarget : tStr, rTarget, resolveBaseStorage(rTarget)};
        };
        for (auto [ia, ib] : fnSum->requiresDisjointParams) {
            if (ia < 0 || ib < 0 || ia >= static_cast<int>(args.size()) || ib >= static_cast<int>(args.size())) continue;
            auto aInfo = extractArgStorage(args[ia].get());
            auto bInfo = extractArgStorage(args[ib].get());
            if (aInfo.root.empty() || bInfo.root.empty()) continue;
            bool sameRootConflict = borrowTargetsConflict(aInfo.target, aInfo.root, bInfo.target, bInfo.root);
            bool sharedBaseConflict = (aInfo.root != bInfo.root &&
                                       !aInfo.baseStorage.empty() && aInfo.baseStorage == bInfo.baseStorage);
            if (sameRootConflict || sharedBaseConflict) {
                diag_.report(args[ib]->loc, Severity::Error,
                             "cannot pass overlapping or aliased slices/references ('" + aInfo.target +
                             "' and '" + bInfo.target + "') to '" + calleeName + "' which requires disjoint parameters");
            }
        }
    }

    // Clean up temporary borrows
    if (!activeBorrowsStack_.empty() && !tempBorrows.empty()) {
        auto& topFrame = activeBorrowsStack_.back();
        size_t count = tempBorrows.size();
        while (count > 0 && !topFrame.empty()) {
            topFrame.pop_back();
            --count;
        }
    }
}

bool TypeChecker::checkBorrowMutation(const std::string& targetOrRoot, const std::string& targetExprStr,
                                      SourceLocation loc, const std::string& exemptBorrower) {
    const std::string& effTarget = targetExprStr.empty() ? targetOrRoot : targetExprStr;
    for (const auto& frame : activeBorrowsStack_) {
        for (const auto& b : frame) {
            if (b.borrower == targetOrRoot) continue;
            if (!exemptBorrower.empty() && b.borrower == exemptBorrower) continue;
            if (borrowTargetsConflict(b.target, b.rootTarget, effTarget, targetOrRoot)) {
                diag_.report(loc, Severity::Error,
                             "cannot mutate '" + targetOrRoot + "' while active pointer '" + b.borrower + "' borrows it");
                return false;
            }
        }
    }
    return true;
}

bool TypeChecker::checkBorrowMove(const std::string& targetOrRoot, SourceLocation loc) {
    for (const auto& frame : activeBorrowsStack_) {
        for (const auto& b : frame) {
            if (b.borrower == targetOrRoot) continue;
            if (b.rootTarget == targetOrRoot || b.target == targetOrRoot) {
                diag_.report(loc, Severity::Error,
                             "cannot move '" + targetOrRoot + "' while active pointer '" + b.borrower + "' borrows it");
                return false;
            }
        }
    }
    return true;
}

bool TypeChecker::isRValue(const ast::Expr* expr) {
    if (!expr) return false;
    switch (expr->kind) {
        case ast::ExprKind::Call:
        case ast::ExprKind::MethodCall:
        case ast::ExprKind::Construct:
        case ast::ExprKind::CompoundInit:
        case ast::ExprKind::ArrayInit:
        case ast::ExprKind::Match:
        case ast::ExprKind::Await:
        case ast::ExprKind::Try:
        case ast::ExprKind::IntLiteral:
        case ast::ExprKind::FloatLiteral:
        case ast::ExprKind::StringLiteral:
        case ast::ExprKind::BoolLiteral:
            return true;
        case ast::ExprKind::Ternary: {
            auto& t = static_cast<const ast::TernaryExpr&>(*expr);
            return isRValue(t.thenExpr.get()) && isRValue(t.elseExpr.get());
        }
        case ast::ExprKind::Tuple: {
            auto& tup = static_cast<const ast::TupleExpr&>(*expr);
            for (const auto& el : tup.elements) {
                if (!isRValue(el.get())) return false;
            }
            return true;
        }
        default:
            return false;
    }
}

void TypeChecker::markAssigned(const std::string& name) {
    bool foundInAssigned = false;
    for (auto it = assignedStack_.rbegin(); it != assignedStack_.rend(); ++it) {
        auto found = it->find(name);
        if (found != it->end()) {
            found->second = true;
            foundInAssigned = true;
            break;
        }
    }
    if (!foundInAssigned && !assignedStack_.empty()) {
        assignedStack_.back()[name] = true;
    }
    // Clear moved state upon reassignment
    bool foundInMoved = false;
    for (auto it = movedStack_.rbegin(); it != movedStack_.rend(); ++it) {
        auto found = it->find(name);
        if (found != it->end()) {
            found->second = false;
            foundInMoved = true;
        }
    }
    if (!foundInMoved && !movedStack_.empty()) {
        movedStack_.back()[name] = false;
    }
}

void TypeChecker::markMoved(const std::string& name) {
    bool foundInMoved = false;
    for (auto it = movedStack_.rbegin(); it != movedStack_.rend(); ++it) {
        auto found = it->find(name);
        if (found != it->end()) {
            found->second = true;
            foundInMoved = true;
        }
    }
    if (!foundInMoved && !movedStack_.empty()) {
        movedStack_.back()[name] = true;
    }
    // Also mark as unassigned
    for (auto it = assignedStack_.rbegin(); it != assignedStack_.rend(); ++it) {
        auto found = it->find(name);
        if (found != it->end()) {
            found->second = false;
            return;
        }
    }
    if (!assignedStack_.empty()) {
        assignedStack_.back()[name] = false;
    }
}

bool TypeChecker::isMoved(const std::string& name) const {
    for (auto it = movedStack_.rbegin(); it != movedStack_.rend(); ++it) {
        auto found = it->find(name);
        if (found != it->end()) {
            return found->second;
        }
    }
    return false;
}

bool TypeChecker::isAssigned(const std::string& name) const {
    for (auto it = assignedStack_.rbegin(); it != assignedStack_.rend(); ++it) {
        auto found = it->find(name);
        if (found != it->end()) {
            return found->second;
        }
    }
    auto sym = syms_.lookup(name);
    if (sym && (sym->isParameter || sym->isFunction || sym->isConst)) {
        return true;
    }
    return true;
}

void TypeChecker::markFieldAssigned(const std::string& varName, const std::string& fieldName) {
    for (auto it = uninitFieldsStack_.rbegin(); it != uninitFieldsStack_.rend(); ++it) {
        auto found = it->find(varName);
        if (found != it->end()) {
            found->second.erase(fieldName);
            return;
        }
    }
}

void TypeChecker::markAllFieldsAssigned(const std::string& varName) {
    for (auto it = uninitFieldsStack_.rbegin(); it != uninitFieldsStack_.rend(); ++it) {
        auto found = it->find(varName);
        if (found != it->end()) {
            found->second.clear();
            return;
        }
    }
}

bool TypeChecker::isFieldUninitialized(const std::string& varName, const std::string& fieldName) const {
    for (auto it = uninitFieldsStack_.rbegin(); it != uninitFieldsStack_.rend(); ++it) {
        auto found = it->find(varName);
        if (found != it->end()) {
            return found->second.count(fieldName) > 0;
        }
    }
    return false;
}

// Arrays > 256 elements use sentinel -1 to switch the set from "uninitialized"
// indices to "initialized" indices, avoiding large per-declaration sets.
void TypeChecker::markArrayElementAssigned(const std::string& arrName, int64_t idx) {
    for (auto it = uninitArrayElementsStack_.rbegin(); it != uninitArrayElementsStack_.rend(); ++it) {
        auto found = it->find(arrName);
        if (found != it->end()) {
            if (found->second.count(-1) > 0) {
                if (idx >= 0) found->second.insert(idx);
            } else {
                found->second.erase(idx);
            }
            return;
        }
    }
}

void TypeChecker::markAllArrayElementsAssigned(const std::string& arrName) {
    for (auto it = uninitArrayElementsStack_.rbegin(); it != uninitArrayElementsStack_.rend(); ++it) {
        auto found = it->find(arrName);
        if (found != it->end()) {
            found->second.clear();
            return;
        }
    }
}

bool TypeChecker::isArrayElementUninitialized(const std::string& arrName, int64_t idx) const {
    for (auto it = uninitArrayElementsStack_.rbegin(); it != uninitArrayElementsStack_.rend(); ++it) {
        auto found = it->find(arrName);
        if (found != it->end()) {
            if (found->second.count(-1) > 0) {
                return found->second.count(idx) == 0;
            }
            return found->second.count(idx) > 0;
        }
    }
    return false;
}

bool TypeChecker::isArrayPartiallyInitialized(const std::string& arrName, int64_t totalSize) const {
    for (auto it = uninitArrayElementsStack_.rbegin(); it != uninitArrayElementsStack_.rend(); ++it) {
        auto found = it->find(arrName);
        if (found != it->end()) {
            if (found->second.count(-1) > 0) return found->second.size() > 1;
            return !found->second.empty() && static_cast<int64_t>(found->second.size()) < totalSize;
        }
    }
    return false;
}

bool TypeChecker::isArrayCompletelyUninitialized(const std::string& arrName, int64_t totalSize) const {
    for (auto it = uninitArrayElementsStack_.rbegin(); it != uninitArrayElementsStack_.rend(); ++it) {
        auto found = it->find(arrName);
        if (found != it->end()) {
            if (found->second.count(-1) > 0) return found->second.size() <= 1;
            if (totalSize > 0) return static_cast<int64_t>(found->second.size()) >= totalSize;
            return !found->second.empty();
        }
    }
    return false;
}

bool TypeChecker::hasAnyUninitializedField(const std::string& varName, std::string* outFirstField) const {
    for (auto it = uninitFieldsStack_.rbegin(); it != uninitFieldsStack_.rend(); ++it) {
        auto found = it->find(varName);
        if (found != it->end() && !found->second.empty()) {
            if (outFirstField) *outFirstField = *found->second.begin();
            return true;
        }
    }
    return false;
}

// Type resolution.

const Type* TypeChecker::resolveNamedType(const std::string& name, SourceLocation loc) {
    if (name.find("::") != std::string::npos) {
        size_t colonPos = name.find("::");
        std::string prefix = name.substr(0, colonPos);
        std::string member = name.substr(colonPos + 2);

        if (!currentModuleScope_) {
            diag_.report(loc, Severity::Error, "unknown module namespace '" + prefix + "'");
            return tc_.getI32();
        }

        auto it = currentModuleScope_->aliasToModule.find(prefix);
        if (it == currentModuleScope_->aliasToModule.end()) {
            diag_.report(loc, Severity::Error, "unknown module alias or namespace '" + prefix + "'");
            return tc_.getI32();
        }

        const ModuleScope* targetMod = it->second;

        // Check exported types
        auto tyIt = targetMod->exportedTypes.find(member);
        if (tyIt != targetMod->exportedTypes.end()) {
            return tyIt->second;
        }

        // Check if it was private in targetMod
        auto privIt = targetMod->types.find(member);
        if (privIt != targetMod->types.end()) {
            diag_.report(loc, Severity::Error, "'" + member + "' is private to module '" + targetMod->logicalName + "'");
            return tc_.getI32();
        }

        diag_.report(loc, Severity::Error, "'" + member + "' is not declared in module '" + targetMod->logicalName + "'");
        return tc_.getI32();
    }

    // Unqualified name: check current module's local types first
    if (currentModuleScope_) {
        auto it = currentModuleScope_->types.find(name);
        if (it != currentModuleScope_->types.end()) {
            return it->second;
        }
    }

    // Check TypeContext global types
    auto sTy = tc_.findRecord(name);
    if (sTy) return sTy;

    auto eTy = tc_.findEnum(name);
    if (eTy) return eTy;

    if (name == "float4") return tc_.getFloat4();
    if (name == "float8") return tc_.getFloat8();
    if (name == "int4") return tc_.getInt4();
    if (name == "int8") return tc_.getInt8();
    if (name == "int16") return tc_.getInt16();

    diag_.report(loc, Severity::Error, "unresolved type: " + name);
    return tc_.getI32();
}

const Symbol* TypeChecker::findSymbol(const std::string& name, SourceLocation loc) {
    if (name.find("::") != std::string::npos) {
        size_t colonPos = name.find("::");
        std::string prefix = name.substr(0, colonPos);
        std::string member = name.substr(colonPos + 2);

        if (prefix == "Option" || prefix == "Result") {
            return nullptr; // Handled as enum variant
        }
        const Type* eTy = tc_.findEnum(prefix);
        if (eTy && eTy->findVariant(member)) {
            return nullptr; // Handled as enum variant
        }

        if (!currentModuleScope_) {
            diag_.report(loc, Severity::Error, "unknown module namespace '" + prefix + "'");
            return nullptr;
        }

        auto it = currentModuleScope_->aliasToModule.find(prefix);
        if (it == currentModuleScope_->aliasToModule.end()) {
            diag_.report(loc, Severity::Error, "unknown module alias or namespace '" + prefix + "'");
            return nullptr;
        }

        const ModuleScope* targetMod = it->second;

        // Check exported symbols
        auto symIt = targetMod->exportedSymbols.find(member);
        if (symIt != targetMod->exportedSymbols.end()) {
            return &symIt->second;
        }

        // Check if it was private in targetMod
        auto privIt = targetMod->symbols.find(member);
        if (privIt != targetMod->symbols.end()) {
            diag_.report(loc, Severity::Error, "'" + member + "' is private to module '" + targetMod->logicalName + "'");
            return nullptr;
        }

        diag_.report(loc, Severity::Error, "'" + member + "' is not declared in module '" + targetMod->logicalName + "'");
        return nullptr;
    }

    if (auto* s = syms_.lookup(name)) {
        return s;
    }
    if (currentModuleScope_) {
        auto it = currentModuleScope_->symbols.find(name);
        if (it != currentModuleScope_->symbols.end()) {
            return &it->second;
        }
    }
    return nullptr;
}

const Type* TypeChecker::resolveType(const ast::TypeNode& node) {
    return resolveTypeImpl(node, 0);
}

const Type* TypeChecker::resolveTypeImpl(const ast::TypeNode& node, int depth) {
    if (depth > MAX_TYPE_DEPTH) {
        diag_.report(node.loc, Severity::Error,
                     "type nesting depth exceeds maximum supported limit of " + std::to_string(MAX_TYPE_DEPTH));
        return tc_.getI32();
    }
    switch (node.kind) {
        case TypeNodeKind::Primitive: {
            auto& pt = static_cast<const PrimitiveTypeNode&>(node);
            switch (pt.primKind) {
                case PrimitiveKind::Void:          return tc_.getVoid();
                case PrimitiveKind::Bool:          return tc_.getBool();
                case PrimitiveKind::Char:          return tc_.getU8();   // char is u8
                case PrimitiveKind::Byte:          return tc_.getU8();
                case PrimitiveKind::Short:         return tc_.getI16();
                case PrimitiveKind::Int:           return tc_.getI32();
                case PrimitiveKind::Long:          return tc_.getI64();
                case PrimitiveKind::UnsignedChar:  return tc_.getU8();
                case PrimitiveKind::UnsignedShort: return tc_.getU16();
                case PrimitiveKind::UnsignedInt:   return tc_.getU32();
                case PrimitiveKind::UnsignedLong:  return tc_.getU64();
                case PrimitiveKind::Float:         return tc_.getF32();
                case PrimitiveKind::Double:        return tc_.getF64();
                case PrimitiveKind::SizeT:         return tc_.getUsize();
                case PrimitiveKind::PtrdiffT:      return tc_.getIsize();
                case PrimitiveKind::U8:            return tc_.getU8();
                case PrimitiveKind::U16:           return tc_.getU16();
                case PrimitiveKind::U32:           return tc_.getU32();
                case PrimitiveKind::U64:           return tc_.getU64();
                case PrimitiveKind::U128:
                case PrimitiveKind::I128:
                    diag_.report(pt.loc, Severity::Error,
                                 "128-bit integers are not yet supported in this compiler release");
                    return tc_.getI64();
                case PrimitiveKind::Usize:         return tc_.getUsize();
                case PrimitiveKind::I8:            return tc_.getI8();
                case PrimitiveKind::I16:           return tc_.getI16();
                case PrimitiveKind::I32:           return tc_.getI32();
                case PrimitiveKind::I64:           return tc_.getI64();
                case PrimitiveKind::Isize:         return tc_.getIsize();
                case PrimitiveKind::Float4:        return tc_.getFloat4();
                case PrimitiveKind::Float8:        return tc_.getFloat8();
                case PrimitiveKind::Int4:          return tc_.getInt4();
                case PrimitiveKind::Int8:          return tc_.getInt8();
                case PrimitiveKind::Int16:         return tc_.getInt16();
            }
            break;
        }
        case TypeNodeKind::Array: {
            auto& at = static_cast<const ArrayTypeNode&>(node);
            auto elemTy = resolveTypeImpl(*at.elementType, depth + 1);
            if (elemTy && elemTy->isVoid()) {
                diag_.report(at.loc, Severity::Error, "cannot form array or slice of type 'void'");
                elemTy = tc_.getI32();
            }
            if (at.sizeExpr) {
                // Fixed size array
                auto eval = evalIntConstExpr(*at.sizeExpr);
                if (eval.divByZero) {
                    diag_.report(at.sizeExpr->loc, Severity::Error, "division by zero in array size expression");
                    return tc_.getArray(elemTy, 0, at.isConst);
                }
                if (eval.overflow) {
                    diag_.report(at.sizeExpr->loc, Severity::Error, "integer overflow in array size expression");
                    return tc_.getArray(elemTy, 0, at.isConst);
                }
                if (!eval.isConst) {
                    diag_.report(at.sizeExpr->loc, Severity::Error,
                                 "variable-length arrays are not supported; array size must be a constant integer expression");
                    return tc_.getArray(elemTy, 0, at.isConst);
                }
                if (eval.value < 0) {
                    diag_.report(at.sizeExpr->loc, Severity::Error,
                                 "array size cannot be negative: " + std::to_string(eval.value));
                    return tc_.getArray(elemTy, 0, at.isConst);
                }
                return tc_.getArray(elemTy, eval.value, at.isConst);
            }
            // Unsized = view
            return tc_.getArrayView(elemTy, at.isConst);
        }
        case TypeNodeKind::Named: {
            auto& nt = static_cast<const NamedTypeNode&>(node);
            if (!nt.typeArgs.empty()) {
                auto tmplStruct = findGenericStruct(nt.name);
                if (tmplStruct) {
                    std::vector<const Type*> resolvedArgs;
                    for (const auto& ta : nt.typeArgs) resolvedArgs.push_back(resolveTypeImpl(*ta, depth + 1));
                    return instantiateGenericStruct(*tmplStruct, resolvedArgs, nt.loc);
                }
                auto tmplEnum = findGenericEnum(nt.name);
                if (tmplEnum) {
                    std::vector<const Type*> resolvedArgs;
                    for (const auto& ta : nt.typeArgs) resolvedArgs.push_back(resolveTypeImpl(*ta, depth + 1));
                    return instantiateGenericEnum(*tmplEnum, resolvedArgs, nt.loc);
                }
                if (nt.name == "Task" && nt.typeArgs.size() == 1) {
                    auto inner = resolveTypeImpl(*nt.typeArgs[0], depth + 1);
                    return tc_.getTask(inner);
                }
                if (nt.name == "Option" && nt.typeArgs.size() == 1) {
                    auto inner = resolveTypeImpl(*nt.typeArgs[0], depth + 1);
                    if (inner && inner->isVoid()) {
                        diag_.report(nt.loc, Severity::Error, "Option<void> is invalid; Option payload cannot be 'void'");
                    }
                    bool isNiche = inner && inner->isHandle();
                    std::string optName = "Option<" + inner->toString() + ">";
                    auto existing = tc_.findEnum(optName);
                    if (existing) return existing;
                    std::vector<EnumVariantType> variants;
                    variants.push_back(EnumVariantType{"Some", 0, {inner}});
                    variants.push_back(EnumVariantType{"None", 1, {}});
                    return tc_.getEnum(optName, std::move(variants), isNiche);
                }
                if (nt.name == "Result" && nt.typeArgs.size() == 2) {
                    auto okTy = resolveTypeImpl(*nt.typeArgs[0], depth + 1);
                    auto errTy = resolveTypeImpl(*nt.typeArgs[1], depth + 1);
                    if ((okTy && okTy->isVoid()) || (errTy && errTy->isVoid())) {
                        diag_.report(nt.loc, Severity::Error, "Result type parameters cannot be 'void'");
                    }
                    std::string resName = "Result<" + okTy->toString() + ", " + errTy->toString() + ">";
                    auto existing = tc_.findEnum(resName);
                    if (existing) return existing;
                    std::vector<EnumVariantType> variants;
                    variants.push_back(EnumVariantType{"Ok", 0, {okTy}});
                    variants.push_back(EnumVariantType{"Err", 1, {errTy}});
                    return tc_.getEnum(resName, std::move(variants), false);
                }
            }
            return resolveNamedType(nt.name, nt.loc);
        }
        case TypeNodeKind::Reference: {
            auto& rt = static_cast<const ReferenceTypeNode&>(node);
            auto refTy = resolveTypeImpl(*rt.referentType, depth + 1);
            if (!rt.isPointer && refTy && refTy->isVoid()) {
                diag_.report(rt.loc, Severity::Error, "cannot form reference '&void' to type 'void'");
            }
            return tc_.getReference(refTy, rt.isConst, rt.isPointer);
        }
        case TypeNodeKind::Handle: {
            auto& ht = static_cast<const HandleTypeNode&>(node);
            auto elemTy = resolveTypeImpl(*ht.innerType, depth + 1);
            if (elemTy && elemTy->isVoid()) {
                diag_.report(ht.loc, Severity::Error, "Handle element type cannot be 'void'");
            }
            return tc_.getHandle(elemTy);
        }
        case TypeNodeKind::Slab: {
            auto& st = static_cast<const SlabTypeNode&>(node);
            auto elemTy = resolveTypeImpl(*st.elementType, depth + 1);
            if (elemTy && elemTy->isVoid()) {
                diag_.report(st.loc, Severity::Error, "Slab element type cannot be 'void'");
            }
            int64_t cap = 0;
            if (st.capacityExpr) {
                auto eval = evalIntConstExpr(*st.capacityExpr);
                if (eval.isConst && !eval.overflow && !eval.divByZero && eval.value > 0) {
                    cap = eval.value;
                }
            }
            return tc_.getSlab(elemTy, cap);
        }
        case TypeNodeKind::Auto: {
            return nullptr;
        }
        case TypeNodeKind::Tuple: {
            auto& tt = static_cast<const ast::TupleTypeNode&>(node);
            std::vector<const Type*> elemTypes;
            for (const auto& elem : tt.elements) {
                auto elTy = resolveTypeImpl(*elem, depth + 1);
                if (elTy && elTy->isVoid()) {
                    diag_.report(elem->loc, Severity::Error, "tuple element cannot be of type 'void'");
                }
                elemTypes.push_back(elTy);
            }
            return tc_.getTuple(std::move(elemTypes));
        }
        case TypeNodeKind::Function: {
            auto& ft = static_cast<const ast::FunctionTypeNode&>(node);
            auto retTy = resolveTypeImpl(*ft.returnType, depth + 1);
            std::vector<const Type*> paramTypes;
            for (const auto& p : ft.paramTypes) {
                auto pTy = resolveTypeImpl(*p, depth + 1);
                if (pTy && pTy->isVoid()) {
                    diag_.report(p->loc, Severity::Error, "function parameter cannot be of type 'void'");
                }
                paramTypes.push_back(pTy);
            }
            return tc_.getFunction(retTy, std::move(paramTypes), {}, ft.isVariadic);
        }
        case TypeNodeKind::Task: {
            auto& tt = static_cast<const ast::TaskTypeNode&>(node);
            auto elemTy = tt.elementType ? resolveTypeImpl(*tt.elementType, depth + 1) : tc_.getVoid();
            return tc_.getTask(elemTy);
        }
    }
    return tc_.getI32();
}

// C ABI boundary rules: extern "C", @export, and @c_layout reject fat-pointer
// closures/slices, async tasks/functions, and slabs.
void TypeChecker::checkCAbiType(const Type* ty, SourceLocation loc) {
    std::unordered_set<const Type*> visited;
    auto checkImpl = [&](auto& self, const Type* t) -> void {
        if (!t || !visited.insert(t).second) return;
        if (t->isFunction()) {
            diag_.report(loc, Severity::Error,
                         "closure type '" + t->toString() + "' has a 16-byte fat-pointer layout and cannot cross C ABI boundaries directly");
            return;
        }
        if (t->isTask()) {
            diag_.report(loc, Severity::Error,
                         "task type '" + t->toString() + "' cannot cross C ABI boundaries directly");
            return;
        }
        if (t->isArrayView()) {
            diag_.report(loc, Severity::Error,
                         "slice type '" + t->toString() + "' has a 16-byte fat-pointer layout and cannot cross C ABI boundaries directly; use raw pointer (*T) instead");
            return;
        }
        if (t->isSlab()) {
            diag_.report(loc, Severity::Error,
                         "slab type '" + t->toString() + "' cannot cross C ABI boundaries directly");
            return;
        }
        if (t->isReference() || t->isArray()) {
            self(self, t->elementType);
        } else if (t->isTuple()) {
            for (const auto* el : t->tupleElements) {
                self(self, el);
            }
        } else if (t->isRecord()) {
            for (const auto& f : t->structFields) {
                if (f.name == "_vptr") continue;
                self(self, f.type);
            }
        } else if (t->isEnum()) {
            for (const auto& v : t->enumVariants) {
                for (const auto* p : v.payloadTypes) {
                    self(self, p);
                }
            }
        }
    };
    checkImpl(checkImpl, ty);
}

void TypeChecker::checkFunctionCAbi(const ast::FunctionDecl& fn) {
    bool isCAbi = fn.isExported || (fn.isExtern && (fn.linkage == "C" || fn.linkage.empty()));
    if (!isCAbi) return;

    if (fn.isAsync) {
        diag_.report(fn.loc, Severity::Error,
                     "async function '" + fn.name + "' cannot have C linkage or be exported directly across C ABI boundary");
        return;
    }

    if (fn.returnType) {
        auto retTy = resolveType(*fn.returnType);
        checkCAbiType(retTy, fn.returnType->loc);
    }
    for (const auto& p : fn.params) {
        if (p.type) {
            auto pTy = resolveType(*p.type);
            if (p.isArray) {
                pTy = tc_.getArrayView(pTy, p.isConst);
            }
            checkCAbiType(pTy, p.loc);
        }
    }
}

void TypeChecker::checkStructCAbi(const ast::StructDecl& sd) {
    if (sd.layout != ast::LayoutDirective::CLayout) return;

    for (const auto& f : sd.fields) {
        if (f.type) {
            auto fTy = resolveType(*f.type);
            checkCAbiType(fTy, f.loc);
        }
    }
    for (const auto& m : sd.methods) {
        if (m.returnType) {
            auto mRet = resolveType(*m.returnType);
            checkCAbiType(mRet, m.returnType->loc);
        }
        for (const auto& p : m.params) {
            if (p.type) {
                auto pTy = resolveType(*p.type);
                if (p.isArray) {
                    pTy = tc_.getArrayView(pTy, p.isConst);
                }
                checkCAbiType(pTy, p.loc);
            }
        }
    }
}

// Expression checking.

const Type* TypeChecker::checkExpr(ast::Expr& expr) {
    if (++exprDepth_ > MAX_EXPR_DEPTH) {
        diag_.report(expr.loc, Severity::Error,
                     "expression nesting depth exceeds maximum supported limit of " +
                     std::to_string(MAX_EXPR_DEPTH));
        --exprDepth_;
        return tc_.getI32();
    }
    struct ExprDepthScope {
        int& d;
        ~ExprDepthScope() { --d; }
    } scope{exprDepth_};

    const Type* ty = nullptr;
    switch (expr.kind) {
        case ExprKind::IntLiteral:   ty = checkIntLiteral(static_cast<IntLiteralExpr&>(expr)); break;
        case ExprKind::FloatLiteral: ty = checkFloatLiteral(static_cast<FloatLiteralExpr&>(expr)); break;
        case ExprKind::BoolLiteral:  ty = checkBoolLiteral(static_cast<BoolLiteralExpr&>(expr)); break;
        case ExprKind::StringLiteral: ty = checkStringLiteral(static_cast<StringLiteralExpr&>(expr)); break;
        case ExprKind::Identifier:   ty = checkIdentifier(static_cast<IdentifierExpr&>(expr)); break;
        case ExprKind::Binary:       ty = checkBinary(static_cast<BinaryExpr&>(expr)); break;
        case ExprKind::Unary:        ty = checkUnary(static_cast<UnaryExpr&>(expr)); break;
        case ExprKind::Assign:       ty = checkAssign(static_cast<AssignExpr&>(expr)); break;
        case ExprKind::Call:         ty = checkCall(static_cast<CallExpr&>(expr)); break;
        case ExprKind::MethodCall:   ty = checkMethodCall(static_cast<MethodCallExpr&>(expr)); break;
        case ExprKind::Index:        ty = checkIndex(static_cast<IndexExpr&>(expr)); break;
        case ExprKind::Field:        ty = checkField(static_cast<FieldExpr&>(expr)); break;
        case ExprKind::Cast:         ty = checkCast(static_cast<CastExpr&>(expr)); break;
        case ExprKind::ArrayInit:    ty = checkArrayInit(static_cast<ArrayInitExpr&>(expr)); break;
        case ExprKind::CompoundInit: ty = checkCompoundInit(static_cast<CompoundInitExpr&>(expr)); break;
        case ExprKind::This:         ty = checkThis(static_cast<ThisExpr&>(expr)); break;
        case ExprKind::Construct:    ty = checkConstruct(static_cast<ConstructExpr&>(expr)); break;
        case ExprKind::Match:        ty = checkMatchExpr(static_cast<MatchExpr&>(expr)); break;
        case ExprKind::Try:          ty = checkTryExpr(static_cast<TryExpr&>(expr)); break;
        case ExprKind::Ternary:      ty = checkTernary(static_cast<TernaryExpr&>(expr)); break;
        case ExprKind::Tuple:        ty = checkTuple(static_cast<TupleExpr&>(expr)); break;
        case ExprKind::TupleIndex:   ty = checkTupleIndex(static_cast<TupleIndexExpr&>(expr)); break;
        case ExprKind::Lambda:       ty = checkLambda(static_cast<LambdaExpr&>(expr)); break;
        case ExprKind::Range:        ty = checkRange(static_cast<RangeExpr&>(expr)); break;
        case ExprKind::Await:        ty = checkAwait(static_cast<AwaitExpr&>(expr)); break;
        case ExprKind::Sizeof: {
            auto& se = static_cast<SizeofExpr&>(expr);
            const Type* targetTy = nullptr;
            if (se.targetType) {
                targetTy = resolveType(*se.targetType);
            } else if (se.targetExpr) {
                targetTy = checkExpr(*se.targetExpr);
            }
            if (targetTy && !targetTy->isVoid()) {
                se.evaluatedSize = targetTy->size();
            } else {
                diag_.report(se.loc, Severity::Error, "invalid operand type for 'sizeof'");
                se.evaluatedSize = 0;
            }
            ty = tc_.getU64();
            break;
        }
    }
    setExprType(&expr, ty);
    return ty;
}

const Type* TypeChecker::checkIntLiteral(IntLiteralExpr& expr) {
    if (expr.value > INT32_MAX || expr.value < INT32_MIN) {
        return tc_.getI64();
    }
    return tc_.getI32();
}

const Type* TypeChecker::checkFloatLiteral(FloatLiteralExpr& expr) {
    if (expr.isSinglePrecision) {
        return tc_.getF32();
    }
    return tc_.getF64();
}

const Type* TypeChecker::checkBoolLiteral(BoolLiteralExpr& /*expr*/) {
    return tc_.getBool();
}

const Type* TypeChecker::checkStringLiteral(StringLiteralExpr& /*expr*/) {
    return tc_.getArrayView(tc_.getU8(), /*isConst=*/true);
}

const Type* TypeChecker::checkIdentifier(IdentifierExpr& expr) {
    auto it = exprTypes_.find(&expr);
    if (it != exprTypes_.end()) return it->second;

    if (expr.name.find("::") != std::string::npos) {
        size_t colon = expr.name.find("::");
        std::string eName = expr.name.substr(0, colon);
        std::string vName = expr.name.substr(colon + 2);
        if (eName == "Option" && vName == "None") {
            std::vector<EnumVariantType> variants;
            variants.push_back(EnumVariantType{"Some", 0, {tc_.getI32()}});
            variants.push_back(EnumVariantType{"None", 1, {}});
            return tc_.getEnum("Option<int>", std::move(variants), false);
        }
        const Type* eTy = tc_.findEnum(eName);
        if (eTy) {
            auto v = eTy->findVariant(vName);
            if (v) return eTy;
        }
    }

    auto sym = findSymbol(expr.name, expr.loc);
    if (!sym) {
        if (expr.name.find("::") != std::string::npos) {
            return tc_.getI32(); // already reported in findSymbol
        }
        if (currentRecord_) {
            auto f = currentRecord_->findField(expr.name);
            if (f) {
                if (!activeLambdaStack_.empty()) {
                    diag_.report(expr.loc, Severity::Error,
                                 "cannot implicitly capture 'this' inside lambda expression when accessing field '" + expr.name + "'");
                }
                ProvenanceSet thisProv(ProvenanceKind::ThisBorrow, 0, "this");
                setExprProvenance(&expr, thisProv);
                return f->type ? f->type : tc_.getI32();
            }
        }
        diag_.report(expr.loc, Severity::Error,
                     "use of undeclared identifier '" + expr.name + "'");
        return tc_.getI32(); // recovery
    }

    if (!sym->mangledName.empty()) {
        expr.name = sym->mangledName;
    }

    if (isMoved(expr.name)) {
        diag_.report(expr.loc, Severity::Error,
                     "use of moved variable '" + expr.name + "'");
    } else if (!sym->isFunction && !sym->isParameter && !sym->isConst && !sym->type->isArray() &&
               !sym->type->isRef() && !isAssigned(expr.name)) {
        diag_.report(expr.loc, Severity::Error,
                     "variable '" + expr.name + "' is used before being initialized");
    }

    ProvenanceSet pSet = getVarProvenance(sym->name);
    if (pSet.empty() && !sym->provenance.empty()) {
        pSet = sym->provenance;
    }
    if (pSet.empty() && sym->regionId > 0) {
        pSet = ProvenanceSet(ProvenanceKind::LocalRegion, sym->regionId);
    }
    if (!pSet.empty()) {
        setExprProvenance(&expr, pSet);
    }

    if (!activeLambdaStack_.empty() && sym && !sym->isFunction && !sym->isGlobal) {
        size_t sDepth = syms_.lookupScopeDepth(expr.name);
        for (auto& lctx : activeLambdaStack_) {
            if (sDepth > 1 && sDepth < lctx.scopeDepth) {
                if (!lctx.captures.count(expr.name)) {
                    lctx.captures[expr.name] = LambdaCapture{expr.name, sym->type, false, sDepth, expr.loc};
                }
            }
        }
    }

    const Type* retTy = sym->type;
    if (sym->isFunction && sym->isUnsafe && unsafeScopeDepth_ == 0) {
        diag_.report(expr.loc, Severity::Error,
                     "unsafe operation: referencing unsafe function '" + expr.name +
                     "' requires an 'unsafe { ... }' block or 'unsafe' function");
    } else if (strictFfi_ && sym->isFunction && unsafeScopeDepth_ == 0) {
        const FunctionBorrowSummary* refSummary = getFunctionSummary(expr.name);
        if (!refSummary && !sym->mangledName.empty()) {
            refSummary = getFunctionSummary(sym->mangledName);
        }
        if (refSummary && refSummary->isExternal && !isKnownNoEscapeLibcFn(expr.name)) {
            diag_.report(expr.loc, Severity::Error,
                         "unsafe operation: referencing external C function '" + expr.name +
                         "' requires an 'unsafe { ... }' block or 'unsafe' function under --strict-ffi");
        }
    }
    if ((sym->isConst || (retTy && retTy->isConst)) && retTy && !retTy->isConst) {
        if (retTy->isArray()) {
            retTy = tc_.getArray(retTy->elementType, retTy->arraySize, true);
        } else if (retTy->isArrayView()) {
            retTy = tc_.getArrayView(retTy->elementType, true);
        }
    }
    return retTy;
}

const Type* TypeChecker::checkBinary(BinaryExpr& expr) {
    auto propagateBinProv = [this](BinaryExpr& b, const Type* resTy) {
        if (!resTy) return;
        if (resTy->isPointer() || resTy->isReference() || resTy->isArrayView()) {
            const Type* lTy = getExprType(b.lhs.get());
            const Type* rTy = getExprType(b.rhs.get());
            ProvenanceSet prov;
            if (lTy && (lTy->isPointer() || lTy->isReference() || lTy->isArrayView())) {
                prov.merge(getExprProvenance(b.lhs.get()));
            }
            if (rTy && (rTy->isPointer() || rTy->isReference() || rTy->isArrayView())) {
                prov.merge(getExprProvenance(b.rhs.get()));
            }
            if (!prov.empty()) {
                setExprProvenance(&b, prov);
                if (prov.hasRegion()) setExprRegionProvenance(&b, prov.primaryRegionId());
            }
        }
    };

    // Collect the left spine of binary expressions to avoid deep recursion
    std::vector<BinaryExpr*> spine;
    BinaryExpr* curr = &expr;
    while (curr->lhs && curr->lhs->kind == ExprKind::Binary) {
        spine.push_back(curr);
        curr = static_cast<BinaryExpr*>(curr->lhs.get());
    }

    if (!spine.empty()) {
        auto leftTy = checkExpr(*curr->lhs);
        auto rightTy = checkExpr(*curr->rhs);
        auto accTy = checkBinaryOpTypes(*curr, leftTy, rightTy);
        setExprType(curr, accTy);
        propagateBinProv(*curr, accTy);

        for (auto it = spine.rbegin(); it != spine.rend(); ++it) {
            BinaryExpr* b = *it;
            auto rTy = checkExpr(*b->rhs);
            accTy = checkBinaryOpTypes(*b, accTy, rTy);
            setExprType(b, accTy);
            propagateBinProv(*b, accTy);
        }
        return accTy;
    }

    auto lhsTy = checkExpr(*expr.lhs);
    auto rhsTy = checkExpr(*expr.rhs);
    auto resTy = checkBinaryOpTypes(expr, lhsTy, rhsTy);
    propagateBinProv(expr, resTy);
    return resTy;
}

const Type* TypeChecker::checkBinaryOpTypes(BinaryExpr& expr, const Type* lhsTy, const Type* rhsTy) {
    if (!lhsTy || !rhsTy) return tc_.getI32();

    // Check for overloaded operator on record (struct/class) types
    const Type* recTy = lhsTy;
    if (recTy && recTy->isReference()) recTy = recTy->elementType;
    if (recTy && recTy->isRecord()) {
        std::string opMethodName;
        switch (expr.op) {
            case BinaryOp::Add:    opMethodName = "operator+"; break;
            case BinaryOp::Sub:    opMethodName = "operator-"; break;
            case BinaryOp::Mul:    opMethodName = "operator*"; break;
            case BinaryOp::Div:    opMethodName = "operator/"; break;
            case BinaryOp::Mod:    opMethodName = "operator%"; break;
            case BinaryOp::EqEq:   opMethodName = "operator=="; break;
            case BinaryOp::NotEq:  opMethodName = "operator!="; break;
            case BinaryOp::Lt:     opMethodName = "operator<"; break;
            case BinaryOp::LtEq:   opMethodName = "operator<="; break;
            case BinaryOp::Gt:     opMethodName = "operator>"; break;
            case BinaryOp::GtEq:   opMethodName = "operator>="; break;
            case BinaryOp::BitAnd: opMethodName = "operator&"; break;
            case BinaryOp::BitOr:  opMethodName = "operator|"; break;
            case BinaryOp::BitXor: opMethodName = "operator^"; break;
            case BinaryOp::Shl:    opMethodName = "operator<<"; break;
            case BinaryOp::Shr:    opMethodName = "operator>>"; break;
            default: break;
        }
        if (!opMethodName.empty()) {
            const MethodType* m = recTy->findMethod(opMethodName, 1);
            if (m && m->paramTypes.size() == 1) {
                const Type* expectedRhs = m->paramTypes[0];
                const Type* actualRhs = rhsTy;
                if (expectedRhs->isReference()) expectedRhs = expectedRhs->elementType;
                if (actualRhs->isReference()) actualRhs = actualRhs->elementType;
                if (*expectedRhs == *actualRhs || actualRhs->isImplicitlyConvertibleTo(*expectedRhs)) {
                    expr.overloadedMethod = opMethodName;
                    setExprType(&expr, m->returnType);
                    return m->returnType;
                }
            }
        }
    }

    // Dereference language references (T&) for built-in operator checks (keep raw pointers intact)
    if (lhsTy->isRef() && lhsTy->elementType) lhsTy = lhsTy->elementType;
    if (rhsTy->isRef() && rhsTy->elementType) rhsTy = rhsTy->elementType;

    if (lhsTy->isSIMDVector() || rhsTy->isSIMDVector()) {
        if (expr.op == BinaryOp::And || expr.op == BinaryOp::Or ||
            expr.op == BinaryOp::Lt || expr.op == BinaryOp::Gt ||
            expr.op == BinaryOp::LtEq || expr.op == BinaryOp::GtEq ||
            expr.op == BinaryOp::EqEq || expr.op == BinaryOp::NotEq) {
            diag_.report(expr.loc, Severity::Error,
                         "relational and logical operators are not supported on SIMD vectors");
            return tc_.getBool();
        }
        const Type* vecTy = lhsTy->isSIMDVector() ? lhsTy : rhsTy;
        if (vecTy->elementType && vecTy->elementType->isFloat() &&
            (expr.op == BinaryOp::BitAnd || expr.op == BinaryOp::BitOr || expr.op == BinaryOp::BitXor ||
             expr.op == BinaryOp::Mod || expr.op == BinaryOp::Shl || expr.op == BinaryOp::Shr)) {
            diag_.report(expr.loc, Severity::Error,
                         "bitwise and modulo operators are not supported on floating-point SIMD vectors");
            return vecTy;
        }
        if (lhsTy->isSIMDVector() && rhsTy->isSIMDVector()) {
            if (*lhsTy == *rhsTy) {
                return lhsTy;
            }
            diag_.report(expr.loc, Severity::Error,
                         "SIMD vector binary operations require identical vector types: " +
                         lhsTy->toString() + " vs " + rhsTy->toString());
            return lhsTy;
        }
        if (lhsTy->isSIMDVector() && rhsTy->isNumeric()) {
            return lhsTy;
        }
        if (lhsTy->isNumeric() && rhsTy->isSIMDVector()) {
            return rhsTy;
        }
        diag_.report(expr.loc, Severity::Error,
                     "invalid binary operation with SIMD vector and " +
                     (lhsTy->isSIMDVector() ? rhsTy->toString() : lhsTy->toString()));
        return vecTy;
    }

    // Comparison operators -> bool result
    switch (expr.op) {
        case BinaryOp::Lt:
        case BinaryOp::Gt:
        case BinaryOp::LtEq:
        case BinaryOp::GtEq:
        case BinaryOp::EqEq:
        case BinaryOp::NotEq: {
            bool isOrdering = (expr.op == BinaryOp::Lt || expr.op == BinaryOp::Gt ||
                               expr.op == BinaryOp::LtEq || expr.op == BinaryOp::GtEq);
            if (isOrdering) {
                if (lhsTy->isRecord() || rhsTy->isRecord() || lhsTy->isEnum() || rhsTy->isEnum() ||
                    lhsTy->isArray() || rhsTy->isArray() || lhsTy->isArrayView() || rhsTy->isArrayView() ||
                    lhsTy->isTuple() || rhsTy->isTuple() || lhsTy->isHandle() || rhsTy->isHandle() ||
                    lhsTy->isSlab() || rhsTy->isSlab() || lhsTy->isTask() || rhsTy->isTask() ||
                    lhsTy->isFunction() || rhsTy->isFunction() || lhsTy->isBool() || rhsTy->isBool()) {
                    diag_.report(expr.loc, Severity::Error,
                                 "ordering comparison not supported for types " + lhsTy->toString() +
                                 " and " + rhsTy->toString());
                    return tc_.getBool();
                }
            } else {
                // Equality (==, !=)
                if (lhsTy->isArrayView() && rhsTy->isArrayView()) {
                    const Type* le = lhsTy->elementType;
                    const Type* re = rhsTy->elementType;
                    if (!le || !re || *le != *re ||
                        le->isRecord() || le->isArray() || le->isArrayView() ||
                        le->isTuple() || le->isSlab() || le->isTask()) {
                        diag_.report(expr.loc, Severity::Error,
                                     "equality comparison not supported for slice types " + lhsTy->toString() +
                                     " and " + rhsTy->toString());
                    }
                    return tc_.getBool();
                }
                if (lhsTy->isRecord() || rhsTy->isRecord() ||
                    lhsTy->isArray() || rhsTy->isArray() || lhsTy->isArrayView() || rhsTy->isArrayView() ||
                    lhsTy->isTuple() || rhsTy->isTuple() || lhsTy->isSlab() || rhsTy->isSlab() ||
                    lhsTy->isTask() || rhsTy->isTask()) {
                    diag_.report(expr.loc, Severity::Error,
                                 "equality comparison not supported for types " + lhsTy->toString() +
                                 " and " + rhsTy->toString());
                    return tc_.getBool();
                }
                if (lhsTy->isEnum() && rhsTy->isEnum() && *lhsTy == *rhsTy) {
                    bool hasPayloads = false;
                    for (const auto& v : lhsTy->enumVariants) {
                        if (!v.payloadTypes.empty()) { hasPayloads = true; break; }
                    }
                    if (hasPayloads) {
                        diag_.report(expr.loc, Severity::Error,
                                     "cannot compare enum '" + lhsTy->enumName + "' with payloads using '==' or '!='; use 'match' instead");
                    }
                    return tc_.getBool();
                }
            }
            if (*lhsTy != *rhsTy && !lhsTy->isImplicitlyConvertibleTo(*rhsTy) &&
                !rhsTy->isImplicitlyConvertibleTo(*lhsTy)) {
                if (lhsTy->isNumeric() && rhsTy->isNumeric()) {
                    return tc_.getBool();
                }
                if (lhsTy->isPointer() && rhsTy->isPointer()) {
                    return tc_.getBool();
                }
                if (!isOrdering &&
                    ((lhsTy->isPointer() && rhsTy->isInteger() && expr.rhs->kind == ExprKind::IntLiteral &&
                      static_cast<const IntLiteralExpr&>(*expr.rhs).value == 0) ||
                     (rhsTy->isPointer() && lhsTy->isInteger() && expr.lhs->kind == ExprKind::IntLiteral &&
                      static_cast<const IntLiteralExpr&>(*expr.lhs).value == 0))) {
                    return tc_.getBool();
                }
                diag_.report(expr.loc, Severity::Error,
                             "type mismatch in comparison: " + lhsTy->toString() +
                             " vs " + rhsTy->toString());
            }
            return tc_.getBool();
        }

        case BinaryOp::And:
        case BinaryOp::Or:
            if (!lhsTy->isBool() || !rhsTy->isBool()) {
                diag_.report(expr.loc, Severity::Error,
                             "logical operators require bool operands");
            }
            return tc_.getBool();

        default:
            // Pointer arithmetic
            if (lhsTy->isPointer() || rhsTy->isPointer()) {
                const Type* pTy = lhsTy->isPointer() ? lhsTy : rhsTy;
                if (!pTy->elementType || pTy->elementType->isVoid()) {
                    diag_.report(expr.loc, Severity::Error,
                                 "pointer arithmetic on 'void*' is not allowed");
                    return pTy;
                }
                if (expr.op == BinaryOp::Add) {
                    if (lhsTy->isPointer() && rhsTy->isInteger()) return lhsTy;
                    if (lhsTy->isInteger() && rhsTy->isPointer()) return rhsTy;
                }
                if (expr.op == BinaryOp::Sub) {
                    if (lhsTy->isPointer() && rhsTy->isInteger()) return lhsTy;
                    if (lhsTy->isPointer() && rhsTy->isPointer()) {
                        if (*lhsTy->elementType != *rhsTy->elementType) {
                            diag_.report(expr.loc, Severity::Error,
                                         "cannot subtract incompatible pointer types " +
                                         lhsTy->toString() + " and " + rhsTy->toString());
                        }
                        return tc_.getI64();
                    }
                }
                diag_.report(expr.loc, Severity::Error, "invalid binary operation on pointer types");
                return pTy;
            }

            // Shift operations: result type is always the type of the left operand
            if (expr.op == BinaryOp::Shl || expr.op == BinaryOp::Shr) {
                if (!lhsTy->isInteger() || !rhsTy->isInteger()) {
                    diag_.report(expr.loc, Severity::Error, "shift operators require integer operands");
                }
                return lhsTy;
            }

            // Bitwise operations (BitAnd, BitOr, BitXor) and Mod: require integer operands
            if (expr.op == BinaryOp::BitAnd || expr.op == BinaryOp::BitOr ||
                expr.op == BinaryOp::BitXor || expr.op == BinaryOp::Mod) {
                if (!lhsTy->isInteger() || !rhsTy->isInteger()) {
                    std::string opStr = (expr.op == BinaryOp::Mod) ? "%" :
                                        (expr.op == BinaryOp::BitAnd ? "&" :
                                         (expr.op == BinaryOp::BitOr ? "|" : "^"));
                    diag_.report(expr.loc, Severity::Error,
                                 "operator '" + opStr + "' requires integer operands, but got " +
                                 lhsTy->toString() + " and " + rhsTy->toString());
                    return lhsTy;
                }
            }

            // Arithmetic and bitwise: operands are promoted to common arithmetic type
            if (*lhsTy != *rhsTy) {
                if ((lhsTy->isInteger() && rhsTy->isInteger()) ||
                    (lhsTy->isNumeric() && rhsTy->isNumeric())) {
                    return tc_.getCommonArithmeticType(lhsTy, rhsTy);
                }
                if (lhsTy->isImplicitlyConvertibleTo(*rhsTy)) {
                    return rhsTy;
                }
                if (rhsTy->isImplicitlyConvertibleTo(*lhsTy)) {
                    return lhsTy;
                }
                diag_.report(expr.loc, Severity::Error,
                             "type mismatch in binary operation: " +
                             lhsTy->toString() + " vs " + rhsTy->toString());
                return lhsTy;
            }

            if (!lhsTy->isNumeric() && !lhsTy->isSIMDVector()) {
                diag_.report(expr.loc, Severity::Error,
                             "binary operator not supported for type '" + lhsTy->toString() + "'");
                return lhsTy;
            }
            return lhsTy;
    }
}

const Type* TypeChecker::checkUnary(UnaryExpr& expr) {
    auto opTy = checkExpr(*expr.operand);
    if (!opTy) return tc_.getI32();

    const Type* recTy = opTy;
    if (recTy && recTy->isReference()) recTy = recTy->elementType;
    if (recTy && recTy->isRecord()) {
        std::string opMethodName;
        switch (expr.op) {
            case UnaryOp::Neg:    opMethodName = "operator-"; break;
            case UnaryOp::Not:    opMethodName = "operator!"; break;
            case UnaryOp::BitNot: opMethodName = "operator~"; break;
            default: break;
        }
        if (!opMethodName.empty()) {
            const MethodType* m = recTy->findMethod(opMethodName, 0);
            if (m && m->paramTypes.empty()) {
                expr.overloadedMethod = opMethodName;
                setExprType(&expr, m->returnType);
                return m->returnType;
            }
        }
    }

    const Type* valOpTy = (opTy->isRef() && opTy->elementType) ? opTy->elementType : opTy;

    switch (expr.op) {
        case UnaryOp::Neg:
            if (!valOpTy->isNumeric()) {
                diag_.report(expr.loc, Severity::Error, "cannot negate non-numeric type");
            }
            return valOpTy;
        case UnaryOp::Not:
            if (!valOpTy->isBool()) {
                diag_.report(expr.loc, Severity::Error, "logical not requires bool");
            }
            return tc_.getBool();
        case UnaryOp::BitNot:
            if (!valOpTy->isInteger()) {
                diag_.report(expr.loc, Severity::Error, "bitwise not requires integer");
            }
            return valOpTy;
        case UnaryOp::PreInc:
        case UnaryOp::PreDec:
        case UnaryOp::PostInc:
        case UnaryOp::PostDec: {
            if (!valOpTy->isInteger()) {
                diag_.report(expr.loc, Severity::Error, "increment/decrement requires integer");
            }
            bool isLVal = (expr.operand->kind == ExprKind::Identifier ||
                           expr.operand->kind == ExprKind::Field ||
                           expr.operand->kind == ExprKind::Index ||
                           expr.operand->kind == ExprKind::TupleIndex ||
                           (expr.operand->kind == ExprKind::Unary && static_cast<UnaryExpr&>(*expr.operand).op == UnaryOp::Deref) ||
                           opTy->isReference());
            if (!isLVal) {
                diag_.report(expr.loc, Severity::Error, "expression is not incrementable (must be a mutable lvalue)");
            } else {
                validateMutationAccess(expr.operand.get(), "increment/decrement", expr.loc);
                if (expr.operand->kind == ExprKind::Identifier) {
                    auto& id = static_cast<IdentifierExpr&>(*expr.operand);
                    auto sym = syms_.lookup(id.name);
                    if (isMoved(id.name)) {
                        diag_.report(id.loc, Severity::Error, "use of moved variable '" + id.name + "'");
                    } else if (sym && !sym->isParameter && !sym->isConst && !isAssigned(id.name)) {
                        diag_.report(id.loc, Severity::Error, "variable '" + id.name + "' is used before being initialized");
                    }
                    if (!activeLambdaStack_.empty() && sym && !sym->isFunction && !sym->isGlobal) {
                        size_t symDepth = syms_.lookupScopeDepth(id.name);
                        for (auto& lctx : activeLambdaStack_) {
                            if (symDepth > 1 && symDepth < lctx.scopeDepth) {
                                lctx.captures[id.name] = LambdaCapture{id.name, sym->type, true, symDepth, id.loc};
                            }
                        }
                    }
                }
                std::string exemptBorrower = findActiveBorrowerRoot(expr.operand.get(), activeBorrowsStack_);
                auto [tStr, rTarget] = extractBorrowTargetImpl(expr.operand.get(), syms_, &activeBorrowsStack_);
                if (!rTarget.empty()) {
                    checkBorrowMutation(rTarget, tStr, expr.loc, exemptBorrower);
                }
            }
            return valOpTy;
        }
        case UnaryOp::AddrOf: {
            bool isLVal = (expr.operand->kind == ExprKind::Identifier ||
                           expr.operand->kind == ExprKind::Field ||
                           expr.operand->kind == ExprKind::Index ||
                           (expr.operand->kind == ExprKind::Unary && static_cast<UnaryExpr&>(*expr.operand).op == UnaryOp::Deref) ||
                           expr.operand->kind == ExprKind::TupleIndex ||
                           (opTy && opTy->isReference()));
            if (!isLVal) {
                diag_.report(expr.loc, Severity::Error, "cannot take address of rvalue");
            }
            bool isOpConst = isExprConstLValue(expr.operand.get());
            if (!activeLambdaStack_.empty()) {
                auto [tStr, rTarget] = extractBorrowTargetImpl(expr.operand.get(), syms_, &activeBorrowsStack_);
                if (!rTarget.empty()) {
                    size_t symDepth = syms_.lookupScopeDepth(rTarget);
                    auto sym = syms_.lookup(rTarget);
                    if (sym && !sym->isFunction && !sym->isGlobal) {
                        for (auto& lctx : activeLambdaStack_) {
                            if (symDepth > 1 && symDepth < lctx.scopeDepth) {
                                lctx.captures[rTarget] = LambdaCapture{rTarget, sym->type, !isOpConst, symDepth, expr.loc};
                            }
                        }
                    }
                }
            }
            if (expr.operand->kind == ExprKind::Index) {
                auto& idx = static_cast<IndexExpr&>(*expr.operand);
                auto arrTy = getExprType(idx.array.get());
                if (arrTy && arrTy->isArray() && arrTy->elementType && arrTy->elementType->isRecord()) {
                    if (arrTy->elementType->layoutDirective == 2 /* Scan / SoA */) {
                        diag_.report(expr.loc, Severity::Error,
                                     "cannot take address of element in Structure-of-Arrays (@layout(scan)) storage; logical elements are not stored contiguously");
                    }
                }
            }
            ProvenanceSet opProv = computeAddrOfProvenance(*expr.operand);
            if (!opProv.empty()) {
                setExprProvenance(&expr, opProv);
                if (opProv.hasRegion()) {
                    setExprRegionProvenance(&expr, opProv.primaryRegionId());
                }
            }
            // Unwrap language reference (T& -> T*) so taking & of T& never yields T&*
            const Type* pointeeTy = (opTy && opTy->isRef() && opTy->elementType) ? opTy->elementType : opTy;
            return tc_.getReference(pointeeTy, isOpConst, /*isPointer=*/true);
        }
        case UnaryOp::Deref: {
            if ((expr.operand->kind == ExprKind::Identifier &&
                 static_cast<const IdentifierExpr&>(*expr.operand).name == "null") ||
                (expr.operand->kind == ExprKind::IntLiteral &&
                 static_cast<const IntLiteralExpr&>(*expr.operand).value == 0)) {
                diag_.report(expr.loc, Severity::Error, "cannot dereference null pointer");
                return opTy && opTy->elementType ? opTy->elementType : tc_.getI32();
            }
            if (!opTy->isReference()) {
                diag_.report(expr.loc, Severity::Error,
                             "cannot dereference non-pointer type '" + opTy->toString() + "'");
                return opTy;
            }
            if (!opTy->elementType || opTy->elementType->isVoid()) {
                diag_.report(expr.loc, Severity::Error, "cannot dereference 'void*' pointer");
                return tc_.getI32();
            }
            ProvenanceSet opProv = getExprProvenance(expr.operand.get());
            if (opProv.empty()) {
                uint64_t opRid = getExprRegionProvenance(expr.operand.get());
                if (opRid > 0) opProv = ProvenanceSet(ProvenanceKind::LocalRegion, opRid);
            }
            if (!opProv.empty()) {
                setExprProvenance(&expr, opProv);
                if (opProv.hasRegion()) {
                    setExprRegionProvenance(&expr, opProv.primaryRegionId());
                }
            }
            return opTy->elementType;
        }
    }
    return opTy;
}

const Type* TypeChecker::checkAssign(AssignExpr& expr) {
    const Type* targetTy = nullptr;
    if (expr.target->kind == ExprKind::Identifier) {
        auto& id = static_cast<IdentifierExpr&>(*expr.target);
        auto sym = syms_.lookup(id.name);
        if (!sym && currentRecord_) {
            auto f = currentRecord_->findField(id.name);
            if (f) {
                if (isCurrentMethodConst_) {
                    diag_.report(expr.loc, Severity::Error,
                                 "cannot modify field '" + id.name + "' in const method");
                }
                if (f->isConst) {
                    diag_.report(expr.loc, Severity::Error,
                                 "cannot assign to const field '" + id.name + "'");
                }
                targetTy = f->type;
                setExprType(expr.target.get(), targetTy);
            }
        }
        if (!sym && !targetTy) {
            diag_.report(expr.loc, Severity::Error,
                         "use of undeclared identifier '" + id.name + "'");
            return tc_.getI32();
        }
        if (sym) {
            if (!activeLambdaStack_.empty() && !sym->isFunction && !sym->isGlobal) {
                size_t symDepth = syms_.lookupScopeDepth(id.name);
                for (auto& lctx : activeLambdaStack_) {
                    if (symDepth > 1 && symDepth < lctx.scopeDepth) {
                        lctx.captures[id.name] = LambdaCapture{id.name, sym->type, true, symDepth, id.loc};
                    }
                }
            }
            if (parallelLoopScopeDepth_ > 0 && !parallelLoopInductionVars_.count(id.name) && !activeReductionVars_.count(id.name)) {
                size_t symDepth = syms_.lookupScopeDepth(id.name);
                if (symDepth > 0 && symDepth < parallelLoopScopeDepth_) {
                    diag_.report(expr.loc, Severity::Error,
                                 "data-race safety violation: mutation of outer scalar variable '" + id.name +
                                 "' is disallowed inside parallel loop; use a parallel reduction or lane-local variable");
                }
            }
            if (sym->isConst) {
                diag_.report(expr.loc, Severity::Error,
                             "cannot assign to const variable '" + id.name + "'");
            }
            if (sym->type->isRef() && sym->type->isConstRef) {
                diag_.report(expr.loc, Severity::Error,
                             "cannot assign to const reference '" + id.name + "'");
            }
            if (expr.op != AssignOp::Assign && !sym->type->isRef()) {
                if (isMoved(id.name)) {
                    diag_.report(expr.loc, Severity::Error,
                                 "use of moved variable '" + id.name + "'");
                } else if (!sym->isParameter && !sym->isConst && !isAssigned(id.name)) {
                    diag_.report(expr.loc, Severity::Error,
                                 "variable '" + id.name + "' is used before being initialized");
                }
            }
            targetTy = sym->type->isRef() ? sym->type->elementType : sym->type;
            setExprType(expr.target.get(), targetTy);
        }
    } else if (expr.target->kind == ExprKind::Field) {
        auto& fe = static_cast<FieldExpr&>(*expr.target);
        if (expr.op == AssignOp::Assign) {
            const ast::Expr* cur = expr.target.get();
            const ast::Expr* childAboveRoot = nullptr;
            while (cur && (cur->kind == ExprKind::Field || cur->kind == ExprKind::Index || cur->kind == ExprKind::TupleIndex)) {
                if (cur->kind == ExprKind::Field) {
                    const auto* obj = static_cast<const FieldExpr*>(cur)->object.get();
                    if (obj && obj->kind == ExprKind::Identifier) { childAboveRoot = cur; cur = obj; break; }
                    cur = obj;
                } else if (cur->kind == ExprKind::Index) {
                    const auto* arr = static_cast<const IndexExpr*>(cur)->array.get();
                    if (arr && arr->kind == ExprKind::Identifier) { childAboveRoot = cur; cur = arr; break; }
                    cur = arr;
                } else {
                    const auto* tup = static_cast<const TupleIndexExpr*>(cur)->tuple.get();
                    if (tup && tup->kind == ExprKind::Identifier) { childAboveRoot = cur; cur = tup; break; }
                    cur = tup;
                }
            }
            if (cur && cur->kind == ExprKind::Identifier && childAboveRoot) {
                const std::string& rootName = static_cast<const IdentifierExpr&>(*cur).name;
                if (childAboveRoot->kind == ExprKind::Field) {
                    markFieldAssigned(rootName, static_cast<const FieldExpr*>(childAboveRoot)->fieldName);
                } else if (childAboveRoot->kind == ExprKind::Index) {
                    const auto& rootIdx = static_cast<const IndexExpr&>(*childAboveRoot);
                    if (rootIdx.index && rootIdx.index->kind == ExprKind::IntLiteral) {
                        markArrayElementAssigned(rootName, static_cast<const IntLiteralExpr&>(*rootIdx.index).value);
                    } else {
                        markAllArrayElementsAssigned(rootName);
                    }
                }
            }
        }
        targetTy = checkField(fe);
        setExprType(expr.target.get(), targetTy);

        if (fe.object->kind == ExprKind::Identifier) {
            auto& bId = static_cast<IdentifierExpr&>(*fe.object);
            auto sym = syms_.lookup(bId.name);
            if (sym && sym->isConst) {
                diag_.report(expr.loc, Severity::Error,
                             "cannot assign to field '" + fe.fieldName + "' of const struct '" + bId.name + "'");
            } else {
                validateMutationAccess(expr.target.get(), "assign to field", expr.loc);
            }
        } else {
            validateMutationAccess(expr.target.get(), "assign to field", expr.loc);
        }
    } else if (expr.target->kind == ExprKind::Index) {
        auto& idx = static_cast<IndexExpr&>(*expr.target);
        if (expr.op == AssignOp::Assign) {
            const ast::Expr* rootArr = idx.array.get();
            const ast::Expr* outerIdxAboveRoot = &idx;
            while (rootArr && (rootArr->kind == ExprKind::Index || rootArr->kind == ExprKind::Field)) {
                if (rootArr->kind == ExprKind::Index) {
                    outerIdxAboveRoot = rootArr;
                    rootArr = static_cast<const IndexExpr*>(rootArr)->array.get();
                } else {
                    outerIdxAboveRoot = rootArr;
                    rootArr = static_cast<const FieldExpr*>(rootArr)->object.get();
                }
            }
            if (rootArr && rootArr->kind == ExprKind::Identifier) {
                auto& id = static_cast<const IdentifierExpr&>(*rootArr);
                if (outerIdxAboveRoot->kind == ExprKind::Index) {
                    const auto& rIdx = static_cast<const IndexExpr&>(*outerIdxAboveRoot);
                    if (rIdx.index && rIdx.index->kind == ExprKind::IntLiteral) {
                        markArrayElementAssigned(id.name, static_cast<const IntLiteralExpr&>(*rIdx.index).value);
                    } else {
                        markAllArrayElementsAssigned(id.name);
                    }
                } else if (outerIdxAboveRoot->kind == ExprKind::Field) {
                    markFieldAssigned(id.name, static_cast<const FieldExpr*>(outerIdxAboveRoot)->fieldName);
                }
            }
        }
        if (idx.array->kind == ExprKind::StringLiteral) {
            diag_.report(expr.loc, Severity::Error, "cannot modify string literal");
        }
        auto arrTy = checkExpr(*idx.array);
        if (arrTy && arrTy->isConst) {
            diag_.report(expr.loc, Severity::Error, "cannot modify element of const array or string literal view");
        }
        if (idx.array->kind == ExprKind::Identifier) {
            auto& id = static_cast<IdentifierExpr&>(*idx.array);
            auto sym = syms_.lookup(id.name);
            if (sym && sym->isConst) {
                diag_.report(expr.loc, Severity::Error, "cannot assign to element of const variable '" + id.name + "'");
            }
        }
        targetTy = checkIndex(idx);
        setExprType(expr.target.get(), targetTy);
        validateMutationAccess(expr.target.get(), "assign to array element", expr.loc);
    } else if (expr.target->kind == ExprKind::Unary) {
        auto& un = static_cast<UnaryExpr&>(*expr.target);
        if (un.op == UnaryOp::Deref) {
            auto ptrTy = checkExpr(*un.operand);
            validateMutationAccess(expr.target.get(), "assign through dereference", expr.loc);
            if (ptrTy && ptrTy->isReference()) {
                if (!ptrTy->elementType || ptrTy->elementType->isVoid()) {
                    diag_.report(expr.loc, Severity::Error, "cannot dereference 'void*' pointer in assignment");
                }
                targetTy = ptrTy->elementType;
            } else {
                diag_.report(expr.loc, Severity::Error, "cannot dereference non-pointer type");
                targetTy = ptrTy;
            }
            setExprType(expr.target.get(), targetTy);
        } else {
            diag_.report(expr.loc, Severity::Error, "expression is not assignable (must be a mutable lvalue)");
            targetTy = checkExpr(*expr.target);
        }
    } else if (expr.target->kind == ExprKind::TupleIndex) {
        auto& ti = static_cast<TupleIndexExpr&>(*expr.target);
        targetTy = checkTupleIndex(ti);
        setExprType(expr.target.get(), targetTy);
        validateMutationAccess(expr.target.get(), "assign to tuple element", expr.loc);
    } else {
        targetTy = checkExpr(*expr.target);
        if (targetTy && targetTy->isReference()) {
            if (targetTy->isConstRef) {
                diag_.report(expr.loc, Severity::Error, "cannot assign to const reference");
            }
            targetTy = targetTy->elementType;
            setExprType(expr.target.get(), targetTy);
        } else {
            diag_.report(expr.loc, Severity::Error, "expression is not assignable (must be a mutable lvalue)");
        }
    }

    auto valueTy = checkExpr(*expr.value);
    if (!targetTy || !valueTy) return tc_.getI32();

    adaptOptionOrResultExpr(expr.value.get(), valueTy, targetTy);

    // Reject copying a struct variable that has all fields uninitialized
    if (targetTy->isRecord() && !targetTy->structFields.empty() && expr.value->kind == ExprKind::Identifier && expr.op == AssignOp::Assign) {
        const auto& valName = static_cast<const IdentifierExpr&>(*expr.value).name;
        for (auto it = uninitFieldsStack_.rbegin(); it != uninitFieldsStack_.rend(); ++it) {
            auto found = it->find(valName);
            if (found != it->end()) {
                if (found->second.size() >= targetTy->structFields.size()) {
                    diag_.report(expr.value->loc, Severity::Error,
                                 "cannot copy struct '" + valName + "' with uninitialized field '" +
                                 *found->second.begin() + "'");
                }
                if (expr.target->kind == ExprKind::Identifier && !uninitFieldsStack_.empty()) {
                    uninitFieldsStack_.back()[static_cast<const IdentifierExpr&>(*expr.target).name] = found->second;
                }
                break;
            }
        }
    }

    if (targetTy->hasNonTrivialDestructor() && !isRValue(expr.value.get())) {
        std::string typeName = targetTy->isEnum() ? targetTy->enumName : targetTy->structName;
        std::string srcName = (expr.value->kind == ExprKind::Identifier) ? static_cast<IdentifierExpr&>(*expr.value).name : "value";
        diag_.report(expr.loc, Severity::Error,
                     "cannot copy or assign resource-owning class '" + typeName + "'; use 'move(" + srcName + ")' to transfer ownership");
    }

    bool canAssign = false;
    if (expr.op == AssignOp::Assign) {
        if (targetTy->isArray()) {
            // Fixed-size array assignment requires matching element type and exact size (or <= array? forbid mismatched sizes)
            canAssign = (valueTy->isArray() && targetTy->arraySize == valueTy->arraySize &&
                         targetTy->elementType && valueTy->elementType &&
                         *targetTy->elementType == *valueTy->elementType);
        } else {
            canAssign = (*targetTy == *valueTy || valueTy->isImplicitlyConvertibleTo(*targetTy));
            if (!canAssign && targetTy->isPointer() && expr.value->kind == ExprKind::IntLiteral &&
                static_cast<IntLiteralExpr&>(*expr.value).value == 0) {
                canAssign = true;
            }
        }
    } else if (expr.op == AssignOp::AddAssign || expr.op == AssignOp::SubAssign) {
        if (targetTy->isPointer()) {
            if (!targetTy->elementType || targetTy->elementType->isVoid()) {
                diag_.report(expr.loc, Severity::Error, "pointer arithmetic on 'void*' is not allowed");
                canAssign = false;
            } else if (valueTy->isInteger()) {
                canAssign = true;
            }
        } else if (targetTy->isNumeric() && valueTy->isNumeric()) {
            canAssign = true;
        } else if (targetTy->isRecord()) {
            std::string opMethod = (expr.op == AssignOp::AddAssign) ? "operator+=" : "operator-=";
            auto m = targetTy->findMethod(opMethod);
            if (!m) m = targetTy->findMethod(expr.op == AssignOp::AddAssign ? "operator+" : "operator-");
            if (m && m->paramTypes.size() == 1 && m->paramTypes[0]) {
                const Type* pT = m->paramTypes[0]->isReference() ? m->paramTypes[0]->elementType : m->paramTypes[0];
                const Type* vT = valueTy->isReference() ? valueTy->elementType : valueTy;
                if (pT && vT && (*pT == *vT || vT->isImplicitlyConvertibleTo(*pT))) {
                    canAssign = true;
                }
            }
        }
    } else if (expr.op == AssignOp::MulAssign || expr.op == AssignOp::DivAssign) {
        if (targetTy->isNumeric() && valueTy->isNumeric()) {
            canAssign = true;
        } else if (targetTy->isRecord()) {
            std::string opMethod = (expr.op == AssignOp::MulAssign) ? "operator*=" : "operator/=";
            auto m = targetTy->findMethod(opMethod);
            if (!m) m = targetTy->findMethod(expr.op == AssignOp::MulAssign ? "operator*" : "operator/");
            if (m && m->paramTypes.size() == 1 && m->paramTypes[0]) {
                const Type* pT = m->paramTypes[0]->isReference() ? m->paramTypes[0]->elementType : m->paramTypes[0];
                const Type* vT = valueTy->isReference() ? valueTy->elementType : valueTy;
                if (pT && vT && (*pT == *vT || vT->isImplicitlyConvertibleTo(*pT))) {
                    canAssign = true;
                }
            }
        }
    } else if (expr.op == AssignOp::ModAssign) {
        if (targetTy->isInteger() && valueTy->isInteger()) {
            canAssign = true;
        } else if (targetTy->isRecord()) {
            auto m = targetTy->findMethod("operator%=");
            if (!m) m = targetTy->findMethod("operator%");
            if (m && m->paramTypes.size() == 1 && m->paramTypes[0]) {
                const Type* pT = m->paramTypes[0]->isReference() ? m->paramTypes[0]->elementType : m->paramTypes[0];
                const Type* vT = valueTy->isReference() ? valueTy->elementType : valueTy;
                if (pT && vT && (*pT == *vT || vT->isImplicitlyConvertibleTo(*pT))) {
                    canAssign = true;
                }
            }
        }
    } else if (expr.op == AssignOp::ShlAssign || expr.op == AssignOp::ShrAssign) {
        if (targetTy->isInteger() && valueTy->isInteger()) {
            canAssign = true;
        }
    } else if (expr.op == AssignOp::AndAssign || expr.op == AssignOp::OrAssign || expr.op == AssignOp::XorAssign) {
        if ((targetTy->isInteger() && valueTy->isInteger()) || (targetTy->isBool() && valueTy->isBool())) {
            canAssign = true;
        }
    }

    if (!canAssign) {
        diag_.report(expr.loc, Severity::Error,
                     "cannot apply assignment operator to " + targetTy->toString() + " and " + valueTy->toString());
    }

    std::string exemptBorrower = findActiveBorrowerRoot(expr.target.get(), activeBorrowsStack_);
    auto [tStrMut, rootTargetMut] = extractBorrowTargetImpl(expr.target.get(), syms_, &activeBorrowsStack_);
    if (!rootTargetMut.empty()) {
        checkBorrowMutation(rootTargetMut, tStrMut, expr.loc, exemptBorrower);
        if (!activeLambdaStack_.empty()) {
            size_t symDepth = syms_.lookupScopeDepth(rootTargetMut);
            auto sym = syms_.lookup(rootTargetMut);
            if (sym && !sym->isFunction && !sym->isGlobal) {
                for (auto& lctx : activeLambdaStack_) {
                    if (symDepth > 1 && symDepth < lctx.scopeDepth) {
                        lctx.captures[rootTargetMut] = LambdaCapture{rootTargetMut, sym->type, true, symDepth, expr.loc};
                    }
                }
            }
        }
    }

    ProvenanceSet valProv = getExprProvenance(expr.value.get());
    if (valProv.empty()) {
        uint64_t valRid = getExprRegionProvenance(expr.value.get());
        if (valRid > 0) valProv = ProvenanceSet(ProvenanceKind::LocalRegion, valRid);
    }

    bool targetIsReference = false;
    if (expr.target->kind == ExprKind::Identifier) {
        auto& id = static_cast<IdentifierExpr&>(*expr.target);
        auto sym = syms_.lookup(id.name);
        if (sym && sym->type->isReference()) {
            targetIsReference = true;
        }
    } else if (targetTy && targetTy->isReference()) {
        targetIsReference = true;
    }

    bool canHoldBorrow = targetIsReference || (targetTy && (targetTy->isArrayView() ||
                                               targetTy->isArray() || targetTy->isFunction() || targetTy->canContainBorrow()));

    ProvenanceSet assignProv = valProv;
    if (targetIsReference && assignProv.empty()) {
        if (expr.value->kind == ExprKind::Index) {
            auto& idx = static_cast<IndexExpr&>(*expr.value);
            assignProv = getExprProvenance(idx.array.get());
            if (assignProv.empty()) {
                uint64_t arrRid = getExprRegionProvenance(idx.array.get());
                if (arrRid > 0) assignProv = ProvenanceSet(ProvenanceKind::LocalRegion, arrRid);
            }
        } else if (expr.value->kind == ExprKind::Field) {
            auto& fe = static_cast<FieldExpr&>(*expr.value);
            assignProv = getExprProvenance(fe.object.get());
            if (assignProv.empty()) {
                uint64_t objRid = getExprRegionProvenance(fe.object.get());
                if (objRid > 0) assignProv = ProvenanceSet(ProvenanceKind::LocalRegion, objRid);
            }
        } else if (expr.value->kind == ExprKind::Identifier) {
            auto& id = static_cast<IdentifierExpr&>(*expr.value);
            assignProv = getVarProvenance(id.name);
            if (assignProv.empty()) {
                auto sym = syms_.lookup(id.name);
                if (sym && sym->regionId > 0) {
                    assignProv = ProvenanceSet(ProvenanceKind::LocalRegion, sym->regionId);
                }
            }
        }
    }

    if (canHoldBorrow && !assignProv.empty()) {
        auto path = resolveLValuePath(expr.target.get());
        bool isGlobal = path.isGlobal;
        uint64_t targetRid = path.rootSymbol ? path.rootSymbol->regionId : 0;
        if (!path.isValid) {
            auto targetProv = getExprProvenance(expr.target.get());
            targetRid = targetProv.primaryRegionId();
            if (targetProv.hasStaticStorage()) isGlobal = true;
        }

        // Determine if target writes through an alias to an outer/parameter/unknown storage
        size_t targetDepth = SIZE_MAX;
        bool isOutStorage = false;
        const ast::Expr* derefOrPtrBase = nullptr;
        if (expr.target->kind == ExprKind::Unary &&
            static_cast<const UnaryExpr*>(expr.target.get())->op == UnaryOp::Deref) {
            derefOrPtrBase = static_cast<const UnaryExpr&>(*expr.target).operand.get();
        } else if (expr.target->kind == ExprKind::Field) {
            const auto& fe = static_cast<const FieldExpr&>(*expr.target);
            const Type* objTy = getExprType(fe.object.get());
            if (fe.isArrow || (objTy && objTy->isReference())) {
                derefOrPtrBase = fe.object.get();
            }
        }

        if (derefOrPtrBase) {
            isOutStorage = true;
            ProvenanceSet baseProv = getExprProvenance(derefOrPtrBase);
            if (baseProv.hasParamBorrow() || baseProv.hasThisBorrow() || baseProv.hasStaticStorage()) {
                targetDepth = 0;
                if (baseProv.hasStaticStorage()) isGlobal = true;
            } else {
                auto [bt, br] = extractBorrowTargetImpl(derefOrPtrBase, syms_, &activeBorrowsStack_);
                if (!br.empty()) {
                    auto bsym = syms_.lookup(br);
                    if (bsym && bsym->isParameter) {
                        targetDepth = 0;
                    } else if (bsym && bsym->provenance.hasParamBorrow()) {
                        targetDepth = 0;
                    } else {
                        // Look up active borrow for br to see if br is itself a pointer variable aliasing an outer/param
                        bool foundOuter = false;
                        for (const auto& frame : activeBorrowsStack_) {
                            for (const auto& b : frame) {
                                if (b.borrower == br && !b.rootTarget.empty()) {
                                    auto tsym = syms_.lookup(b.rootTarget);
                                    targetDepth = (tsym && tsym->isParameter) ? 0 : syms_.lookupScopeDepth(b.rootTarget);
                                    foundOuter = true;
                                    break;
                                }
                            }
                            if (foundOuter) break;
                        }
                        if (!foundOuter) {
                            // Dereferencing a pointer whose provenance was ParameterBorrow or Unknown
                            targetDepth = (bsym && bsym->type && bsym->type->isPointer()) ? 0 : syms_.lookupScopeDepth(br);
                        }
                    }
                } else {
                    targetDepth = 0;
                }
            }
            if (assignProv.hasRegion()) {
                targetRid = baseProv.primaryRegionId();
            }
        } else if (expr.target->kind == ExprKind::Identifier) {
            auto& id = static_cast<IdentifierExpr&>(*expr.target);
            targetDepth = syms_.lookupScopeDepth(id.name);
            auto sym = syms_.lookup(id.name);
            if (sym && sym->isParameter) {
                targetDepth = 0;
                isOutStorage = true;
            }
        } else if (expr.target->kind == ExprKind::Index || expr.target->kind == ExprKind::Field || expr.target->kind == ExprKind::TupleIndex) {
            auto [tStr, rTarget] = extractBorrowTargetImpl(expr.target.get(), syms_, &activeBorrowsStack_);
            if (!rTarget.empty()) {
                targetDepth = syms_.lookupScopeDepth(rTarget);
                auto sym = syms_.lookup(rTarget);
                if (sym && (sym->isParameter || (sym->type && sym->type->isReference()))) {
                    targetDepth = 0;
                    isOutStorage = true;
                }
            }
        }

        std::string reason;
        if (!canAssignProvenance(assignProv, targetRid, isGlobal, reason)) {
            diag_.report(expr.loc, Severity::Error, reason);
        } else {
            if (path.isValid && path.bindingId > 0 && !derefOrPtrBase) {
                if (path.path.empty()) {
                    setVarProvenance(path.bindingId, assignProv);
                } else {
                    setFieldProvenance(path.bindingId, path.path, assignProv);
                }
            } else if (expr.target->kind == ExprKind::Identifier) {
                auto& id = static_cast<IdentifierExpr&>(*expr.target);
                setVarProvenance(id.name, assignProv);
            }

            if (targetDepth != SIZE_MAX) {
                for (const auto& o : assignProv.origins) {
                    if (o.kind == ProvenanceKind::LocalStack && (o.identity > targetDepth || (isOutStorage && targetDepth == 0))) {
                        if (isOutStorage && expr.target->kind == ExprKind::Unary) {
                            diag_.report(expr.loc, Severity::Error,
                                         "cannot assign pointer or reference to local stack variable '" + o.detail +
                                         "' to outer storage through dereference");
                        } else if (derefOrPtrBase) {
                            diag_.report(expr.loc, Severity::Error,
                                         "cannot assign pointer or reference to local stack variable '" + o.detail +
                                         "' into outer object through pointer");
                        } else {
                            diag_.report(expr.loc, Severity::Error,
                                         "cannot assign pointer or reference to variable '" + o.detail +
                                         "' outliving its lexical block scope");
                        }
                    }
                }
            }
        }
    }

    // Build canonical borrower identity (so h.p and a[0] are tracked and updated cleanly)
    auto pathForBorrower = resolveLValuePath(expr.target.get());
    std::string borrower;
    if (pathForBorrower.isValid && pathForBorrower.rootSymbol) {
        borrower = pathForBorrower.rootSymbol->name;
        if (!pathForBorrower.path.empty()) borrower += "." + pathForBorrower.path;
    } else if (expr.target->kind == ExprKind::Identifier) {
        borrower = static_cast<IdentifierExpr&>(*expr.target).name;
    } else {
        borrower = tStrMut;
    }

    bool targetIsPointer = false;
    if (expr.target->kind == ExprKind::Identifier) {
        auto& id = static_cast<IdentifierExpr&>(*expr.target);
        auto sym = syms_.lookup(id.name);
        if (sym && sym->type->isPointer()) {
            targetIsPointer = true;
        }
    } else if (targetTy && targetTy->isPointer()) {
        targetIsPointer = true;
    }

    // Only pointer slots (T*) can be rebound to a new borrow target on assignment;
    // T& references auto-deref to mutate the pointee value (e.g., `a = b;` inside swap).
    if (targetIsPointer && expr.value) {
        std::string tStr, rTarget;
        if (expr.value->kind == ExprKind::Unary &&
            static_cast<UnaryExpr&>(*expr.value).op == UnaryOp::AddrOf) {
            auto& un = static_cast<UnaryExpr&>(*expr.value);
            std::tie(tStr, rTarget) = extractBorrowTargetImpl(un.operand.get(), syms_, &activeBorrowsStack_);
        } else if (expr.value->kind == ExprKind::Identifier) {
            auto srcName = static_cast<IdentifierExpr&>(*expr.value).name;
            for (const auto& frame : activeBorrowsStack_) {
                for (const auto& b : frame) {
                    if (b.borrower == srcName) {
                        tStr = b.target;
                        rTarget = b.rootTarget;
                        break;
                    }
                }
                if (!tStr.empty()) break;
            }
        }
        if (tStr.empty()) {
            ProvenanceSet rhsValProv = getExprProvenance(expr.value.get());
            for (const auto& o : rhsValProv.origins) {
                if ((o.kind == ProvenanceKind::LocalStack || o.kind == ProvenanceKind::ParameterBorrow) &&
                    !o.detail.empty()) {
                    tStr = o.detail;
                    rTarget = o.detail;
                    break;
                }
            }
        }
        if (!tStr.empty()) {
            registerBorrow(borrower, tStr, rTarget, !targetTy->isConstRef, syms_.depth(), expr.loc);
        } else if (!borrower.empty() && expr.op == AssignOp::Assign) {
            // Reassigned to null or static storage: release prior borrow on this slot.
            for (auto& frame : activeBorrowsStack_) {
                frame.erase(std::remove_if(frame.begin(), frame.end(),
                    [&](const ActiveBorrow& b) { return b.borrower == borrower; }), frame.end());
            }
        }
    }

    if (expr.target->kind == ExprKind::Identifier && expr.op == AssignOp::Assign) {
        auto& id = static_cast<IdentifierExpr&>(*expr.target);
        markAssigned(id.name);
        markAllFieldsAssigned(id.name);
        markAllArrayElementsAssigned(id.name);
    }

    if (targetTy && targetTy->isFunction() && !rootTargetMut.empty()) {
        if (expr.value && expr.value->kind == ExprKind::Lambda) {
            auto* caps = getLambdaCaptures(static_cast<const LambdaExpr*>(expr.value.get()));
            if (caps) {
                for (const auto& cap : *caps) {
                    registerBorrow(rootTargetMut, cap.name, cap.name, cap.isMutable, syms_.depth(), expr.loc);
                }
            }
        } else if (!valProv.empty()) {
            for (const auto& o : valProv.origins) {
                if (o.kind == ProvenanceKind::LocalStack && !o.detail.empty()) {
                    registerBorrow(rootTargetMut, o.detail, o.detail, true, syms_.depth(), expr.loc);
                }
            }
        }
        setVarProvenance(rootTargetMut, valProv);
    }

    return targetTy;
}

static bool isCharBufferOrView(const Type* ty) {
    if (!ty) return false;
    if (ty->isReference()) ty = ty->elementType;
    if (!ty) return false;
    if (ty->isArray() || ty->isArrayView()) {
        return ty->elementType && (ty->elementType->kind == TypeKind::I8 || ty->elementType->kind == TypeKind::U8);
    }
    return false;
}

static bool isPrintableCharType(const Type* ty) {
    if (isCharBufferOrView(ty)) return true;
    if (!ty) return false;
    if (ty->isReference()) ty = ty->elementType;
    if (!ty) return false;
    if (ty->isPointer() && ty->elementType) {
        return ty->elementType->kind == TypeKind::I8 || ty->elementType->kind == TypeKind::U8;
    }
    return false;
}

static bool isStringViewType(const Type* ty) {
    return ty && ty->isArrayView() && ty->elementType &&
           (ty->elementType->kind == TypeKind::U8 || ty->elementType->kind == TypeKind::I8);
}

const Type* TypeChecker::checkCall(CallExpr& expr) {
    if (expr.calleeExpr) {
        auto calleeTy = checkExpr(*expr.calleeExpr);
        if (calleeTy && calleeTy->isFunction()) {
            bool tooFew = expr.args.size() < calleeTy->paramTypes.size();
            bool tooMany = !calleeTy->isVariadic && expr.args.size() > calleeTy->paramTypes.size();
            if (tooFew || tooMany) {
                diag_.report(expr.loc, Severity::Error,
                             std::string("function pointer expects ") +
                             (calleeTy->isVariadic ? "at least " : "") +
                             std::to_string(calleeTy->paramTypes.size()) + " arguments, got " +
                             std::to_string(expr.args.size()));
                return calleeTy->returnType ? calleeTy->returnType : tc_.getVoid();
            }
            for (size_t i = 0; i < expr.args.size(); ++i) {
                auto argTy = checkExpr(*expr.args[i]);
                if (i >= calleeTy->paramTypes.size()) {
                    if (argTy) checkCAbiType(argTy, expr.args[i]->loc);
                    continue;
                }
                auto paramTy = calleeTy->paramTypes[i];
                bool isNullToPtr = (paramTy && paramTy->isPointer() && expr.args[i]->kind == ExprKind::IntLiteral &&
                                    static_cast<const IntLiteralExpr*>(expr.args[i].get())->value == 0);
                if (argTy && paramTy && !argTy->isImplicitlyConvertibleTo(*paramTy) && !isNullToPtr) {
                    diag_.report(expr.args[i]->loc, Severity::Error,
                                 "argument " + std::to_string(i + 1) + " type mismatch in function pointer call: expected " +
                                 paramTy->toString() + ", got " + argTy->toString());
                }
            }
            if (parallelLoopScopeDepth_ > 0) {
                if (expr.calleeExpr->kind == ExprKind::Lambda) {
                    auto* caps = getLambdaCaptures(static_cast<const LambdaExpr*>(expr.calleeExpr.get()));
                    if (caps) {
                        for (const auto& cap : *caps) {
                            if (cap.isMutable && cap.scopeDepth < parallelLoopScopeDepth_) {
                                diag_.report(expr.loc, Severity::Error,
                                             "data-race safety violation: closure with mutable captures cannot be used inside parallel loop; outer variable '" +
                                             cap.name + "' is captured as mutable");
                            }
                        }
                    }
                } else if (expr.calleeExpr->kind == ExprKind::Identifier) {
                    auto calleeName = static_cast<IdentifierExpr&>(*expr.calleeExpr).name;
                    for (const auto& frame : activeBorrowsStack_) {
                        for (const auto& b : frame) {
                            if (b.borrower == calleeName && b.isMutable) {
                                size_t targetDepth = syms_.lookupScopeDepth(b.rootTarget);
                                if (targetDepth > 0 && targetDepth < parallelLoopScopeDepth_) {
                                    diag_.report(expr.loc, Severity::Error,
                                                 "data-race safety violation: closure with mutable captures cannot be used inside parallel loop; outer variable '" +
                                                 b.rootTarget + "' is captured as mutable");
                                }
                            }
                        }
                    }
                }
            }
            checkCallSiteBorrowSafety("<function pointer>", expr.args, calleeTy->paramTypes, expr.loc);
            return calleeTy->returnType ? calleeTy->returnType : tc_.getVoid();
        } else {
            diag_.report(expr.loc, Severity::Error, "called object is not a function or function pointer");
            return tc_.getI32();
        }
    }

    if (expr.callee == "move") {
        if (expr.args.size() != 1) {
            diag_.report(expr.loc, Severity::Error, "move() expects exactly 1 argument, got " + std::to_string(expr.args.size()));
            return tc_.getI32();
        }
        if (expr.args[0]->kind != ExprKind::Identifier) {
            diag_.report(expr.loc, Severity::Error, "cannot move non-lvalue expression; argument to move() must be a variable");
            return checkExpr(*expr.args[0]);
        }
        auto& id = static_cast<IdentifierExpr&>(*expr.args[0]);
        auto sym = syms_.lookup(id.name);
        if (!sym) {
            diag_.report(id.loc, Severity::Error, "use of undeclared identifier '" + id.name + "'");
            return tc_.getI32();
        }
        const Type* varTy = sym->type->isReference() ? sym->type->elementType : sym->type;
        setExprType(&id, varTy);
        validateMoveVar(id.name, varTy ? varTy->toString() : "unknown", expr.loc);
        // Preserve borrow/region/local-stack provenance across `move(x)` (Bug #1: `return move(doc)`).
        ProvenanceSet moveProv = getVarProvenance(id.name);
        auto lval = resolveLValuePath(&id);
        if (lval.isValid && lval.bindingId > 0) {
            moveProv.merge(getVarProvenance(lval.bindingId));
            auto fit = bindingFieldProvenance_.find(lval.bindingId);
            if (fit != bindingFieldProvenance_.end()) {
                for (const auto& [fp, fprov] : fit->second) {
                    moveProv.merge(fprov);
                }
            }
        }
        if (!moveProv.empty()) {
            setExprProvenance(&expr, moveProv);
            if (moveProv.hasRegion()) {
                setExprRegionProvenance(&expr, moveProv.primaryRegionId());
            }
        }
        setExprType(&expr, varTy);
        return varTy;
    }

    if (expr.callee.find("::") != std::string::npos) {
        size_t colon = expr.callee.find("::");
        std::string eName = expr.callee.substr(0, colon);
        std::string vName = expr.callee.substr(colon + 2);

        if (eName == "Option" && vName == "Some" && expr.args.size() == 1) {
            auto valTy = checkExpr(*expr.args[0]);
            if (valTy && valTy->hasNonTrivialDestructor() && !isRValue(expr.args[0].get())) {
                std::string typeName = valTy->isEnum() ? valTy->enumName : valTy->structName;
                std::string srcName = (expr.args[0]->kind == ExprKind::Identifier) ? static_cast<IdentifierExpr&>(*expr.args[0]).name : "argument";
                diag_.report(expr.args[0]->loc, Severity::Error,
                             "cannot copy resource-owning " +
                             std::string(valTy->isClass() ? "class '" : "type '") +
                             typeName + "'; use 'move(" + srcName + ")'");
            }
            bool isNiche = valTy && valTy->isHandle();
            std::string optName = "Option<" + (valTy ? valTy->toString() : "int") + ">";
            auto existing = tc_.findEnum(optName);
            if (!existing) {
                std::vector<EnumVariantType> variants;
                variants.push_back(EnumVariantType{"Some", 0, {valTy}});
                variants.push_back(EnumVariantType{"None", 1, {}});
                existing = tc_.getEnum(optName, std::move(variants), isNiche);
            }
            ProvenanceSet p = getExprProvenance(expr.args[0].get());
            if (!p.empty()) {
                setExprProvenance(&expr, p);
                if (p.hasRegion()) setExprRegionProvenance(&expr, p.primaryRegionId());
            }
            return existing;
        }
        if (eName == "Result" && vName == "Ok" && expr.args.size() == 1) {
            auto valTy = checkExpr(*expr.args[0]);
            if (valTy && valTy->hasNonTrivialDestructor() && !isRValue(expr.args[0].get())) {
                std::string typeName = valTy->isEnum() ? valTy->enumName : valTy->structName;
                std::string srcName = (expr.args[0]->kind == ExprKind::Identifier) ? static_cast<IdentifierExpr&>(*expr.args[0]).name : "argument";
                diag_.report(expr.args[0]->loc, Severity::Error,
                             "cannot copy resource-owning " +
                             std::string(valTy->isClass() ? "class '" : "type '") +
                             typeName + "'; use 'move(" + srcName + ")'");
            }
            std::string resName = "Result<" + (valTy ? valTy->toString() : "int") + ", int>";
            auto existing = tc_.findEnum(resName);
            if (!existing) {
                std::vector<EnumVariantType> variants;
                variants.push_back(EnumVariantType{"Ok", 0, {valTy}});
                variants.push_back(EnumVariantType{"Err", 1, {tc_.getI32()}});
                existing = tc_.getEnum(resName, std::move(variants), false);
            }
            ProvenanceSet p = getExprProvenance(expr.args[0].get());
            if (!p.empty()) {
                setExprProvenance(&expr, p);
                if (p.hasRegion()) setExprRegionProvenance(&expr, p.primaryRegionId());
            }
            return existing;
        }
        if (eName == "Result" && vName == "Err" && expr.args.size() == 1) {
            auto errTy = checkExpr(*expr.args[0]);
            if (errTy && errTy->hasNonTrivialDestructor() && !isRValue(expr.args[0].get())) {
                std::string typeName = errTy->isEnum() ? errTy->enumName : errTy->structName;
                std::string srcName = (expr.args[0]->kind == ExprKind::Identifier) ? static_cast<IdentifierExpr&>(*expr.args[0]).name : "argument";
                diag_.report(expr.args[0]->loc, Severity::Error,
                             "cannot copy resource-owning " +
                             std::string(errTy->isClass() ? "class '" : "type '") +
                             typeName + "'; use 'move(" + srcName + ")'");
            }
            std::string resName = "Result<int, " + (errTy ? errTy->toString() : "int") + ">";
            auto existing = tc_.findEnum(resName);
            if (!existing) {
                std::vector<EnumVariantType> variants;
                variants.push_back(EnumVariantType{"Ok", 0, {tc_.getI32()}});
                variants.push_back(EnumVariantType{"Err", 1, {errTy}});
                existing = tc_.getEnum(resName, std::move(variants), false);
            }
            ProvenanceSet p = getExprProvenance(expr.args[0].get());
            if (!p.empty()) {
                setExprProvenance(&expr, p);
                if (p.hasRegion()) setExprRegionProvenance(&expr, p.primaryRegionId());
            }
            return existing;
        }

        const Type* eTy = tc_.findEnum(eName);
        if (!eTy && currentModuleScope_) {
            auto tit = currentModuleScope_->types.find(eName);
            if (tit != currentModuleScope_->types.end() && tit->second && tit->second->isEnum()) {
                eTy = tit->second;
                expr.callee = eTy->enumName + "::" + vName;
            }
        }
        if (!eTy) {
            if (auto* tmplEnum = findGenericEnum(eName)) {
                std::vector<const Type*> typeArgs;
                if (!expr.typeArgs.empty()) {
                    for (const auto& ta : expr.typeArgs) typeArgs.push_back(resolveType(*ta));
                    eTy = instantiateGenericEnum(*tmplEnum, typeArgs, expr.loc);
                    expr.callee = eTy->enumName + "::" + vName;
                    expr.typeArgs.clear();
                } else {
                    const EnumVariant* tmplVar = nullptr;
                    for (const auto& v : tmplEnum->variants) {
                        if (v.name == vName) { tmplVar = &v; break; }
                    }
                    if (tmplVar) {
                        std::vector<const Type*> deduced(tmplEnum->typeParams.size(), nullptr);
                        for (size_t i = 0; i < std::min(expr.args.size(), tmplVar->payloadTypes.size()); ++i) {
                            auto argTy = checkExpr(*expr.args[i]);
                            if (argTy && argTy->isReference()) argTy = argTy->elementType;
                            if (tmplVar->payloadTypes[i] && tmplVar->payloadTypes[i]->kind == TypeNodeKind::Named) {
                                auto& pNt = static_cast<const NamedTypeNode&>(*tmplVar->payloadTypes[i]);
                                for (size_t j = 0; j < tmplEnum->typeParams.size(); ++j) {
                                    if (tmplEnum->typeParams[j] == pNt.name) {
                                        if (!deduced[j]) deduced[j] = argTy;
                                    }
                                }
                            }
                        }
                        bool allDeduced = !deduced.empty();
                        for (const auto* d : deduced) {
                            if (!d) { allDeduced = false; break; }
                        }
                        if (allDeduced) {
                            eTy = instantiateGenericEnum(*tmplEnum, deduced, expr.loc);
                            expr.callee = eTy->enumName + "::" + vName;
                        } else {
                            diag_.report(expr.loc, Severity::Error,
                                         "cannot deduce type arguments for generic enum '" + eName +
                                         "' in variant constructor '" + vName + "'");
                            return tc_.getI32();
                        }
                    }
                }
            }
        }
        if (eTy) {
            auto v = eTy->findVariant(vName);
            if (v) {
                if (expr.args.size() != v->payloadTypes.size()) {
                    diag_.report(expr.loc, Severity::Error,
                        "variant '" + vName + "' expects " + std::to_string(v->payloadTypes.size()) +
                        " arguments, but " + std::to_string(expr.args.size()) + " were provided");
                }
                ProvenanceSet mergedProv;
                for (size_t i = 0; i < expr.args.size(); ++i) {
                    auto aTy = checkExpr(*expr.args[i]);
                    mergedProv.merge(getExprProvenance(expr.args[i].get()));
                    if (i < v->payloadTypes.size() && v->payloadTypes[i] && aTy) {
                        if (v->payloadTypes[i]->hasNonTrivialDestructor() && !isRValue(expr.args[i].get())) {
                            std::string typeName = v->payloadTypes[i]->isEnum() ? v->payloadTypes[i]->enumName : v->payloadTypes[i]->structName;
                            std::string srcName = (expr.args[i]->kind == ExprKind::Identifier) ? static_cast<IdentifierExpr&>(*expr.args[i]).name : "argument";
                            diag_.report(expr.args[i]->loc, Severity::Error,
                                         "cannot copy resource-owning " +
                                         std::string(v->payloadTypes[i]->isClass() ? "class '" : "type '") +
                                         typeName + "'; use 'move(" + srcName + ")'");
                        }
                        if (!aTy->isImplicitlyConvertibleTo(*v->payloadTypes[i])) {
                            diag_.report(expr.args[i]->loc, Severity::Error,
                                "type mismatch in variant '" + vName + "' argument " + std::to_string(i + 1) +
                                ": expected " + v->payloadTypes[i]->toString() + ", got " + aTy->toString());
                        }
                    }
                }
                if (!mergedProv.empty()) {
                    setExprProvenance(&expr, mergedProv);
                    if (mergedProv.hasRegion()) setExprRegionProvenance(&expr, mergedProv.primaryRegionId());
                }
                return eTy;
            }
        }
    }

    // Track argument types already checked during generic deduction to avoid re-running checkExpr on move(x)
    std::vector<const Type*> precheckedArgTypes;
    bool hasPrecheckedArgs = false;

    // Check if callee is a generic function template
    auto tmplFn = findGenericFunction(expr.callee);
    if (tmplFn) {
        std::vector<const Type*> typeArgs;
        if (!expr.typeArgs.empty()) {
            for (const auto& ta : expr.typeArgs) {
                typeArgs.push_back(resolveType(*ta));
            }
        } else {
            // Type argument deduction from actual arguments
            std::vector<const Type*> deduced(tmplFn->typeParams.size(), nullptr);
            precheckedArgTypes.resize(expr.args.size(), nullptr);
            hasPrecheckedArgs = true;
            for (size_t i = 0; i < expr.args.size(); ++i) {
                auto argTy = checkExpr(*expr.args[i]);
                precheckedArgTypes[i] = argTy;
                if (i >= tmplFn->params.size()) continue;
                const Type* matchArgTy = (argTy && argTy->isReference()) ? argTy->elementType : argTy;
                if (tmplFn->params[i].type->kind == TypeNodeKind::Named) {
                    auto& pNt = static_cast<const NamedTypeNode&>(*tmplFn->params[i].type);
                    for (size_t j = 0; j < tmplFn->typeParams.size(); ++j) {
                        if (tmplFn->typeParams[j] == pNt.name) {
                            if (!deduced[j]) {
                                deduced[j] = matchArgTy;
                            } else if (matchArgTy && *deduced[j] != *matchArgTy) {
                                diag_.report(expr.args[i]->loc, Severity::Error,
                                    "conflicting deduced types for type parameter '" + tmplFn->typeParams[j] +
                                    "': deduced both '" + deduced[j]->toString() + "' and '" + matchArgTy->toString() + "'");
                            }
                        }
                    }
                    if (!pNt.typeArgs.empty() && matchArgTy && matchArgTy->isRecord()) {
                        auto structTmpl = findGenericStruct(pNt.name);
                        if (structTmpl) {
                            for (size_t k = 0; k < structTmpl->fields.size() && k < matchArgTy->structFields.size(); ++k) {
                                if (structTmpl->fields[k].type->kind == TypeNodeKind::Named) {
                                    auto& fNt = static_cast<const NamedTypeNode&>(*structTmpl->fields[k].type);
                                    for (size_t j = 0; j < tmplFn->typeParams.size(); ++j) {
                                        if (tmplFn->typeParams[j] == fNt.name) {
                                            if (!deduced[j]) {
                                                deduced[j] = matchArgTy->structFields[k].type;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
            for (size_t j = 0; j < tmplFn->typeParams.size(); ++j) {
                if (!deduced[j]) {
                    diag_.report(expr.loc, Severity::Error,
                        "cannot deduce type argument for parameter '" + tmplFn->typeParams[j] +
                        "' in call to generic function '" + expr.callee + "'");
                    return tc_.getI32();
                }
            }
            typeArgs = std::move(deduced);
        }

        std::string specializedName;
        instantiateGenericFunction(*tmplFn, typeArgs, expr.loc, specializedName);
        expr.callee = specializedName;
        expr.typeArgs.clear();
        // Fall through to full call validation (arity, defaults, moves, borrows, provenance, async Task<T>)
    }

    // Benchmark timing intrinsics (test/benchmark only)
    if (expr.callee == "__benchmark_start") {
        if (!expr.args.empty()) {
            diag_.report(expr.loc, Severity::Error, "__benchmark_start() takes 0 arguments");
        }
        return tc_.getVoid();
    }
    if (expr.callee == "__benchmark_elapsed_ms" || expr.callee == "__benchmark_stop") {
        if (!expr.args.empty()) {
            diag_.report(expr.loc, Severity::Error, expr.callee + "() takes 0 arguments");
        }
        return tc_.getF64();
    }
    if (expr.callee == "__f64_to_bits" || expr.callee == "__double_to_bits") {
        if (expr.args.size() != 1) {
            diag_.report(expr.loc, Severity::Error, expr.callee + "() takes exactly 1 argument");
            return tc_.getU64();
        }
        auto argTy = checkExpr(*expr.args[0]);
        if (!argTy || argTy->kind != TypeKind::F64) {
            diag_.report(expr.loc, Severity::Error,
                         expr.callee + "() argument must be f64 or double, got " +
                         (argTy ? argTy->toString() : "unknown"));
        }
        return tc_.getU64();
    }

    // Bit manipulation builtins: ctz, clz, popcount, popcnt
    if (expr.callee == "ctz" || expr.callee == "__builtin_ctz" ||
        expr.callee == "clz" || expr.callee == "__builtin_clz" ||
        expr.callee == "popcount" || expr.callee == "__builtin_popcount" ||
        expr.callee == "popcnt" || expr.callee == "__builtin_popcnt") {
        if (expr.args.size() != 1) {
            diag_.report(expr.loc, Severity::Error, expr.callee + "() takes exactly 1 argument");
            return tc_.getI32();
        }
        auto argTy = checkExpr(*expr.args[0]);
        if (!argTy || !argTy->isInteger()) {
            diag_.report(expr.loc, Severity::Error,
                         expr.callee + "() argument must be an integer, got " +
                         (argTy ? argTy->toString() : "unknown"));
        }
        return tc_.getI32();
    }

    if (expr.callee == "bitrev" || expr.callee == "__builtin_bitrev" ||
        expr.callee == "bitreverse" || expr.callee == "__builtin_bitreverse" ||
        expr.callee == "bswap" || expr.callee == "__builtin_bswap") {
        if (expr.args.size() != 1) {
            diag_.report(expr.loc, Severity::Error, expr.callee + "() takes exactly 1 argument");
            return tc_.getI32();
        }
        auto argTy = checkExpr(*expr.args[0]);
        if (!argTy || !argTy->isInteger()) {
            diag_.report(expr.loc, Severity::Error,
                         expr.callee + "() argument must be an integer, got " +
                         (argTy ? argTy->toString() : "unknown"));
            return tc_.getI32();
        }
        return argTy;
    }

    // Builtin hash
    if (expr.callee == "__builtin_hash" || expr.callee == "hash") {
        if (expr.args.size() != 1) {
            diag_.report(expr.loc, Severity::Error, expr.callee + "() takes exactly 1 argument");
            return tc_.getI32();
        }
        checkExpr(*expr.args[0]);
        return tc_.getI32();
    }

    // SIMD vector reduction builtins: reduce_add, dot_product
    if (expr.callee == "reduce_add" || expr.callee == "__builtin_reduce_add") {
        if (expr.args.size() != 1) {
            diag_.report(expr.loc, Severity::Error, "reduce_add() takes exactly 1 argument");
            return tc_.getF32();
        }
        auto argTy = checkExpr(*expr.args[0]);
        if (!argTy || !argTy->isSIMDVector()) {
            diag_.report(expr.loc, Severity::Error,
                         "reduce_add() argument must be a SIMD vector, got " +
                         (argTy ? argTy->toString() : "unknown"));
            return tc_.getF32();
        }
        return argTy->elementType ? argTy->elementType : tc_.getF32();
    }

    if (expr.callee == "dot_product" || expr.callee == "__builtin_dot_product") {
        if (expr.args.size() != 2) {
            diag_.report(expr.loc, Severity::Error, "dot_product() takes exactly 2 arguments");
            return tc_.getF32();
        }
        auto a1Ty = checkExpr(*expr.args[0]);
        auto a2Ty = checkExpr(*expr.args[1]);
        if (!a1Ty || !a1Ty->isSIMDVector() || !a2Ty || !a2Ty->isSIMDVector() || *a1Ty != *a2Ty) {
            diag_.report(expr.loc, Severity::Error,
                         "dot_product() requires two arguments of identical SIMD vector type");
            return tc_.getF32();
        }
        return a1Ty->elementType ? a1Ty->elementType : tc_.getF32();
    }

    // Math builtins: sqrt, sqrtf
    if (expr.callee == "sqrtf" || expr.callee == "__builtin_sqrtf" ||
        expr.callee == "sqrt" || expr.callee == "__builtin_sqrt" ||
        expr.callee == "std::math::sqrtf" || expr.callee == "math::sqrtf") {
        if (expr.args.size() != 1) {
            diag_.report(expr.loc, Severity::Error, expr.callee + "() takes exactly 1 argument");
            return tc_.getF32();
        }
        auto argTy = checkExpr(*expr.args[0]);
        if (!argTy || (!argTy->isFloat() && !argTy->isInteger())) {
            diag_.report(expr.loc, Severity::Error,
                         expr.callee + "() argument must be a number, got " +
                         (argTy ? argTy->toString() : "unknown"));
        }
        if (expr.callee == "sqrt" || expr.callee == "__builtin_sqrt" || (argTy && argTy->kind == TypeKind::F64)) {
            return tc_.getF64();
        }
        return tc_.getF32();
    }

    // Builtin len() function returns size_t (usize)
    if (expr.callee == "len") {
        if (expr.args.size() != 1) {
            diag_.report(expr.loc, Severity::Error, "len() takes exactly 1 argument");
            return tc_.getUsize();
        }
        auto argTy = checkExpr(*expr.args[0]);
        if (!argTy || (!argTy->isArray() && !argTy->isArrayView())) {
            diag_.report(expr.loc, Severity::Error,
                         "len() argument must be an array or array view, got " +
                         (argTy ? argTy->toString() : "unknown"));
        }
        return tc_.getUsize();
    }

    // Builtin print() and println()
    if (expr.callee == "println" || expr.callee == "io::println" || expr.callee == "__builtin_println") {
        if (expr.args.size() > 1) {
            diag_.report(expr.loc, Severity::Error, "println() takes at most 1 argument");
        }
        for (auto& arg : expr.args) {
            auto argTy = checkExpr(*arg);
            if (!argTy) continue;
            if (argTy->isReference()) argTy = argTy->elementType;
            bool valid = argTy->isInteger() || argTy->isFloat() || argTy->isBool() || isPrintableCharType(argTy);
            if (!valid) {
                diag_.report(arg->loc, Severity::Error,
                             "unsupported argument type for println(): " + argTy->toString() +
                             "; aggregate, record, function, or void expressions cannot be printed");
            }
        }
        return tc_.getVoid();
    }
    if (expr.callee == "print" || expr.callee == "io::print" || expr.callee == "__builtin_print") {
        if (expr.args.empty()) {
            diag_.report(expr.loc, Severity::Error, "print() takes at least 1 argument");
            return tc_.getVoid();
        }
        if (expr.args.size() > 1) {
            diag_.report(expr.loc, Severity::Error, "print() takes exactly 1 argument");
        }
        for (auto& arg : expr.args) {
            auto argTy = checkExpr(*arg);
            if (!argTy) continue;
            if (argTy->isReference()) argTy = argTy->elementType;
            bool valid = argTy->isInteger() || argTy->isFloat() || argTy->isBool() || isPrintableCharType(argTy);
            if (!valid) {
                diag_.report(arg->loc, Severity::Error,
                             "unsupported argument type for print(): " + argTy->toString() +
                             "; aggregate, record, function, or void expressions cannot be printed");
            }
        }
        return tc_.getVoid();
    }
    // Builtin getInput()
    if (expr.callee == "getInput" || expr.callee == "io::getInput" || expr.callee == "__builtin_get_input") {
        if (expr.args.empty()) {
            diag_.report(expr.loc, Severity::Warning,
                         "zero-argument getInput() is deprecated; it returns a temporary view into shared static storage that will be overwritten by subsequent input calls. Use getInput(buffer, capacity) instead.");
            return tc_.getArrayView(tc_.getU8(), /*isConst=*/true);
        }
        if (expr.args.size() > 2) {
            diag_.report(expr.loc, Severity::Error, "getInput() takes 0, 1, or 2 arguments");
            return tc_.getI32();
        }
        auto bTy = checkExpr(*expr.args[0]);
        if (bTy) {
            if (!isCharBufferOrView(bTy)) {
                diag_.report(expr.args[0]->loc, Severity::Error,
                             "getInput() buffer must be a character array or view, got " + bTy->toString());
            }
            if (bTy->isConst || bTy->isConstRef || (bTy->elementType && bTy->elementType->isConst) ||
                isExprConstLValue(expr.args[0].get())) {
                diag_.report(expr.args[0]->loc, Severity::Error, "getInput() buffer cannot be const");
            }
            if (expr.args[0]->kind == ExprKind::StringLiteral) {
                diag_.report(expr.args[0]->loc, Severity::Error,
                             "cannot pass string literal as writable input buffer to getInput()");
            }
        }
        if (expr.args[0]->kind == ExprKind::Identifier) {
            markAllArrayElementsAssigned(static_cast<const IdentifierExpr&>(*expr.args[0]).name);
        }
        validateMutationAccess(expr.args[0].get(), "write into", expr.args[0]->loc);
        if (expr.args.size() == 2) {
            auto capTy = checkExpr(*expr.args[1]);
            if (capTy && !capTy->isInteger()) {
                diag_.report(expr.args[1]->loc, Severity::Error,
                             "getInput() capacity must be an integer, got " + capTy->toString());
            }
        }
        return tc_.getI32();
    }

    // Builtin readLine()
    if (expr.callee == "readLine" || expr.callee == "io::readLine") {
        if (expr.args.empty() || expr.args.size() > 2) {
            diag_.report(expr.loc, Severity::Error, "readLine() takes 1 or 2 arguments");
            return tc_.getI32();
        }
        auto bTy = checkExpr(*expr.args[0]);
        if (bTy) {
            if (!isCharBufferOrView(bTy)) {
                diag_.report(expr.args[0]->loc, Severity::Error,
                             "readLine() buffer must be a character array or view, got " + bTy->toString());
            }
            if (bTy->isConst || bTy->isConstRef || (bTy->elementType && bTy->elementType->isConst) ||
                isExprConstLValue(expr.args[0].get())) {
                diag_.report(expr.args[0]->loc, Severity::Error, "readLine() buffer cannot be const");
            }
            if (expr.args[0]->kind == ExprKind::StringLiteral) {
                diag_.report(expr.args[0]->loc, Severity::Error,
                             "cannot pass string literal as writable input buffer to readLine()");
            }
        }
        if (expr.args[0]->kind == ExprKind::Identifier) {
            markAllArrayElementsAssigned(static_cast<const IdentifierExpr&>(*expr.args[0]).name);
        }
        validateMutationAccess(expr.args[0].get(), "write into", expr.args[0]->loc);
        if (expr.args.size() == 2) {
            auto capTy = checkExpr(*expr.args[1]);
            if (capTy && !capTy->isInteger()) {
                diag_.report(expr.args[1]->loc, Severity::Error,
                             "readLine() capacity must be an integer, got " + capTy->toString());
            }
        }
        return tc_.getI32();
    }

    // Builtin file operations
    if (expr.callee == "openFile" || expr.callee == "io::openFile" || expr.callee == "file::open" || expr.callee == "__builtin_file_open") {
        if (expr.args.size() != 2) {
            diag_.report(expr.loc, Severity::Error, "openFile() takes exactly 2 arguments (path, mode)");
            return tc_.getI64();
        }
        auto pTy = checkExpr(*expr.args[0]);
        auto mTy = checkExpr(*expr.args[1]);
        if (pTy && !isCharBufferOrView(pTy)) {
            diag_.report(expr.args[0]->loc, Severity::Error, "openFile() path must be a character array or view, got " + pTy->toString());
        }
        if (mTy && !isCharBufferOrView(mTy)) {
            diag_.report(expr.args[1]->loc, Severity::Error, "openFile() mode must be a character array or view, got " + mTy->toString());
        }
        return tc_.getI64();
    }
    if (expr.callee == "closeFile" || expr.callee == "io::closeFile" || expr.callee == "file::close" || expr.callee == "__builtin_file_close") {
        if (expr.args.size() != 1) {
            diag_.report(expr.loc, Severity::Error, "closeFile() takes exactly 1 argument (handle)");
            return tc_.getI32();
        }
        auto hTy = checkExpr(*expr.args[0]);
        if (hTy && !hTy->isInteger()) {
            diag_.report(expr.args[0]->loc, Severity::Error, "closeFile() handle must be an integer, got " + hTy->toString());
        }
        return tc_.getI32();
    }
    if (expr.callee == "readFile" || expr.callee == "io::readFile" || expr.callee == "file::read" || expr.callee == "__builtin_read_file") {
        if (expr.args.size() != 3) {
            diag_.report(expr.loc, Severity::Error, "readFile() takes exactly 3 arguments (path, buffer, maxBytes)");
            return tc_.getI32();
        }
        auto pTy = checkExpr(*expr.args[0]);
        auto bTy = checkExpr(*expr.args[1]);
        auto mTy = checkExpr(*expr.args[2]);
        if (pTy && !isCharBufferOrView(pTy)) {
            diag_.report(expr.args[0]->loc, Severity::Error, "readFile() path must be a character array or view, got " + pTy->toString());
        }
        if (bTy) {
            if (!isCharBufferOrView(bTy)) {
                diag_.report(expr.args[1]->loc, Severity::Error, "readFile() buffer must be a character array or view, got " + bTy->toString());
            }
            bool isArgConst = bTy->isConst || (bTy->elementType && bTy->elementType->isConst);
            if (expr.args[1]->kind == ExprKind::Identifier) {
                auto idSym = syms_.lookup(static_cast<IdentifierExpr*>(expr.args[1].get())->name);
                if (idSym && idSym->isConst) isArgConst = true;
            }
            if (isArgConst) {
                diag_.report(expr.args[1]->loc, Severity::Error, "readFile() buffer cannot be const");
            }
            if (expr.args[1]->kind == ExprKind::StringLiteral) {
                diag_.report(expr.args[1]->loc, Severity::Error, "cannot pass string literal as writable input buffer to readFile()");
            }
        }
        if (mTy && !mTy->isInteger()) {
            diag_.report(expr.args[2]->loc, Severity::Error, "readFile() maxBytes must be an integer, got " + mTy->toString());
        }
        if (expr.args[1]->kind == ExprKind::Identifier) {
            markAllArrayElementsAssigned(static_cast<const IdentifierExpr&>(*expr.args[1]).name);
        }
        return tc_.getI32();
    }
    if (expr.callee == "writeFile" || expr.callee == "io::writeFile" || expr.callee == "file::write" || expr.callee == "__builtin_write_file") {
        if (expr.args.size() != 2) {
            diag_.report(expr.loc, Severity::Error, "writeFile() takes exactly 2 arguments (path, text)");
            return tc_.getI32();
        }
        auto pTy = checkExpr(*expr.args[0]);
        auto tTy = checkExpr(*expr.args[1]);
        if (pTy && !isCharBufferOrView(pTy)) {
            diag_.report(expr.args[0]->loc, Severity::Error, "writeFile() path must be a character array or view, got " + pTy->toString());
        }
        if (tTy && !isCharBufferOrView(tTy)) {
            diag_.report(expr.args[1]->loc, Severity::Error, "writeFile() text must be a character array or view, got " + tTy->toString());
        }
        return tc_.getI32();
    }
    if (expr.callee == "appendFile" || expr.callee == "io::appendFile" || expr.callee == "file::append" || expr.callee == "__builtin_append_file") {
        if (expr.args.size() != 2) {
            diag_.report(expr.loc, Severity::Error, "appendFile() takes exactly 2 arguments (path, text)");
            return tc_.getI32();
        }
        auto pTy = checkExpr(*expr.args[0]);
        auto tTy = checkExpr(*expr.args[1]);
        if (pTy && !isCharBufferOrView(pTy)) {
            diag_.report(expr.args[0]->loc, Severity::Error, "appendFile() path must be a character array or view, got " + pTy->toString());
        }
        if (tTy && !isCharBufferOrView(tTy)) {
            diag_.report(expr.args[1]->loc, Severity::Error, "appendFile() text must be a character array or view, got " + tTy->toString());
        }
        return tc_.getI32();
    }
    if (expr.callee == "fileExists" || expr.callee == "io::fileExists" || expr.callee == "file::exists" || expr.callee == "__builtin_file_exists") {
        if (expr.args.size() != 1) {
            diag_.report(expr.loc, Severity::Error, "fileExists() takes exactly 1 argument (path)");
            return tc_.getBool();
        }
        auto pTy = checkExpr(*expr.args[0]);
        if (pTy && !isCharBufferOrView(pTy)) {
            diag_.report(expr.args[0]->loc, Severity::Error, "fileExists() path must be a character array or view, got " + pTy->toString());
        }
        return tc_.getBool();
    }
    if (expr.callee == "removeFile" || expr.callee == "io::removeFile" || expr.callee == "file::remove" || expr.callee == "__builtin_file_remove") {
        if (expr.args.size() != 1) {
            diag_.report(expr.loc, Severity::Error, "removeFile() takes exactly 1 argument (path)");
            return tc_.getI32();
        }
        auto pTy = checkExpr(*expr.args[0]);
        if (pTy && !isCharBufferOrView(pTy)) {
            diag_.report(expr.args[0]->loc, Severity::Error, "removeFile() path must be a character array or view, got " + pTy->toString());
        }
        return tc_.getI32();
    }
    if (expr.callee == "fileRead" || expr.callee == "__builtin_file_read") {
        if (expr.args.size() != 3) {
            diag_.report(expr.loc, Severity::Error, "fileRead() takes exactly 3 arguments (handle, buffer, maxBytes)");
            return tc_.getI32();
        }
        auto hTy = checkExpr(*expr.args[0]);
        auto bTy = checkExpr(*expr.args[1]);
        auto mTy = checkExpr(*expr.args[2]);
        if (hTy && !hTy->isInteger()) {
            diag_.report(expr.args[0]->loc, Severity::Error, "fileRead() handle must be an integer, got " + hTy->toString());
        }
        if (bTy) {
            if (!isCharBufferOrView(bTy)) {
                diag_.report(expr.args[1]->loc, Severity::Error, "fileRead() buffer must be a character array or view, got " + bTy->toString());
            }
            bool isArgConst = bTy->isConst || (bTy->elementType && bTy->elementType->isConst);
            if (expr.args[1]->kind == ExprKind::Identifier) {
                auto idSym = syms_.lookup(static_cast<IdentifierExpr*>(expr.args[1].get())->name);
                if (idSym && idSym->isConst) isArgConst = true;
            }
            if (isArgConst) {
                diag_.report(expr.args[1]->loc, Severity::Error, "fileRead() buffer cannot be const");
            }
            if (expr.args[1]->kind == ExprKind::StringLiteral) {
                diag_.report(expr.args[1]->loc, Severity::Error, "cannot pass string literal as writable input buffer to fileRead()");
            }
        }
        if (mTy && !mTy->isInteger()) {
            diag_.report(expr.args[2]->loc, Severity::Error, "fileRead() maxBytes must be an integer, got " + mTy->toString());
        }
        if (expr.args[1]->kind == ExprKind::Identifier) {
            markAllArrayElementsAssigned(static_cast<const IdentifierExpr&>(*expr.args[1]).name);
        }
        return tc_.getI32();
    }
    if (expr.callee == "fileWrite" || expr.callee == "__builtin_file_write") {
        if (expr.args.size() != 2) {
            diag_.report(expr.loc, Severity::Error, "fileWrite() takes exactly 2 arguments (handle, text)");
            return tc_.getI32();
        }
        auto hTy = checkExpr(*expr.args[0]);
        auto tTy = checkExpr(*expr.args[1]);
        if (hTy && !hTy->isInteger()) {
            diag_.report(expr.args[0]->loc, Severity::Error, "fileWrite() handle must be an integer, got " + hTy->toString());
        }
        if (tTy && !isCharBufferOrView(tTy)) {
            diag_.report(expr.args[1]->loc, Severity::Error, "fileWrite() text must be a character array or view, got " + tTy->toString());
        }
        return tc_.getI32();
    }
    if (expr.callee == "fileFlush" || expr.callee == "__builtin_file_flush") {
        if (expr.args.size() != 1) {
            diag_.report(expr.loc, Severity::Error, "fileFlush() takes exactly 1 argument (handle)");
            return tc_.getVoid();
        }
        auto hTy = checkExpr(*expr.args[0]);
        if (hTy && !hTy->isInteger()) {
            diag_.report(expr.args[0]->loc, Severity::Error, "fileFlush() handle must be an integer, got " + hTy->toString());
        }
        return tc_.getVoid();
    }

    // Dynamic Heap & Memory Builtins
    if (expr.callee == "__builtin_alloc" || expr.callee == "mem::alloc") {
        if (unsafeScopeDepth_ == 0) {
            diag_.report(expr.loc, Severity::Error,
                         "unsafe operation: call to '" + expr.callee +
                         "' requires an 'unsafe { ... }' block or 'unsafe' function (returns uninitialized heap memory)");
        }
        if (expr.typeArgs.empty()) {
            diag_.report(expr.loc, Severity::Error, "__builtin_alloc requires a type argument, e.g. __builtin_alloc<int>(count)");
            return tc_.getArrayView(tc_.getI32(), false);
        }
        if (expr.args.size() != 1) {
            diag_.report(expr.loc, Severity::Error, "__builtin_alloc takes exactly 1 argument (count)");
            return tc_.getArrayView(tc_.getI32(), false);
        }
        auto elemTy = resolveType(*expr.typeArgs[0]);
        if (elemTy && elemTy->isVoid()) {
            diag_.report(expr.loc, Severity::Error, "__builtin_alloc element type cannot be 'void'");
        }
        auto cntTy = checkExpr(*expr.args[0]);
        if (cntTy && !cntTy->isInteger()) {
            diag_.report(expr.args[0]->loc, Severity::Error, "__builtin_alloc count must be an integer, got " + cntTy->toString());
        }
        return tc_.getArrayView(elemTy, false);
    }
    if (expr.callee == "__builtin_realloc" || expr.callee == "mem::realloc") {
        if (unsafeScopeDepth_ == 0) {
            diag_.report(expr.loc, Severity::Error,
                         "unsafe operation: call to '" + expr.callee +
                         "' requires an 'unsafe { ... }' block or 'unsafe' function (may invalidate aliased slice views)");
        }
        if (expr.typeArgs.empty()) {
            diag_.report(expr.loc, Severity::Error, "__builtin_realloc requires a type argument, e.g. __builtin_realloc<int>(slice, newCount)");
            return tc_.getArrayView(tc_.getI32(), false);
        }
        if (expr.args.size() != 2) {
            diag_.report(expr.loc, Severity::Error, "__builtin_realloc takes exactly 2 arguments (slice, newCount)");
            return tc_.getArrayView(tc_.getI32(), false);
        }
        auto elemTy = resolveType(*expr.typeArgs[0]);
        auto sliceTy = checkExpr(*expr.args[0]);
        auto cntTy = checkExpr(*expr.args[1]);
        if (expr.args[0]->kind == ExprKind::StringLiteral || (sliceTy && (sliceTy->isConst || (sliceTy->elementType && sliceTy->elementType->isConst)))) {
            diag_.report(expr.args[0]->loc, Severity::Error, "__builtin_realloc cannot reallocate const slice or string literal");
        } else if (!sliceTy || !sliceTy->isArrayView()) {
            diag_.report(expr.args[0]->loc, Severity::Error, "__builtin_realloc requires a heap-allocated slice (cannot reallocate fixed stack array)");
        } else if (elemTy && sliceTy->elementType && *elemTy != *sliceTy->elementType) {
            diag_.report(expr.loc, Severity::Error,
                         "__builtin_realloc type argument '" + elemTy->toString() +
                         "' does not match slice element type '" + sliceTy->elementType->toString() + "'");
        }
        if (cntTy && !cntTy->isInteger()) {
            diag_.report(expr.args[1]->loc, Severity::Error, "__builtin_realloc new count must be an integer");
        }
        if (parallelLoopScopeDepth_ > 0) {
            diag_.report(expr.loc, Severity::Error, "data-race safety violation: __builtin_realloc is disallowed inside parallel loop");
        }
        return tc_.getArrayView(elemTy, false);
    }
    if (expr.callee == "__builtin_free" || expr.callee == "mem::free") {
        if (unsafeScopeDepth_ == 0) {
            diag_.report(expr.loc, Severity::Error,
                         "unsafe operation: call to '" + expr.callee +
                         "' requires an 'unsafe { ... }' block or 'unsafe' function (manual deallocation)");
        }
        if (expr.args.size() != 1) {
            diag_.report(expr.loc, Severity::Error, "__builtin_free takes exactly 1 argument (slice)");
            return tc_.getVoid();
        }
        auto sliceTy = checkExpr(*expr.args[0]);
        if (expr.args[0]->kind == ExprKind::StringLiteral || (sliceTy && (sliceTy->isConst || (sliceTy->elementType && sliceTy->elementType->isConst)))) {
            diag_.report(expr.args[0]->loc, Severity::Error, "__builtin_free cannot free const slice or string literal");
        } else if (!sliceTy || !sliceTy->isArrayView()) {
            diag_.report(expr.args[0]->loc, Severity::Error, "__builtin_free requires a heap-allocated slice (cannot free stack array)");
        }
        if (parallelLoopScopeDepth_ > 0) {
            diag_.report(expr.loc, Severity::Error, "data-race safety violation: __builtin_free is disallowed inside parallel loop");
        }
        if (expr.args[0]->kind == ExprKind::Identifier) {
            const std::string& fName = static_cast<const IdentifierExpr&>(*expr.args[0]).name;
            checkBorrowMove(fName, expr.loc);
            markMoved(fName);
        }
        return tc_.getVoid();
    }
    if (expr.callee == "__builtin_memcpy" || expr.callee == "mem::copy" ||
        expr.callee == "__builtin_memmove" || expr.callee == "mem::move") {
        bool isMove = (expr.callee == "__builtin_memmove" || expr.callee == "mem::move");
        const char* fnName = isMove ? "__builtin_memmove" : "__builtin_memcpy";
        if (expr.args.size() != 5) {
            diag_.report(expr.loc, Severity::Error, std::string(fnName) + " takes 5 arguments (dst, dstOffset, src, srcOffset, count)");
            return tc_.getVoid();
        }
        auto dstTy = checkExpr(*expr.args[0]);
        auto dstOffTy = checkExpr(*expr.args[1]);
        auto srcTy = checkExpr(*expr.args[2]);
        auto srcOffTy = checkExpr(*expr.args[3]);
        auto cntTy = checkExpr(*expr.args[4]);
        const Type* dstUnwrapped = (dstTy && dstTy->isReference()) ? dstTy->elementType : dstTy;
        const Type* srcUnwrapped = (srcTy && srcTy->isReference()) ? srcTy->elementType : srcTy;
        if (!dstUnwrapped || (!dstUnwrapped->isArrayView() && !dstUnwrapped->isArray())) {
            diag_.report(expr.args[0]->loc, Severity::Error, std::string(fnName) + " dst must be an array or slice");
        } else if (expr.args[0]->kind == ExprKind::StringLiteral || dstUnwrapped->isConst || isExprConstLValue(expr.args[0].get())) {
            diag_.report(expr.args[0]->loc, Severity::Error, std::string(fnName) + " cannot write to const destination or string literal");
        }
        if (!srcUnwrapped || (!srcUnwrapped->isArrayView() && !srcUnwrapped->isArray())) {
            diag_.report(expr.args[2]->loc, Severity::Error, std::string(fnName) + " src must be an array or slice");
        }
        if (dstUnwrapped && srcUnwrapped && (dstUnwrapped->isArrayView() || dstUnwrapped->isArray()) &&
            (srcUnwrapped->isArrayView() || srcUnwrapped->isArray()) &&
            dstUnwrapped->elementType && srcUnwrapped->elementType) {
            if (*dstUnwrapped->elementType != *srcUnwrapped->elementType) {
                diag_.report(expr.loc, Severity::Error,
                             std::string(fnName) + " element type mismatch: " +
                             dstUnwrapped->elementType->toString() + " vs " + srcUnwrapped->elementType->toString());
            }
            if (dstUnwrapped->elementType->hasNonTrivialDestructor()) {
                diag_.report(expr.loc, Severity::Error,
                             std::string(fnName) + " cannot perform bitwise copy on resource-owning type '" +
                             dstUnwrapped->elementType->toString() + "'");
            }
        }
        if (!expr.typeArgs.empty()) {
            auto explicitTy = resolveType(*expr.typeArgs[0]);
            if (dstUnwrapped && dstUnwrapped->elementType && explicitTy && *explicitTy != *dstUnwrapped->elementType) {
                diag_.report(expr.loc, Severity::Error,
                             std::string(fnName) + " type argument does not match destination element type");
            }
        }
        if (dstOffTy && !dstOffTy->isInteger()) diag_.report(expr.args[1]->loc, Severity::Error, std::string(fnName) + " dstOffset must be an integer");
        if (srcOffTy && !srcOffTy->isInteger()) diag_.report(expr.args[3]->loc, Severity::Error, std::string(fnName) + " srcOffset must be an integer");
        if (cntTy && !cntTy->isInteger()) diag_.report(expr.args[4]->loc, Severity::Error, std::string(fnName) + " count must be an integer");
        if (parallelLoopScopeDepth_ > 0) {
            diag_.report(expr.loc, Severity::Error, "data-race safety violation: " + std::string(fnName) + " is disallowed inside parallel loop");
        }
        if (expr.args[0]->kind == ExprKind::Identifier) {
            markAllArrayElementsAssigned(static_cast<const IdentifierExpr&>(*expr.args[0]).name);
        }
        return tc_.getVoid();
    }
    if (expr.callee == "__builtin_memset" || expr.callee == "mem::set") {
        if (expr.args.size() != 4) {
            diag_.report(expr.loc, Severity::Error, "__builtin_memset takes 4 arguments (dst, dstOffset, byteVal, count)");
            return tc_.getVoid();
        }
        auto dstTy = checkExpr(*expr.args[0]);
        auto offTy = checkExpr(*expr.args[1]);
        auto valTy = checkExpr(*expr.args[2]);
        auto cntTy = checkExpr(*expr.args[3]);
        const Type* dstUnwrapped = (dstTy && dstTy->isReference()) ? dstTy->elementType : dstTy;
        if (!dstUnwrapped || (!dstUnwrapped->isArrayView() && !dstUnwrapped->isArray())) {
            diag_.report(expr.args[0]->loc, Severity::Error, "__builtin_memset dst must be an array or slice");
        } else if (expr.args[0]->kind == ExprKind::StringLiteral || dstUnwrapped->isConst || isExprConstLValue(expr.args[0].get())) {
            diag_.report(expr.args[0]->loc, Severity::Error, "__builtin_memset cannot write to const buffer or string literal");
        } else if (dstUnwrapped->elementType && dstUnwrapped->elementType->hasNonTrivialDestructor()) {
            diag_.report(expr.loc, Severity::Error, "__builtin_memset cannot overwrite resource-owning elements");
        }
        if (offTy && !offTy->isInteger()) diag_.report(expr.args[1]->loc, Severity::Error, "__builtin_memset offset must be an integer");
        if (valTy && !valTy->isInteger()) diag_.report(expr.args[2]->loc, Severity::Error, "__builtin_memset byteVal must be an integer");
        if (cntTy && !cntTy->isInteger()) diag_.report(expr.args[3]->loc, Severity::Error, "__builtin_memset count must be an integer");
        if (parallelLoopScopeDepth_ > 0) {
            diag_.report(expr.loc, Severity::Error, "data-race safety violation: __builtin_memset is disallowed inside parallel loop");
        }
        if (expr.args[0]->kind == ExprKind::Identifier) {
            markAllArrayElementsAssigned(static_cast<const IdentifierExpr&>(*expr.args[0]).name);
        }
        return tc_.getVoid();
    }
    if (expr.callee == "__builtin_get_unchecked" || expr.callee == "mem::get_unchecked") {
        if (unsafeScopeDepth_ == 0) {
            diag_.report(expr.loc, Severity::Error,
                         "unsafe operation: call to '" + expr.callee +
                         "' requires an 'unsafe { ... }' block or 'unsafe' function (bypasses bounds check)");
        }
        if (expr.typeArgs.empty()) {
            diag_.report(expr.loc, Severity::Error, "__builtin_get_unchecked requires a type argument, e.g. __builtin_get_unchecked<int>(slice, idx)");
            return tc_.getI32();
        }
        if (expr.args.size() != 2) {
            diag_.report(expr.loc, Severity::Error, "__builtin_get_unchecked takes exactly 2 arguments (slice, idx)");
            return tc_.getI32();
        }
        auto elemTy = resolveType(*expr.typeArgs[0]);
        auto sliceTy = checkExpr(*expr.args[0]);
        auto iTy = checkExpr(*expr.args[1]);
        if (!sliceTy || (!sliceTy->isArrayView() && !sliceTy->isArray())) {
            diag_.report(expr.args[0]->loc, Severity::Error, "__builtin_get_unchecked first argument must be an array or slice");
        } else if (elemTy && sliceTy->elementType && *elemTy != *sliceTy->elementType) {
            diag_.report(expr.loc, Severity::Error,
                         "__builtin_get_unchecked type argument '" + elemTy->toString() +
                         "' does not match element type '" + sliceTy->elementType->toString() + "'");
        }
        if (iTy && !iTy->isInteger()) {
            diag_.report(expr.args[1]->loc, Severity::Error, "index must be an integer, got " + iTy->toString());
        }
        return elemTy;
    }
    if (expr.callee == "__builtin_set_unchecked" || expr.callee == "mem::set_unchecked") {
        if (unsafeScopeDepth_ == 0) {
            diag_.report(expr.loc, Severity::Error,
                         "unsafe operation: call to '" + expr.callee +
                         "' requires an 'unsafe { ... }' block or 'unsafe' function (bypasses bounds check)");
        }
        if (expr.typeArgs.empty()) {
            diag_.report(expr.loc, Severity::Error, "__builtin_set_unchecked requires a type argument, e.g. __builtin_set_unchecked<int>(slice, idx, val)");
            return tc_.getVoid();
        }
        if (expr.args.size() != 3) {
            diag_.report(expr.loc, Severity::Error, "__builtin_set_unchecked takes exactly 3 arguments (slice, idx, val)");
            return tc_.getVoid();
        }
        auto elemTy = resolveType(*expr.typeArgs[0]);
        auto sliceTy = checkExpr(*expr.args[0]);
        auto iTy = checkExpr(*expr.args[1]);
        auto vTy = checkExpr(*expr.args[2]);
        if (!sliceTy || (!sliceTy->isArrayView() && !sliceTy->isArray())) {
            diag_.report(expr.args[0]->loc, Severity::Error, "__builtin_set_unchecked first argument must be an array or slice");
        } else if (expr.args[0]->kind == ExprKind::StringLiteral || sliceTy->isConst || isExprConstLValue(expr.args[0].get())) {
            diag_.report(expr.args[0]->loc, Severity::Error, "__builtin_set_unchecked cannot write to const slice or string literal");
        } else if (elemTy && sliceTy->elementType && *elemTy != *sliceTy->elementType) {
            diag_.report(expr.loc, Severity::Error,
                         "__builtin_set_unchecked type argument '" + elemTy->toString() +
                         "' does not match element type '" + sliceTy->elementType->toString() + "'");
        }
        if (iTy && !iTy->isInteger()) {
            diag_.report(expr.args[1]->loc, Severity::Error, "index must be an integer, got " + iTy->toString());
        }
        if (elemTy && vTy && !vTy->isImplicitlyConvertibleTo(*elemTy)) {
            diag_.report(expr.args[2]->loc, Severity::Error,
                         "__builtin_set_unchecked value type mismatch: expected " + elemTy->toString() + ", got " + vTy->toString());
        }
        if (parallelLoopScopeDepth_ > 0) {
            diag_.report(expr.loc, Severity::Error, "data-race safety violation: __builtin_set_unchecked is disallowed inside parallel loop");
        }
        return tc_.getVoid();
    }
    if (expr.callee == "__builtin_drop_at" || expr.callee == "__builtin_drop_slice") {
        if (unsafeScopeDepth_ == 0) {
            diag_.report(expr.loc, Severity::Error,
                         "unsafe operation: call to '" + expr.callee +
                         "' requires an 'unsafe { ... }' block or 'unsafe' function");
        }
        if (expr.typeArgs.empty()) {
            diag_.report(expr.loc, Severity::Error, expr.callee + " requires a type argument");
            return tc_.getVoid();
        }
        if (expr.args.size() != 2) {
            diag_.report(expr.loc, Severity::Error, expr.callee + " takes exactly 2 arguments (slice, index_or_count)");
            return tc_.getVoid();
        }
        auto elemTy = resolveType(*expr.typeArgs[0]);
        auto sliceTy = checkExpr(*expr.args[0]);
        auto iTy = checkExpr(*expr.args[1]);
        if (!sliceTy || (!sliceTy->isArrayView() && !sliceTy->isArray())) {
            diag_.report(expr.args[0]->loc, Severity::Error, expr.callee + " first argument must be an array or slice");
        } else if (elemTy && sliceTy->elementType && *elemTy != *sliceTy->elementType) {
            diag_.report(expr.loc, Severity::Error,
                         expr.callee + " type argument '" + elemTy->toString() +
                         "' does not match element type '" + sliceTy->elementType->toString() + "'");
        }
        if (iTy && !iTy->isInteger()) {
            diag_.report(expr.args[1]->loc, Severity::Error, "index/count must be an integer, got " + iTy->toString());
        }
        if (parallelLoopScopeDepth_ > 0) {
            diag_.report(expr.loc, Severity::Error, "data-race safety violation: " + expr.callee + " is disallowed inside parallel loop");
        }
        return tc_.getVoid();
    }
    auto isAtomicTarget = [](const ast::Expr& e, const Type* ty) {
        if (!ty) return false;
        if (ty->isReference() || ty->isPointer()) return true;
        return (e.kind == ExprKind::Identifier || e.kind == ExprKind::Field ||
                e.kind == ExprKind::Index || (e.kind == ExprKind::Unary && static_cast<const UnaryExpr&>(e).op == UnaryOp::Deref));
    };

    auto isAtomicScalarType = [](const Type* valTy) {
        if (!valTy) return false;
        return valTy->isInteger() || valTy->isBool() || valTy->isPointer();
    };

    auto isTargetConst = [&](const ast::Expr& e, const Type* ty) {
        if (ty && ty->isReference() && ty->isConstRef) return true;
        return isExprConstLValue(&e);
    };

    auto getTargetValueType = [](const Type* ty) -> const Type* {
        if (!ty) return nullptr;
        if (ty->isReference() || ty->isPointer()) return ty->elementType;
        return ty;
    };

    if (expr.callee == "__builtin_atomic_load") {
        if (expr.args.size() != 1) {
            diag_.report(expr.loc, Severity::Error, "__builtin_atomic_load takes 1 argument (target)");
            return tc_.getI32();
        }
        auto targetTy = checkExpr(*expr.args[0]);
        auto valTy = getTargetValueType(targetTy);
        if (!isAtomicTarget(*expr.args[0], targetTy)) {
            diag_.report(expr.args[0]->loc, Severity::Error, "__builtin_atomic_load target must be an lvalue, pointer, or reference");
            return tc_.getI32();
        } else if (!isAtomicScalarType(valTy)) {
            diag_.report(expr.args[0]->loc, Severity::Error,
                         "__builtin_atomic_load requires atomic integer, bool, or pointer target, got '" +
                         (valTy ? valTy->toString() : "unknown") + "'");
        }
        if (!expr.typeArgs.empty()) {
            auto explicitTy = resolveType(*expr.typeArgs[0]);
            if (valTy && explicitTy && *explicitTy != *valTy) {
                diag_.report(expr.loc, Severity::Error,
                             "explicit type argument '" + explicitTy->toString() + "' does not match target type '" +
                             valTy->toString() + "'");
            }
            return explicitTy ? explicitTy : (valTy ? valTy : tc_.getI32());
        }
        return valTy ? valTy : tc_.getI32();
    }
    if (expr.callee == "__builtin_atomic_store") {
        if (expr.args.size() != 2) {
            diag_.report(expr.loc, Severity::Error, "__builtin_atomic_store takes 2 arguments (target, val)");
            return tc_.getVoid();
        }
        auto targetTy = checkExpr(*expr.args[0]);
        auto valTy = checkExpr(*expr.args[1]);
        auto targetValTy = getTargetValueType(targetTy);
        if (!isAtomicTarget(*expr.args[0], targetTy)) {
            diag_.report(expr.args[0]->loc, Severity::Error, "__builtin_atomic_store target must be an lvalue, pointer, or reference");
        } else if (!isAtomicScalarType(targetValTy)) {
            diag_.report(expr.args[0]->loc, Severity::Error,
                         "__builtin_atomic_store requires atomic integer, bool, or pointer target, got '" +
                         (targetValTy ? targetValTy->toString() : "unknown") + "'");
        } else if (isTargetConst(*expr.args[0], targetTy)) {
            diag_.report(expr.args[0]->loc, Severity::Error, "cannot atomically store to a const target");
        } else if (valTy && targetValTy && *valTy != *targetValTy) {
            diag_.report(expr.args[1]->loc, Severity::Error,
                         "cannot store value of type '" + valTy->toString() + "' to atomic target of type '" +
                         targetValTy->toString() + "'");
        }
        return tc_.getVoid();
    }
    if (expr.callee == "__builtin_atomic_add" || expr.callee == "__builtin_atomic_sub") {
        if (expr.args.size() != 2) {
            diag_.report(expr.loc, Severity::Error, expr.callee + " takes 2 arguments (target, delta)");
            return tc_.getI32();
        }
        auto targetTy = checkExpr(*expr.args[0]);
        auto deltaTy = checkExpr(*expr.args[1]);
        auto targetValTy = getTargetValueType(targetTy);
        if (!isAtomicTarget(*expr.args[0], targetTy)) {
            diag_.report(expr.args[0]->loc, Severity::Error, expr.callee + " target must be an lvalue, pointer, or reference");
        } else if (!targetValTy || !targetValTy->isInteger()) {
            diag_.report(expr.args[0]->loc, Severity::Error,
                         expr.callee + " requires integer atomic target, got '" +
                         (targetValTy ? targetValTy->toString() : "unknown") + "'");
        } else if (isTargetConst(*expr.args[0], targetTy)) {
            diag_.report(expr.args[0]->loc, Severity::Error, "cannot atomically modify a const target");
        } else if (deltaTy && targetValTy && *deltaTy != *targetValTy) {
            diag_.report(expr.args[1]->loc, Severity::Error,
                         "cannot modify atomic target of type '" + targetValTy->toString() +
                         "' with delta of type '" + deltaTy->toString() + "'");
        }
        if (!expr.typeArgs.empty()) {
            auto explicitTy = resolveType(*expr.typeArgs[0]);
            if (targetValTy && explicitTy && *explicitTy != *targetValTy) {
                diag_.report(expr.loc, Severity::Error,
                             "explicit type argument '" + explicitTy->toString() + "' does not match atomic target type '" +
                             targetValTy->toString() + "'");
            }
            return explicitTy;
        }
        return targetValTy ? targetValTy : tc_.getI32();
    }
    if (expr.callee == "__builtin_atomic_cmpxchg") {
        if (expr.args.size() != 3) {
            diag_.report(expr.loc, Severity::Error, "__builtin_atomic_cmpxchg takes 3 arguments (target, expected, desired)");
            return tc_.getBool();
        }
        auto targetTy = checkExpr(*expr.args[0]);
        auto expTy = checkExpr(*expr.args[1]);
        auto desTy = checkExpr(*expr.args[2]);
        auto targetValTy = getTargetValueType(targetTy);
        if (!isAtomicTarget(*expr.args[0], targetTy)) {
            diag_.report(expr.args[0]->loc, Severity::Error, "__builtin_atomic_cmpxchg target must be an lvalue, pointer, or reference");
        } else if (!isAtomicScalarType(targetValTy)) {
            diag_.report(expr.args[0]->loc, Severity::Error,
                         "__builtin_atomic_cmpxchg requires atomic integer, bool, or pointer target");
        } else if (isTargetConst(*expr.args[0], targetTy)) {
            diag_.report(expr.args[0]->loc, Severity::Error, "cannot atomically modify a const target");
        } else {
            if (expTy && targetValTy && *expTy != *targetValTy) {
                diag_.report(expr.args[1]->loc, Severity::Error,
                             "expected value of type '" + expTy->toString() + "' does not match atomic target of type '" +
                             targetValTy->toString() + "'");
            }
            if (desTy && targetValTy && *desTy != *targetValTy) {
                diag_.report(expr.args[2]->loc, Severity::Error,
                             "desired value of type '" + desTy->toString() + "' does not match atomic target of type '" +
                             targetValTy->toString() + "'");
            }
        }
        return tc_.getBool();
    }

    // Check cross-module record constructor calls (e.g. mf::Pt(10)) before findSymbol emits error
    const Type* crossModRecTy = nullptr;
    if (expr.callee.find("::") != std::string::npos && currentModuleScope_) {
        size_t colonPos = expr.callee.find("::");
        std::string prefix = expr.callee.substr(0, colonPos);
        std::string member = expr.callee.substr(colonPos + 2);
        auto mit = currentModuleScope_->aliasToModule.find(prefix);
        if (mit != currentModuleScope_->aliasToModule.end()) {
            const ModuleScope* targetMod = mit->second;
            auto tit = targetMod->exportedTypes.find(member);
            if (tit != targetMod->exportedTypes.end() && tit->second && tit->second->isRecord()) {
                crossModRecTy = tit->second;
            }
        }
    }

    auto sym = crossModRecTy ? nullptr : findSymbol(expr.callee, expr.loc);
    if (!sym && currentRecord_) {
        auto m = currentRecord_->findMethod(expr.callee);
        if (m) {
            if (!activeLambdaStack_.empty()) {
                diag_.report(expr.loc, Severity::Error,
                             "cannot implicitly capture 'this' inside lambda expression when calling method '" + expr.callee + "'");
            }
            if (isCurrentMethodConst_ && !m->isConst) {
                diag_.report(expr.loc, Severity::Error,
                             "cannot call non-const method '" + expr.callee +
                             "' from const method of '" + currentRecord_->structName + "'");
            }
            if (expr.args.size() < m->paramTypes.size() && m->defaultArgs.size() == m->paramTypes.size()) {
                for (size_t i = expr.args.size(); i < m->paramTypes.size(); ++i) {
                    if (!m->defaultArgs[i]) break;
                    expr.args.push_back(Monomorphizer::substituteExpr(m->defaultArgs[i], {}));
                }
            }
            if (m->isUnsafe && unsafeScopeDepth_ == 0) {
                diag_.report(expr.loc, Severity::Error,
                             "unsafe operation: call to unsafe method '" + expr.callee +
                             "' requires an 'unsafe { ... }' block or 'unsafe' function");
            }
            if (expr.args.size() != m->paramTypes.size()) {
                diag_.report(expr.loc, Severity::Error,
                             "method '" + expr.callee + "' expects " +
                             std::to_string(m->paramTypes.size()) + " arguments, got " +
                             std::to_string(expr.args.size()));
                return m->returnType ? m->returnType : tc_.getVoid();
            }
            for (size_t i = 0; i < expr.args.size(); ++i) {
                auto argTy = checkExpr(*expr.args[i]);
                auto paramTy = m->paramTypes[i];
                if (paramTy && paramTy->hasNonTrivialDestructor() && !paramTy->isReference() && !isRValue(expr.args[i].get())) {
                    std::string typeName = paramTy->isEnum() ? paramTy->enumName : paramTy->structName;
                    std::string srcName = (expr.args[i]->kind == ExprKind::Identifier) ? static_cast<IdentifierExpr&>(*expr.args[i]).name : "argument";
                    diag_.report(expr.args[i]->loc, Severity::Error,
                                 "cannot pass resource-owning " +
                                 std::string(paramTy->isClass() ? "class '" : "type '") +
                                 typeName + "' by value; use 'move(" + srcName + ")' or pass by reference");
                }
                bool isNullToPtr = (paramTy && paramTy->isPointer() && expr.args[i]->kind == ExprKind::IntLiteral &&
                                    static_cast<const IntLiteralExpr*>(expr.args[i].get())->value == 0);
                if (argTy && !argTy->isImplicitlyConvertibleTo(*paramTy) && !isNullToPtr) {
                    diag_.report(expr.args[i]->loc, Severity::Error,
                                  "argument " + std::to_string(i + 1) + " type mismatch in call to '" +
                                  expr.callee + "': expected " + paramTy->toString() + ", got " + argTy->toString());
                }
            }
            ProvenanceSet retProv(ProvenanceKind::ThisBorrow, 0, "this");
            if (m->isAsync) {
                for (auto& arg : expr.args) {
                    retProv.merge(getExprProvenance(arg.get()));
                }
            }
            setExprProvenance(&expr, retProv);
            const Type* resRetTy = m->returnType ? m->returnType : tc_.getVoid();
            if (m->isAsync) {
                return tc_.getTask(resRetTy);
            }
            return resRetTy;
        }
    }

    if (!sym) {
        const Type* recTy = crossModRecTy ? crossModRecTy : tc_.findRecord(expr.callee);
        if (recTy && recTy->isRecord()) {
            expr.callee = recTy->structName;
            if (recTy->isAbstract) {
                diag_.report(expr.loc, Severity::Error,
                             "cannot instantiate abstract class '" + recTy->structName +
                             "' with pure virtual methods");
                return recTy;
            }
            bool foundCtor = false;
            std::vector<const Type*> argTys(expr.args.size(), nullptr);
            for (size_t i = 0; i < expr.args.size(); ++i) {
                argTys[i] = (hasPrecheckedArgs && i < precheckedArgTypes.size() && precheckedArgTypes[i])
                                ? precheckedArgTypes[i]
                                : checkExpr(*expr.args[i]);
            }
            for (const auto& ctor : recTy->constructors) {
                if (ctor.paramTypes.size() == expr.args.size()) {
                    bool exactOrConv = true;
                    for (size_t i = 0; i < expr.args.size(); ++i) {
                        auto paramTy = ctor.paramTypes[i];
                        bool isNullToPtr = paramTy && paramTy->isPointer() &&
                                           expr.args[i]->kind == ExprKind::IntLiteral &&
                                           static_cast<const IntLiteralExpr*>(expr.args[i].get())->value == 0;
                        if (argTys[i] && paramTy && !isNullToPtr && !argTys[i]->isImplicitlyConvertibleTo(*paramTy)) {
                            exactOrConv = false;
                            break;
                        }
                    }
                    if (exactOrConv || recTy->constructors.size() == 1) {
                        foundCtor = true;
                        if (!canAccessMember(recTy->structName, ctor.access)) {
                            diag_.report(expr.loc, Severity::Error,
                                         "cannot call " + std::string(ctor.access == 1 ? "private" : "protected") +
                                         " constructor of class '" + recTy->structName + "'");
                        }
                        for (size_t i = 0; i < expr.args.size(); ++i) {
                            auto argTy = argTys[i];
                            auto paramTy = ctor.paramTypes[i];
                            if (paramTy && paramTy->hasNonTrivialDestructor() && !paramTy->isReference() && !isRValue(expr.args[i].get())) {
                                std::string typeName = paramTy->isEnum() ? paramTy->enumName : paramTy->structName;
                                std::string srcName = (expr.args[i]->kind == ExprKind::Identifier) ? static_cast<IdentifierExpr&>(*expr.args[i]).name : "argument";
                                diag_.report(expr.args[i]->loc, Severity::Error,
                                             "cannot pass resource-owning " +
                                             std::string(paramTy->isClass() ? "class '" : "type '") +
                                             typeName + "' by value; use 'move(" + srcName + ")' or pass by reference");
                            }
                            bool isNullToPtr = paramTy && paramTy->isPointer() &&
                                               expr.args[i]->kind == ExprKind::IntLiteral &&
                                               static_cast<const IntLiteralExpr*>(expr.args[i].get())->value == 0;
                            if (argTy && paramTy && !isNullToPtr && !argTy->isImplicitlyConvertibleTo(*paramTy)) {
                                diag_.report(expr.args[i]->loc, Severity::Error,
                                             "argument " + std::to_string(i + 1) + " type mismatch in constructor call to '" +
                                             recTy->structName + "': expected " + paramTy->toString() + ", got " + argTy->toString());
                            }
                        }
                        break;
                    }
                }
            }
            if (!foundCtor && !(recTy->constructors.empty() && expr.args.empty())) {
                diag_.report(expr.loc, Severity::Error,
                             "type '" + recTy->structName + "' has no constructor taking " +
                             std::to_string(expr.args.size()) + " arguments");
            }
            return recTy;
        }

        if (expr.callee.find("::") != std::string::npos) {
            return tc_.getI32(); // already reported in findSymbol
        }
        diag_.report(expr.loc, Severity::Error,
                     "call to undeclared function '" + expr.callee + "'");
        return tc_.getI32(); // recovery
    }

    if (!sym->mangledName.empty()) {
        expr.callee = sym->mangledName;
    }

    if (sym->isFunction && sym->isUnsafe && unsafeScopeDepth_ == 0) {
        diag_.report(expr.loc, Severity::Error,
                     "unsafe operation: call to unsafe function '" + expr.callee +
                     "' requires an 'unsafe { ... }' block or 'unsafe' function");
    }

    if (!sym->isFunction) {
        if (sym->type && sym->type->isFunction()) {
            auto fnTy = sym->type;
            bool tooFew = expr.args.size() < fnTy->paramTypes.size();
            bool tooMany = !fnTy->isVariadic && expr.args.size() > fnTy->paramTypes.size();
            if (tooFew || tooMany) {
                diag_.report(expr.loc, Severity::Error,
                             "function pointer '" + expr.callee + "' expects " +
                             std::string(fnTy->isVariadic ? "at least " : "") +
                             std::to_string(fnTy->paramTypes.size()) + " arguments, got " +
                             std::to_string(expr.args.size()));
                return fnTy->returnType ? fnTy->returnType : tc_.getVoid();
            }
            for (size_t i = 0; i < expr.args.size(); ++i) {
                auto argTy = checkExpr(*expr.args[i]);
                if (i >= fnTy->paramTypes.size()) {
                    if (argTy) checkCAbiType(argTy, expr.args[i]->loc);
                    continue;
                }
                auto paramTy = fnTy->paramTypes[i];
                bool isNullToPtr = (paramTy && paramTy->isPointer() && expr.args[i]->kind == ExprKind::IntLiteral &&
                                    static_cast<const IntLiteralExpr*>(expr.args[i].get())->value == 0);
                if (argTy && paramTy && !argTy->isImplicitlyConvertibleTo(*paramTy) && !isNullToPtr) {
                    diag_.report(expr.args[i]->loc, Severity::Error,
                                 "argument " + std::to_string(i + 1) + " type mismatch in call to '" +
                                 expr.callee + "': expected " + paramTy->toString() + ", got " + argTy->toString());
                }
            }
            if (parallelLoopScopeDepth_ > 0) {
                for (const auto& frame : activeBorrowsStack_) {
                    for (const auto& b : frame) {
                        if (b.borrower == expr.callee && b.isMutable) {
                            size_t targetDepth = syms_.lookupScopeDepth(b.rootTarget);
                            if (targetDepth > 0 && targetDepth < parallelLoopScopeDepth_) {
                                diag_.report(expr.loc, Severity::Error,
                                             "data-race safety violation: closure with mutable captures cannot be used inside parallel loop; outer variable '" +
                                             b.rootTarget + "' is captured as mutable");
                            }
                        }
                    }
                }
            }
            checkCallSiteBorrowSafety("<function pointer>", expr.args, fnTy->paramTypes, expr.loc);
            return fnTy->returnType ? fnTy->returnType : tc_.getVoid();
        }
        diag_.report(expr.loc, Severity::Error,
                     "'" + expr.callee + "' is not a function");
        return tc_.getI32();
    }

    auto fnTy = sym->type;
    if (expr.args.size() < fnTy->paramTypes.size() && fnTy->defaultArgs.size() == fnTy->paramTypes.size()) {
        for (size_t i = expr.args.size(); i < fnTy->paramTypes.size(); ++i) {
            if (!fnTy->defaultArgs[i]) break;
            expr.args.push_back(Monomorphizer::substituteExpr(fnTy->defaultArgs[i], {}));
        }
    }
    if (expr.args.size() < fnTy->paramTypes.size() ||
        (!fnTy->isVariadic && expr.args.size() > fnTy->paramTypes.size())) {
        diag_.report(expr.loc, Severity::Error,
                     "function '" + expr.callee + "' expects " +
                     std::string(fnTy->isVariadic ? "at least " : "") +
                     std::to_string(fnTy->paramTypes.size()) + " arguments, got " +
                     std::to_string(expr.args.size()));
        return fnTy->returnType;
    }

    for (size_t i = 0; i < expr.args.size(); ++i) {
        if (i >= fnTy->paramTypes.size()) {
            const Type* argTy = (hasPrecheckedArgs && i < precheckedArgTypes.size() && precheckedArgTypes[i])
                                    ? precheckedArgTypes[i]
                                    : checkExpr(*expr.args[i]);
            if (argTy) checkCAbiType(argTy, expr.args[i]->loc);
            continue;
        }
        auto paramTy = fnTy->paramTypes[i];
        const Type* argTy = (hasPrecheckedArgs && i < precheckedArgTypes.size() && precheckedArgTypes[i])
                                ? precheckedArgTypes[i]
                                : checkExpr(*expr.args[i]);
        adaptOptionOrResultExpr(expr.args[i].get(), argTy, paramTy);
        if (paramTy && paramTy->isRef() && !paramTy->isConstRef && argTy && !argTy->isReference()) {
            bool isLVal = (expr.args[i]->kind == ExprKind::Identifier ||
                           expr.args[i]->kind == ExprKind::Field ||
                           expr.args[i]->kind == ExprKind::Index ||
                           expr.args[i]->kind == ExprKind::TupleIndex ||
                           (expr.args[i]->kind == ExprKind::Unary && static_cast<const UnaryExpr&>(*expr.args[i]).op == UnaryOp::Deref));
            if (!isLVal) {
                diag_.report(expr.args[i]->loc, Severity::Error,
                             "cannot bind non-const reference parameter to an rvalue/temporary");
            } else if (isExprConstLValue(expr.args[i].get())) {
                diag_.report(expr.args[i]->loc, Severity::Error,
                             "cannot bind non-const reference parameter to const value");
            }
        }
        if (paramTy && paramTy->hasNonTrivialDestructor() && !paramTy->isReference() && !isRValue(expr.args[i].get())) {
            std::string typeName = paramTy->isEnum() ? paramTy->enumName : paramTy->structName;
            std::string srcName = (expr.args[i]->kind == ExprKind::Identifier) ? static_cast<IdentifierExpr&>(*expr.args[i]).name : "argument";
            diag_.report(expr.args[i]->loc, Severity::Error,
                         "cannot pass resource-owning " +
                         std::string(paramTy->isClass() ? "class '" : "type '") +
                         typeName + "' by value; use 'move(" + srcName + ")' or pass by reference");
        }
        if (paramTy && paramTy->isRecord() && !paramTy->structFields.empty() && expr.args[i]->kind == ExprKind::Identifier) {
            const auto& argName = static_cast<const IdentifierExpr&>(*expr.args[i]).name;
            for (auto it = uninitFieldsStack_.rbegin(); it != uninitFieldsStack_.rend(); ++it) {
                auto found = it->find(argName);
                if (found != it->end() && found->second.size() >= paramTy->structFields.size()) {
                    diag_.report(expr.args[i]->loc, Severity::Error,
                                 "cannot pass struct '" + argName + "' with uninitialized field '" +
                                 *found->second.begin() + "'");
                    break;
                }
            }
        }
        bool isNullToPtr = (paramTy && paramTy->isPointer() && expr.args[i]->kind == ExprKind::IntLiteral &&
                            static_cast<const IntLiteralExpr*>(expr.args[i].get())->value == 0);
        if (argTy && !argTy->isImplicitlyConvertibleTo(*paramTy) && !isNullToPtr) {
            diag_.report(expr.args[i]->loc, Severity::Error,
                         "argument " + std::to_string(i + 1) + " type mismatch: expected " +
                         paramTy->toString() + ", got " + argTy->toString());
        }
    }

    checkCallSiteBorrowSafety(expr.callee, expr.args, fnTy->paramTypes, expr.loc);

    const FunctionBorrowSummary* summary = getFunctionSummary(expr.callee);
    if (!summary && sym && !sym->mangledName.empty()) {
        summary = getFunctionSummary(sym->mangledName);
    }

    // Group B: Transitive parallel-for data-race effect enforcement (Bugs #10–#11).
    if (parallelLoopScopeDepth_ > 0 && summary && summary->effectsComputed) {
        auto isPureMathName = [](const std::string& n) {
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
        if (!isPureMathName(expr.callee)) {
            if (summary->writesGlobals) {
                diag_.report(expr.loc, Severity::Error,
                             "data-race safety violation: cannot call '" + expr.callee +
                             "' inside parallel loop because it may mutate global state");
            }
            if (summary->callsUnknownExternal) {
                diag_.report(expr.loc, Severity::Error,
                             "data-race safety violation: cannot call '" + expr.callee +
                             "' inside parallel loop because it invokes an external or unverified function");
            }
            auto isDisjointParallelArg = [&](const ast::Expr* arg, std::string& outRoot, bool& outIsWholeOuter) -> bool {
                outRoot.clear();
                outIsWholeOuter = false;
                if (!arg) return true;
                if (arg->kind == ExprKind::Identifier) {
                    const std::string& n = static_cast<const IdentifierExpr*>(arg)->name;
                    auto itD = parallelLoopDisjointSliceRoot_.find(n);
                    if (itD != parallelLoopDisjointSliceRoot_.end()) {
                        outRoot = itD->second;
                        return true;
                    }
                    size_t depth = syms_.lookupScopeDepth(n);
                    if (depth >= parallelLoopScopeDepth_) return true; // Loop-local variable
                    outRoot = n;
                    outIsWholeOuter = true;
                    return false;
                }
                if (arg->kind == ExprKind::Index) {
                    auto& ix = static_cast<const IndexExpr&>(*arg);
                    if (ix.array && ix.array->kind == ExprKind::Identifier) {
                        outRoot = static_cast<const IdentifierExpr*>(ix.array.get())->name;
                        size_t depth = syms_.lookupScopeDepth(outRoot);
                        if (depth >= parallelLoopScopeDepth_) return true;
                        if (ix.index && ix.index->kind == ExprKind::Range) {
                            if (isDisjointParallelSliceRange(ix.index.get())) return true;
                            outIsWholeOuter = true;
                            return false;
                        }
                        if (ix.index && ix.index->kind == ExprKind::Identifier &&
                            parallelLoopInductionVars_.count(static_cast<const IdentifierExpr*>(ix.index.get())->name)) {
                            return true;
                        }
                        if (ix.index && ix.index->kind == ExprKind::Binary) {
                            auto& b = static_cast<const BinaryExpr&>(*ix.index);
                            if ((b.op == BinaryOp::Add || b.op == BinaryOp::Sub) &&
                                b.lhs && b.lhs->kind == ExprKind::Identifier &&
                                parallelLoopInductionVars_.count(static_cast<const IdentifierExpr*>(b.lhs.get())->name) &&
                                b.rhs && b.rhs->kind == ExprKind::IntLiteral) {
                                return true;
                            }
                        }
                        outIsWholeOuter = true;
                        return false;
                    }
                }
                return true;
            };
            for (int pIdx : summary->mutatesParams) {
                if (pIdx < 0 || pIdx >= static_cast<int>(expr.args.size())) continue;
                std::string root;
                bool isWholeOuter = false;
                if (!isDisjointParallelArg(expr.args[pIdx].get(), root, isWholeOuter)) {
                    diag_.report(expr.args[pIdx]->loc, Severity::Error,
                                 "data-race safety violation: cannot pass shared slice or reference '" + root +
                                 "' to mutating helper '" + expr.callee + "' inside parallel loop");
                } else if (!root.empty()) {
                    auto pIt = parallelLoopDisjointSliceRoot_.find(expr.args[pIdx]->kind == ExprKind::Identifier
                        ? static_cast<const IdentifierExpr*>(expr.args[pIdx].get())->name : "");
                    bool isDisjSlice = (pIt != parallelLoopDisjointSliceRoot_.end()) ||
                                       (expr.args[pIdx]->kind == ExprKind::Index &&
                                        static_cast<const IndexExpr*>(expr.args[pIdx].get())->index &&
                                        static_cast<const IndexExpr*>(expr.args[pIdx].get())->index->kind == ExprKind::Range);
                    if (!isDisjSlice) {
                        parallelLoopWrittenArrays_.insert(root);
                    }
                }
            }
            for (int pIdx : summary->readsSliceParams) {
                if (pIdx < 0 || pIdx >= static_cast<int>(expr.args.size())) continue;
                std::string root;
                bool isWholeOuter = false;
                isDisjointParallelArg(expr.args[pIdx].get(), root, isWholeOuter);
                if (isWholeOuter && !root.empty()) {
                    if (parallelLoopWrittenArrays_.count(root)) {
                        diag_.report(expr.args[pIdx]->loc, Severity::Error,
                                     "data-race safety violation: helper '" + expr.callee +
                                     "' reads shared slice/array '" + root + "' that is written in parallel loop");
                    }
                    parallelLoopReadArrays_.insert(root);
                }
            }
        }
    }

    bool isExternal = (summary && summary->isExternal);
    if (!summary && sym) {
        isExternal = false;
    }
    const bool isVerifiedNoEscapeLibc = isExternal && isKnownNoEscapeLibcFn(expr.callee);
    if (strictFfi_ && isExternal && !isVerifiedNoEscapeLibc && unsafeScopeDepth_ == 0 && !(sym && sym->isUnsafe)) {
        diag_.report(expr.loc, Severity::Error,
                     "unsafe operation: call to external C function '" + expr.callee +
                     "' requires an 'unsafe { ... }' block or 'unsafe' function under --strict-ffi");
    }
    if (isVerifiedNoEscapeLibc) {
        isExternal = false;
    }

    for (size_t i = 0; i < expr.args.size(); ++i) {
        ProvenanceSet aProv = getExprProvenance(expr.args[i].get());
        if (aProv.empty()) {
            uint64_t aRid = getExprRegionProvenance(expr.args[i].get());
            if (aRid > 0) aProv = ProvenanceSet(ProvenanceKind::LocalRegion, aRid);
        }

        auto argTy = getExprType(expr.args[i].get());
        bool isStackArg = aProv.hasLocalStack();
        if (argTy && (argTy->isArray() || (argTy->isReference() && !argTy->isPointer()))) {
            if (expr.args[i]->kind == ExprKind::Identifier) {
                auto name = static_cast<IdentifierExpr&>(*expr.args[i]).name;
                auto s = syms_.lookup(name);
                if (s && s->regionId == 0 && !s->isParameter) {
                    isStackArg = true;
                }
                if (i < fnTy->paramTypes.size() && fnTy->paramTypes[i]) {
                    auto pTy = fnTy->paramTypes[i];
                    if (pTy->isArray() || pTy->isArrayView() || (pTy->isReference() && !pTy->isConstRef)) {
                        markAllArrayElementsAssigned(name);
                    }
                }
            }
        }
        bool isRawPointerParam = (i < fnTy->paramTypes.size() && fnTy->paramTypes[i] && fnTy->paramTypes[i]->isPointer());
        bool isStackArray = (argTy && argTy->isArray() && isStackArg);
        if (isExternal && (isStackArray || (isStackArg && (unsafeScopeDepth_ == 0 || !isRawPointerParam)))) {
            diag_.report(expr.args[i]->loc, Severity::Error,
                         "cannot pass safe stack pointer, reference, or array to unknown external function '" +
                         expr.callee + "' without verified no-escape contract");
            continue;
        }

        if (aProv.hasNonStaticBorrowOrRegion() && (unsafeScopeDepth_ == 0 || !isRawPointerParam)) {
            if (!isVerifiedNoEscapeLibc && (isExternal || (summary && summary->isParamUnknown(i)))) {
                diag_.report(expr.args[i]->loc, Severity::Error,
                             "cannot pass borrowed parameter, reference, or view to unknown external function '" +
                             expr.callee + "' without verified no-escape contract");
            } else if (summary && summary->paramEscapes(i)) {
                diag_.report(expr.args[i]->loc, Severity::Error,
                             "cannot pass region-backed reference or view to parameter " +
                             std::to_string(i + 1) + " of function '" + expr.callee +
                             "' which escapes to global storage");
            }
        }
    }

    ProvenanceSet retProv;
    if (sym->isAsync) {
        // Async calls suspend across points and retain all borrowed/pointer/view/closure args inside Task<T>.
        for (size_t i = 0; i < expr.args.size(); ++i) {
            retProv.merge(getExprProvenance(expr.args[i].get()));
            uint64_t aRid = getExprRegionProvenance(expr.args[i].get());
            if (aRid > 0) retProv.merge(ProvenanceSet(ProvenanceKind::LocalRegion, aRid));
        }
    } else if (summary && !summary->returnBorrowsFromParam.empty()) {
        for (int pIdx : summary->returnBorrowsFromParam) {
            if (pIdx >= 0 && pIdx < static_cast<int>(expr.args.size())) {
                retProv.merge(getExprProvenance(expr.args[pIdx].get()));
            }
        }
    } else if (!isExternal && !isVerifiedNoEscapeLibc && fnTy->returnType &&
               (fnTy->returnType->isReference() || fnTy->returnType->isArrayView() ||
                fnTy->returnType->isFunction() || fnTy->returnType->canContainBorrow())) {
        for (size_t i = 0; i < expr.args.size(); ++i) {
            retProv.merge(getExprProvenance(expr.args[i].get()));
        }
    }

    if (!retProv.empty()) {
        setExprProvenance(&expr, retProv);
        if (retProv.hasRegion()) {
            setExprRegionProvenance(&expr, retProv.primaryRegionId());
        }
    }

    if (sym->isAsync) {
        return tc_.getTask(fnTy->returnType ? fnTy->returnType : tc_.getVoid());
    }

    return fnTy->returnType;
}

const Type* TypeChecker::checkIndex(IndexExpr& expr) {
    auto arrTy = checkExpr(*expr.array);
    auto idxTy = checkExpr(*expr.index);

    if (!arrTy) return tc_.getI32();
    if (arrTy->isPointer()) {
        if (!idxTy || !idxTy->isInteger()) {
            diag_.report(expr.index->loc, Severity::Error,
                         "pointer subscript index must be an integer, got " + (idxTy ? idxTy->toString() : "unknown"));
        }
        const Type* elTy = arrTy->elementType ? arrTy->elementType : tc_.getI32();
        if (elTy->isReference() || elTy->isArrayView() || elTy->isFunction() || elTy->canContainBorrow()) {
            ProvenanceSet arrProv = getExprProvenance(expr.array.get());
            if (!arrProv.empty()) {
                setExprProvenance(&expr, arrProv);
                if (arrProv.hasRegion()) setExprRegionProvenance(&expr, arrProv.primaryRegionId());
            }
        }
        return elTy;
    }
    if (arrTy->isReference()) arrTy = arrTy->elementType;

    if (arrTy->isSlab()) {
        if (!idxTy || !idxTy->isHandle()) {
            diag_.report(expr.index->loc, Severity::Error,
                         "slab subscript index must be a Handle, got " + (idxTy ? idxTy->toString() : "unknown"));
            return arrTy->elementType ? arrTy->elementType : tc_.getI32();
        }
        if (arrTy->elementType && idxTy->elementType && *arrTy->elementType != *idxTy->elementType) {
            diag_.report(expr.index->loc, Severity::Error,
                         "handle type mismatch: cannot index " + arrTy->toString() + " with " + idxTy->toString());
        }
        return arrTy->elementType;
    }

    if (arrTy->isSIMDVector()) {
        if (!idxTy || !idxTy->isInteger()) {
            diag_.report(expr.index->loc, Severity::Error,
                         "SIMD vector subscript index must be an integer, got " + (idxTy ? idxTy->toString() : "unknown"));
        }
        return arrTy->elementType ? arrTy->elementType : tc_.getF32();
    }

    if (!arrTy->isArray() && !arrTy->isArrayView()) {
        if (arrTy->isRecord()) {
            auto m = arrTy->findMethod("operator[]");
            if (!m) m = arrTy->findMethod("get");
            if (m && m->paramTypes.size() == 1) {
                const Type* expectedIdx = m->paramTypes[0];
                if (expectedIdx->isReference()) expectedIdx = expectedIdx->elementType;
                const Type* actualIdx = idxTy;
                if (actualIdx && actualIdx->isReference()) actualIdx = actualIdx->elementType;
                if (actualIdx && (*expectedIdx == *actualIdx || actualIdx->isImplicitlyConvertibleTo(*expectedIdx))) {
                    expr.overloadedMethod = m->name;
                    setExprType(&expr, m->returnType);
                    return m->returnType ? m->returnType : tc_.getI32();
                }
            }
        }
        diag_.report(expr.loc, Severity::Error,
                     "subscripted value is not an array, got " + arrTy->toString());
        return tc_.getI32();
    }

    if (expr.index->kind == ExprKind::Range) {
        auto& range = static_cast<RangeExpr&>(*expr.index);
        int64_t startVal = 0;
        bool startIsConst = false;
        if (range.start) {
            auto sTy = checkExpr(*range.start);
            if (sTy && !sTy->isInteger()) {
                diag_.report(range.start->loc, Severity::Error,
                             "range start must be an integer, got " + sTy->toString());
            }
            auto eval = evalIntConstExpr(*range.start);
            if (eval.isConst && !eval.overflow) {
                startVal = eval.value;
                startIsConst = true;
            }
        } else {
            startIsConst = true;
        }

        int64_t endVal = arrTy->arraySize >= 0 ? arrTy->arraySize : 0;
        bool endIsConst = false;
        if (range.end) {
            auto eTy = checkExpr(*range.end);
            if (eTy && !eTy->isInteger()) {
                diag_.report(range.end->loc, Severity::Error,
                             "range end must be an integer, got " + eTy->toString());
            }
            auto eval = evalIntConstExpr(*range.end);
            if (eval.isConst && !eval.overflow) {
                endVal = eval.value;
                endIsConst = true;
            }
        } else if (arrTy->arraySize >= 0) {
            endIsConst = true;
        }

        if (startIsConst && startVal < 0) {
            diag_.report(expr.index->loc, Severity::Error,
                         "range start cannot be negative: " + std::to_string(startVal));
        }
        if (startIsConst && endIsConst && startVal > endVal) {
            diag_.report(expr.index->loc, Severity::Error,
                         "range start (" + std::to_string(startVal) + ") cannot exceed range end (" +
                         std::to_string(endVal) + ")");
        }
        if (arrTy->isArray() && arrTy->arraySize >= 0 && endIsConst && endVal > arrTy->arraySize) {
            diag_.report(expr.index->loc, Severity::Error,
                         "range end (" + std::to_string(endVal) + ") exceeds fixed array length " +
                         std::to_string(arrTy->arraySize));
        }

        ProvenanceSet arrProv = getExprProvenance(expr.array.get());
        if (arrProv.empty()) {
            uint64_t arrRid = getExprRegionProvenance(expr.array.get());
            if (arrRid > 0) arrProv = ProvenanceSet(ProvenanceKind::LocalRegion, arrRid);
        }
        if (!arrProv.empty()) {
            setExprProvenance(&expr, arrProv);
            if (arrProv.hasRegion()) {
                setExprRegionProvenance(&expr, arrProv.primaryRegionId());
            }
        }

        return tc_.getArrayView(arrTy->elementType, arrTy->isConst);
    }

    if (idxTy && idxTy->isReference()) {
        idxTy = idxTy->elementType;
    }
    if (idxTy && !idxTy->isInteger()) {
        diag_.report(expr.index->loc, Severity::Error,
                     "array index must be an integer, got " + idxTy->toString());
    }

    recordParallelRead(&expr);

    // Compile-time bounds checking for fixed arrays with constant indices (including negative literals).
    if (arrTy->isArray() && arrTy->arraySize >= 0) {
        bool hasConstIdx = false;
        int64_t idxVal = 0;
        if (expr.index->kind == ExprKind::IntLiteral) {
            hasConstIdx = true;
            idxVal = static_cast<int64_t>(static_cast<IntLiteralExpr*>(expr.index.get())->value);
        } else if (expr.index->kind == ExprKind::Unary &&
                   static_cast<UnaryExpr*>(expr.index.get())->op == UnaryOp::Neg &&
                   static_cast<UnaryExpr*>(expr.index.get())->operand &&
                   static_cast<UnaryExpr*>(expr.index.get())->operand->kind == ExprKind::IntLiteral) {
            hasConstIdx = true;
            idxVal = -static_cast<int64_t>(static_cast<IntLiteralExpr*>(static_cast<UnaryExpr*>(expr.index.get())->operand.get())->value);
        }
        if (hasConstIdx && (idxVal < 0 || idxVal >= arrTy->arraySize)) {
            diag_.report(expr.index->loc, Severity::Error,
                         "array index out of bounds: index " + std::to_string(idxVal) +
                         (idxVal < 0 ? " is negative" : " exceeds fixed array length " + std::to_string(arrTy->arraySize)));
        }
    }

    if (expr.array->kind == ExprKind::Identifier && expr.index->kind == ExprKind::IntLiteral) {
        auto& id = static_cast<IdentifierExpr&>(*expr.array);
        auto idxVal = static_cast<IntLiteralExpr&>(*expr.index).value;
        if (isArrayElementUninitialized(id.name, idxVal) &&
            isArrayPartiallyInitialized(id.name, arrTy->arraySize)) {
            diag_.report(expr.loc, Severity::Error,
                         "array element '" + id.name + "[" + std::to_string(idxVal) + "]' is used before being initialized");
        }
    }

    ProvenanceSet arrProv = getExprProvenance(expr.array.get());
    if (arrProv.empty()) {
        uint64_t arrRid = getExprRegionProvenance(expr.array.get());
        if (arrRid > 0) arrProv = ProvenanceSet(ProvenanceKind::LocalRegion, arrRid);
    }
    if (arrTy->elementType && (arrTy->elementType->isReference() || arrTy->elementType->isArrayView() || arrTy->elementType->canContainBorrow())) {
        if (!arrProv.empty()) {
            setExprProvenance(&expr, arrProv);
            if (arrProv.hasRegion()) {
                setExprRegionProvenance(&expr, arrProv.primaryRegionId());
            }
        }
    }

    return arrTy->elementType;
}

const Type* TypeChecker::checkField(FieldExpr& expr) {
    auto baseTy = checkExpr(*expr.object);
    if (!baseTy) return tc_.getI32();

    if (baseTy->isReference()) {
        baseTy = baseTy->elementType;
    }

    if (baseTy->isHandle()) {
        if (expr.fieldName == "slot" || expr.fieldName == "slot_index") {
            return tc_.getU32();
        }
        if (expr.fieldName == "generation" || expr.fieldName == "gen") {
            return tc_.getU32();
        }
        diag_.report(expr.loc, Severity::Error,
                     "unknown field '" + expr.fieldName + "' on " + baseTy->toString());
        return tc_.getI32();
    }

    if (baseTy->isSIMDVector()) {
        uint32_t lane = 0xFFFFFFFF;
        if (expr.fieldName == "x" || expr.fieldName == "r") lane = 0;
        else if (expr.fieldName == "y" || expr.fieldName == "g") lane = 1;
        else if (expr.fieldName == "z" || expr.fieldName == "b") lane = 2;
        else if (expr.fieldName == "w" || expr.fieldName == "a") lane = 3;

        if (lane != 0xFFFFFFFF && lane < baseTy->vectorWidth) {
            return baseTy->elementType ? baseTy->elementType : tc_.getF32();
        }
        diag_.report(expr.loc, Severity::Error,
                     "invalid swizzle/component '" + expr.fieldName + "' on " + baseTy->toString());
        return baseTy->elementType ? baseTy->elementType : tc_.getF32();
    }

    if (baseTy->isArrayView() || baseTy->isArray()) {
        if (expr.fieldName == "len" || expr.fieldName == "length") {
            return tc_.getU64();
        }
        if (expr.fieldName == "ptr") {
            const Type* elemTy = baseTy->elementType ? baseTy->elementType : tc_.getU8();
            const Type* ptrTy = tc_.getReference(elemTy, /*isConst=*/baseTy->isConst, /*isPointer=*/true);
            ProvenanceSet baseProv = getExprProvenance(expr.object.get());
            if (!baseProv.empty()) {
                setExprProvenance(&expr, baseProv);
                if (baseProv.hasRegion()) {
                    setExprRegionProvenance(&expr, baseProv.primaryRegionId());
                }
            }
            return ptrTy;
        }
        diag_.report(expr.loc, Severity::Error,
                     "unknown field '" + expr.fieldName + "' on " + baseTy->toString());
        return tc_.getI32();
    }

    if (!baseTy->isRecord()) {
        diag_.report(expr.loc, Severity::Error,
                     "cannot access member '" + expr.fieldName + "' on non-record type " +
                     baseTy->toString());
        return tc_.getI32();
    }

    auto f = baseTy->findField(expr.fieldName);
    if (!f) {
        diag_.report(expr.loc, Severity::Error,
                     "type '" + baseTy->structName + "' has no member named '" +
                     expr.fieldName + "'");
        return tc_.getI32();
    }

    // Access control check
    if (!canAccessMember(f->definingClass, f->access)) {
        diag_.report(expr.loc, Severity::Error,
                     "cannot access " + std::string(f->access == 1 ? "private" : "protected") +
                     " member '" + expr.fieldName + "' of class '" + baseTy->structName + "'");
        return tc_.getI32();
    }

    if (expr.object->kind == ExprKind::Identifier) {
        auto& id = static_cast<IdentifierExpr&>(*expr.object);
        if (isFieldUninitialized(id.name, expr.fieldName)) {
            diag_.report(expr.loc, Severity::Error,
                         "field '" + expr.fieldName + "' of variable '" + id.name + "' is used before being initialized");
        }
    }

    ProvenanceSet fieldProv;
    auto lval = resolveLValuePath(&expr);
    if (lval.isValid && lval.bindingId > 0) {
        fieldProv = getFieldProvenance(lval.bindingId, lval.path);
    }
    if (fieldProv.empty() && expr.object->kind == ExprKind::Identifier) {
        auto& id = static_cast<IdentifierExpr&>(*expr.object);
        fieldProv = getFieldProvenance(id.name, expr.fieldName);
    }
    if (fieldProv.empty()) {
        fieldProv = getExprProvenance(expr.object.get());
    }
    if (expr.object->kind == ExprKind::This && fieldProv.empty()) {
        fieldProv = ProvenanceSet(ProvenanceKind::ThisBorrow, 0, "this");
    }
    if (f->type && (f->type->isArray() || f->type->isReference() || f->type->isArrayView() || f->type->isFunction() || f->type->canContainBorrow())) {
        if (!fieldProv.empty()) {
            setExprProvenance(&expr, fieldProv);
            if (fieldProv.hasRegion()) {
                setExprRegionProvenance(&expr, fieldProv.primaryRegionId());
            }
        }
    }

    return f->type ? f->type : tc_.getI32();
}

const Type* TypeChecker::checkCast(CastExpr& expr) {
    auto targetTy = resolveType(*expr.targetType);
    auto opTy = checkExpr(*expr.operand);
    if (!targetTy || !opTy) return targetTy ? targetTy : tc_.getI32();

    if (opTy->isFunction()) {
        diag_.report(expr.loc, Severity::Error,
                     "closure type '" + opTy->toString() +
                     "' has a 16-byte fat-pointer layout and cannot cross C ABI boundaries directly");
        return targetTy;
    }
    if (targetTy->isFunction()) {
        diag_.report(expr.loc, Severity::Error,
                     "closure type '" + targetTy->toString() +
                     "' has a 16-byte fat-pointer layout and cannot cross C ABI boundaries directly");
        return targetTy;
    }

    if (opTy->isVoid() || targetTy->isVoid()) {
        diag_.report(expr.loc, Severity::Error,
                     "cannot cast between '" + opTy->toString() + "' and '" + targetTy->toString() + "'");
        return targetTy;
    }

    auto enumHasPayloads = [](const Type* et) {
        if (!et || !et->isEnum()) return false;
        for (const auto& v : et->enumVariants) {
            if (!v.payloadTypes.empty()) return true;
        }
        return false;
    };

    if (!targetTy->isReference()) {
        if (*opTy == *targetTy) {
            // Identity cast ok
        } else if ((opTy->isNumeric() || opTy->isBool()) && (targetTy->isNumeric() || targetTy->isBool())) {
            // Valid scalar numeric/bool conversion
        } else if (opTy->isEnum() && !enumHasPayloads(opTy) && (targetTy->isInteger() || targetTy->isBool())) {
            // Unit enum to integer/bool
        } else if ((opTy->isInteger() || opTy->isBool()) && targetTy->isEnum() && !enumHasPayloads(targetTy)) {
            // Integer/bool to unit enum
        } else if (opTy->isPointer() && (targetTy->isInteger() || targetTy->isBool())) {
            // Pointer-to-int (ptrtoint) or null check
        } else if (targetTy->isSIMDVector() && (opTy->isNumeric() || opTy->isBool())) {
            // Valid scalar-to-SIMD splat cast (e.g. (float4)1.5f, (int8)7)
        } else {
            diag_.report(expr.loc, Severity::Error,
                         "cannot cast value of type '" + opTy->toString() +
                         "' to incompatible type '" + targetTy->toString() + "'");
            return targetTy;
        }
    } else if (!targetTy->isPointer()) {
        diag_.report(expr.loc, Severity::Error,
                     "cannot cast expression to reference type '" + targetTy->toString() + "'");
        return targetTy;
    } else if (!opTy->isReference()) {
        // Reject non-pointer-to-pointer cast laundering (prevents bypassing borrow checker & lifetime escape)
        diag_.report(expr.loc, Severity::Error,
                     "cannot cast integer of type '" + opTy->toString() +
                     "' to pointer or reference type '" + targetTy->toString() +
                     "'; integer-to-pointer provenance laundering is disallowed");
        return targetTy;
    } else {
        // Pointer-to-pointer cast checks: const correctness + type safety
        if (opTy->isConstRef && !targetTy->isConstRef) {
            diag_.report(expr.loc, Severity::Error,
                         "cannot cast away constness from '" + opTy->toString() +
                         "' to '" + targetTy->toString() + "'");
            return targetTy;
        }
        const Type* opElem = opTy->elementType;
        const Type* targetElem = targetTy->elementType;
        bool isCompatible = false;
        if (opElem && targetElem) {
            if (*opElem == *targetElem) {
                isCompatible = true;
            } else if (opElem->isVoid()) {
                // Disallow *void -> *T pointer forging ((T*)((void*)expr))
                isCompatible = false;
            } else if (targetElem->isVoid()) {
                // Single-step *T -> *void is allowed (const already checked above)
                isCompatible = true;
            } else if (opElem->isRecord() && targetElem->isRecord() &&
                       (opElem->inheritsFrom(targetElem) || targetElem->inheritsFrom(opElem))) {
                isCompatible = true;
            }
        }
        if (!isCompatible) {
            diag_.report(expr.loc, Severity::Error,
                         "cannot cast pointer/reference from '" + opTy->toString() +
                         "' to incompatible type '" + targetTy->toString() +
                         "'; pointer type punning is disallowed");
            return targetTy;
        }
    }

    ProvenanceSet opProv = getExprProvenance(expr.operand.get());
    if (opProv.empty()) {
        uint64_t opRid = getExprRegionProvenance(expr.operand.get());
        if (opRid > 0) opProv = ProvenanceSet(ProvenanceKind::LocalRegion, opRid);
    }
    if (!opProv.empty()) {
        setExprProvenance(&expr, opProv);
        if (opProv.hasRegion()) {
            setExprRegionProvenance(&expr, opProv.primaryRegionId());
        }
    }
    return targetTy;
}

const Type* TypeChecker::checkArrayInit(ArrayInitExpr& expr) {
    if (expr.elements.empty()) {
        return tc_.getArray(tc_.getI32(), 0);
    }
    const Type* elemTy = nullptr;
    for (auto& el : expr.elements) {
        auto ty = checkExpr(*el);
        if (ty && ty->hasNonTrivialDestructor() && !isRValue(el.get())) {
            std::string typeName = ty->isEnum() ? ty->enumName : ty->structName;
            std::string srcName = (el->kind == ExprKind::Identifier) ? static_cast<IdentifierExpr&>(*el).name : "element";
            diag_.report(el->loc, Severity::Error,
                         "cannot copy resource-owning " +
                         std::string(ty->isClass() ? "class '" : "type '") +
                         typeName + "' into array element; use 'move(" + srcName + ")'");
        }
        if (!elemTy) elemTy = ty;
        else if (ty && *ty != *elemTy && !ty->isImplicitlyConvertibleTo(*elemTy)) {
            diag_.report(el->loc, Severity::Error,
                         "array initializer element type mismatch: expected " +
                         elemTy->toString() + ", got " + ty->toString());
        }
    }
    return tc_.getArray(elemTy ? elemTy : tc_.getI32(),
                        static_cast<int64_t>(expr.elements.size()));
}

const Type* TypeChecker::checkCompoundInit(CompoundInitExpr& expr) {
    const Type* structTy = nullptr;
    if (expr.type) {
        structTy = resolveType(*expr.type);
    } else {
        structTy = getExprType(&expr);
    }

    if (!structTy || !structTy->isStruct()) {
        diag_.report(expr.loc, Severity::Error,
                     "compound literal type must be a struct, got " +
                     (structTy ? structTy->toString() : "unknown"));
        return tc_.getI32();
    }

    if (structTy->isPolymorphic) {
        diag_.report(expr.loc, Severity::Error,
                     "cannot initialize polymorphic type '" + structTy->structName + "' with aggregate compound literal");
        return structTy;
    }

    ProvenanceSet aggregateProv;
    for (size_t i = 0; i < expr.fields.size(); ++i) {
        auto& f = expr.fields[i];
        const StructFieldType* sft = nullptr;
        if (!f.fieldName.empty()) {
            if (f.fieldName == "_vptr") {
                diag_.report(f.loc, Severity::Error, "cannot initialize internal '_vptr' field");
                continue;
            }
            sft = structTy->findField(f.fieldName);
            if (!sft) {
                diag_.report(f.loc, Severity::Error,
                             "struct '" + structTy->structName + "' has no field named '" +
                             f.fieldName + "'");
                continue;
            }
        } else {
            if (i < structTy->structFields.size()) {
                sft = &structTy->structFields[i];
                if (sft->name == "_vptr") {
                    diag_.report(f.loc, Severity::Error, "cannot initialize internal '_vptr' field");
                    continue;
                }
            } else {
                diag_.report(f.loc, Severity::Error,
                             "too many initializers for struct '" + structTy->structName + "'");
                continue;
            }
        }

        if (sft && !canAccessMember(sft->definingClass, sft->access)) {
            diag_.report(f.loc, Severity::Error,
                         "cannot initialize " + std::string(sft->access == 1 ? "private" : "protected") +
                         " field '" + sft->name + "' of '" + structTy->structName + "' in compound literal");
            continue;
        }

        if (sft && sft->type) {
            if (sft->type->hasNonTrivialDestructor() && !isRValue(f.value.get())) {
                std::string typeName = sft->type->isEnum() ? sft->type->enumName : sft->type->structName;
                std::string srcName = (f.value->kind == ExprKind::Identifier) ? static_cast<IdentifierExpr&>(*f.value).name : "value";
                diag_.report(f.loc, Severity::Error,
                             "cannot copy resource-owning " +
                             std::string(sft->type->isClass() ? "class '" : "type '") +
                             typeName + "' into field '" + sft->name + "'; use 'move(" + srcName + ")'");
            }
            if (sft->type->isStruct() && f.value->kind == ExprKind::ArrayInit) {
                auto* aInit = static_cast<ArrayInitExpr*>(f.value.get());
                std::vector<StructInitField> sFields;
                for (auto& elem : aInit->elements) {
                    auto eLoc = elem->loc;
                    sFields.push_back(StructInitField{"", std::move(elem), eLoc});
                }
                auto cInit = std::make_unique<CompoundInitExpr>(nullptr, std::move(sFields), f.value->loc);
                setExprType(cInit.get(), sft->type);
                f.value = std::move(cInit);
            } else if (sft->type->isStruct() && f.value->kind == ExprKind::CompoundInit) {
                auto* cInit = static_cast<CompoundInitExpr*>(f.value.get());
                if (!cInit->type) {
                    setExprType(cInit, sft->type);
                }
            }
            auto valTy = checkExpr(*f.value);
            if (sft->type->isEnum() && valTy) {
                adaptOptionOrResultExpr(f.value.get(), valTy, sft->type);
            }
            ProvenanceSet fProv = getExprProvenance(f.value.get());
            // Tag reference/view struct fields initialized directly from locals or by-value params (Bug #5).
            if (fProv.empty() && sft->type && (sft->type->isReference() || (sft->type->isArrayView() && valTy && valTy->isArray()))) {
                const ast::Expr* rootE = f.value.get();
                while (rootE) {
                    if (rootE->kind == ExprKind::Unary && static_cast<const UnaryExpr*>(rootE)->op == UnaryOp::AddrOf)
                        rootE = static_cast<const UnaryExpr*>(rootE)->operand.get();
                    else if (rootE->kind == ExprKind::Field) rootE = static_cast<const FieldExpr*>(rootE)->object.get();
                    else if (rootE->kind == ExprKind::Index) rootE = static_cast<const IndexExpr*>(rootE)->array.get();
                    else if (rootE->kind == ExprKind::TupleIndex) rootE = static_cast<const TupleIndexExpr*>(rootE)->tuple.get();
                    else break;
                }
                if (rootE && rootE->kind == ExprKind::Identifier) {
                    const std::string& rName = static_cast<const IdentifierExpr*>(rootE)->name;
                    auto rSym = syms_.lookup(rName);
                    if (rSym && !rSym->isGlobal && (!rSym->isParameter || (rSym->type && !rSym->type->isReference() && !rSym->type->isArrayView()))) {
                        size_t rDepth = syms_.lookupScopeDepth(rName);
                        fProv.add(ProvenanceOrigin{ProvenanceKind::LocalStack, rDepth > 0 ? rDepth : syms_.depth(), rName});
                        setExprProvenance(f.value.get(), fProv);
                    }
                }
            }
            if (!fProv.empty()) {
                aggregateProv.merge(fProv);
            }
            bool isNullToPtr = sft->type->isPointer() && f.value->kind == ExprKind::IntLiteral &&
                               static_cast<const IntLiteralExpr*>(f.value.get())->value == 0;
            if (valTy && *valTy != *sft->type && !isNullToPtr && !valTy->isImplicitlyConvertibleTo(*sft->type)) {
                diag_.report(f.loc, Severity::Error,
                             "type mismatch initializing field '" + sft->name + "': expected " +
                             sft->type->toString() + ", got " + valTy->toString());
            }
        }
    }

    if (!aggregateProv.empty()) {
        setExprProvenance(&expr, aggregateProv);
        if (aggregateProv.hasRegion()) {
            setExprRegionProvenance(&expr, aggregateProv.primaryRegionId());
        }
    }

    return structTy;
}

const Type* TypeChecker::checkThis(ThisExpr& expr) {
    if (!currentRecord_) {
        diag_.report(expr.loc, Severity::Error,
                     "'this' is only available inside member methods or constructors");
        return tc_.getI32();
    }
    if (!activeLambdaStack_.empty()) {
        diag_.report(expr.loc, Severity::Error,
                     "cannot capture 'this' inside lambda expression");
        return tc_.getReference(currentRecord_, isCurrentMethodConst_);
    }
    setExprProvenance(&expr, ProvenanceSet(ProvenanceKind::ThisBorrow, 0, "this"));
    return tc_.getReference(currentRecord_, isCurrentMethodConst_);
}

const Type* TypeChecker::checkMethodCall(MethodCallExpr& expr) {
    bool isFieldInitCall = false;
    std::string fieldInitOwner;
    std::string fieldInitName;
    bool wasFieldUninit = false;
    if (expr.methodName == "init" && expr.object->kind == ExprKind::Field) {
        auto& fe = static_cast<FieldExpr&>(*expr.object);
        if (fe.object && fe.object->kind == ExprKind::Identifier) {
            fieldInitOwner = static_cast<IdentifierExpr&>(*fe.object).name;
            fieldInitName = fe.fieldName;
            if (isFieldUninitialized(fieldInitOwner, fieldInitName)) {
                isFieldInitCall = true;
                wasFieldUninit = true;
                // Temporarily clear so receiver type lookup succeeds without masking arg reads.
                markFieldAssigned(fieldInitOwner, fieldInitName);
            }
        }
    }
    if (expr.object->kind == ExprKind::Identifier) {
        auto& id = static_cast<IdentifierExpr&>(*expr.object);
        markAllFieldsAssigned(id.name);
    }
    auto baseTy = checkExpr(*expr.object);
    if (isFieldInitCall && wasFieldUninit) {
        // Restore until after argument checking so `h.v.init(h.v.size())` is rejected.
        for (auto it = uninitFieldsStack_.rbegin(); it != uninitFieldsStack_.rend(); ++it) {
            auto found = it->find(fieldInitOwner);
            if (found != it->end()) {
                found->second.insert(fieldInitName);
                break;
            }
        }
    }
    if (!baseTy) return tc_.getI32();

    if (baseTy->isReference()) {
        baseTy = baseTy->elementType;
    }

    if (baseTy->isSlab()) {
        const std::string& method = expr.methodName;
        ProvenanceSet slabProv = getExprProvenance(expr.object.get());
        if (slabProv.empty()) {
            uint64_t sRid = getExprRegionProvenance(expr.object.get());
            if (sRid > 0) {
                slabProv = ProvenanceSet(ProvenanceKind::LocalRegion, sRid);
            } else if (expr.object->kind == ExprKind::Identifier) {
                const std::string& sName = static_cast<const IdentifierExpr&>(*expr.object).name;
                size_t sDepth = syms_.lookupScopeDepth(sName);
                auto sym = syms_.lookup(sName);
                if (sym && !sym->isGlobal && sDepth > 1) {
                    slabProv = ProvenanceSet(ProvenanceKind::LocalStack, sDepth, sName);
                } else {
                    slabProv = ProvenanceSet(ProvenanceKind::StaticStorage, 0, sName);
                }
            } else {
                slabProv = ProvenanceSet(ProvenanceKind::LocalStack, syms_.depth(), "slab");
            }
        }
        bool isSlabConst = isExprConstLValue(expr.object.get());
        if (method == "insert") {
            if (isSlabConst) {
                diag_.report(expr.loc, Severity::Error, "cannot insert into const Slab");
            }
            validateMutationAccess(expr.object.get(), "mutate slab", expr.loc);
            if (expr.args.size() != 1) {
                diag_.report(expr.loc, Severity::Error,
                             "slab.insert expects exactly 1 argument, got " + std::to_string(expr.args.size()));
            } else {
                auto argTy = checkExpr(*expr.args[0]);
                if (argTy && baseTy->elementType && *argTy != *baseTy->elementType &&
                    !argTy->isImplicitlyConvertibleTo(*baseTy->elementType)) {
                    diag_.report(expr.args[0]->loc, Severity::Error,
                                 "cannot insert element of type " + argTy->toString() +
                                 " into " + baseTy->toString());
                }
            }
            return tc_.getHandle(baseTy->elementType);
        }
        if (method == "get") {
            if (expr.args.size() != 1) {
                diag_.report(expr.loc, Severity::Error,
                             "slab.get expects exactly 1 argument (Handle<T>), got " + std::to_string(expr.args.size()));
            } else {
                auto argTy = checkExpr(*expr.args[0]);
                if (!argTy || !argTy->isHandle()) {
                    diag_.report(expr.args[0]->loc, Severity::Error,
                                 "slab.get argument must be a Handle, got " + (argTy ? argTy->toString() : "unknown"));
                } else if (baseTy->elementType && argTy->elementType && *baseTy->elementType != *argTy->elementType) {
                    diag_.report(expr.args[0]->loc, Severity::Error,
                                 "handle type mismatch: cannot retrieve from " + baseTy->toString() + " using " + argTy->toString());
                }
            }
            setExprProvenance(&expr, slabProv);
            if (slabProv.hasRegion()) {
                setExprRegionProvenance(&expr, slabProv.primaryRegionId());
            }
            return tc_.getReference(baseTy->elementType, isSlabConst);
        }
        if (method == "is_valid") {
            if (expr.args.size() != 1) {
                diag_.report(expr.loc, Severity::Error,
                             "slab.is_valid expects exactly 1 argument (Handle<T>), got " + std::to_string(expr.args.size()));
            } else {
                auto argTy = checkExpr(*expr.args[0]);
                if (!argTy || !argTy->isHandle()) {
                    diag_.report(expr.args[0]->loc, Severity::Error,
                                 "slab.is_valid argument must be a Handle, got " + (argTy ? argTy->toString() : "unknown"));
                } else if (baseTy->elementType && argTy->elementType && *baseTy->elementType != *argTy->elementType) {
                    diag_.report(expr.args[0]->loc, Severity::Error,
                                 "handle type mismatch: cannot check validity in " + baseTy->toString() + " using " + argTy->toString());
                }
            }
            return tc_.getBool();
        }
        if (method == "try_get") {
            if (expr.args.size() != 2) {
                diag_.report(expr.loc, Severity::Error,
                             "slab.try_get expects 2 arguments: (Handle<T>, out_ref), got " + std::to_string(expr.args.size()));
            } else {
                auto arg0Ty = checkExpr(*expr.args[0]);
                auto arg1Ty = checkExpr(*expr.args[1]);
                if (!arg0Ty || !arg0Ty->isHandle()) {
                    diag_.report(expr.args[0]->loc, Severity::Error,
                                 "slab.try_get first argument must be a Handle, got " + (arg0Ty ? arg0Ty->toString() : "unknown"));
                } else if (baseTy->elementType && arg0Ty->elementType && *baseTy->elementType != *arg0Ty->elementType) {
                    diag_.report(expr.args[0]->loc, Severity::Error,
                                 "handle type mismatch: cannot try_get from " + baseTy->toString() + " using " + arg0Ty->toString());
                }
                bool isOutLValue = (expr.args[1]->kind == ExprKind::Identifier ||
                                    expr.args[1]->kind == ExprKind::Field ||
                                    expr.args[1]->kind == ExprKind::Index ||
                                    expr.args[1]->kind == ExprKind::TupleIndex ||
                                    (expr.args[1]->kind == ExprKind::Unary && static_cast<const UnaryExpr&>(*expr.args[1]).op == UnaryOp::Deref));
                if (!isOutLValue) {
                    diag_.report(expr.args[1]->loc, Severity::Error,
                                 "slab.try_get out-parameter must be a mutable lvalue");
                } else if (isExprConstLValue(expr.args[1].get())) {
                    diag_.report(expr.args[1]->loc, Severity::Error,
                                 "slab.try_get out-parameter cannot be const");
                } else if (expr.args[1]->kind == ExprKind::Identifier) {
                    markAssigned(static_cast<const IdentifierExpr&>(*expr.args[1]).name);
                }
                const Type* targetElem = arg1Ty;
                if (targetElem && targetElem->isReference()) targetElem = targetElem->elementType;
                if (baseTy->elementType && targetElem && *baseTy->elementType != *targetElem) {
                    diag_.report(expr.args[1]->loc, Severity::Error,
                                 "slab.try_get output target type mismatch: " + targetElem->toString() + " vs " + baseTy->elementType->toString());
                }
            }
            return tc_.getBool();
        }
        if (method == "remove") {
            if (isSlabConst) {
                diag_.report(expr.loc, Severity::Error, "cannot remove from const Slab");
            }
            validateMutationAccess(expr.object.get(), "mutate slab", expr.loc);
            if (expr.args.size() != 1) {
                diag_.report(expr.loc, Severity::Error,
                             "slab.remove expects exactly 1 argument (Handle<T>), got " + std::to_string(expr.args.size()));
            } else {
                auto argTy = checkExpr(*expr.args[0]);
                if (!argTy || !argTy->isHandle()) {
                    diag_.report(expr.args[0]->loc, Severity::Error,
                                 "slab.remove argument must be a Handle, got " + (argTy ? argTy->toString() : "unknown"));
                } else if (baseTy->elementType && argTy->elementType && *baseTy->elementType != *argTy->elementType) {
                    diag_.report(expr.args[0]->loc, Severity::Error,
                                 "handle type mismatch: cannot remove from " + baseTy->toString() + " using " + argTy->toString());
                }
            }
            return tc_.getBool();
        }
        if (method == "count") {
            if (!expr.args.empty()) {
                diag_.report(expr.loc, Severity::Error, "slab.count takes no arguments");
            }
            return tc_.getI64();
        }
        if (method == "capacity") {
            if (!expr.args.empty()) {
                diag_.report(expr.loc, Severity::Error, "slab.capacity takes no arguments");
            }
            return tc_.getI64();
        }
        if (method == "clear") {
            if (isSlabConst) {
                diag_.report(expr.loc, Severity::Error, "cannot clear const Slab");
            }
            validateMutationAccess(expr.object.get(), "mutate slab", expr.loc);
            if (!expr.args.empty()) {
                diag_.report(expr.loc, Severity::Error, "slab.clear takes no arguments");
            }
            return tc_.getVoid();
        }
        diag_.report(expr.loc, Severity::Error,
                     "unknown method '" + method + "' on " + baseTy->toString());
        return tc_.getI32();
    }

    if (baseTy->isHandle()) {
        const std::string& method = expr.methodName;
        if (method == "is_valid") {
            if (!expr.args.empty()) {
                diag_.report(expr.loc, Severity::Error, "handle.is_valid takes no arguments");
            }
            return tc_.getBool();
        }
        if (method == "slot" || method == "slot_index") {
            if (!expr.args.empty()) {
                diag_.report(expr.loc, Severity::Error, "handle." + method + " takes no arguments");
            }
            return tc_.getU32();
        }
        if (method == "generation" || method == "gen") {
            if (!expr.args.empty()) {
                diag_.report(expr.loc, Severity::Error, "handle." + method + " takes no arguments");
            }
            return tc_.getU32();
        }
        diag_.report(expr.loc, Severity::Error,
                     "unknown method '" + method + "' on " + baseTy->toString());
        return tc_.getI32();
    }

    if (!baseTy->isRecord()) {
        diag_.report(expr.loc, Severity::Error,
                     "cannot call method '" + expr.methodName + "' on non-record type " +
                     baseTy->toString());
        return tc_.getI32();
    }

    auto m = baseTy->findMethod(expr.methodName);
    if (!m) {
        diag_.report(expr.loc, Severity::Error,
                     "type '" + baseTy->structName + "' has no method named '" +
                     expr.methodName + "'");
        return tc_.getI32();
    }
    if (!m->deferredError.empty()) {
        diag_.report(expr.loc, Severity::Error,
                     "cannot call '" + baseTy->structName + "." + expr.methodName +
                     "': " + m->deferredError);
    }
    recordCalledMethod(baseTy->structName, expr.methodName);

    // Access control
    if (!canAccessMember(m->definingClass, m->access)) {
        diag_.report(expr.loc, Severity::Error,
                     "cannot call " + std::string(m->access == 1 ? "private" : "protected") +
                     " method '" + expr.methodName + "' of class '" + baseTy->structName + "'");
        return tc_.getI32();
    }

    // Const checking
    bool isObjectConst = isExprConstLValue(expr.object.get());
    auto objType = getExprType(expr.object.get());
    if (objType && objType->isReference() && objType->isConstRef) isObjectConst = true;

    if (isObjectConst && !m->isConst) {
        diag_.report(expr.loc, Severity::Error,
                     "cannot call non-const method '" + expr.methodName +
                     "' on const instance of '" + baseTy->structName + "'");
    }

    if (!m->isConst && !isThreadSafeConcurrentType(baseTy)) {
        validateMutationAccess(expr.object.get(), "call mutating method '" + expr.methodName + "' on", expr.loc);
        auto [rawT, rawRoot] = extractBorrowTargetImpl(expr.object.get(), syms_, nullptr);
        const std::string& rawCmpT = rawT.empty() ? rawRoot : rawT;
        auto [recvT, recvRoot] = extractBorrowTargetImpl(expr.object.get(), syms_, &activeBorrowsStack_);
        if (!recvRoot.empty()) {
            const std::string& cmpT = recvT.empty() ? recvRoot : recvT;
            for (const auto& frame : activeBorrowsStack_) {
                for (const auto& b : frame) {
                    if (!rawCmpT.empty() && b.borrower == rawCmpT) continue;
                    if (borrowTargetsConflict(b.target, b.rootTarget, cmpT, recvRoot)) {
                        diag_.report(expr.loc, Severity::Error,
                                     "cannot call mutating method '" + expr.methodName + "' on '" + cmpT +
                                     "' while active borrow '" + b.borrower + "' borrows it");
                        break;
                    }
                }
            }
        }
    }

    if (!m->isConst && !activeLambdaStack_.empty() && expr.object->kind == ExprKind::Identifier) {
        auto idName = static_cast<IdentifierExpr*>(expr.object.get())->name;
        size_t symDepth = syms_.lookupScopeDepth(idName);
        auto sym = syms_.lookup(idName);
        if (sym && !sym->isFunction && !sym->isGlobal) {
            for (auto& lctx : activeLambdaStack_) {
                if (symDepth > 1 && symDepth < lctx.scopeDepth) {
                    lctx.captures[idName] = LambdaCapture{idName, sym->type, true, symDepth, expr.loc};
                }
            }
        }
    }

    // Argument checking
    if (expr.args.size() < m->paramTypes.size() && m->defaultArgs.size() == m->paramTypes.size()) {
        for (size_t i = expr.args.size(); i < m->paramTypes.size(); ++i) {
            if (!m->defaultArgs[i]) break;
            expr.args.push_back(Monomorphizer::substituteExpr(m->defaultArgs[i], {}));
        }
    }
    if (expr.args.size() != m->paramTypes.size()) {
        diag_.report(expr.loc, Severity::Error,
                     "method '" + expr.methodName + "' expects " +
                     std::to_string(m->paramTypes.size()) + " arguments, got " +
                     std::to_string(expr.args.size()));
        return m->returnType ? m->returnType : tc_.getVoid();
    }

    if (m->isUnsafe && unsafeScopeDepth_ == 0) {
        diag_.report(expr.loc, Severity::Error,
                     "unsafe operation: call to unsafe method '" + expr.methodName +
                     "' requires an 'unsafe { ... }' block or 'unsafe' function");
    }

    // Track resource-owning struct field init()/release() to prevent silent double-init leaks.
    if (expr.object->kind == ExprKind::Field) {
        auto& fe = static_cast<FieldExpr&>(*expr.object);
        if (fe.object && fe.object->kind == ExprKind::Identifier) {
            std::string key = static_cast<IdentifierExpr&>(*fe.object).name + "." + fe.fieldName;
            if (expr.methodName == "init" && baseTy->hasNonTrivialDestructor()) {
                bool alreadyInited = false;
                for (auto it = initializedResourceFieldsStack_.rbegin(); it != initializedResourceFieldsStack_.rend(); ++it) {
                    if (it->count(key)) { alreadyInited = true; break; }
                }
                if (alreadyInited) {
                    diag_.report(expr.loc, Severity::Error,
                                 "cannot call 'init()' on already-initialized resource-owning field '" + key +
                                 "'; call 'release()' first to avoid leaking");
                }
            }
        }
    }

    for (size_t i = 0; i < expr.args.size(); ++i) {
        auto expectedTy = m->paramTypes[i];
        auto argTy = checkExpr(*expr.args[i]);
        if (expectedTy && expectedTy->isEnum() && argTy) {
            adaptOptionOrResultExpr(expr.args[i].get(), argTy, expectedTy);
        }
        if (expectedTy && expectedTy->hasNonTrivialDestructor() && !expectedTy->isReference() &&
            !isRValue(expr.args[i].get())) {
            diag_.report(expr.args[i]->loc, Severity::Error,
                         "cannot pass resource-owning " +
                         std::string(expectedTy->isClass() ? "class '" : "type '") +
                         expectedTy->structName + "' by value; pass by reference instead");
        }
        if (expectedTy && expectedTy->isRecord() && !expectedTy->structFields.empty() && expr.args[i]->kind == ExprKind::Identifier) {
            const auto& argName = static_cast<const IdentifierExpr&>(*expr.args[i]).name;
            for (auto it = uninitFieldsStack_.rbegin(); it != uninitFieldsStack_.rend(); ++it) {
                auto found = it->find(argName);
                if (found != it->end() && found->second.size() >= expectedTy->structFields.size()) {
                    diag_.report(expr.args[i]->loc, Severity::Error,
                                 "cannot pass struct '" + argName + "' with uninitialized field '" +
                                 *found->second.begin() + "'");
                    break;
                }
            }
        }
        if (expectedTy && expectedTy->isRef() && !expectedTy->isConstRef) {
            bool isLVal = (expr.args[i]->kind == ExprKind::Identifier ||
                           expr.args[i]->kind == ExprKind::Field ||
                           expr.args[i]->kind == ExprKind::Index ||
                           expr.args[i]->kind == ExprKind::TupleIndex ||
                           (expr.args[i]->kind == ExprKind::Unary && static_cast<const UnaryExpr&>(*expr.args[i]).op == UnaryOp::Deref));
            if (!isLVal) {
                diag_.report(expr.args[i]->loc, Severity::Error,
                             "cannot bind non-const reference parameter to an rvalue/temporary");
            } else if (isExprConstLValue(expr.args[i].get())) {
                diag_.report(expr.args[i]->loc, Severity::Error,
                             "cannot pass const value to mutable reference parameter");
            }
        }
        if (argTy && expectedTy && !argTy->isImplicitlyConvertibleTo(*expectedTy)) {
            diag_.report(expr.args[i]->loc, Severity::Error,
                         "argument " + std::to_string(i + 1) + " type mismatch in call to '" +
                         expr.methodName + "': expected " + expectedTy->toString() +
                         ", got " + argTy->toString());
        }
    }

    checkCallSiteBorrowSafety(expr.methodName, expr.args, m->paramTypes, expr.loc,
                              (!m->isConst && !isThreadSafeConcurrentType(baseTy)) ? expr.object.get() : nullptr);

    if (isFieldInitCall) {
        markFieldAssigned(fieldInitOwner, fieldInitName);
        if (baseTy->hasNonTrivialDestructor() && !initializedResourceFieldsStack_.empty()) {
            initializedResourceFieldsStack_.back().insert(fieldInitOwner + "." + fieldInitName);
        }
    } else if (expr.object->kind == ExprKind::Field) {
        auto& fe = static_cast<FieldExpr&>(*expr.object);
        if (fe.object && fe.object->kind == ExprKind::Identifier) {
            std::string key = static_cast<IdentifierExpr&>(*fe.object).name + "." + fe.fieldName;
            if (expr.methodName == "release" && baseTy->hasNonTrivialDestructor()) {
                for (auto& frame : initializedResourceFieldsStack_) {
                    frame.erase(key);
                }
            }
        }
    }

    std::string methodMangled = baseTy->structName + "_" + expr.methodName;
    const FunctionBorrowSummary* summary = getFunctionSummary(methodMangled);
    if (!summary) {
        summary = getFunctionSummary(expr.methodName);
    }

    ProvenanceSet retProv;
    ProvenanceSet objProv = getExprProvenance(expr.object.get());
    if (objProv.empty()) {
        uint64_t objRid = getExprRegionProvenance(expr.object.get());
        if (objRid > 0) objProv = ProvenanceSet(ProvenanceKind::LocalRegion, objRid);
    }

    bool isExternalMethod = (summary && summary->isExternal);
    if (!summary) {
        if (m->isPureVirtual) isExternalMethod = true;
    }

    if (objProv.hasNonStaticBorrowOrRegion()) {
        if (isExternalMethod || (summary && summary->isReceiverUnknown())) {
            diag_.report(expr.object->loc, Severity::Error,
                         "cannot call unknown external method '" + expr.methodName +
                         "' on borrowed or region-backed receiver without verified no-escape contract");
        } else if (summary && summary->thisEscapes()) {
            diag_.report(expr.object->loc, Severity::Error,
                         "cannot call method '" + expr.methodName +
                         "' on borrowed or region-backed receiver because 'this' escapes to static or global storage");
        }
    }

    for (size_t i = 0; i < expr.args.size(); ++i) {
        ProvenanceSet aProv = getExprProvenance(expr.args[i].get());
        if (aProv.empty()) {
            uint64_t aRid = getExprRegionProvenance(expr.args[i].get());
            if (aRid > 0) aProv = ProvenanceSet(ProvenanceKind::LocalRegion, aRid);
        }
        if (aProv.hasNonStaticBorrowOrRegion()) {
            if (isExternalMethod || (summary && summary->isParamUnknown(i))) {
                diag_.report(expr.args[i]->loc, Severity::Error,
                             "cannot pass borrowed parameter, reference, or view to unknown external method '" +
                             expr.methodName + "' without verified no-escape contract");
            } else if (summary && summary->paramEscapes(i)) {
                diag_.report(expr.args[i]->loc, Severity::Error,
                             "cannot pass region-backed reference or view to parameter " +
                             std::to_string(i + 1) + " of method '" + expr.methodName +
                             "' which escapes to global storage");
            }
        }
    }

    // Track borrows stored into receiver fields (e.g., JsonDocument::parse(src) storing `this.source = src`).
    // Union both MethodType's transitive fixed-point list and any FunctionBorrowSummary entries.
    std::vector<int> mergedStoredBorrows;
    auto addStoredIdx = [&](int idx) {
        if (std::find(mergedStoredBorrows.begin(), mergedStoredBorrows.end(), idx) == mergedStoredBorrows.end()) {
            mergedStoredBorrows.push_back(idx);
        }
    };
    for (int idx : m->paramBorrowsStoredInThis) addStoredIdx(idx);
    if (summary) {
        for (int idx : summary->paramBorrowsStoredInThis) addStoredIdx(idx);
    }
    if (!mergedStoredBorrows.empty()) {
        auto [docPathT, docPathR] = extractBorrowTargetImpl(expr.object.get(), syms_, nullptr);
        std::string borrowerKey = docPathT.empty() ? docPathR : docPathT;
        std::string docName;
        const ast::Expr* docRoot = expr.object.get();
        while (docRoot) {
            if (docRoot->kind == ExprKind::Field) docRoot = static_cast<const FieldExpr*>(docRoot)->object.get();
            else if (docRoot->kind == ExprKind::Index) docRoot = static_cast<const IndexExpr*>(docRoot)->array.get();
            else break;
        }
        if (docRoot && docRoot->kind == ExprKind::Identifier) {
            docName = static_cast<const IdentifierExpr&>(*docRoot).name;
        }
        if (borrowerKey.empty()) borrowerKey = docName;
        size_t docDepth = !docName.empty() ? syms_.lookupScopeDepth(docName) : 0;
        for (int pIdx : mergedStoredBorrows) {
            if (pIdx < 0 || pIdx >= static_cast<int>(expr.args.size())) continue;
            const ast::Expr* arg = expr.args[pIdx].get();
            ProvenanceSet aProv = getExprProvenance(arg);
            std::string argT, argRoot;
            if (arg->kind == ExprKind::MethodCall) {
                auto& mc = static_cast<const MethodCallExpr&>(*arg);
                std::tie(argT, argRoot) = extractBorrowTargetImpl(mc.object.get(), syms_, &activeBorrowsStack_);
            } else {
                std::tie(argT, argRoot) = extractBorrowTargetImpl(arg, syms_, &activeBorrowsStack_);
            }
            if (argRoot.empty()) {
                for (const auto& o : aProv.origins) {
                    if (o.isStack() && !o.detail.empty()) {
                        argT = o.detail;
                        argRoot = o.detail;
                        break;
                    }
                }
            }
            if (docDepth > 0) {
                for (const auto& o : aProv.origins) {
                    if (o.kind == ProvenanceKind::LocalStack && o.identity > docDepth) {
                        diag_.report(expr.loc, Severity::Error,
                                     "cannot store borrow of shorter-lived variable '" + o.detail +
                                     "' in '" + docName + "'");
                    }
                }
                if (!argRoot.empty()) {
                    size_t argDepth = syms_.lookupScopeDepth(argRoot);
                    if (argDepth > docDepth) {
                        diag_.report(expr.loc, Severity::Error,
                                     "cannot store borrow of shorter-lived variable '" + argRoot +
                                     "' in '" + docName + "'");
                    }
                }
            }
            if (!docName.empty()) {
                if (!aProv.empty()) {
                    ProvenanceSet merged = getVarProvenance(docName);
                    merged.merge(aProv);
                    setVarProvenance(docName, merged);
                }
                if (!argRoot.empty() && argRoot != docName) {
                    auto argSym = syms_.lookup(argRoot);
                    if (argSym && !argSym->isGlobal) {
                        if (aProv.empty() && !argSym->isParameter) {
                            ProvenanceSet merged = getVarProvenance(docName);
                            size_t argDepth = syms_.lookupScopeDepth(argRoot);
                            merged.add(ProvenanceOrigin{ProvenanceKind::LocalStack, argDepth > 0 ? argDepth : syms_.depth(), argRoot});
                            setVarProvenance(docName, merged);
                        }
                        registerBorrow(borrowerKey, argT.empty() ? argRoot : argT, argRoot,
                                       /*isMutable=*/false, docDepth > 0 ? docDepth : syms_.depth(), expr.loc,
                                       /*accumulate=*/true);
                    }
                }
            }
        }
    } else if (expr.methodName == "release") {
        auto [docT, docR] = extractBorrowTargetImpl(expr.object.get(), syms_, nullptr);
        std::string docName = docT.empty() ? docR : docT;
        if (!docName.empty()) {
            for (auto& frame : activeBorrowsStack_) {
                frame.erase(std::remove_if(frame.begin(), frame.end(),
                    [&](const ActiveBorrow& b) { return b.borrower == docName; }), frame.end());
            }
        }
    }

    if (m->isAsync) {
        retProv.merge(objProv);
        for (auto& arg : expr.args) {
            retProv.merge(getExprProvenance(arg.get()));
        }
    } else if (summary) {
        if (summary->returnBorrowsFromThis) {
            retProv.merge(objProv);
        }
        for (int pIdx : summary->returnBorrowsFromParam) {
            if (pIdx >= 0 && pIdx < static_cast<int>(expr.args.size())) {
                retProv.merge(getExprProvenance(expr.args[pIdx].get()));
            }
        }
    } else {
        if (m->returnType && (m->returnType->isReference() || m->returnType->isArrayView() || m->returnType->isFunction() || m->returnType->canContainBorrow())) {
            retProv.merge(objProv);
            for (auto& arg : expr.args) {
                retProv.merge(getExprProvenance(arg.get()));
            }
        }
    }

    // Tag slice/reference returns from local owning receivers with LocalStack
    // provenance so views like `Vec::as_slice()` cannot escape the owner's scope (V1).
    if (!retProv.hasRegion() && !retProv.hasLocalStack() &&
        m->returnType && (m->returnType->isReference() || m->returnType->isArrayView() ||
                          m->returnType->isFunction() || m->returnType->canContainBorrow()) &&
        (!summary || summary->returnBorrowsFromThis)) {
        const ast::Expr* rootExpr = expr.object.get();
        while (rootExpr) {
            if (rootExpr->kind == ExprKind::Field) rootExpr = static_cast<const FieldExpr*>(rootExpr)->object.get();
            else if (rootExpr->kind == ExprKind::Index) rootExpr = static_cast<const IndexExpr*>(rootExpr)->array.get();
            else if (rootExpr->kind == ExprKind::TupleIndex) rootExpr = static_cast<const TupleIndexExpr*>(rootExpr)->tuple.get();
            else break;
        }
        if (rootExpr && rootExpr->kind == ExprKind::Identifier) {
            const std::string& rootName = static_cast<const IdentifierExpr&>(*rootExpr).name;
            auto rootSym = syms_.lookup(rootName);
            size_t rootDepth = syms_.lookupScopeDepth(rootName);
            const Type* rootTy = rootSym ? rootSym->type : nullptr;
            bool isLocalOwner = rootSym && !rootSym->isGlobal && rootSym->regionId == 0 &&
                (!rootSym->isParameter || (rootTy && !rootTy->isReference() && !rootTy->isArrayView() && !rootTy->isPointer()));
            bool ownsStorage = rootTy && (rootTy->hasNonTrivialDestructor() || rootTy->isArray() ||
                (rootTy->isRecord() && !rootTy->canContainBorrow()));
            if (isLocalOwner && ownsStorage) {
                retProv.add(ProvenanceOrigin{ProvenanceKind::LocalStack,
                                             rootDepth > 0 ? rootDepth : syms_.depth(),
                                             rootName});
            }
        }
    }

    if (!retProv.empty() && (m->isAsync || (m->returnType && (m->returnType->isReference() || m->returnType->isArrayView() || m->returnType->isFunction() || m->returnType->canContainBorrow())))) {
        setExprProvenance(&expr, retProv);
        if (retProv.hasRegion()) {
            setExprRegionProvenance(&expr, retProv.primaryRegionId());
        }
    }

    const Type* resRetTy = m->returnType ? m->returnType : tc_.getVoid();
    if (m->isAsync) {
        return tc_.getTask(resRetTy);
    }
    return resRetTy;
}

const Type* TypeChecker::checkConstruct(ConstructExpr& expr) {
    if (expr.typeName == "float4" || expr.typeName == "float8" ||
        expr.typeName == "int4" || expr.typeName == "int8" || expr.typeName == "int16") {
        uint32_t width = 4;
        const Type* simdTy = tc_.getFloat4();
        if (expr.typeName == "float8") {
            width = 8;
            simdTy = tc_.getFloat8();
        } else if (expr.typeName == "int4") {
            simdTy = tc_.getInt4();
        } else if (expr.typeName == "int8") {
            width = 8;
            simdTy = tc_.getInt8();
        } else if (expr.typeName == "int16") {
            width = 16;
            simdTy = tc_.getInt16();
        }

        if (expr.args.empty()) {
            diag_.report(expr.loc, Severity::Error, expr.typeName + " constructor requires at least 1 argument");
            return simdTy;
        }

        if (expr.args.size() == 1) {
            auto argTy = checkExpr(*expr.args[0]);
            if (argTy && !argTy->isNumeric()) {
                diag_.report(expr.args[0]->loc, Severity::Error,
                             "SIMD splat argument must be numeric, got " + argTy->toString());
            }
            return simdTy;
        }

        if (expr.args.size() == width) {
            for (auto& arg : expr.args) {
                auto argTy = checkExpr(*arg);
                if (argTy && !argTy->isNumeric()) {
                    diag_.report(arg->loc, Severity::Error,
                                 "SIMD vector component must be numeric, got " + argTy->toString());
                }
            }
            return simdTy;
        }

        diag_.report(expr.loc, Severity::Error,
                     expr.typeName + " constructor expects 1 argument (splat) or " +
                     std::to_string(width) + " component arguments, got " +
                     std::to_string(expr.args.size()));
        return simdTy;
    }

    if (expr.typeName == "Slab") {
        if (!expr.args.empty()) {
            if (expr.args.size() > 1) {
                diag_.report(expr.loc, Severity::Error,
                             "Slab constructor takes at most 1 capacity argument");
            } else {
                auto argTy = checkExpr(*expr.args[0]);
                if (argTy && !argTy->isInteger()) {
                    diag_.report(expr.args[0]->loc, Severity::Error,
                                 "Slab capacity argument must be an integer, got " + argTy->toString());
                }
            }
        }
        return tc_.getSlab(tc_.getI32());
    }

    auto recTy = resolveNamedType(expr.typeName, expr.loc);
    if (!recTy || !recTy->isRecord()) {
        if (expr.typeName.find("::") == std::string::npos) {
            diag_.report(expr.loc, Severity::Error,
                         "unresolved type in constructor call: " + expr.typeName);
        }
        return tc_.getI32();
    }
    expr.typeName = recTy->structName;

    if (recTy->isAbstract) {
        diag_.report(expr.loc, Severity::Error,
                     "cannot instantiate abstract class '" + recTy->structName +
                     "' with pure virtual methods");
        return recTy;
    }

    if (recTy->constructors.empty()) {
        if (!expr.args.empty()) {
            diag_.report(expr.loc, Severity::Error,
                         "type '" + recTy->structName + "' has no constructor taking " +
                         std::to_string(expr.args.size()) + " arguments");
        }
        return recTy;
    }

    bool matched = false;
    ProvenanceSet ctorProv;
    for (const auto& ctor : recTy->constructors) {
        if (ctor.paramTypes.size() == expr.args.size()) {
            bool typesMatch = true;
            for (size_t i = 0; i < expr.args.size(); ++i) {
                auto argTy = checkExpr(*expr.args[i]);
                if (ctor.paramTypes[i]->isEnum() && argTy) {
                    adaptOptionOrResultExpr(expr.args[i].get(), argTy, ctor.paramTypes[i]);
                }
                bool isNullToPtr = ctor.paramTypes[i]->isPointer() &&
                                   expr.args[i]->kind == ExprKind::IntLiteral &&
                                   static_cast<const IntLiteralExpr*>(expr.args[i].get())->value == 0;
                if (argTy && !isNullToPtr && !argTy->isImplicitlyConvertibleTo(*ctor.paramTypes[i])) {
                    typesMatch = false;
                    break;
                }
            }
            if (typesMatch) {
                matched = true;
                for (size_t i = 0; i < expr.args.size(); ++i) {
                    if (ctor.paramTypes[i]->hasNonTrivialDestructor() && !ctor.paramTypes[i]->isReference() &&
                        !isRValue(expr.args[i].get())) {
                        diag_.report(expr.args[i]->loc, Severity::Error,
                                     "cannot copy resource-owning value into constructor parameter; use 'move(...)'");
                    }
                    if (ctor.paramTypes[i]->isRef() && !ctor.paramTypes[i]->isConstRef &&
                        isExprConstLValue(expr.args[i].get())) {
                        diag_.report(expr.args[i]->loc, Severity::Error,
                                     "cannot pass const value to mutable reference constructor parameter");
                    }
                    ctorProv.merge(getExprProvenance(expr.args[i].get()));
                }
                if (!canAccessMember(recTy->structName, ctor.access)) {
                    diag_.report(expr.loc, Severity::Error,
                                 "cannot call " + std::string(ctor.access == 1 ? "private" : "protected") +
                                 " constructor of class '" + recTy->structName + "'");
                }
                break;
            }
        }
    }

    if (!matched) {
        diag_.report(expr.loc, Severity::Error,
                     "no matching constructor for '" + recTy->structName +
                     "' taking " + std::to_string(expr.args.size()) + " arguments");
    } else if (!ctorProv.empty() && recTy->canContainBorrow()) {
        setExprProvenance(&expr, ctorProv);
        if (ctorProv.hasRegion()) {
            setExprRegionProvenance(&expr, ctorProv.primaryRegionId());
        }
    }

    return recTy;
}

static bool stmtAlwaysReturns(const ast::Stmt* stmt) {
    if (!stmt) return false;
    switch (stmt->kind) {
        case ast::StmtKind::Return:
            return true;
        case ast::StmtKind::Block: {
            for (const auto& s : static_cast<const ast::BlockStmt&>(*stmt).stmts) {
                if (stmtAlwaysReturns(s.get())) return true;
            }
            return false;
        }
        case ast::StmtKind::If: {
            auto& i = static_cast<const ast::IfStmt&>(*stmt);
            return stmtAlwaysReturns(i.thenBlock.get()) && stmtAlwaysReturns(i.elseBlock.get());
        }
        case ast::StmtKind::TaskScope: {
            return stmtAlwaysReturns(static_cast<const ast::TaskScopeStmt&>(*stmt).body.get());
        }
        case ast::StmtKind::Region: {
            return stmtAlwaysReturns(static_cast<const ast::RegionStmt&>(*stmt).body.get());
        }
        case ast::StmtKind::Match: {
            auto& m = static_cast<const ast::MatchStmt&>(*stmt);
            if (m.cases.empty()) return false;
            for (const auto& c : m.cases) {
                if (!stmtAlwaysReturns(c.body.get())) return false;
            }
            return true;
        }
        case ast::StmtKind::Switch: {
            auto& sw = static_cast<const ast::SwitchStmt&>(*stmt);
            bool hasDefault = false;
            for (const auto& c : sw.cases) {
                if (!c.value) hasDefault = true;
                bool caseReturns = false;
                for (const auto& s : c.body) {
                    if (stmtAlwaysReturns(s.get())) { caseReturns = true; break; }
                }
                if (!caseReturns) return false;
            }
            return hasDefault;
        }
        default:
            return false;
    }
}

const Type* TypeChecker::checkMatchExpr(ast::MatchExpr& expr) {
    if (!expr.expr) return tc_.getI32();
    auto targetTy = checkExpr(*expr.expr);
    if (!targetTy) return tc_.getI32();

    ProvenanceSet targetProv = getExprProvenance(expr.expr.get());
    if (expr.expr->kind == ExprKind::Identifier) {
        targetProv.merge(getVarProvenance(static_cast<const IdentifierExpr&>(*expr.expr).name));
    }

    if (targetTy->hasNonTrivialDestructor()) {
        if (expr.expr->kind == ExprKind::Identifier) {
            auto& id = static_cast<IdentifierExpr&>(*expr.expr);
            validateMoveVar(id.name, targetTy->isEnum() ? targetTy->enumName : targetTy->structName, expr.loc);
        } else if (!isRValue(expr.expr.get())) {
            diag_.report(expr.loc, Severity::Error,
                         "cannot match resource-owning field or non-rvalue expression by value; move to a local variable first");
        }
    }

    if (!targetTy->isEnum() && !targetTy->isInteger() && !isStringViewType(targetTy)) {
        diag_.report(expr.loc, Severity::Error,
                     "cannot match on non-enum, non-integer type '" + targetTy->toString() + "'");
        return tc_.getI32();
    }

    const Type* commonResultTy = nullptr;
    ProvenanceSet matchResultProv;

    auto savedAssigned = assignedStack_;
    auto savedMoved = movedStack_;
    auto savedUninitFields = uninitFieldsStack_;
    auto savedUninitArray = uninitArrayElementsStack_;

    struct ArmState {
        bool returns = false;
        decltype(assignedStack_) assigned;
        decltype(movedStack_) moved;
        decltype(uninitFieldsStack_) uninitFields;
        decltype(uninitArrayElementsStack_) uninitArray;
    };
    std::vector<ArmState> armStates;

    std::vector<bool> matchedVariants;
    if (targetTy->isEnum()) {
        matchedVariants.assign(targetTy->enumVariants.size(), false);
    }
    bool hasCatchAll = false;

    for (auto& c : expr.cases) {
        if (hasCatchAll) {
            diag_.report(c.loc, Severity::Warning, "unreachable pattern in match expression");
        }

        assignedStack_ = savedAssigned;
        movedStack_ = savedMoved;
        uninitFieldsStack_ = savedUninitFields;
        uninitArrayElementsStack_ = savedUninitArray;

        pushScope();
        syms_.pushScope();

        if (c.pattern.kind == MatchPatternKind::Wildcard) {
            if (!c.guard) hasCatchAll = true;
        } else if (c.pattern.kind == MatchPatternKind::Binding) {
            if (!c.guard) hasCatchAll = true;
            if (!c.pattern.bindings.empty()) {
                Symbol sym;
                sym.name = c.pattern.bindings[0];
                sym.type = targetTy;
                sym.isConst = false;
                sym.provenance = targetProv;
                sym.regionId = targetProv.primaryRegionId();
                sym.loc = c.pattern.loc;
                syms_.declare(c.pattern.bindings[0], std::move(sym));
                setVarProvenance(c.pattern.bindings[0], targetProv);
                markAssigned(c.pattern.bindings[0]);
            }
        } else if (c.pattern.kind == MatchPatternKind::Variant) {
            if (!targetTy->isEnum()) {
                diag_.report(c.pattern.loc, Severity::Error,
                             "variant pattern '" + c.pattern.variantName + "' cannot match integer type '" + targetTy->toString() + "'");
            } else {
                int varIdx = targetTy->getVariantIndex(c.pattern.variantName);
                if (varIdx < 0) {
                    diag_.report(c.pattern.loc, Severity::Error,
                                 "variant '" + c.pattern.variantName + "' is not a member of enum '" + targetTy->enumName + "'");
                } else {
                    if (matchedVariants[varIdx] && !c.guard) {
                        diag_.report(c.pattern.loc, Severity::Warning,
                                     "unreachable pattern: variant '" + c.pattern.variantName + "' has already been matched");
                    }
                    if (!c.guard) {
                        matchedVariants[varIdx] = true;
                    }
                    const auto& v = targetTy->enumVariants[varIdx];
                    if (c.pattern.bindings.size() != v.payloadTypes.size()) {
                        diag_.report(c.pattern.loc, Severity::Error,
                                     "variant pattern '" + c.pattern.variantName + "' binds " +
                                     std::to_string(c.pattern.bindings.size()) + " variables, but variant has " +
                                     std::to_string(v.payloadTypes.size()) + " payload fields");
                    } else {
                        for (size_t i = 0; i < c.pattern.bindings.size(); ++i) {
                            Symbol sym;
                            sym.name = c.pattern.bindings[i];
                            sym.type = v.payloadTypes[i];
                            sym.isConst = false;
                            sym.provenance = targetProv;
                            sym.regionId = targetProv.primaryRegionId();
                            sym.loc = c.pattern.loc;
                            syms_.declare(c.pattern.bindings[i], std::move(sym));
                            setVarProvenance(c.pattern.bindings[i], targetProv);
                            markAssigned(c.pattern.bindings[i]);
                        }
                    }
                }
            }
        } else if (c.pattern.kind == MatchPatternKind::Literal) {
            if (targetTy->isEnum()) {
                diag_.report(c.pattern.loc, Severity::Error,
                             "literal pattern cannot match enum type '" + targetTy->enumName + "'");
            } else if (c.pattern.literalExpr) {
                auto lTy = checkExpr(*c.pattern.literalExpr);
                bool ok = isStringViewType(targetTy) ? isStringViewType(lTy) : (lTy && lTy->isInteger());
                if (lTy && !ok) {
                    diag_.report(c.pattern.loc, Severity::Error, "literal pattern type mismatch with match target");
                }
            }
        }

        if (c.guard) {
            auto gTy = checkExpr(*c.guard);
            if (gTy && !gTy->isBool()) {
                diag_.report(c.guard->loc, Severity::Error,
                             "match guard condition must be of type 'bool', got " + gTy->toString());
            }
        }

        const Type* armTy = nullptr;
        bool armReturns = false;
        if (c.body) {
            if (c.body->kind == StmtKind::Expr) {
                auto& es = static_cast<ExprStmt&>(*c.body);
                if (es.expr) {
                    armTy = checkExpr(*es.expr);
                    matchResultProv.merge(getExprProvenance(es.expr.get()));
                }
            } else {
                checkStmt(*c.body, currentFuncReturnType_);
                armReturns = stmtAlwaysReturns(c.body.get());
                if (!armReturns) {
                    diag_.report(c.loc, Severity::Error,
                                 "match expression arm must yield a value or return on all paths");
                }
            }
        }

        if (armTy) {
            if (!commonResultTy) {
                commonResultTy = armTy;
            } else if (*armTy != *commonResultTy) {
                if (armTy->isEnum() && commonResultTy->isEnum()) {
                    bool okAdapt = false;
                    if (c.body && c.body->kind == StmtKind::Expr && static_cast<ExprStmt&>(*c.body).expr) {
                        okAdapt = adaptOptionOrResultExpr(static_cast<ExprStmt&>(*c.body).expr.get(), armTy, commonResultTy);
                    }
                    if (!okAdapt || *armTy != *commonResultTy) {
                        diag_.report(c.loc, Severity::Error,
                                     "match arms have incompatible types: " + armTy->toString() + " vs " + commonResultTy->toString());
                    }
                } else if (armTy->isImplicitlyConvertibleTo(*commonResultTy)) {
                    // fine
                } else if (commonResultTy->isImplicitlyConvertibleTo(*armTy)) {
                    commonResultTy = armTy;
                } else {
                    diag_.report(c.loc, Severity::Error,
                                 "match arms have incompatible types: " + armTy->toString() + " vs " + commonResultTy->toString());
                }
            }
        }

        syms_.popScope();
        popScope();

        ArmState st;
        st.returns = armReturns;
        st.assigned = assignedStack_;
        st.moved = movedStack_;
        st.uninitFields = uninitFieldsStack_;
        st.uninitArray = uninitArrayElementsStack_;
        armStates.push_back(std::move(st));
    }

    // Merge post-match state across non-returning arms
    assignedStack_ = savedAssigned;
    movedStack_ = savedMoved;
    uninitFieldsStack_ = savedUninitFields;
    uninitArrayElementsStack_ = savedUninitArray;

    bool anyFallthrough = false;
    for (const auto& arm : armStates) {
        if (!arm.returns) { anyFallthrough = true; break; }
    }
    if (anyFallthrough) {
        for (size_t d = 0; d < assignedStack_.size(); ++d) {
            for (auto& [var, assigned] : assignedStack_[d]) {
                bool allAssigned = true;
                for (const auto& arm : armStates) {
                    if (arm.returns) continue;
                    bool inArm = (d < arm.assigned.size() && arm.assigned[d].count(var) && arm.assigned[d].at(var));
                    if (!inArm) { allAssigned = false; break; }
                }
                assigned = allAssigned;
            }
        }
        for (size_t d = 0; d < movedStack_.size(); ++d) {
            for (const auto& arm : armStates) {
                if (arm.returns || d >= arm.moved.size()) continue;
                for (const auto& [var, wasMoved] : arm.moved[d]) {
                    if (wasMoved) movedStack_[d][var] = true;
                }
            }
        }
        for (size_t d = 0; d < uninitFieldsStack_.size(); ++d) {
            std::unordered_map<std::string, std::unordered_set<std::string>> merged;
            for (const auto& arm : armStates) {
                if (arm.returns || d >= arm.uninitFields.size()) continue;
                for (const auto& [vn, fset] : arm.uninitFields[d]) {
                    merged[vn].insert(fset.begin(), fset.end());
                }
            }
            uninitFieldsStack_[d] = std::move(merged);
        }
        for (size_t d = 0; d < uninitArrayElementsStack_.size(); ++d) {
            std::unordered_map<std::string, std::unordered_set<int64_t>> merged;
            for (const auto& arm : armStates) {
                if (arm.returns || d >= arm.uninitArray.size()) continue;
                for (const auto& [vn, iset] : arm.uninitArray[d]) {
                    merged[vn].insert(iset.begin(), iset.end());
                }
            }
            uninitArrayElementsStack_[d] = std::move(merged);
        }
    }

    if (!hasCatchAll) {
        if (targetTy->isEnum()) {
            for (size_t i = 0; i < matchedVariants.size(); ++i) {
                if (!matchedVariants[i]) {
                    diag_.report(expr.loc, Severity::Error,
                                 "non-exhaustive patterns in match: missing variant '" + targetTy->enumVariants[i].name + "'");
                }
            }
        } else {
            diag_.report(expr.loc, Severity::Error,
                         "non-exhaustive patterns in match: integer match requires a wildcard '_' or binding arm");
        }
    }

    if (!matchResultProv.empty()) {
        setExprProvenance(&expr, matchResultProv);
        if (matchResultProv.hasRegion()) setExprRegionProvenance(&expr, matchResultProv.primaryRegionId());
    }

    return commonResultTy ? commonResultTy : tc_.getI32();
}

const Type* TypeChecker::checkTryExpr(ast::TryExpr& expr) {
    if (!expr.operand) return tc_.getI32();
    auto operandTy = checkExpr(*expr.operand);
    if (!operandTy) return tc_.getI32();

    if (!operandTy->isEnum()) {
        diag_.report(expr.loc, Severity::Error,
                     "the '?' operator can only be applied to 'Option' or 'Result' types, got " + operandTy->toString());
        return tc_.getI32();
    }

    ProvenanceSet opProv = getExprProvenance(expr.operand.get());
    if (opProv.empty()) {
        uint64_t opRid = getExprRegionProvenance(expr.operand.get());
        if (opRid > 0) opProv = ProvenanceSet(ProvenanceKind::LocalRegion, opRid);
    }

    if (operandTy->enumName.rfind("Option", 0) == 0) {
        if (!currentFuncReturnType_ || !currentFuncReturnType_->isEnum() ||
            currentFuncReturnType_->enumName.rfind("Option<", 0) != 0) {
            diag_.report(expr.loc, Severity::Error,
                         "the '?' operator on 'Option' requires enclosing function to return 'Option', got '" +
                         (currentFuncReturnType_ ? currentFuncReturnType_->toString() : "void") + "'");
        }
        auto someVar = operandTy->findVariant("Some");
        if (!someVar || someVar->payloadTypes.empty()) {
            return tc_.getI32();
        }
        if (!opProv.empty()) {
            setExprProvenance(&expr, opProv);
            if (opProv.hasRegion()) setExprRegionProvenance(&expr, opProv.primaryRegionId());
        }
        return someVar->payloadTypes[0];
    }

    if (operandTy->enumName.rfind("Result", 0) == 0) {
        auto okVar = operandTy->findVariant("Ok");
        auto errVar = operandTy->findVariant("Err");
        const Type* opErrTy = (errVar && !errVar->payloadTypes.empty()) ? errVar->payloadTypes[0] : nullptr;
        const Type* fnErrTy = nullptr;
        bool validFnRet = currentFuncReturnType_ && currentFuncReturnType_->isEnum() &&
                          currentFuncReturnType_->enumName.rfind("Result<", 0) == 0;
        if (validFnRet) {
            auto fnErrVar = currentFuncReturnType_->findVariant("Err");
            if (fnErrVar && !fnErrVar->payloadTypes.empty()) fnErrTy = fnErrVar->payloadTypes[0];
        }
        if (!validFnRet) {
            diag_.report(expr.loc, Severity::Error,
                         "the '?' operator on 'Result' requires enclosing function to return 'Result', got '" +
                         (currentFuncReturnType_ ? currentFuncReturnType_->toString() : "void") + "'");
        } else if (opErrTy && fnErrTy && *opErrTy != *fnErrTy && !opErrTy->isImplicitlyConvertibleTo(*fnErrTy)) {
            diag_.report(expr.loc, Severity::Error,
                         "error type '" + opErrTy->toString() + "' in '?' operator is incompatible with enclosing Result error type '" +
                         fnErrTy->toString() + "'");
        }
        if (!okVar || okVar->payloadTypes.empty()) {
            return tc_.getI32();
        }
        if (!opProv.empty()) {
            setExprProvenance(&expr, opProv);
            if (opProv.hasRegion()) setExprRegionProvenance(&expr, opProv.primaryRegionId());
        }
        return okVar->payloadTypes[0];
    }

    diag_.report(expr.loc, Severity::Error,
                 "the '?' operator can only be applied to 'Option' or 'Result' types, got " + operandTy->toString());
    return tc_.getI32();
}

const Type* TypeChecker::checkTernary(ast::TernaryExpr& expr) {
    if (!expr.condition || !expr.thenExpr || !expr.elseExpr) return tc_.getI32();

    auto condTy = checkExpr(*expr.condition);
    auto thenTy = checkExpr(*expr.thenExpr);
    auto elseTy = checkExpr(*expr.elseExpr);

    if (condTy && !condTy->isBool() && !condTy->isInteger() && !condTy->isReference()) {
        diag_.report(expr.condition->loc, Severity::Error,
                     "ternary condition must be convertible to boolean, got " + condTy->toString());
    }

    if (!thenTy || !elseTy) return tc_.getI32();

    if (thenTy->isEnum() && elseTy->isEnum() && *thenTy != *elseTy) {
        if (!adaptOptionOrResultExpr(expr.elseExpr.get(), elseTy, thenTy) || *elseTy != *thenTy) {
            adaptOptionOrResultExpr(expr.thenExpr.get(), thenTy, elseTy);
        }
    }

    const Type* resultTy = nullptr;
    bool thenIsNull = thenTy->isInteger() && expr.thenExpr->kind == ExprKind::IntLiteral &&
                      static_cast<const IntLiteralExpr*>(expr.thenExpr.get())->value == 0;
    bool elseIsNull = elseTy->isInteger() && expr.elseExpr->kind == ExprKind::IntLiteral &&
                      static_cast<const IntLiteralExpr*>(expr.elseExpr.get())->value == 0;

    if (*thenTy == *elseTy) {
        resultTy = thenTy;
    } else if (thenTy->isPointer() && elseIsNull) {
        resultTy = thenTy;
    } else if (elseTy->isPointer() && thenIsNull) {
        resultTy = elseTy;
    } else if (thenTy->isNumeric() && elseTy->isNumeric()) {
        resultTy = tc_.getCommonArithmeticType(thenTy, elseTy);
    } else if (thenTy->isImplicitlyConvertibleTo(*elseTy)) {
        resultTy = elseTy;
    } else if (elseTy->isImplicitlyConvertibleTo(*thenTy)) {
        resultTy = thenTy;
    } else {
        diag_.report(expr.loc, Severity::Error,
                     "incompatible branch types in ternary operator: " + thenTy->toString() + " vs " + elseTy->toString());
        resultTy = thenTy;
    }

    // Merge lifetime and provenance for memory safety
    ProvenanceSet thenProv = getExprProvenance(expr.thenExpr.get());
    ProvenanceSet elseProv = getExprProvenance(expr.elseExpr.get());
    thenProv.merge(elseProv);
    setExprProvenance(&expr, thenProv);
    if (thenProv.primaryRegionId() > 0) {
        setExprRegionProvenance(&expr, thenProv.primaryRegionId());
    }

    return resultTy;
}

const Type* TypeChecker::checkTuple(ast::TupleExpr& expr) {
    std::vector<const Type*> elemTypes;
    ProvenanceSet mergedProv;
    for (auto& el : expr.elements) {
        auto elTy = checkExpr(*el);
        elemTypes.push_back(elTy ? elTy : tc_.getI32());
        mergedProv.merge(getExprProvenance(el.get()));
    }
    setExprProvenance(&expr, mergedProv);
    if (mergedProv.primaryRegionId() > 0) {
        setExprRegionProvenance(&expr, mergedProv.primaryRegionId());
    }
    return tc_.getTuple(std::move(elemTypes));
}

const Type* TypeChecker::checkTupleIndex(ast::TupleIndexExpr& expr) {
    if (!expr.tuple) return tc_.getI32();
    auto baseTy = checkExpr(*expr.tuple);
    if (baseTy && baseTy->isReference()) baseTy = baseTy->elementType;
    if (!baseTy || !baseTy->isTuple()) {
        diag_.report(expr.loc, Severity::Error,
                     "cannot index non-tuple type '" + (baseTy ? baseTy->toString() : "unknown") + "' with tuple index");
        return tc_.getI32();
    }
    if (expr.index >= baseTy->tupleElements.size()) {
        diag_.report(expr.loc, Severity::Error,
                     "tuple index " + std::to_string(expr.index) + " is out of bounds for tuple with " +
                     std::to_string(baseTy->tupleElements.size()) + " elements");
        return tc_.getI32();
    }
    setExprProvenance(&expr, getExprProvenance(expr.tuple.get()));
    return baseTy->tupleElements[expr.index];
}

const Type* TypeChecker::checkLambda(ast::LambdaExpr& expr) {
    std::vector<const Type*> paramTypes;
    syms_.pushScope();
    pushScope();
    size_t lambdaScopeDepth = syms_.depth();

    LambdaCheckContext ctx;
    ctx.expr = &expr;
    ctx.scopeDepth = lambdaScopeDepth;
    activeLambdaStack_.push_back(std::move(ctx));

    for (auto& param : expr.params) {
        const Type* pTy = nullptr;
        if (param.type && param.type->kind != ast::TypeNodeKind::Auto) {
            pTy = resolveType(*param.type);
        } else {
            pTy = tc_.getI32();
        }
        if (pTy && pTy->isVoid()) {
            diag_.report(param.loc, Severity::Error,
                         "lambda parameter '" + param.name + "' cannot have type 'void'");
            pTy = tc_.getI32();
        }
        if (param.isArray) {
            pTy = tc_.getArrayView(pTy, param.isConst);
        }
        paramTypes.push_back(pTy);

        Symbol sym;
        sym.name = param.name;
        sym.type = pTy;
        sym.isConst = param.isConst;
        sym.isParameter = true;
        sym.loc = param.loc;
        syms_.declare(param.name, sym);
        markAssigned(param.name);
    }

    const Type* retTy = nullptr;
    if (expr.returnType) {
        retTy = resolveType(*expr.returnType);
    }

    // Reset unsafe context so closures cannot capture/smuggle unsafe capability.
    int savedUnsafeDepth = unsafeScopeDepth_;
    unsafeScopeDepth_ = 0;
    struct RestoreUnsafeDepth {
        int& cur;
        int saved;
        ~RestoreUnsafeDepth() { cur = saved; }
    } unsafeGuard{unsafeScopeDepth_, savedUnsafeDepth};

    if (expr.exprBody) {
        auto bodyTy = checkExpr(*expr.exprBody);
        if (!retTy) {
            retTy = bodyTy ? bodyTy : tc_.getI32();
        } else if (bodyTy) {
            if (retTy->isEnum()) adaptOptionOrResultExpr(expr.exprBody.get(), bodyTy, retTy);
            if (!bodyTy->isImplicitlyConvertibleTo(*retTy)) {
                diag_.report(expr.exprBody->loc, Severity::Error,
                             "lambda return type mismatch: expected " + retTy->toString() +
                             ", got " + bodyTy->toString());
            }
        }
    } else if (expr.blockBody) {
        const Type* savedFuncRet = currentFuncReturnType_;
        currentFuncReturnType_ = retTy;
        for (auto& s : expr.blockBody->stmts) {
            checkStmt(*s, currentFuncReturnType_);
            if (!retTy && !activeLambdaStack_.empty() && activeLambdaStack_.back().inferredReturnType) {
                retTy = activeLambdaStack_.back().inferredReturnType;
                currentFuncReturnType_ = retTy;
            }
        }
        if (!retTy && !activeLambdaStack_.empty() && activeLambdaStack_.back().inferredReturnType) {
            retTy = activeLambdaStack_.back().inferredReturnType;
        }
        currentFuncReturnType_ = savedFuncRet;
        if (!retTy) retTy = tc_.getVoid();
        if (!retTy->isVoid() && !stmtAlwaysReturns(expr.blockBody.get())) {
            diag_.report(expr.loc, Severity::Error,
                         "non-void lambda must return a value on all control paths");
        }
    } else {
        if (!retTy) retTy = tc_.getVoid();
    }

    auto finishedCtx = std::move(activeLambdaStack_.back());
    activeLambdaStack_.pop_back();

    popScope();
    syms_.popScope();

    // Propagate captures to enclosing lambdas whose scope lies inside the captured binding's scope.
    for (auto& outerCtx : activeLambdaStack_) {
        for (const auto& [name, cap] : finishedCtx.captures) {
            if (cap.scopeDepth < outerCtx.scopeDepth) {
                if (!outerCtx.captures.count(name)) {
                    outerCtx.captures[name] = cap;
                } else if (cap.isMutable) {
                    outerCtx.captures[name].isMutable = true;
                }
            }
        }
    }

    std::vector<LambdaCapture> capturesList;
    expr.captures.clear();
    ProvenanceSet lambdaProv;
    for (auto& [name, cap] : finishedCtx.captures) {
        expr.captures.push_back(name);
        capturesList.push_back(cap);
        lambdaProv.add(ProvenanceOrigin{ProvenanceKind::LocalStack, cap.scopeDepth, name});
    }
    lambdaCaptures_[&expr] = std::move(capturesList);
    setExprProvenance(&expr, lambdaProv);

    return tc_.getFunction(retTy, std::move(paramTypes));
}

const Type* TypeChecker::checkRange(ast::RangeExpr& expr) {
    if (expr.start) {
        auto sTy = checkExpr(*expr.start);
        if (sTy && !sTy->isInteger()) {
            diag_.report(expr.start->loc, Severity::Error,
                         "range start must be an integer, got " + sTy->toString());
        }
    }
    if (expr.end) {
        auto eTy = checkExpr(*expr.end);
        if (eTy && !eTy->isInteger()) {
            diag_.report(expr.end->loc, Severity::Error,
                         "range end must be an integer, got " + eTy->toString());
        }
    }
    return tc_.getVoid();
}

const Type* TypeChecker::checkAwait(ast::AwaitExpr& expr) {
    if (!expr.operand) {
        diag_.report(expr.loc, Severity::Error, "expected operand after 'await'");
        return tc_.getVoid();
    }
    auto opTy = checkExpr(*expr.operand);
    if (!opTy) return tc_.getVoid();
    if (!opTy->isTask()) {
        diag_.report(expr.loc, Severity::Error,
                     "cannot await non-task type '" + opTy->toString() + "'");
        return tc_.getI32();
    }
    if (expr.operand->kind == ExprKind::Identifier) {
        auto& id = static_cast<IdentifierExpr&>(*expr.operand);
        validateMoveVar(id.name, opTy->toString(), expr.loc);
    }
    ProvenanceSet opProv = getExprProvenance(expr.operand.get());
    if (opProv.empty()) {
        uint64_t opRid = getExprRegionProvenance(expr.operand.get());
        if (opRid > 0) opProv = ProvenanceSet(ProvenanceKind::LocalRegion, opRid);
    }
    const Type* unwrapped = opTy->elementType;
    if (!unwrapped || unwrapped->isVoid()) {
        return tc_.getVoid();
    }
    if (!opProv.empty()) {
        setExprProvenance(&expr, opProv);
        if (opProv.hasRegion()) {
            setExprRegionProvenance(&expr, opProv.primaryRegionId());
        }
    }
    return unwrapped;
}

void TypeChecker::checkMatchStmt(ast::MatchStmt& stmt, const Type* currentFuncReturnType) {
    if (!stmt.expr) return;
    auto targetTy = checkExpr(*stmt.expr);
    if (!targetTy) return;

    ProvenanceSet targetProv = getExprProvenance(stmt.expr.get());
    if (stmt.expr->kind == ExprKind::Identifier) {
        targetProv.merge(getVarProvenance(static_cast<const IdentifierExpr&>(*stmt.expr).name));
    }

    if (targetTy->hasNonTrivialDestructor()) {
        if (stmt.expr->kind == ExprKind::Identifier) {
            auto& id = static_cast<IdentifierExpr&>(*stmt.expr);
            validateMoveVar(id.name, targetTy->isEnum() ? targetTy->enumName : targetTy->structName, stmt.loc);
        } else if (!isRValue(stmt.expr.get())) {
            diag_.report(stmt.loc, Severity::Error,
                         "cannot match resource-owning field or non-rvalue expression by value; move to a local variable first");
        }
    }

    if (!targetTy->isEnum() && !targetTy->isInteger() && !isStringViewType(targetTy)) {
        diag_.report(stmt.loc, Severity::Error,
                     "cannot match on non-enum, non-integer type '" + targetTy->toString() + "'");
        return;
    }

    auto savedAssigned = assignedStack_;
    auto savedMoved = movedStack_;
    auto savedUninitFields = uninitFieldsStack_;
    auto savedUninitArray = uninitArrayElementsStack_;

    struct ArmState {
        bool returns = false;
        decltype(assignedStack_) assigned;
        decltype(movedStack_) moved;
        decltype(uninitFieldsStack_) uninitFields;
        decltype(uninitArrayElementsStack_) uninitArray;
    };
    std::vector<ArmState> armStates;

    std::vector<bool> matchedVariants;
    if (targetTy->isEnum()) {
        matchedVariants.assign(targetTy->enumVariants.size(), false);
    }
    bool hasCatchAll = false;

    for (auto& c : stmt.cases) {
        if (hasCatchAll) {
            diag_.report(c.loc, Severity::Warning, "unreachable pattern in match: pattern appears after a wildcard or catch-all arm");
        }

        assignedStack_ = savedAssigned;
        movedStack_ = savedMoved;
        uninitFieldsStack_ = savedUninitFields;
        uninitArrayElementsStack_ = savedUninitArray;

        pushScope();
        syms_.pushScope();

        if (c.pattern.kind == MatchPatternKind::Wildcard) {
            if (!c.guard) hasCatchAll = true;
        } else if (c.pattern.kind == MatchPatternKind::Binding) {
            if (!c.guard) hasCatchAll = true;
            if (!c.pattern.bindings.empty()) {
                Symbol sym;
                sym.name = c.pattern.bindings[0];
                sym.type = targetTy;
                sym.isConst = false;
                sym.provenance = targetProv;
                sym.regionId = targetProv.primaryRegionId();
                sym.loc = c.pattern.loc;
                syms_.declare(c.pattern.bindings[0], std::move(sym));
                setVarProvenance(c.pattern.bindings[0], targetProv);
                markAssigned(c.pattern.bindings[0]);
            }
        } else if (c.pattern.kind == MatchPatternKind::Variant) {
            if (!targetTy->isEnum()) {
                diag_.report(c.pattern.loc, Severity::Error,
                             "variant pattern '" + c.pattern.variantName + "' cannot match integer type '" + targetTy->toString() + "'");
            } else {
                int varIdx = targetTy->getVariantIndex(c.pattern.variantName);
                if (varIdx < 0) {
                    diag_.report(c.pattern.loc, Severity::Error,
                                 "variant '" + c.pattern.variantName + "' is not a member of enum '" + targetTy->enumName + "'");
                } else {
                    if (matchedVariants[varIdx] && !c.guard) {
                        diag_.report(c.pattern.loc, Severity::Warning,
                                     "unreachable pattern: variant '" + c.pattern.variantName + "' has already been matched");
                    }
                    if (!c.guard) {
                        matchedVariants[varIdx] = true;
                    }
                    const auto& v = targetTy->enumVariants[varIdx];
                    if (c.pattern.bindings.size() != v.payloadTypes.size()) {
                        diag_.report(c.pattern.loc, Severity::Error,
                                     "variant pattern '" + c.pattern.variantName + "' binds " +
                                     std::to_string(c.pattern.bindings.size()) + " variables, but variant has " +
                                     std::to_string(v.payloadTypes.size()) + " payload fields");
                    } else {
                        for (size_t i = 0; i < c.pattern.bindings.size(); ++i) {
                            Symbol sym;
                            sym.name = c.pattern.bindings[i];
                            sym.type = v.payloadTypes[i];
                            sym.isConst = false;
                            sym.provenance = targetProv;
                            sym.regionId = targetProv.primaryRegionId();
                            sym.loc = c.pattern.loc;
                            syms_.declare(c.pattern.bindings[i], std::move(sym));
                            setVarProvenance(c.pattern.bindings[i], targetProv);
                            markAssigned(c.pattern.bindings[i]);
                        }
                    }
                }
            }
        } else if (c.pattern.kind == MatchPatternKind::Literal) {
            if (targetTy->isEnum()) {
                diag_.report(c.pattern.loc, Severity::Error,
                             "literal pattern cannot match enum type '" + targetTy->enumName + "'");
            } else if (c.pattern.literalExpr) {
                auto lTy = checkExpr(*c.pattern.literalExpr);
                bool ok = isStringViewType(targetTy) ? isStringViewType(lTy) : (lTy && lTy->isInteger());
                if (lTy && !ok) {
                    diag_.report(c.pattern.loc, Severity::Error, "literal pattern type mismatch with match target");
                }
            }
        }

        if (c.guard) {
            auto gTy = checkExpr(*c.guard);
            if (gTy && !gTy->isBool()) {
                diag_.report(c.guard->loc, Severity::Error,
                             "match guard condition must be of type 'bool', got " + gTy->toString());
            }
        }

        bool armReturns = false;
        if (c.body) {
            checkStmt(*c.body, currentFuncReturnType);
            armReturns = stmtAlwaysReturns(c.body.get());
        }

        syms_.popScope();
        popScope();

        ArmState st;
        st.returns = armReturns;
        st.assigned = assignedStack_;
        st.moved = movedStack_;
        st.uninitFields = uninitFieldsStack_;
        st.uninitArray = uninitArrayElementsStack_;
        armStates.push_back(std::move(st));
    }

    assignedStack_ = savedAssigned;
    movedStack_ = savedMoved;
    uninitFieldsStack_ = savedUninitFields;
    uninitArrayElementsStack_ = savedUninitArray;

    bool anyFallthrough = false;
    for (const auto& arm : armStates) {
        if (!arm.returns) { anyFallthrough = true; break; }
    }
    if (anyFallthrough) {
        for (size_t d = 0; d < assignedStack_.size(); ++d) {
            for (auto& [var, assigned] : assignedStack_[d]) {
                bool allAssigned = true;
                for (const auto& arm : armStates) {
                    if (arm.returns) continue;
                    bool inArm = (d < arm.assigned.size() && arm.assigned[d].count(var) && arm.assigned[d].at(var));
                    if (!inArm) { allAssigned = false; break; }
                }
                assigned = allAssigned;
            }
        }
        for (size_t d = 0; d < movedStack_.size(); ++d) {
            for (const auto& arm : armStates) {
                if (arm.returns || d >= arm.moved.size()) continue;
                for (const auto& [var, wasMoved] : arm.moved[d]) {
                    if (wasMoved) movedStack_[d][var] = true;
                }
            }
        }
        for (size_t d = 0; d < uninitFieldsStack_.size(); ++d) {
            std::unordered_map<std::string, std::unordered_set<std::string>> merged;
            for (const auto& arm : armStates) {
                if (arm.returns || d >= arm.uninitFields.size()) continue;
                for (const auto& [vn, fset] : arm.uninitFields[d]) {
                    merged[vn].insert(fset.begin(), fset.end());
                }
            }
            uninitFieldsStack_[d] = std::move(merged);
        }
        for (size_t d = 0; d < uninitArrayElementsStack_.size(); ++d) {
            std::unordered_map<std::string, std::unordered_set<int64_t>> merged;
            for (const auto& arm : armStates) {
                if (arm.returns || d >= arm.uninitArray.size()) continue;
                for (const auto& [vn, iset] : arm.uninitArray[d]) {
                    merged[vn].insert(iset.begin(), iset.end());
                }
            }
            uninitArrayElementsStack_[d] = std::move(merged);
        }
    }

    if (!hasCatchAll) {
        if (targetTy->isEnum()) {
            for (size_t i = 0; i < matchedVariants.size(); ++i) {
                if (!matchedVariants[i]) {
                    diag_.report(stmt.loc, Severity::Error,
                                 "non-exhaustive patterns in match: missing variant '" + targetTy->enumVariants[i].name + "'");
                }
            }
        } else {
            diag_.report(stmt.loc, Severity::Error,
                         "non-exhaustive patterns in match: integer match requires a wildcard '_' or binding arm");
        }
    }
}

// Statement checking.

// Computes per-variable last-use statement index within a single block and marks
// variables that must remain pinned until lexical scope exit (defer, lambda capture,
// address-taken, direct borrow-value alias/copy, or return-escaped borrows).
static void computeNllBlockLiveness(const std::vector<ast::StmtPtr>& stmts,
                                    std::unordered_map<std::string, size_t>& lastUse,
                                    std::unordered_set<std::string>& pinned) {
    struct Scanner {
        std::unordered_map<std::string, size_t>& lastUse;
        std::unordered_set<std::string>& pinned;
        size_t curIdx = 0;

        void recordUse(const std::string& name, bool pin) {
            if (name.empty()) return;
            auto it = lastUse.find(name);
            if (it == lastUse.end() || curIdx > it->second) {
                lastUse[name] = curIdx;
            }
            if (pin) pinned.insert(name);
        }

        void visitExpr(const ast::Expr* expr, bool inPinnedCtx, bool pinDirectIdent = false) {
            if (!expr) return;
            switch (expr->kind) {
                case ExprKind::Identifier:
                    recordUse(static_cast<const IdentifierExpr*>(expr)->name, inPinnedCtx || pinDirectIdent);
                    break;
                case ExprKind::Binary: {
                    auto& b = static_cast<const BinaryExpr&>(*expr);
                    visitExpr(b.lhs.get(), inPinnedCtx);
                    visitExpr(b.rhs.get(), inPinnedCtx);
                    break;
                }
                case ExprKind::Unary: {
                    auto& u = static_cast<const UnaryExpr&>(*expr);
                    if (u.op == UnaryOp::AddrOf) {
                        // Pin direct identifiers (&x) and deref-reborrows (&(*p)).
                        const ast::Expr* op = u.operand.get();
                        while (op && op->kind == ExprKind::Unary &&
                               static_cast<const UnaryExpr*>(op)->op == UnaryOp::Deref) {
                            op = static_cast<const UnaryExpr*>(op)->operand.get();
                        }
                        visitExpr(op, inPinnedCtx, /*pinDirectIdent=*/true);
                    } else {
                        visitExpr(u.operand.get(), inPinnedCtx);
                    }
                    break;
                }
                case ExprKind::Assign: {
                    auto& a = static_cast<const AssignExpr&>(*expr);
                    visitExpr(a.target.get(), inPinnedCtx);
                    // Pin a borrow identifier copied directly into another slot (e.g., q = p).
                    visitExpr(a.value.get(), inPinnedCtx, /*pinDirectIdent=*/true);
                    break;
                }
                case ExprKind::Call: {
                    auto& c = static_cast<const CallExpr&>(*expr);
                    for (const auto& arg : c.args) {
                        // Direct identifier arg could alias/escape; deref (*p) or index (s[i]) only reads.
                        visitExpr(arg.get(), inPinnedCtx, /*pinDirectIdent=*/true);
                    }
                    break;
                }
                case ExprKind::MethodCall: {
                    auto& mc = static_cast<const MethodCallExpr&>(*expr);
                    visitExpr(mc.object.get(), inPinnedCtx);
                    for (const auto& arg : mc.args) {
                        visitExpr(arg.get(), inPinnedCtx, /*pinDirectIdent=*/true);
                    }
                    break;
                }
                case ExprKind::Index: {
                    auto& idx = static_cast<const IndexExpr&>(*expr);
                    visitExpr(idx.array.get(), inPinnedCtx);
                    visitExpr(idx.index.get(), inPinnedCtx);
                    break;
                }
                case ExprKind::Field:
                    visitExpr(static_cast<const FieldExpr*>(expr)->object.get(), inPinnedCtx);
                    break;
                case ExprKind::Cast:
                    visitExpr(static_cast<const CastExpr*>(expr)->operand.get(), inPinnedCtx);
                    break;
                case ExprKind::ArrayInit: {
                    for (const auto& el : static_cast<const ArrayInitExpr*>(expr)->elements) {
                        visitExpr(el.get(), inPinnedCtx, /*pinDirectIdent=*/true);
                    }
                    break;
                }
                case ExprKind::CompoundInit: {
                    for (const auto& f : static_cast<const CompoundInitExpr*>(expr)->fields) {
                        visitExpr(f.value.get(), inPinnedCtx, /*pinDirectIdent=*/true);
                    }
                    break;
                }
                case ExprKind::Construct: {
                    for (const auto& arg : static_cast<const ConstructExpr*>(expr)->args) {
                        visitExpr(arg.get(), inPinnedCtx, /*pinDirectIdent=*/true);
                    }
                    break;
                }
                case ExprKind::Ternary: {
                    auto& t = static_cast<const TernaryExpr&>(*expr);
                    visitExpr(t.condition.get(), inPinnedCtx);
                    visitExpr(t.thenExpr.get(), inPinnedCtx);
                    visitExpr(t.elseExpr.get(), inPinnedCtx);
                    break;
                }
                case ExprKind::Tuple: {
                    for (const auto& el : static_cast<const TupleExpr*>(expr)->elements) {
                        visitExpr(el.get(), inPinnedCtx, /*pinDirectIdent=*/true);
                    }
                    break;
                }
                case ExprKind::TupleIndex:
                    visitExpr(static_cast<const TupleIndexExpr*>(expr)->tuple.get(), inPinnedCtx);
                    break;
                case ExprKind::Range: {
                    auto& r = static_cast<const RangeExpr&>(*expr);
                    visitExpr(r.start.get(), inPinnedCtx);
                    visitExpr(r.end.get(), inPinnedCtx);
                    break;
                }
                case ExprKind::Await:
                    visitExpr(static_cast<const AwaitExpr*>(expr)->operand.get(), /*inPinnedCtx=*/true);
                    break;
                case ExprKind::Try:
                    visitExpr(static_cast<const TryExpr*>(expr)->operand.get(), inPinnedCtx, /*pinDirectIdent=*/true);
                    break;
                case ExprKind::Lambda: {
                    auto& l = static_cast<const LambdaExpr&>(*expr);
                    if (l.exprBody) visitExpr(l.exprBody.get(), /*inPinnedCtx=*/true);
                    if (l.blockBody) visitStmt(l.blockBody.get(), /*inPinnedCtx=*/true);
                    break;
                }
                case ExprKind::Match: {
                    auto& m = static_cast<const MatchExpr&>(*expr);
                    visitExpr(m.expr.get(), inPinnedCtx);
                    for (const auto& c : m.cases) {
                        if (c.guard) visitExpr(c.guard.get(), inPinnedCtx);
                        if (c.body) visitStmt(c.body.get(), inPinnedCtx);
                    }
                    break;
                }
                default:
                    break;
            }
        }

        void visitStmt(const ast::Stmt* stmt, bool inPinnedCtx) {
            if (!stmt) return;
            switch (stmt->kind) {
                case StmtKind::Block:
                    for (const auto& s : static_cast<const BlockStmt*>(stmt)->stmts) {
                        visitStmt(s.get(), inPinnedCtx);
                    }
                    break;
                case StmtKind::VarDecl: {
                    auto& v = static_cast<const VarDeclStmt&>(*stmt);
                    if (v.initializer) visitExpr(v.initializer.get(), inPinnedCtx, /*pinDirectIdent=*/true);
                    break;
                }
                case StmtKind::DestructureVarDecl: {
                    auto& d = static_cast<const DestructureVarDeclStmt&>(*stmt);
                    if (d.initializer) visitExpr(d.initializer.get(), inPinnedCtx, /*pinDirectIdent=*/true);
                    break;
                }
                case StmtKind::Expr:
                    visitExpr(static_cast<const ExprStmt*>(stmt)->expr.get(), inPinnedCtx);
                    break;
                case StmtKind::If: {
                    auto& ifs = static_cast<const IfStmt&>(*stmt);
                    visitExpr(ifs.condition.get(), inPinnedCtx);
                    visitStmt(ifs.thenBlock.get(), inPinnedCtx);
                    visitStmt(ifs.elseBlock.get(), inPinnedCtx);
                    break;
                }
                case StmtKind::While: {
                    auto& w = static_cast<const WhileStmt&>(*stmt);
                    visitExpr(w.condition.get(), inPinnedCtx);
                    visitStmt(w.body.get(), inPinnedCtx);
                    break;
                }
                case StmtKind::For: {
                    auto& f = static_cast<const ForStmt&>(*stmt);
                    visitStmt(f.init.get(), inPinnedCtx);
                    visitExpr(f.condition.get(), inPinnedCtx);
                    visitExpr(f.increment.get(), inPinnedCtx);
                    visitStmt(f.body.get(), inPinnedCtx);
                    break;
                }
                case StmtKind::ParallelFor: {
                    auto& pf = static_cast<const ParallelForStmt&>(*stmt);
                    visitStmt(pf.init.get(), inPinnedCtx);
                    visitExpr(pf.condition.get(), inPinnedCtx);
                    visitExpr(pf.increment.get(), inPinnedCtx);
                    visitStmt(pf.body.get(), /*inPinnedCtx=*/true);
                    break;
                }
                case StmtKind::Return: {
                    auto& r = static_cast<const ReturnStmt&>(*stmt);
                    visitExpr(r.value.get(), inPinnedCtx, /*pinDirectIdent=*/true);
                    break;
                }
                case StmtKind::Defer: {
                    auto& d = static_cast<const DeferStmt&>(*stmt);
                    visitStmt(d.body.get(), /*inPinnedCtx=*/true);
                    break;
                }
                case StmtKind::Switch: {
                    auto& sw = static_cast<const SwitchStmt&>(*stmt);
                    visitExpr(sw.condition.get(), inPinnedCtx);
                    for (const auto& c : sw.cases) {
                        for (const auto& st : c.body) visitStmt(st.get(), inPinnedCtx);
                    }
                    break;
                }
                case StmtKind::Match: {
                    auto& ms = static_cast<const MatchStmt&>(*stmt);
                    visitExpr(ms.expr.get(), inPinnedCtx);
                    for (const auto& c : ms.cases) {
                        if (c.guard) visitExpr(c.guard.get(), inPinnedCtx);
                        visitStmt(c.body.get(), inPinnedCtx);
                    }
                    break;
                }
                case StmtKind::Region:
                    visitStmt(static_cast<const RegionStmt*>(stmt)->body.get(), /*inPinnedCtx=*/true);
                    break;
                case StmtKind::Spawn:
                    visitStmt(static_cast<const SpawnStmt*>(stmt)->body.get(), /*inPinnedCtx=*/true);
                    break;
                case StmtKind::TaskScope:
                    visitStmt(static_cast<const TaskScopeStmt*>(stmt)->body.get(), /*inPinnedCtx=*/true);
                    break;
                case StmtKind::Select: {
                    auto& sel = static_cast<const SelectStmt&>(*stmt);
                    for (const auto& c : sel.cases) {
                        visitExpr(c.condition.get(), /*inPinnedCtx=*/true);
                        for (const auto& st : c.body) visitStmt(st.get(), /*inPinnedCtx=*/true);
                    }
                    for (const auto& st : sel.defaultBody) visitStmt(st.get(), /*inPinnedCtx=*/true);
                    break;
                }
                default:
                    break;
            }
        }
    };

    Scanner scanner{lastUse, pinned, 0};
    for (size_t i = 0; i < stmts.size(); ++i) {
        scanner.curIdx = i;
        scanner.visitStmt(stmts[i].get(), /*inPinnedCtx=*/false);
    }
}

void TypeChecker::checkBlockStatements(std::vector<ast::StmtPtr>& stmts, const Type* currentFuncReturnType) {
    std::unordered_map<std::string, size_t> lastUse;
    std::unordered_set<std::string> pinned;
    computeNllBlockLiveness(stmts, lastUse, pinned);

    for (size_t i = 0; i < stmts.size(); ++i) {
        // Expire non-lexical borrows declared in THIS block frame whose last use
        // strictly precedes statement `i`. Outer-frame borrows (including loop-carried
        // borrows) are never expired here, preserving loop and nested-block soundness.
        if (!activeBorrowsStack_.empty()) {
            auto& curFrame = activeBorrowsStack_.back();
            curFrame.erase(std::remove_if(curFrame.begin(), curFrame.end(),
                [&](const ActiveBorrow& b) {
                    if (b.borrower.empty()) return false;
                    if (pinned.count(b.borrower)) return false;
                    auto sym = syms_.lookup(b.borrower);
                    if (!sym || !sym->type) return false;
                    // Only expire pure pointer/ref/slice locals; owning structs (e.g. JsonDocument)
                    // and closures remain live until release() or lexical scope exit.
                    if (!sym->type->isPointer() && !sym->type->isRef() && !sym->type->isArrayView()) {
                        return false;
                    }
                    // Only expire borrows that were actually used and whose last use precedes `i`;
                    // completely unused borrows stay lexically live so accidental alias declarations still diagnose.
                    auto it = lastUse.find(b.borrower);
                    return (it != lastUse.end()) && (it->second < i);
                }), curFrame.end());
        }
        checkStmt(*stmts[i], currentFuncReturnType);
    }
}

void TypeChecker::checkStmt(ast::Stmt& stmt, const Type* currentFuncReturnType) {
    if (++stmtDepth_ > MAX_STMT_DEPTH) {
        diag_.report(stmt.loc, Severity::Error,
                     "statement nesting depth exceeds maximum supported limit of " +
                     std::to_string(MAX_STMT_DEPTH));
        --stmtDepth_;
        return;
    }
    struct StmtDepthScope {
        int& d;
        ~StmtDepthScope() { --d; }
    } scope{stmtDepth_};

    currentFuncReturnType_ = currentFuncReturnType;
    switch (stmt.kind) {
        case StmtKind::Block: {
            auto& b = static_cast<BlockStmt&>(stmt);
            pushScope();
            syms_.pushScope();
            if (b.isUnsafe) enterUnsafeScope();
            checkBlockStatements(b.stmts, currentFuncReturnType);
            if (b.isUnsafe) exitUnsafeScope();
            syms_.popScope();
            popScope();
            break;
        }
        case StmtKind::VarDecl: {
            auto& v = static_cast<VarDeclStmt&>(stmt);
            bool isAuto = false;
            bool isConstAuto = false;
            bool isAutoRef = false;
            bool isConstAutoRef = false;

            if (v.type->kind == TypeNodeKind::Auto) {
                isAuto = true;
                isConstAuto = static_cast<const AutoTypeNode*>(v.type.get())->isConst || v.isConst;
            } else if (v.type->kind == TypeNodeKind::Reference) {
                auto& rt = static_cast<const ReferenceTypeNode&>(*v.type);
                if (rt.referentType && rt.referentType->kind == TypeNodeKind::Auto) {
                    isAutoRef = true;
                    isConstAutoRef = rt.isConst || static_cast<const AutoTypeNode*>(rt.referentType.get())->isConst || v.isConst;
                }
            }

            const Type* varTy = nullptr;
            const Type* elemTy = nullptr;
            bool preCheckedInit = false;
            const Type* preCheckedInitTy = nullptr;

            if (isAuto || isAutoRef) {
                if (!v.initializer) {
                    diag_.report(v.loc, Severity::Error,
                                 "variable declared with 'auto' must have an initializer");
                    return;
                }
                auto initTy = checkExpr(*v.initializer);
                preCheckedInit = true;
                preCheckedInitTy = initTy;
                if (!initTy || initTy->isVoid()) {
                    diag_.report(v.initializer->loc, Severity::Error,
                                 "cannot infer 'auto' type from void or invalid initializer");
                    return;
                }
                if (isAutoRef) {
                    elemTy = initTy->isRef() ? initTy->elementType : initTy;
                    varTy = tc_.getReference(elemTy, isConstAutoRef);
                    if (isConstAutoRef) v.isConst = true;
                } else {
                    elemTy = initTy->isRef() ? initTy->elementType : initTy;
                    varTy = elemTy;
                    if (isConstAuto) v.isConst = true;
                }
            } else {
                elemTy = resolveType(*v.type);
                varTy = elemTy;
                if (v.isConst && varTy && varTy->isReference() && !varTy->isConstRef) {
                    varTy = tc_.getReference(varTy->elementType, true, varTy->isRawPointer);
                }
            }

            if (elemTy && elemTy->isVoid()) {
                if (v.isArray) {
                    diag_.report(v.loc, Severity::Error, "cannot declare array of type 'void'");
                } else {
                    diag_.report(v.loc, Severity::Error, "variable '" + v.name + "' cannot be of type 'void'");
                }
                return;
            }

            if (v.isArray) {
                if (v.arraySize) {
                    // Fixed array T[N]
                    checkExpr(*v.arraySize);
                    auto eval = evalIntConstExpr(*v.arraySize);
                    if (!eval.isConst) {
                        diag_.report(v.arraySize->loc, Severity::Error,
                                     "variable-length arrays are not supported; array size must be a constant integer");
                        varTy = tc_.getArray(elemTy, 0, v.isConst);
                    } else if (eval.overflow) {
                        diag_.report(v.arraySize->loc, Severity::Error,
                                     "array size expression overflows 64-bit integer limit");
                        varTy = tc_.getArray(elemTy, 0, v.isConst);
                    } else if (eval.value < 0) {
                        diag_.report(v.arraySize->loc, Severity::Error,
                                     "array size cannot be negative (" + std::to_string(eval.value) + ")");
                        varTy = tc_.getArray(elemTy, 0, v.isConst);
                    } else {
                        int64_t size = eval.value;
                        int64_t elemSize = elemTy ? elemTy->size() : 4;
                        if (elemSize > 0 && size > (INT64_MAX / elemSize)) {
                            diag_.report(v.arraySize->loc, Severity::Error,
                                         "array total byte size overflows 64-bit integer limit (" +
                                         std::to_string(size) + " * " + std::to_string(elemSize) + " bytes)");
                        } else if (size * elemSize > 0x10000000000LL /* 1 TB */) {
                            diag_.report(v.arraySize->loc, Severity::Error,
                                         "array total size exceeds maximum supported allocation limit (" +
                                         std::to_string(size * elemSize) + " bytes)");
                        }
                        v.evaluatedArraySize = size;
                        varTy = tc_.getArray(elemTy, size, v.isConst);
                    }
                } else if (v.initializer) {
                    // Inferred array T[] = { ... } or T[] = arr
                    if (auto* aInit = dynamic_cast<ArrayInitExpr*>(v.initializer.get())) {
                        preCheckedInitTy = checkExpr(*v.initializer);
                        preCheckedInit = true;
                        int64_t count = static_cast<int64_t>(aInit->elements.size());
                        v.evaluatedArraySize = count;
                        varTy = tc_.getArray(elemTy, count, v.isConst);
                    } else {
                        preCheckedInitTy = checkExpr(*v.initializer);
                        preCheckedInit = true;
                        if (preCheckedInitTy && (preCheckedInitTy->isArray() || preCheckedInitTy->isArrayView())) {
                            if (elemTy && preCheckedInitTy->elementType && *elemTy != *preCheckedInitTy->elementType) {
                                diag_.report(v.loc, Severity::Error,
                                             "cannot initialize slice '" + elemTy->toString() + "[]' from '" +
                                             preCheckedInitTy->toString() + "'");
                            }
                            varTy = tc_.getArrayView(elemTy ? elemTy : preCheckedInitTy->elementType, v.isConst || preCheckedInitTy->isConst);
                        } else if (v.initializer->kind == ExprKind::StringLiteral) {
                            if (elemTy && *elemTy != *tc_.getU8() && *elemTy != *tc_.getI8()) {
                                diag_.report(v.loc, Severity::Error,
                                             "cannot initialize slice '" + elemTy->toString() + "[]' with string literal");
                            }
                            varTy = tc_.getArrayView(elemTy ? elemTy : tc_.getU8(), true);
                        } else {
                            diag_.report(v.loc, Severity::Error,
                                         "unsized array declaration initializer must be an array initializer");
                            varTy = tc_.getArray(elemTy, 0, v.isConst);
                        }
                    }
                } else {
                    diag_.report(v.loc, Severity::Error,
                                 "unsized array declaration must have an initializer");
                    varTy = tc_.getArray(elemTy, 0, v.isConst);
                }

                if (v.initializer) {
                    if (auto* initExpr = dynamic_cast<ArrayInitExpr*>(v.initializer.get())) {
                        if (varTy->arraySize >= 0 && static_cast<int64_t>(initExpr->elements.size()) > varTy->arraySize) {
                            diag_.report(v.initializer->loc, Severity::Error,
                                         "excess elements in array initializer: expected at most " +
                                         std::to_string(varTy->arraySize) + ", got " +
                                         std::to_string(initExpr->elements.size()));
                        }
                    }
                }
            }

            bool isInitialized = false;
            const Type* initTy = nullptr;
            std::optional<std::unordered_set<std::string>> copiedUninitFields;
            if (v.initializer) {
                if (varTy->hasNonTrivialDestructor() && !varTy->isReference() && !isRValue(v.initializer.get())) {
                    std::string typeName = varTy->isEnum() ? varTy->enumName : varTy->structName;
                    std::string srcName = (v.initializer->kind == ExprKind::Identifier) ? static_cast<IdentifierExpr&>(*v.initializer).name : "value";
                    diag_.report(v.loc, Severity::Error,
                                 "cannot copy resource-owning class '" + typeName + "'; use 'move(" + srcName + ")' to transfer ownership");
                }
                if (varTy->isRecord() && !varTy->structFields.empty() && v.initializer->kind == ExprKind::Identifier) {
                    const auto& srcName = static_cast<const IdentifierExpr&>(*v.initializer).name;
                    for (auto it = uninitFieldsStack_.rbegin(); it != uninitFieldsStack_.rend(); ++it) {
                        auto found = it->find(srcName);
                        if (found != it->end() && !found->second.empty()) {
                            if (found->second.size() >= varTy->structFields.size()) {
                                diag_.report(v.initializer->loc, Severity::Error,
                                             "cannot copy struct '" + srcName + "' with uninitialized field '" + *found->second.begin() + "'");
                            } else {
                                copiedUninitFields = found->second;
                            }
                            break;
                        }
                    }
                }
                if (varTy->isStruct() && v.initializer->kind == ExprKind::CompoundInit) {
                    auto& cie = static_cast<CompoundInitExpr&>(*v.initializer);
                    if (!cie.type) {
                        setExprType(&cie, varTy);
                    }
                }
                initTy = preCheckedInit ? preCheckedInitTy : checkExpr(*v.initializer);
                if (varTy->isEnum() && initTy) {
                    adaptOptionOrResultExpr(v.initializer.get(), initTy, varTy);
                }
                bool canInit = initTy && initTy->isImplicitlyConvertibleTo(*varTy);
                if (!canInit && varTy->isArray() && initTy && initTy->isArrayView() && *varTy->elementType == *initTy->elementType) {
                    canInit = true;
                }
                if (!canInit && varTy->isSlab() && v.initializer->kind == ExprKind::Construct) {
                    canInit = true;
                }
                if (!canInit && varTy->isPointer() && v.initializer->kind == ExprKind::IntLiteral &&
                    static_cast<IntLiteralExpr&>(*v.initializer).value == 0) {
                    canInit = true;
                }
                if (!canInit) {
                    diag_.report(v.initializer->loc, Severity::Error,
                                 "cannot initialize " + varTy->toString() +
                                 " with " + (initTy ? initTy->toString() : "unknown"));
                }
                isInitialized = true;
            }

            // Reference checking
            if (varTy->isReference()) {
                if (!v.initializer) {
                    if (varTy->isRef()) {
                        diag_.report(v.loc, Severity::Error,
                                     "reference variable '" + v.name + "' must be initialized");
                    }
                } else if (varTy->isRef() && !varTy->isConstRef) {
                    bool isDirectRef = initTy && initTy->isReference();
                    bool isLValue = isDirectRef ||
                                     v.initializer->kind == ExprKind::Identifier ||
                                     v.initializer->kind == ExprKind::Field ||
                                     v.initializer->kind == ExprKind::Index ||
                                     v.initializer->kind == ExprKind::TupleIndex ||
                                     (v.initializer->kind == ExprKind::Unary && static_cast<const UnaryExpr&>(*v.initializer).op == UnaryOp::Deref);
                    if (!isLValue) {
                        diag_.report(v.initializer->loc, Severity::Error,
                                     "cannot bind non-const reference '" + v.name + "' to an rvalue/temporary");
                    } else if (!isDirectRef && isExprConstLValue(v.initializer.get())) {
                        diag_.report(v.initializer->loc, Severity::Error,
                                     "cannot bind mutable reference '" + v.name + "' to const value");
                    } else if (isDirectRef && initTy->isConstRef) {
                        diag_.report(v.initializer->loc, Severity::Error,
                                     "cannot bind mutable reference '" + v.name + "' to const value");
                    }
                }
                std::string tStr, rTarget;
                if (v.initializer) {
                    if (v.initializer->kind == ExprKind::Unary &&
                        static_cast<UnaryExpr&>(*v.initializer).op == UnaryOp::AddrOf) {
                        auto& un = static_cast<UnaryExpr&>(*v.initializer);
                        std::tie(tStr, rTarget) = extractBorrowTargetImpl(un.operand.get(), syms_, &activeBorrowsStack_);
                    } else if (v.initializer->kind == ExprKind::Identifier) {
                        auto srcName = static_cast<IdentifierExpr&>(*v.initializer).name;
                        for (const auto& frame : activeBorrowsStack_) {
                            for (const auto& b : frame) {
                                if (b.borrower == srcName) {
                                    tStr = b.target;
                                    rTarget = b.rootTarget;
                                    break;
                                }
                            }
                            if (!tStr.empty()) break;
                        }
                        if (tStr.empty()) {
                            tStr = srcName;
                            rTarget = srcName;
                        }
                    }
                }
                if (tStr.empty() && v.initializer && !(varTy->isPointer() && v.initializer->kind == ExprKind::Binary)) {
                    ProvenanceSet initProv = getExprProvenance(v.initializer.get());
                    for (const auto& o : initProv.origins) {
                        if ((o.kind == ProvenanceKind::LocalStack || o.kind == ProvenanceKind::ParameterBorrow) &&
                            !o.detail.empty()) {
                            tStr = o.detail;
                            rTarget = o.detail;
                            break;
                        }
                    }
                }
                if (!tStr.empty()) {
                    registerBorrow(v.name, tStr, rTarget, !varTy->isConstRef, syms_.depth(), v.loc);
                }
                if (v.initializer && v.initializer->kind == ExprKind::Index) {
                    auto& idx = static_cast<IndexExpr&>(*v.initializer);
                    auto arrTy = getExprType(idx.array.get());
                    if (arrTy && arrTy->isArray() && arrTy->elementType && arrTy->elementType->isRecord()) {
                        if (arrTy->elementType->layoutDirective == 2 /* Scan / SoA */) {
                            diag_.report(v.initializer->loc, Severity::Error,
                                         "cannot take address of element in Structure-of-Arrays (@layout(scan)) storage; logical elements are not stored contiguously");
                        }
                    }
                }
            }

            // Record default construction checking
            if (varTy->isRecord() && !v.initializer) {
                if (varTy->isAbstract) {
                    diag_.report(v.loc, Severity::Error,
                                 "cannot instantiate abstract class '" + varTy->structName +
                                 "' with pure virtual methods");
                } else if (!varTy->constructors.empty()) {
                    bool hasDefaultCtor = false;
                    for (const auto& ctor : varTy->constructors) {
                        if (ctor.paramTypes.empty()) {
                            hasDefaultCtor = true;
                            if (!canAccessMember(varTy->structName, ctor.access)) {
                                diag_.report(v.loc, Severity::Error,
                                             "cannot call " + std::string(ctor.access == 1 ? "private" : "protected") +
                                             " default constructor of class '" + varTy->structName + "'");
                            }
                            break;
                        }
                    }
                    if (!hasDefaultCtor) {
                        diag_.report(v.loc, Severity::Error,
                                     "class '" + varTy->structName + "' does not provide a default constructor");
                    }
                }
            }

            if (!v.initializer && varTy->isRecord() && varTy->constructors.empty() && currentRegionId() == 0) {
                if (!uninitFieldsStack_.empty()) {
                    auto& set = uninitFieldsStack_.back()[v.name];
                    for (const auto& f : varTy->structFields) {
                        set.insert(f.name);
                    }
                }
            } else if (copiedUninitFields && !uninitFieldsStack_.empty()) {
                uninitFieldsStack_.back()[v.name] = std::move(*copiedUninitFields);
            }

            if (v.isArray && !v.initializer && varTy->arraySize > 0 && currentRegionId() == 0) {
                if (!uninitArrayElementsStack_.empty()) {
                    auto& set = uninitArrayElementsStack_.back()[v.name];
                    if (varTy->arraySize <= 256) {
                        for (int64_t i = 0; i < varTy->arraySize; ++i) {
                            set.insert(i);
                        }
                    } else {
                        set.insert(-1);
                    }
                }
            }

            if (v.isArray || varTy->isStruct()) {
                isInitialized = true;
            }
            if (varTy->isSlab()) {
                isInitialized = true;
            }

            if (!assignedStack_.empty()) {
                assignedStack_.back()[v.name] = isInitialized;
            }
            if (!movedStack_.empty()) {
                movedStack_.back()[v.name] = false;
            }

            std::optional<int64_t> localConstVal;
            if (v.isConst && v.initializer && varTy && varTy->isInteger()) {
                auto eval = evalIntConstExpr(*v.initializer);
                if (eval.divByZero) {
                    diag_.report(v.initializer->loc, Severity::Error,
                                 "division or modulo by zero in constant expression");
                } else if (eval.overflow) {
                    diag_.report(v.initializer->loc, Severity::Error,
                                 "integer overflow in constant expression");
                } else if (eval.isConst) {
                    localConstVal = eval.value;
                }
            }

            uint64_t curRid = currentRegionId();
            if (curRid > 0) {
                if (v.isArray || varTy->isArray() || varTy->isRecord()) {
                    if (elemTy && elemTy->isRecord() && elemTy->layoutDirective == 2 /* Scan / SoA */) {
                        diag_.report(v.loc, Severity::Error,
                                     "region allocation does not support @layout(scan) SoA arrays in v0.5.1; use contiguous Array-of-Structures or stack allocation");
                    }
                }
            }

            ProvenanceSet symProv;
            uint64_t symRid = 0;
            if (curRid > 0 && (v.isArray || varTy->isArray() || varTy->isRecord())) {
                symRid = curRid;
                symProv = ProvenanceSet(ProvenanceKind::LocalRegion, curRid);
            } else {
                if (curRid == 0 && (v.isArray || varTy->isArray()) && varTy->isArray()) {
                    symProv.add(ProvenanceOrigin{ProvenanceKind::LocalStack, syms_.depth(), v.name});
                }
                if (v.initializer && (varTy->isReference() || varTy->isArrayView() || varTy->isArray() ||
                                      varTy->isRecord() || varTy->isFunction() || varTy->isTuple() ||
                                      varTy->isEnum() || varTy->isTask() || varTy->canContainBorrow())) {
                    symProv.merge(getExprProvenance(v.initializer.get()));
                    uint64_t initRid = getExprRegionProvenance(v.initializer.get());
                    if (initRid > 0) symProv.add(ProvenanceOrigin{ProvenanceKind::LocalRegion, initRid, ""});
                    std::string reason;
                    if (!canAssignProvenance(symProv, curRid, /*isDestGlobal=*/false, reason)) {
                        diag_.report(v.loc, Severity::Error,
                                     "cannot bind outer reference to region-backed storage");
                    }
                    symRid = symProv.primaryRegionId();
                }
            }

            setVarDeclType(&v, varTy);

            Symbol sym{
                .name        = v.name,
                .type        = varTy,
                .isConst     = v.isConst || varTy->isConst,
                .isFunction  = false,
                .isParameter = false,
                .regionId    = symRid,
                .provenance  = symProv,
                .constIntValue = localConstVal,
                .loc         = v.loc,
            };
            if (!syms_.declare(v.name, std::move(sym))) {
                diag_.report(v.loc, Severity::Error,
                             "redefinition of variable '" + v.name + "'");
            }

            setVarProvenance(v.name, symProv);
            if (parallelLoopScopeDepth_ > 0 && varTy && varTy->isArrayView() &&
                v.initializer && v.initializer->kind == ExprKind::Index) {
                auto& ix = static_cast<const IndexExpr&>(*v.initializer);
                if (ix.array && ix.array->kind == ExprKind::Identifier &&
                    isDisjointParallelSliceRange(ix.index.get())) {
                    parallelLoopDisjointSliceRoot_[v.name] =
                        static_cast<const IdentifierExpr*>(ix.array.get())->name;
                }
            }

            if (v.initializer && !varTy->isReference()) {
                registerBorrowsInInitializer(v.name, varTy, v.initializer.get(), syms_.depth(), v.loc);
            }

            if (varTy && varTy->isFunction()) {
                if (v.initializer && v.initializer->kind == ExprKind::Lambda) {
                    auto* caps = getLambdaCaptures(static_cast<const LambdaExpr*>(v.initializer.get()));
                    if (caps) {
                        for (const auto& cap : *caps) {
                            registerBorrow(v.name, cap.name, cap.name, cap.isMutable, syms_.depth(), v.loc);
                        }
                    }
                } else if (!symProv.empty()) {
                    for (const auto& o : symProv.origins) {
                        if (o.kind == ProvenanceKind::LocalStack && !o.detail.empty()) {
                            registerBorrow(v.name, o.detail, o.detail, true, syms_.depth(), v.loc);
                        }
                    }
                }
            }

            MemoryReportEntry rep;
            rep.name = v.name;
            rep.typeName = varTy ? varTy->toString() : "unknown";
            rep.size = varTy ? varTy->size() : 0;
            rep.align = varTy ? varTy->alignment() : 0;
            if (symRid > 0) {
                rep.storageClass = "Region";
                rep.storageRegion = "r" + std::to_string(symRid);
                rep.lifetime = "Region(r" + std::to_string(symRid) + ")";
                rep.dtorKind = (varTy && varTy->hasNonTrivialDestructor()) ? "Sparse Sidecar" : "None";
            } else {
                rep.storageClass = "Stack";
                rep.storageRegion = "-";
                rep.lifetime = "Lexical";
                rep.dtorKind = (varTy && varTy->hasNonTrivialDestructor()) ? "Direct RAII" : "None";
            }
            rep.hasNonTrivialDestructor = varTy ? varTy->hasNonTrivialDestructor() : false;
            rep.requiresSidecar = (symRid > 0) && rep.hasNonTrivialDestructor;
            rep.containsReferencesOrViews = varTy ? varTy->canContainBorrow() : false;
            rep.hasExternalBorrow = false;
            for (const auto& orig : symProv.origins) {
                if (orig.isBorrow() || (orig.isRegion() && orig.identity != symRid)) {
                    rep.hasExternalBorrow = true;
                    break;
                }
            }
            // Disentangle storage provenance from reference-containing types
            rep.containsBorrows = rep.containsReferencesOrViews || rep.hasExternalBorrow;
            rep.payloadContribution = rep.size;
            memoryReport_.push_back(std::move(rep));

            if (v.initializer && v.initializer->kind == ExprKind::CompoundInit && varTy->isRecord()) {
                auto& cInit = static_cast<CompoundInitExpr&>(*v.initializer);
                for (size_t i = 0; i < cInit.fields.size(); ++i) {
                    auto& f = cInit.fields[i];
                    std::string fName = f.fieldName;
                    if (fName.empty() && i < varTy->structFields.size()) {
                        fName = varTy->structFields[i].name;
                    }
                    if (!fName.empty()) {
                        ProvenanceSet fProv = getExprProvenance(f.value.get());
                        if (!fProv.empty()) {
                            setFieldProvenance(v.name, fName, fProv);
                        }
                    }
                }
            }
            break;
        }
        case StmtKind::DestructureVarDecl: {
            auto& ds = static_cast<DestructureVarDeclStmt&>(stmt);
            if (!ds.initializer) {
                diag_.report(ds.loc, Severity::Error, "destructuring declaration requires an initializer");
                break;
            }
            auto initTy = checkExpr(*ds.initializer);
            if (initTy && initTy->isReference()) initTy = initTy->elementType;
            if (!initTy || !initTy->isTuple()) {
                diag_.report(ds.loc, Severity::Error,
                    "cannot destructure non-tuple type '" + (initTy ? initTy->toString() : "unknown") + "'");
                break;
            }
            if (initTy->hasNonTrivialDestructor()) {
                if (ds.initializer->kind == ExprKind::Identifier) {
                    validateMoveVar(static_cast<IdentifierExpr&>(*ds.initializer).name, initTy->toString(), ds.loc);
                } else if (!isRValue(ds.initializer.get())) {
                    diag_.report(ds.loc, Severity::Error,
                                 "cannot destructure non-rvalue tuple containing resource-owning elements; use 'move(...)'");
                }
            }
            if (ds.names.size() != initTy->tupleElements.size()) {
                diag_.report(ds.loc, Severity::Error,
                    "destructuring arity mismatch: tuple has " + std::to_string(initTy->tupleElements.size()) +
                    " elements, but " + std::to_string(ds.names.size()) + " variables were provided");
                break;
            }
            ProvenanceSet initProv = getExprProvenance(ds.initializer.get());
            for (size_t i = 0; i < ds.names.size(); ++i) {
                const auto* elemTy = initTy->tupleElements[i];
                if (i < ds.types.size() && ds.types[i]) {
                    auto explicitTy = resolveType(*ds.types[i]);
                    if (explicitTy && elemTy && !elemTy->isImplicitlyConvertibleTo(*explicitTy)) {
                        diag_.report(ds.loc, Severity::Error,
                                     "type mismatch in destructuring for '" + ds.names[i] +
                                     "': expected " + explicitTy->toString() + ", got " + elemTy->toString());
                    }
                    if (explicitTy) elemTy = explicitTy;
                }
                destructureTypes_[&ds].push_back(elemTy);
                Symbol sym{
                    .name        = ds.names[i],
                    .type        = elemTy,
                    .isConst     = ds.isConst || elemTy->isConst,
                    .isFunction  = false,
                    .isParameter = false,
                    .regionId    = initProv.primaryRegionId(),
                    .provenance  = initProv,
                    .loc         = ds.loc,
                };
                if (!syms_.declare(ds.names[i], std::move(sym))) {
                    diag_.report(ds.loc, Severity::Error,
                                 "redefinition of variable '" + ds.names[i] + "'");
                }
                setVarProvenance(ds.names[i], initProv);
                markAssigned(ds.names[i]);
                if (!movedStack_.empty()) {
                    movedStack_.back()[ds.names[i]] = false;
                }
            }
            break;
        }
        case StmtKind::Expr: {
            auto& e = static_cast<ExprStmt&>(stmt);
            if (e.expr) checkExpr(*e.expr);
            break;
        }
        case StmtKind::Return: {
            auto& r = static_cast<ReturnStmt&>(stmt);
            if (r.value) {
                auto valTy = checkExpr(*r.value);
                if (!activeLambdaStack_.empty()) {
                    auto& lctx = activeLambdaStack_.back();
                    if (!currentFuncReturnType && !lctx.inferredReturnType) {
                        lctx.inferredReturnType = valTy;
                    } else if (!currentFuncReturnType && lctx.inferredReturnType && valTy) {
                        if (*valTy != *lctx.inferredReturnType && !valTy->isImplicitlyConvertibleTo(*lctx.inferredReturnType)) {
                            if (lctx.inferredReturnType->isNumeric() && valTy->isNumeric()) {
                                lctx.inferredReturnType = tc_.getCommonArithmeticType(lctx.inferredReturnType, valTy);
                            } else if (lctx.inferredReturnType->isImplicitlyConvertibleTo(*valTy)) {
                                lctx.inferredReturnType = valTy;
                            } else {
                                diag_.report(r.loc, Severity::Error,
                                             "lambda return type mismatch: expected " +
                                             lctx.inferredReturnType->toString() + ", got " + valTy->toString());
                            }
                        }
                    }
                }
                if (currentFuncReturnType && currentFuncReturnType->isEnum() && valTy) {
                    adaptOptionOrResultExpr(r.value.get(), valTy, currentFuncReturnType);
                }
                if (valTy && valTy->hasNonTrivialDestructor() && (!currentFuncReturnType || !currentFuncReturnType->isReference())) {
                    if (r.value->kind == ExprKind::Identifier) {
                        auto& id = static_cast<IdentifierExpr&>(*r.value);
                        validateMoveVar(id.name, valTy->isEnum() ? valTy->enumName : valTy->structName, r.loc);
                    } else if (!isRValue(r.value.get())) {
                        diag_.report(r.loc, Severity::Error,
                                     "cannot return non-owned resource expression by value; move to a local or return by reference");
                    }
                }
                if (r.value->kind == ExprKind::Identifier && valTy && valTy->isRecord() && !valTy->structFields.empty() &&
                    (!currentFuncReturnType || !currentFuncReturnType->isReference())) {
                    const auto& idName = static_cast<IdentifierExpr&>(*r.value).name;
                    for (auto it = uninitFieldsStack_.rbegin(); it != uninitFieldsStack_.rend(); ++it) {
                        auto found = it->find(idName);
                        if (found != it->end() && found->second.size() >= valTy->structFields.size()) {
                            diag_.report(r.value->loc, Severity::Error,
                                         "cannot return struct '" + idName + "' with uninitialized field '" + *found->second.begin() + "'");
                            break;
                        }
                    }
                }
                if (currentFuncReturnType && currentFuncReturnType->isReference()) {
                    if (currentFuncReturnType->isRef() && !currentFuncReturnType->isConstRef &&
                        isExprConstLValue(r.value.get())) {
                        diag_.report(r.value->loc, Severity::Error,
                                     "cannot return const value as mutable reference");
                    }
                    std::string rootName;
                    if (r.value->kind == ExprKind::Identifier) {
                        rootName = static_cast<IdentifierExpr&>(*r.value).name;
                    } else if (r.value->kind == ExprKind::Field || r.value->kind == ExprKind::Index ||
                               r.value->kind == ExprKind::TupleIndex) {
                        const ast::Expr* cur = r.value.get();
                        while (cur) {
                            if (cur->kind == ExprKind::Field) cur = static_cast<const FieldExpr*>(cur)->object.get();
                            else if (cur->kind == ExprKind::Index) cur = static_cast<const IndexExpr*>(cur)->array.get();
                            else if (cur->kind == ExprKind::TupleIndex) cur = static_cast<const TupleIndexExpr*>(cur)->tuple.get();
                            else break;
                        }
                        if (cur && cur->kind == ExprKind::Identifier) {
                            rootName = static_cast<const IdentifierExpr*>(cur)->name;
                        }
                    }
                    if (!rootName.empty()) {
                        auto sym = syms_.lookup(rootName);
                        if (sym && !sym->isGlobal && !sym->isParameter) {
                            diag_.report(r.value->loc, Severity::Error,
                                         "cannot return reference to local variable '" + rootName + "'");
                        } else if (sym && sym->isParameter && sym->type && !sym->type->isReference()) {
                            diag_.report(r.value->loc, Severity::Error,
                                         "cannot return reference to by-value parameter '" + rootName + "'");
                        }
                    }
                }
                ProvenanceSet valProv = getExprProvenance(r.value.get());
                if (valProv.empty()) {
                    uint64_t oldRid = getExprRegionProvenance(r.value.get());
                    if (oldRid > 0) valProv = ProvenanceSet(ProvenanceKind::LocalRegion, oldRid);
                }
                auto needsEscapeCheck = [](const Type* t) {
                    return t && (t->isReference() || t->isArrayView() || t->isArray() ||
                                 t->isFunction() || t->isTuple() || t->isEnum() ||
                                 t->isTask() || t->canContainBorrow());
                };
                bool retIsRefOrView = needsEscapeCheck(currentFuncReturnType) || needsEscapeCheck(valTy);
                if (retIsRefOrView) {
                    ProvenanceSet retProv = valProv;
                    if (r.value->kind == ExprKind::Identifier) {
                        auto& id = static_cast<IdentifierExpr&>(*r.value);
                        retProv.merge(getVarProvenance(id.name));
                    } else if (r.value->kind == ExprKind::Index) {
                        auto& idx = static_cast<IndexExpr&>(*r.value);
                        retProv.merge(getExprProvenance(idx.array.get()));
                    } else if (r.value->kind == ExprKind::Field) {
                        auto& fe = static_cast<FieldExpr&>(*r.value);
                        retProv.merge(getExprProvenance(fe.object.get()));
                    }
                    auto lval = resolveLValuePath(r.value.get());
                    if (lval.isValid && lval.bindingId > 0) {
                        retProv.merge(getVarProvenance(lval.bindingId));
                        auto it = bindingFieldProvenance_.find(lval.bindingId);
                        if (it != bindingFieldProvenance_.end()) {
                            for (const auto& [fp, fprov] : it->second) {
                                retProv.merge(fprov);
                            }
                        }
                    }
                    if (retProv.hasRegion()) {
                        diag_.report(r.loc, Severity::Error,
                                     "cannot return reference or view to local region-backed storage");
                    }
                    if (retProv.hasLocalStack()) {
                        std::string varName;
                        for (const auto& o : retProv.origins) {
                            if (o.isStack()) { varName = o.detail; break; }
                        }
                        if (valTy && valTy->isFunction()) {
                            diag_.report(r.loc, Severity::Error,
                                         "cannot return closure capturing local variable '" + varName + "'");
                        } else if (valTy && valTy->isRecord()) {
                            diag_.report(r.loc, Severity::Error,
                                         "cannot return struct containing pointer or reference to local stack variable '" + varName + "'");
                        } else {
                            diag_.report(r.loc, Severity::Error,
                                         "cannot return pointer or reference to local stack variable '" + varName + "'");
                        }
                    }
                    setExprProvenance(r.value.get(), retProv);
                }
                if (currentFuncReturnType && currentFuncReturnType->isVoid()) {
                    diag_.report(r.loc, Severity::Error,
                                 "void function should not return a value");
                } else if (valTy && currentFuncReturnType) {
                    bool isNullToPtr = currentFuncReturnType->isPointer() &&
                                       r.value->kind == ExprKind::IntLiteral &&
                                       static_cast<const IntLiteralExpr*>(r.value.get())->value == 0;
                    if (!isNullToPtr && !valTy->isImplicitlyConvertibleTo(*currentFuncReturnType)) {
                        diag_.report(r.loc, Severity::Error,
                                     "return type mismatch: expected " +
                                     currentFuncReturnType->toString() + ", got " +
                                     valTy->toString());
                    }
                }
            } else {
                if (!activeLambdaStack_.empty() && !currentFuncReturnType) {
                    auto& lctx = activeLambdaStack_.back();
                    if (!lctx.inferredReturnType) lctx.inferredReturnType = tc_.getVoid();
                    else if (!lctx.inferredReturnType->isVoid()) {
                        diag_.report(r.loc, Severity::Error,
                                     "lambda return type mismatch: expected " +
                                     lctx.inferredReturnType->toString() + ", got void");
                    }
                }
                if (currentFuncReturnType && !currentFuncReturnType->isVoid()) {
                    diag_.report(r.loc, Severity::Error,
                                 "non-void function must return a value");
                }
            }
            break;
        }
        case StmtKind::If: {
            auto& i = static_cast<IfStmt&>(stmt);
            auto condTy = checkExpr(*i.condition);
            if (condTy && !condTy->isBool() && !condTy->isInteger()) {
                diag_.report(i.condition->loc, Severity::Error,
                             "if condition must be bool or integer");
            }

            auto beforeStack = assignedStack_;
            auto beforeMoved = movedStack_;
            auto beforeUninitFields = uninitFieldsStack_;
            auto beforeUninitArray = uninitArrayElementsStack_;

            checkStmt(*i.thenBlock, currentFuncReturnType);
            bool thenReturns = stmtAlwaysReturns(i.thenBlock.get());
            auto thenStack = assignedStack_;
            auto thenMoved = movedStack_;
            auto thenUninitFields = uninitFieldsStack_;
            auto thenUninitArray = uninitArrayElementsStack_;

            if (i.elseBlock) {
                assignedStack_ = beforeStack;
                movedStack_ = beforeMoved;
                uninitFieldsStack_ = beforeUninitFields;
                uninitArrayElementsStack_ = beforeUninitArray;
                checkStmt(*i.elseBlock, currentFuncReturnType);
                bool elseReturns = stmtAlwaysReturns(i.elseBlock.get());
                auto elseStack = assignedStack_;
                auto elseMoved = movedStack_;
                auto elseUninitFields = uninitFieldsStack_;
                auto elseUninitArray = uninitArrayElementsStack_;

                assignedStack_ = beforeStack;
                movedStack_ = beforeMoved;
                uninitFieldsStack_ = beforeUninitFields;
                uninitArrayElementsStack_ = beforeUninitArray;

                if (thenReturns && !elseReturns) {
                    assignedStack_ = elseStack;
                    movedStack_ = elseMoved;
                    uninitFieldsStack_ = elseUninitFields;
                    uninitArrayElementsStack_ = elseUninitArray;
                } else if (!thenReturns && elseReturns) {
                    assignedStack_ = thenStack;
                    movedStack_ = thenMoved;
                    uninitFieldsStack_ = thenUninitFields;
                    uninitArrayElementsStack_ = thenUninitArray;
                } else if (!thenReturns && !elseReturns) {
                    for (size_t depth = 0; depth < assignedStack_.size(); ++depth) {
                        for (auto& [var, assigned] : assignedStack_[depth]) {
                            bool inThen = (depth < thenStack.size() && thenStack[depth].count(var) && thenStack[depth].at(var));
                            bool inElse = (depth < elseStack.size() && elseStack[depth].count(var) && elseStack[depth].at(var));
                            assigned = inThen && inElse;
                        }
                    }
                    for (size_t depth = 0; depth < movedStack_.size(); ++depth) {
                        if (depth < thenMoved.size()) {
                            for (const auto& [var, wasMoved] : thenMoved[depth]) {
                                if (wasMoved) movedStack_[depth][var] = true;
                            }
                        }
                        if (depth < elseMoved.size()) {
                            for (const auto& [var, wasMoved] : elseMoved[depth]) {
                                if (wasMoved) movedStack_[depth][var] = true;
                            }
                        }
                    }
                    for (size_t depth = 0; depth < uninitFieldsStack_.size(); ++depth) {
                        std::unordered_map<std::string, std::unordered_set<std::string>> merged;
                        if (depth < thenUninitFields.size()) {
                            for (const auto& [vn, fset] : thenUninitFields[depth]) merged[vn].insert(fset.begin(), fset.end());
                        }
                        if (depth < elseUninitFields.size()) {
                            for (const auto& [vn, fset] : elseUninitFields[depth]) merged[vn].insert(fset.begin(), fset.end());
                        }
                        uninitFieldsStack_[depth] = std::move(merged);
                    }
                    for (size_t depth = 0; depth < uninitArrayElementsStack_.size(); ++depth) {
                        std::unordered_map<std::string, std::unordered_set<int64_t>> merged;
                        if (depth < thenUninitArray.size()) {
                            for (const auto& [vn, iset] : thenUninitArray[depth]) merged[vn].insert(iset.begin(), iset.end());
                        }
                        if (depth < elseUninitArray.size()) {
                            for (const auto& [vn, iset] : elseUninitArray[depth]) merged[vn].insert(iset.begin(), iset.end());
                        }
                        uninitArrayElementsStack_[depth] = std::move(merged);
                    }
                }
            } else {
                assignedStack_ = beforeStack;
                movedStack_ = beforeMoved;
                uninitFieldsStack_ = beforeUninitFields;
                uninitArrayElementsStack_ = beforeUninitArray;
                if (!thenReturns) {
                    for (size_t depth = 0; depth < assignedStack_.size(); ++depth) {
                        for (auto& [var, assigned] : assignedStack_[depth]) {
                            bool inThen = (depth < thenStack.size() && thenStack[depth].count(var) && thenStack[depth].at(var));
                            if (assigned && !inThen) {
                                assigned = false;
                            }
                        }
                    }
                    for (size_t depth = 0; depth < movedStack_.size(); ++depth) {
                        if (depth < thenMoved.size()) {
                            for (const auto& [var, wasMoved] : thenMoved[depth]) {
                                if (wasMoved) movedStack_[depth][var] = true;
                            }
                        }
                    }
                    for (size_t depth = 0; depth < uninitFieldsStack_.size(); ++depth) {
                        if (depth < thenUninitFields.size()) {
                            for (const auto& [vn, fset] : thenUninitFields[depth]) {
                                uninitFieldsStack_[depth][vn].insert(fset.begin(), fset.end());
                            }
                        }
                    }
                    for (size_t depth = 0; depth < uninitArrayElementsStack_.size(); ++depth) {
                        if (depth < thenUninitArray.size()) {
                            for (const auto& [vn, iset] : thenUninitArray[depth]) {
                                uninitArrayElementsStack_[depth][vn].insert(iset.begin(), iset.end());
                            }
                        }
                    }
                }
            }
            break;
        }
        case StmtKind::While: {
            auto& w = static_cast<WhileStmt&>(stmt);
            auto condTy = checkExpr(*w.condition);
            if (condTy && !condTy->isBool() && !condTy->isInteger()) {
                diag_.report(w.condition->loc, Severity::Error,
                             "while condition must be bool or integer");
            }
            auto beforeStack = assignedStack_;
            ++loopDepth_;
            loopEntryDepths_.push_back(syms_.depth());
            checkStmt(*w.body, currentFuncReturnType);
            loopEntryDepths_.pop_back();
            --loopDepth_;
            assignedStack_ = beforeStack;
            break;
        }
        case StmtKind::For: {
            auto& f = static_cast<ForStmt&>(stmt);
            syms_.pushScope();
            pushScope();
            if (f.init) checkStmt(*f.init, currentFuncReturnType);
            auto outerAssigned = assignedStack_;
            if (f.condition) {
                auto condTy = checkExpr(*f.condition);
                if (condTy && !condTy->isBool() && !condTy->isInteger()) {
                    diag_.report(f.condition->loc, Severity::Error,
                                 "for condition must be bool or integer");
                }
            }
            if (f.increment) checkExpr(*f.increment);
            ++loopDepth_;
            loopEntryDepths_.push_back(syms_.depth());
            checkStmt(*f.body, currentFuncReturnType);
            loopEntryDepths_.pop_back();
            --loopDepth_;
            popScope();
            syms_.popScope();
            for (size_t d = 0; d < assignedStack_.size(); ++d) {
                for (auto& [var, assigned] : assignedStack_[d]) {
                    if (d < outerAssigned.size() && outerAssigned[d].count(var)) {
                        assigned = outerAssigned[d].at(var);
                    }
                }
            }
            break;
        }
        case StmtKind::Break:
            if (loopDepth_ == 0 && switchDepth_ == 0) {
                diag_.report(stmt.loc, Severity::Error, "'break' statement not within a loop or switch");
            }
            break;
        case StmtKind::Continue:
            if (loopDepth_ == 0) {
                diag_.report(stmt.loc, Severity::Error, "'continue' statement not within a loop");
            }
            break;
        case StmtKind::Defer: {
            auto& df = static_cast<DeferStmt&>(stmt);
            if (df.body) {
                checkStmt(*df.body, currentFuncReturnType);
            }
            break;
        }
        case StmtKind::Switch: {
            // Safe switch: reject duplicate defaults and constant int cases, require compatible
            // case/condition types, and isolate each case arm in its own lexical/borrow scope.
            auto& sw = static_cast<SwitchStmt&>(stmt);
            const Type* condTy = sw.condition ? checkExpr(*sw.condition) : nullptr;
            if (!condTy) break;
            std::unordered_set<int64_t> seenIntCases;
            bool hasDefault = false;
            ++switchDepth_;
            for (auto& cc : sw.cases) {
                if (!cc.value) {
                    if (hasDefault) {
                        diag_.report(sw.loc, Severity::Error, "duplicate 'default' clause in switch statement");
                    }
                    hasDefault = true;
                } else {
                    const Type* valTy = checkExpr(*cc.value);
                    if (condTy->isInteger() && valTy && valTy->isInteger()) {
                        auto ev = evalIntConstExpr(*cc.value);
                        if (ev.isConst && !ev.overflow && !ev.divByZero) {
                            if (!seenIntCases.insert(ev.value).second) {
                                diag_.report(cc.value->loc, Severity::Error, "duplicate case value in switch statement");
                            }
                        }
                    } else if (valTy && !(*valTy == *condTy) && !(valTy->isNumeric() && condTy->isNumeric())) {
                        diag_.report(cc.value->loc, Severity::Error,
                                     "switch case type '" + valTy->toString() +
                                     "' is incompatible with condition type '" + condTy->toString() + "'");
                    }
                }
                syms_.pushScope();
                pushScope();
                for (auto& s : cc.body) {
                    if (s) checkStmt(*s, currentFuncReturnType);
                }
                popScope();
                syms_.popScope();
            }
            --switchDepth_;
            break;
        }
        case StmtKind::Region: {
            auto& r = static_cast<RegionStmt&>(stmt);
            if (r.capacityExpr) {
                auto capTy = checkExpr(*r.capacityExpr);
                if (!capTy || !capTy->isInteger()) {
                    diag_.report(r.capacityExpr->loc, Severity::Error,
                                 "region capacity must be a positive integer constant");
                } else {
                    auto eval = evalIntConstExpr(*r.capacityExpr);
                    if (!eval.isConst) {
                        diag_.report(r.capacityExpr->loc, Severity::Error,
                                     "region capacity must be a compile-time integer constant expression");
                    } else if (eval.overflow) {
                        diag_.report(r.capacityExpr->loc, Severity::Error,
                                     "region capacity expression overflows 64-bit integer limit");
                    } else if (eval.value <= 0) {
                        diag_.report(r.capacityExpr->loc, Severity::Error,
                                     "region capacity must be positive (" + std::to_string(eval.value) + ")");
                    } else if (eval.value > 0x1000000000LL /* 64 GB */) {
                        diag_.report(r.capacityExpr->loc, Severity::Error,
                                     "region capacity exceeds maximum supported limit (" + std::to_string(eval.value) + " bytes)");
                    }
                }
            }

            uint64_t parentRid = currentRegionId();
            uint64_t rid = nextRegionId_++;
            regionParent_[rid] = parentRid;
            regionDepth_[rid] = activeRegionIds_.size() + 1;
            activeRegionIds_.push_back(rid);

            if (r.body) {
                checkStmt(*r.body, currentFuncReturnType);
            }

            activeRegionIds_.pop_back();
            break;
        }
        case StmtKind::Match: {
            auto& m = static_cast<MatchStmt&>(stmt);
            checkMatchStmt(m, currentFuncReturnType);
            break;
        }
        case StmtKind::ParallelFor: {
            auto& pf = static_cast<ParallelForStmt&>(stmt);
            syms_.pushScope();
            pushScope();
            size_t savedPforDepth = parallelLoopScopeDepth_;
            parallelLoopScopeDepth_ = syms_.depth();
            auto savedWrittenArrays = parallelLoopWrittenArrays_;
            auto savedReadArrays = parallelLoopReadArrays_;
            auto savedBaseReads = parallelLoopBaseReadOwner_;
            auto savedBaseWrites = parallelLoopBaseWriteOwner_;
            auto savedDisjointSlices = parallelLoopDisjointSliceRoot_;
            parallelLoopWrittenArrays_.clear();
            parallelLoopReadArrays_.clear();
            parallelLoopBaseReadOwner_.clear();
            parallelLoopBaseWriteOwner_.clear();
            parallelLoopDisjointSliceRoot_.clear();

            std::vector<std::string> registeredReductions;
            for (const auto& r : pf.reductions) {
                auto sym = syms_.lookup(r.varName);
                if (!sym) {
                    diag_.report(r.loc, Severity::Error,
                                 "reduction variable '" + r.varName + "' not found");
                    continue;
                }
                if (sym->isConst) {
                    diag_.report(r.loc, Severity::Error,
                                 "cannot reduce into const variable '" + r.varName + "'");
                    continue;
                }
                auto symTy = sym->type;
                if (symTy && symTy->isReference()) symTy = symTy->elementType;
                if (!symTy || (!symTy->isInteger() && !symTy->isFloat())) {
                    diag_.report(r.loc, Severity::Error,
                                 "reduction variable '" + r.varName + "' must have integer or floating-point type");
                    continue;
                }
                activeReductionVars_.insert(r.varName);
                registeredReductions.push_back(r.varName);
            }

            // Reject non-reduction reads of reduction variables inside parallel loops.
            if (pf.body && !pf.reductions.empty()) {
                std::function<bool(const ast::Expr*, const std::string&)> exprMentionsVar =
                    [&](const ast::Expr* e, const std::string& name) -> bool {
                    if (!e) return false;
                    switch (e->kind) {
                        case ExprKind::Identifier:
                            return static_cast<const IdentifierExpr*>(e)->name == name;
                        case ExprKind::Binary: {
                            auto& b = static_cast<const BinaryExpr&>(*e);
                            return exprMentionsVar(b.lhs.get(), name) || exprMentionsVar(b.rhs.get(), name);
                        }
                        case ExprKind::Unary:
                            return exprMentionsVar(static_cast<const UnaryExpr*>(e)->operand.get(), name);
                        case ExprKind::Assign: {
                            auto& a = static_cast<const AssignExpr&>(*e);
                            return exprMentionsVar(a.target.get(), name) || exprMentionsVar(a.value.get(), name);
                        }
                        case ExprKind::Call: {
                            auto& c = static_cast<const CallExpr&>(*e);
                            for (const auto& a : c.args) if (exprMentionsVar(a.get(), name)) return true;
                            return false;
                        }
                        case ExprKind::MethodCall: {
                            auto& mc = static_cast<const MethodCallExpr&>(*e);
                            if (exprMentionsVar(mc.object.get(), name)) return true;
                            for (const auto& a : mc.args) if (exprMentionsVar(a.get(), name)) return true;
                            return false;
                        }
                        case ExprKind::Field:
                            return exprMentionsVar(static_cast<const FieldExpr*>(e)->object.get(), name);
                        case ExprKind::Index: {
                            auto& ix = static_cast<const IndexExpr&>(*e);
                            return exprMentionsVar(ix.array.get(), name) || exprMentionsVar(ix.index.get(), name);
                        }
                        case ExprKind::TupleIndex:
                            return exprMentionsVar(static_cast<const TupleIndexExpr*>(e)->tuple.get(), name);
                        case ExprKind::Cast:
                            return exprMentionsVar(static_cast<const CastExpr*>(e)->operand.get(), name);
                        case ExprKind::Ternary: {
                            auto& t = static_cast<const TernaryExpr&>(*e);
                            return exprMentionsVar(t.condition.get(), name) ||
                                   exprMentionsVar(t.thenExpr.get(), name) ||
                                   exprMentionsVar(t.elseExpr.get(), name);
                        }
                        case ExprKind::ArrayInit:
                            for (const auto& el : static_cast<const ArrayInitExpr*>(e)->elements)
                                if (exprMentionsVar(el.get(), name)) return true;
                            return false;
                        case ExprKind::Tuple:
                            for (const auto& el : static_cast<const TupleExpr*>(e)->elements)
                                if (exprMentionsVar(el.get(), name)) return true;
                            return false;
                        case ExprKind::CompoundInit:
                            for (const auto& f : static_cast<const CompoundInitExpr*>(e)->fields)
                                if (exprMentionsVar(f.value.get(), name)) return true;
                            return false;
                        default:
                            return false;
                    }
                };
                auto isCanonicalUpdate = [&](const ast::Expr* e, const ReductionClause& r) -> bool {
                    if (!e || e->kind != ExprKind::Assign) return false;
                    auto& a = static_cast<const AssignExpr&>(*e);
                    if (!a.target || a.target->kind != ExprKind::Identifier) return false;
                    if (static_cast<const IdentifierExpr*>(a.target.get())->name != r.varName) return false;
                    auto matchAssign = [&](AssignOp ao) {
                        switch (r.op) {
                            case ReductionOp::Add:    return ao == AssignOp::AddAssign;
                            case ReductionOp::Mul:    return ao == AssignOp::MulAssign;
                            case ReductionOp::BitAnd: return ao == AssignOp::AndAssign;
                            case ReductionOp::BitOr:  return ao == AssignOp::OrAssign;
                            case ReductionOp::BitXor: return ao == AssignOp::XorAssign;
                            default: return false;
                        }
                    };
                    auto matchBin = [&](BinaryOp bo) {
                        switch (r.op) {
                            case ReductionOp::Add:    return bo == BinaryOp::Add;
                            case ReductionOp::Mul:    return bo == BinaryOp::Mul;
                            case ReductionOp::BitAnd: return bo == BinaryOp::BitAnd;
                            case ReductionOp::BitOr:  return bo == BinaryOp::BitOr;
                            case ReductionOp::BitXor: return bo == BinaryOp::BitXor;
                            default: return false;
                        }
                    };
                    if (matchAssign(a.op)) {
                        return !exprMentionsVar(a.value.get(), r.varName);
                    }
                    if (a.op == AssignOp::Assign && a.value && a.value->kind == ExprKind::Binary) {
                        auto& b = static_cast<const BinaryExpr&>(*a.value);
                        if (matchBin(b.op)) {
                            bool lhsIsVar = b.lhs && b.lhs->kind == ExprKind::Identifier &&
                                            static_cast<const IdentifierExpr*>(b.lhs.get())->name == r.varName;
                            bool rhsIsVar = b.rhs && b.rhs->kind == ExprKind::Identifier &&
                                            static_cast<const IdentifierExpr*>(b.rhs.get())->name == r.varName;
                            if (lhsIsVar && !exprMentionsVar(b.rhs.get(), r.varName)) return true;
                            if (rhsIsVar && !exprMentionsVar(b.lhs.get(), r.varName)) return true;
                        }
                    }
                    return false;
                };
                auto isCanonicalMinMaxIf = [&](const ast::IfStmt& ifs, const ReductionClause& r) -> bool {
                    if (r.op != ReductionOp::Min && r.op != ReductionOp::Max) return false;
                    if (ifs.elseBlock || !ifs.condition || ifs.condition->kind != ExprKind::Binary) return false;
                    auto& cmp = static_cast<const BinaryExpr&>(*ifs.condition);
                    bool lhsIsVar = cmp.lhs && cmp.lhs->kind == ExprKind::Identifier &&
                                    static_cast<const IdentifierExpr*>(cmp.lhs.get())->name == r.varName;
                    bool rhsIsVar = cmp.rhs && cmp.rhs->kind == ExprKind::Identifier &&
                                    static_cast<const IdentifierExpr*>(cmp.rhs.get())->name == r.varName;
                    if (lhsIsVar == rhsIsVar) return false;
                    const ast::Expr* cand = lhsIsVar ? cmp.rhs.get() : cmp.lhs.get();
                    bool okCmp = false;
                    if (r.op == ReductionOp::Min) {
                        okCmp = rhsIsVar ? (cmp.op == BinaryOp::Lt || cmp.op == BinaryOp::LtEq)
                                         : (cmp.op == BinaryOp::Gt || cmp.op == BinaryOp::GtEq);
                    } else {
                        okCmp = rhsIsVar ? (cmp.op == BinaryOp::Gt || cmp.op == BinaryOp::GtEq)
                                         : (cmp.op == BinaryOp::Lt || cmp.op == BinaryOp::LtEq);
                    }
                    if (!okCmp || exprMentionsVar(cand, r.varName)) return false;
                    const ast::Stmt* thenS = ifs.thenBlock.get();
                    if (thenS && thenS->kind == StmtKind::Block) {
                        auto& blk = static_cast<const BlockStmt&>(*thenS);
                        thenS = (blk.stmts.size() == 1) ? blk.stmts[0].get() : nullptr;
                    }
                    if (!thenS || thenS->kind != StmtKind::Expr) return false;
                    auto* ae = static_cast<const ExprStmt*>(thenS)->expr.get();
                    if (!ae || ae->kind != ExprKind::Assign) return false;
                    auto& a = static_cast<const AssignExpr&>(*ae);
                    return a.op == AssignOp::Assign &&
                           a.target && a.target->kind == ExprKind::Identifier &&
                           static_cast<const IdentifierExpr*>(a.target.get())->name == r.varName &&
                           !exprMentionsVar(a.value.get(), r.varName);
                };
                std::function<void(const ast::Stmt*, const ReductionClause&)> checkRedStmt =
                    [&](const ast::Stmt* s, const ReductionClause& r) {
                    if (!s) return;
                    auto reportBadRead = [&](SourceLocation loc) {
                        diag_.report(loc, Severity::Error,
                                     "cannot read reduction variable '" + r.varName +
                                     "' inside parallel loop outside its canonical reduction update");
                    };
                    switch (s->kind) {
                        case StmtKind::Block:
                            for (const auto& st : static_cast<const BlockStmt*>(s)->stmts)
                                checkRedStmt(st.get(), r);
                            break;
                        case StmtKind::Expr: {
                            auto* e = static_cast<const ExprStmt*>(s)->expr.get();
                            if (isCanonicalUpdate(e, r)) break;
                            if (exprMentionsVar(e, r.varName)) reportBadRead(s->loc);
                            break;
                        }
                        case StmtKind::If: {
                            auto& ifs = static_cast<const IfStmt&>(*s);
                            if (isCanonicalMinMaxIf(ifs, r)) break;
                            if (exprMentionsVar(ifs.condition.get(), r.varName)) reportBadRead(ifs.condition->loc);
                            checkRedStmt(ifs.thenBlock.get(), r);
                            checkRedStmt(ifs.elseBlock.get(), r);
                            break;
                        }
                        case StmtKind::VarDecl: {
                            auto& vd = static_cast<const VarDeclStmt&>(*s);
                            if (exprMentionsVar(vd.initializer.get(), r.varName)) reportBadRead(vd.loc);
                            break;
                        }
                        case StmtKind::For: {
                            auto& fs = static_cast<const ForStmt&>(*s);
                            checkRedStmt(fs.init.get(), r);
                            if (exprMentionsVar(fs.condition.get(), r.varName)) reportBadRead(fs.condition->loc);
                            if (exprMentionsVar(fs.increment.get(), r.varName)) reportBadRead(fs.increment->loc);
                            checkRedStmt(fs.body.get(), r);
                            break;
                        }
                        case StmtKind::While: {
                            auto& ws = static_cast<const WhileStmt&>(*s);
                            if (exprMentionsVar(ws.condition.get(), r.varName)) reportBadRead(ws.condition->loc);
                            checkRedStmt(ws.body.get(), r);
                            break;
                        }
                        case StmtKind::ParallelFor: {
                            auto& inner = static_cast<const ParallelForStmt&>(*s);
                            checkRedStmt(inner.body.get(), r);
                            break;
                        }
                        case StmtKind::Switch: {
                            auto& sw = static_cast<const SwitchStmt&>(*s);
                            if (exprMentionsVar(sw.condition.get(), r.varName)) reportBadRead(sw.condition->loc);
                            for (const auto& c : sw.cases)
                                for (const auto& st : c.body) checkRedStmt(st.get(), r);
                            break;
                        }
                        case StmtKind::Return: {
                            auto& rs = static_cast<const ReturnStmt&>(*s);
                            if (exprMentionsVar(rs.value.get(), r.varName)) reportBadRead(rs.loc);
                            break;
                        }
                        default:
                            break;
                    }
                };
                for (const auto& r : pf.reductions) {
                    if (activeReductionVars_.count(r.varName)) {
                        checkRedStmt(pf.body.get(), r);
                    }
                }
            }

            std::string indVar;
            if (pf.init) {
                checkStmt(*pf.init, currentFuncReturnType);
                if (pf.init->kind == StmtKind::VarDecl) {
                    indVar = static_cast<VarDeclStmt&>(*pf.init).name;
                    parallelLoopInductionVars_.insert(indVar);
                }
            }
            auto outerAssigned = assignedStack_;
            if (pf.condition) {
                auto condTy = checkExpr(*pf.condition);
                if (condTy && !condTy->isBool() && !condTy->isInteger()) {
                    diag_.report(pf.condition->loc, Severity::Error,
                                 "parallel for condition must be bool or integer");
                }
            }
            if (pf.increment) checkExpr(*pf.increment);
            if (pf.grainSize) {
                auto gTy = checkExpr(*pf.grainSize);
                if (gTy && !gTy->isInteger()) {
                    diag_.report(pf.grainSize->loc, Severity::Error,
                                 "parallel grain size must be an integer");
                }
            }

            ++loopDepth_;
            loopEntryDepths_.push_back(syms_.depth());
            if (pf.body) {
                checkStmt(*pf.body, currentFuncReturnType);
            }
            loopEntryDepths_.pop_back();
            --loopDepth_;

            if (!indVar.empty()) {
                parallelLoopInductionVars_.erase(indVar);
            }
            for (const auto& v : registeredReductions) {
                activeReductionVars_.erase(v);
            }
            parallelLoopScopeDepth_ = savedPforDepth;
            parallelLoopWrittenArrays_ = savedWrittenArrays;
            parallelLoopReadArrays_ = savedReadArrays;
            parallelLoopBaseReadOwner_ = savedBaseReads;
            parallelLoopBaseWriteOwner_ = savedBaseWrites;
            parallelLoopDisjointSliceRoot_ = savedDisjointSlices;
            popScope();
            syms_.popScope();

            for (size_t d = 0; d < assignedStack_.size(); ++d) {
                for (auto& [var, assigned] : assignedStack_[d]) {
                    if (d < outerAssigned.size() && outerAssigned[d].count(var)) {
                        assigned = outerAssigned[d].at(var);
                    }
                }
            }
            break;
        }
        case StmtKind::TaskScope: {
            auto& ts = static_cast<TaskScopeStmt&>(stmt);
            TaskScopeTracker tracker;
            tracker.scopeDepth = syms_.depth();
            tracker.entryLoopDepth = static_cast<size_t>(loopDepth_);
            taskScopeStack_.push_back(std::move(tracker));
            ++taskScopeDepth_;
            if (ts.body) {
                checkStmt(*ts.body, currentFuncReturnType);
            }
            --taskScopeDepth_;
            if (ts.body && !taskScopeStack_.back().spawns.empty()) {
                std::function<void(const ast::Stmt*, bool&)> checkSeq = [&](const ast::Stmt* s, bool& afterSpawn) {
                    if (!s) return;
                    if (s->kind == StmtKind::Spawn) {
                        afterSpawn = true;
                        return;
                    }
                    if (s->kind == StmtKind::Block) {
                        for (const auto& sub : static_cast<const BlockStmt&>(*s).stmts) {
                            checkSeq(sub.get(), afterSpawn);
                        }
                        return;
                    }
                    if (afterSpawn) {
                        SpawnEffects seqFx;
                        std::unordered_set<std::string> locals;
                        collectSpawnStmtEffects(s, seqFx, locals);
                        checkSpawnConflict(seqFx, false, s->loc);
                    } else if (s->kind == StmtKind::If) {
                        auto& ifs = static_cast<const IfStmt&>(*s);
                        bool b1 = afterSpawn, b2 = afterSpawn;
                        checkSeq(ifs.thenBlock.get(), b1);
                        checkSeq(ifs.elseBlock.get(), b2);
                        afterSpawn = afterSpawn || b1 || b2;
                    } else if (s->kind == StmtKind::While) {
                        checkSeq(static_cast<const WhileStmt&>(*s).body.get(), afterSpawn);
                    } else if (s->kind == StmtKind::For) {
                        checkSeq(static_cast<const ForStmt&>(*s).body.get(), afterSpawn);
                    }
                };
                bool afterSpawn = false;
                checkSeq(ts.body.get(), afterSpawn);
            }
            taskScopeStack_.pop_back();
            break;
        }
        case StmtKind::Spawn: {
            auto& sp = static_cast<SpawnStmt&>(stmt);
            if (taskScopeDepth_ == 0) {
                diag_.report(stmt.loc, Severity::Error,
                             "structured concurrency safety violation: 'spawn' is only permitted within an active 'task_scope' block");
            }
            if (sp.body) {
                checkStmt(*sp.body, currentFuncReturnType);
                if (!taskScopeStack_.empty()) {
                    SpawnEffects fx;
                    std::unordered_set<std::string> locals;
                    collectSpawnStmtEffects(sp.body.get(), fx, locals);
                    auto& tracker = taskScopeStack_.back();
                    bool inLoop = (loopDepth_ > static_cast<int>(tracker.entryLoopDepth));
                    checkSpawnConflict(fx, inLoop, stmt.loc);
                    tracker.spawns.push_back(std::move(fx));
                }
            }
            break;
        }
        case StmtKind::Select: {
            auto& sel = static_cast<SelectStmt&>(stmt);
            auto savedAssigned = assignedStack_;
            auto savedMoved = movedStack_;
            auto savedUninitFields = uninitFieldsStack_;
            auto savedUninitArray = uninitArrayElementsStack_;
            struct BranchState {
                bool returns = false;
                decltype(assignedStack_) assigned;
                decltype(movedStack_) moved;
                decltype(uninitFieldsStack_) uninitFields;
                decltype(uninitArrayElementsStack_) uninitArray;
            };
            std::vector<BranchState> branches;

            for (auto& sc : sel.cases) {
                if (sc.condition) {
                    if (sc.condition->kind == ExprKind::MethodCall) {
                        auto& mc = static_cast<MethodCallExpr&>(*sc.condition);
                        if (mc.methodName == "recv") mc.methodName = "try_recv";
                        else if (mc.methodName == "send") mc.methodName = "try_send";
                    }
                    auto condTy = checkExpr(*sc.condition);
                    if (condTy && !condTy->isBool() && !condTy->isInteger()) {
                        diag_.report(sc.loc, Severity::Error,
                                     "select case condition must evaluate to a boolean");
                    }
                }
                assignedStack_ = savedAssigned;
                movedStack_ = savedMoved;
                uninitFieldsStack_ = savedUninitFields;
                uninitArrayElementsStack_ = savedUninitArray;

                pushScope();
                syms_.pushScope();
                bool branchRet = false;
                for (auto& s : sc.body) {
                    checkStmt(*s, currentFuncReturnType);
                    if (stmtAlwaysReturns(s.get())) branchRet = true;
                }
                syms_.popScope();
                popScope();

                branches.push_back(BranchState{
                    branchRet, assignedStack_, movedStack_, uninitFieldsStack_, uninitArrayElementsStack_
                });
            }
            if (sel.hasDefault) {
                assignedStack_ = savedAssigned;
                movedStack_ = savedMoved;
                uninitFieldsStack_ = savedUninitFields;
                uninitArrayElementsStack_ = savedUninitArray;

                pushScope();
                syms_.pushScope();
                bool branchRet = false;
                for (auto& s : sel.defaultBody) {
                    checkStmt(*s, currentFuncReturnType);
                    if (stmtAlwaysReturns(s.get())) branchRet = true;
                }
                syms_.popScope();
                popScope();

                branches.push_back(BranchState{
                    branchRet, assignedStack_, movedStack_, uninitFieldsStack_, uninitArrayElementsStack_
                });
            }

            assignedStack_ = savedAssigned;
            movedStack_ = savedMoved;
            uninitFieldsStack_ = savedUninitFields;
            uninitArrayElementsStack_ = savedUninitArray;

            bool anyFallthrough = false;
            for (const auto& br : branches) {
                if (!br.returns) { anyFallthrough = true; break; }
            }
            if (anyFallthrough && !branches.empty()) {
                for (size_t d = 0; d < assignedStack_.size(); ++d) {
                    for (auto& [var, assigned] : assignedStack_[d]) {
                        bool allAssn = true;
                        for (const auto& br : branches) {
                            if (br.returns) continue;
                            bool inBr = (d < br.assigned.size() && br.assigned[d].count(var) && br.assigned[d].at(var));
                            if (!inBr) { allAssn = false; break; }
                        }
                        assigned = allAssn;
                    }
                }
                for (size_t d = 0; d < movedStack_.size(); ++d) {
                    for (const auto& br : branches) {
                        if (br.returns || d >= br.moved.size()) continue;
                        for (const auto& [var, wasMoved] : br.moved[d]) {
                            if (wasMoved) movedStack_[d][var] = true;
                        }
                    }
                }
                for (size_t d = 0; d < uninitFieldsStack_.size(); ++d) {
                    std::unordered_map<std::string, std::unordered_set<std::string>> merged;
                    for (const auto& br : branches) {
                        if (br.returns || d >= br.uninitFields.size()) continue;
                        for (const auto& [vn, fset] : br.uninitFields[d]) merged[vn].insert(fset.begin(), fset.end());
                    }
                    uninitFieldsStack_[d] = std::move(merged);
                }
                for (size_t d = 0; d < uninitArrayElementsStack_.size(); ++d) {
                    std::unordered_map<std::string, std::unordered_set<int64_t>> merged;
                    for (const auto& br : branches) {
                        if (br.returns || d >= br.uninitArray.size()) continue;
                        for (const auto& [vn, iset] : br.uninitArray[d]) merged[vn].insert(iset.begin(), iset.end());
                    }
                    uninitArrayElementsStack_[d] = std::move(merged);
                }
            }
            break;
        }
    }
}

void TypeChecker::printMemoryReport(std::ostream& os) const {
    os << "=== TAMARIN Static Memory Planning Report ===\n";
    os << std::left << std::setw(18) << "Name"
       << std::left << std::setw(20) << "Type"
       << std::right << std::setw(7) << "Size"
       << std::right << std::setw(7) << "Align"
       << "  " << std::left << std::setw(9) << "Storage"
       << std::left << std::setw(8) << "Region"
       << std::left << std::setw(14) << "Lifetime"
       << std::left << std::setw(16) << "Destructor"
       << std::left << std::setw(9) << "Sidecar"
       << std::left << std::setw(10) << "Refs/Views"
       << std::left << std::setw(10) << "ExtBorrow"
       << std::right << std::setw(9) << "Payload" << "\n";
    os << std::string(135, '-') << "\n";

    int64_t totalRegionPayload = 0;
    int64_t totalStackPayload = 0;
    int64_t totalGlobalPayload = 0;

    for (const auto& e : memoryReport_) {
        std::string dispType = e.typeName.size() > 18 ? (e.typeName.substr(0, 15) + "...") : e.typeName;
        os << std::left << std::setw(18) << e.name
           << std::left << std::setw(20) << dispType
           << std::right << std::setw(7) << e.size
           << std::right << std::setw(7) << e.align
           << "  " << std::left << std::setw(9) << e.storageClass
           << std::left << std::setw(8) << e.storageRegion
           << std::left << std::setw(14) << e.lifetime
           << std::left << std::setw(16) << e.dtorKind
           << std::left << std::setw(9) << (e.requiresSidecar ? "Yes" : "No")
           << std::left << std::setw(10) << (e.containsReferencesOrViews ? "Yes" : "No")
           << std::left << std::setw(10) << (e.hasExternalBorrow ? "Yes" : "No")
           << std::right << std::setw(7) << e.payloadContribution << " B\n";

        if (e.storageClass == "Region") totalRegionPayload += e.payloadContribution;
        else if (e.storageClass == "Stack") totalStackPayload += e.payloadContribution;
        else if (e.storageClass == "Global") totalGlobalPayload += e.payloadContribution;
    }
    os << std::string(135, '-') << "\n";
    os << "Total Static Allocations:  " << memoryReport_.size() << "\n";
    os << "Total Region Payload:      " << totalRegionPayload << " bytes\n";
    os << "Total Stack Payload:       " << totalStackPayload << " bytes\n";
    os << "Total Global Payload:      " << totalGlobalPayload << " bytes\n";
    os << "=============================================\n";
}

} // namespace tamarin::sema

