// ============================================================================
// ast_printer.cpp - Debug printer for the Tamarin AST
// ============================================================================

#include "tamarin/ast/ast_printer.h"
#include <iostream>

namespace tamarin::ast {

namespace {

const char* accessToString(AccessSpecifier acc) noexcept {
    switch (acc) {
        case AccessSpecifier::Public:    return "public";
        case AccessSpecifier::Private:   return "private";
        case AccessSpecifier::Protected: return "protected";
    }
    return "public";
}

const char* layoutToString(LayoutDirective lay) noexcept {
    switch (lay) {
        case LayoutDirective::Default: return "default";
        case LayoutDirective::Point:   return "point";
        case LayoutDirective::Scan:    return "scan";
        case LayoutDirective::Grouped: return "grouped";
        case LayoutDirective::CLayout: return "c_layout";
    }
    return "default";
}

const char* unaryOpToString(UnaryOp op) noexcept {
    switch (op) {
        case UnaryOp::Neg:     return "-";
        case UnaryOp::Not:     return "!";
        case UnaryOp::BitNot:  return "~";
        case UnaryOp::PreInc:  return "pre++";
        case UnaryOp::PreDec:  return "pre--";
        case UnaryOp::PostInc: return "post++";
        case UnaryOp::PostDec: return "post--";
        case UnaryOp::AddrOf:  return "&";
        case UnaryOp::Deref:   return "*";
    }
    return "?";
}

const char* assignOpToString(AssignOp op) noexcept {
    switch (op) {
        case AssignOp::Assign:    return "=";
        case AssignOp::AddAssign: return "+=";
        case AssignOp::SubAssign: return "-=";
        case AssignOp::MulAssign: return "*=";
        case AssignOp::DivAssign: return "/=";
        case AssignOp::ModAssign: return "%=";
        case AssignOp::AndAssign: return "&=";
        case AssignOp::OrAssign:  return "|=";
        case AssignOp::XorAssign: return "^=";
        case AssignOp::ShlAssign: return "<<=";
        case AssignOp::ShrAssign: return ">>=";
    }
    return "=";
}

const char* reductionOpToString(ReductionOp op) noexcept {
    switch (op) {
        case ReductionOp::Add:    return "+";
        case ReductionOp::Mul:    return "*";
        case ReductionOp::Min:    return "min";
        case ReductionOp::Max:    return "max";
        case ReductionOp::BitAnd: return "&";
        case ReductionOp::BitOr:  return "|";
        case ReductionOp::BitXor: return "^";
    }
    return "+";
}

} // namespace

void ASTPrinter::pad(int indent) {
    for (int i = 0; i < indent; ++i) os_ << "  ";
}

void ASTPrinter::print(const Program& prog) {
    os_ << "Program\n";
    for (const auto& imp : prog.imports) {
        pad(1);
        os_ << "Import " << imp.modulePath;
        if (!imp.alias.empty()) os_ << " as " << imp.alias;
        os_ << "\n";
    }
    for (const auto& d : prog.decls) {
        if (d) printDecl(*d, 1);
    }
}

void ASTPrinter::printType(const TypeNode& type) {
    switch (type.kind) {
        case TypeNodeKind::Primitive: {
            auto& pt = static_cast<const PrimitiveTypeNode&>(type);
            static const char* names[] = {
                "void","bool","char","byte","short","int","long",
                "unsigned char","unsigned short","unsigned int","unsigned long",
                "float","double","size_t","ptrdiff_t",
                "u8","u16","u32","u64","u128","usize",
                "i8","i16","i32","i64","i128","isize",
                "float4","float8","int4","int8","int16",
            };
            os_ << names[static_cast<int>(pt.primKind)];
            break;
        }
        case TypeNodeKind::Array: {
            auto& at = static_cast<const ArrayTypeNode&>(type);
            if (at.isConst) os_ << "const ";
            if (at.elementType) printType(*at.elementType);
            else os_ << "<null>";
            os_ << "[";
            if (at.sizeExpr) {
                if (at.sizeExpr->kind == ExprKind::IntLiteral) {
                    os_ << static_cast<const IntLiteralExpr&>(*at.sizeExpr).value;
                } else {
                    os_ << "<expr>";
                }
            }
            os_ << "]";
            break;
        }
        case TypeNodeKind::Named: {
            auto& nt = static_cast<const NamedTypeNode&>(type);
            os_ << nt.name;
            if (!nt.typeArgs.empty()) {
                os_ << "<";
                for (size_t i = 0; i < nt.typeArgs.size(); ++i) {
                    if (i > 0) os_ << ", ";
                    if (nt.typeArgs[i]) printType(*nt.typeArgs[i]);
                    else os_ << "<null>";
                }
                os_ << ">";
            }
            break;
        }
        case TypeNodeKind::Reference: {
            auto& rt = static_cast<const ReferenceTypeNode&>(type);
            if (rt.isConst) os_ << "const ";
            if (rt.referentType) printType(*rt.referentType);
            else os_ << "<null>";
            os_ << (rt.isPointer ? "*" : "&");
            break;
        }
        case TypeNodeKind::Handle: {
            auto& ht = static_cast<const HandleTypeNode&>(type);
            os_ << "Handle<";
            if (ht.innerType) printType(*ht.innerType);
            os_ << ">";
            break;
        }
        case TypeNodeKind::Slab: {
            auto& st = static_cast<const SlabTypeNode&>(type);
            os_ << "Slab<";
            if (st.elementType) printType(*st.elementType);
            if (st.capacityExpr) {
                os_ << ", ";
                if (st.capacityExpr->kind == ExprKind::IntLiteral) {
                    os_ << static_cast<const IntLiteralExpr&>(*st.capacityExpr).value;
                } else {
                    os_ << "<expr>";
                }
            }
            os_ << ">";
            break;
        }
        case TypeNodeKind::Auto: {
            auto& at = static_cast<const AutoTypeNode&>(type);
            if (at.isConst) os_ << "const ";
            os_ << "auto";
            break;
        }
        case TypeNodeKind::Tuple: {
            auto& tt = static_cast<const TupleTypeNode&>(type);
            os_ << "(";
            for (size_t i = 0; i < tt.elements.size(); ++i) {
                if (i > 0) os_ << ", ";
                if (tt.elements[i]) printType(*tt.elements[i]);
                else os_ << "<null>";
            }
            os_ << ")";
            break;
        }
        case TypeNodeKind::Function: {
            auto& ft = static_cast<const FunctionTypeNode&>(type);
            os_ << "fn(";
            for (size_t i = 0; i < ft.paramTypes.size(); ++i) {
                if (i > 0) os_ << ", ";
                if (ft.paramTypes[i]) printType(*ft.paramTypes[i]);
                else os_ << "<null>";
            }
            if (ft.isVariadic) {
                if (!ft.paramTypes.empty()) os_ << ", ";
                os_ << "...";
            }
            os_ << ") -> ";
            if (ft.returnType) printType(*ft.returnType);
            else os_ << "<null>";
            break;
        }
        case TypeNodeKind::Task: {
            auto& tt = static_cast<const TaskTypeNode&>(type);
            os_ << "Task<";
            if (tt.elementType) printType(*tt.elementType);
            else os_ << "void";
            os_ << ">";
            break;
        }
    }
}

void ASTPrinter::printDecl(const Decl& decl, int indent) {
    pad(indent);
    auto printParams = [&](const std::vector<ParamDecl>& params, bool isVariadic) {
        os_ << "(";
        for (size_t i = 0; i < params.size(); ++i) {
            if (i > 0) os_ << ", ";
            const auto& p = params[i];
            if (p.isConst) os_ << "const ";
            if (p.type) printType(*p.type);
            else os_ << "<null>";
            if (p.isArray) {
                os_ << "[";
                if (p.arraySize && p.arraySize->kind == ExprKind::IntLiteral) {
                    os_ << static_cast<const IntLiteralExpr&>(*p.arraySize).value;
                }
                os_ << "]";
            }
            os_ << " " << p.name;
        }
        if (isVariadic) {
            if (!params.empty()) os_ << ", ";
            os_ << "...";
        }
        os_ << ")";
    };

    auto printMethod = [&](const MethodDecl& m, int mIndent) {
        pad(mIndent);
        os_ << "MethodDecl [" << accessToString(m.access) << "]";
        if (m.isVirtual) os_ << " virtual";
        if (m.isOverride) os_ << " override";
        if (m.isAsync) os_ << " async";
        os_ << ": ";
        if (m.returnType) printType(*m.returnType);
        else os_ << "<null>";
        os_ << " " << m.name;
        if (!m.typeParams.empty()) {
            os_ << "<";
            for (size_t i = 0; i < m.typeParams.size(); ++i) {
                if (i > 0) os_ << ", ";
                os_ << m.typeParams[i];
            }
            os_ << ">";
        }
        printParams(m.params, false);
        if (m.isConst) os_ << " const";
        if (m.isPureVirtual) os_ << " = 0";
        os_ << "\n";
        if (m.body) printStmt(*m.body, mIndent + 1);
    };

    switch (decl.kind) {
        case DeclKind::Function: {
            auto& fn = static_cast<const FunctionDecl&>(decl);
            os_ << "FunctionDecl";
            if (fn.isPublic) os_ << " public";
            if (fn.isExtern) os_ << " extern(\"" << fn.linkage << "\")";
            if (fn.isExported) os_ << " @export";
            if (fn.isAsync) os_ << " async";
            if (fn.isNoInline) os_ << " @noinline";
            if (fn.isAlwaysInline) os_ << " @inline";
            os_ << ": ";
            if (fn.returnType) printType(*fn.returnType);
            else os_ << "<null>";
            os_ << " " << fn.name;
            if (!fn.typeParams.empty()) {
                os_ << "<";
                for (size_t i = 0; i < fn.typeParams.size(); ++i) {
                    if (i > 0) os_ << ", ";
                    os_ << fn.typeParams[i];
                }
                os_ << ">";
            }
            printParams(fn.params, fn.isVariadic);
            if (!fn.traitBounds.empty()) {
                os_ << " where ";
                for (size_t i = 0; i < fn.traitBounds.size(); ++i) {
                    if (i > 0) os_ << ", ";
                    os_ << fn.traitBounds[i].first << ": " << fn.traitBounds[i].second;
                }
            }
            os_ << "\n";
            if (fn.body) printStmt(*fn.body, indent + 1);
            break;
        }
        case DeclKind::Const: {
            auto& cd = static_cast<const ConstDecl&>(decl);
            os_ << "ConstDecl";
            if (cd.isPublic) os_ << " public";
            os_ << ": ";
            if (cd.type) printType(*cd.type);
            else os_ << "<null>";
            os_ << " " << cd.name << "\n";
            if (cd.value) printExpr(*cd.value, indent + 1);
            break;
        }
        case DeclKind::Struct: {
            auto& sd = static_cast<const StructDecl&>(decl);
            os_ << (sd.isInterface ? "InterfaceDecl" : (sd.isClass ? "ClassDecl" : "StructDecl"));
            if (sd.isPublic) os_ << " public";
            if (sd.layout != LayoutDirective::Default) {
                os_ << " @layout(" << layoutToString(sd.layout) << ")";
            }
            os_ << ": " << sd.name;
            if (!sd.typeParams.empty()) {
                os_ << "<";
                for (size_t i = 0; i < sd.typeParams.size(); ++i) {
                    if (i > 0) os_ << ", ";
                    os_ << sd.typeParams[i];
                }
                os_ << ">";
            }
            if (!sd.baseClasses.empty()) {
                os_ << " : ";
                for (size_t i = 0; i < sd.baseClasses.size(); ++i) {
                    if (i > 0) os_ << ", ";
                    os_ << accessToString(sd.baseClasses[i].access) << " " << sd.baseClasses[i].name;
                    if (!sd.baseClasses[i].typeArgs.empty()) {
                        os_ << "<";
                        for (size_t j = 0; j < sd.baseClasses[i].typeArgs.size(); ++j) {
                            if (j > 0) os_ << ", ";
                            if (sd.baseClasses[i].typeArgs[j]) printType(*sd.baseClasses[i].typeArgs[j]);
                        }
                        os_ << ">";
                    }
                }
            }
            os_ << "\n";
            for (const auto& f : sd.fields) {
                pad(indent + 1);
                os_ << "[" << accessToString(f.access) << "]";
                if (f.isCold) os_ << " @cold";
                if (f.isConst) os_ << " const";
                os_ << " ";
                if (f.type) printType(*f.type);
                else os_ << "<null>";
                os_ << " " << f.name << "\n";
            }
            for (const auto& c : sd.constructors) {
                pad(indent + 1);
                os_ << "Constructor [" << accessToString(c.access) << "]: " << c.name;
                printParams(c.params, false);
                os_ << "\n";
                if (c.body) printStmt(*c.body, indent + 2);
            }
            if (sd.destructor) {
                pad(indent + 1);
                os_ << "Destructor [" << accessToString(sd.destructor->access) << "]";
                if (sd.destructor->isVirtual) os_ << " virtual";
                os_ << ": ~" << sd.destructor->name << "()\n";
                if (sd.destructor->body) printStmt(*sd.destructor->body, indent + 2);
            }
            for (const auto& m : sd.methods) {
                printMethod(m, indent + 1);
            }
            break;
        }
        case DeclKind::Trait: {
            auto& td = static_cast<const TraitDecl&>(decl);
            os_ << "TraitDecl";
            if (td.isPublic) os_ << " public";
            os_ << ": " << td.name;
            if (!td.typeParams.empty()) {
                os_ << "<";
                for (size_t i = 0; i < td.typeParams.size(); ++i) {
                    if (i > 0) os_ << ", ";
                    os_ << td.typeParams[i];
                }
                os_ << ">";
            }
            os_ << "\n";
            for (const auto& m : td.methods) {
                pad(indent + 1);
                if (m.returnType) printType(*m.returnType);
                else os_ << "<null>";
                os_ << " " << m.name;
                printParams(m.params, false);
                os_ << "\n";
                if (m.defaultBody) printStmt(*m.defaultBody, indent + 2);
            }
            break;
        }
        case DeclKind::Impl: {
            auto& id = static_cast<const ImplDecl&>(decl);
            os_ << "ImplDecl";
            if (!id.typeParams.empty()) {
                os_ << "<";
                for (size_t i = 0; i < id.typeParams.size(); ++i) {
                    if (i > 0) os_ << ", ";
                    os_ << id.typeParams[i];
                }
                os_ << ">";
            }
            os_ << ": " << id.traitName;
            if (!id.traitTypeArgs.empty()) {
                os_ << "<";
                for (size_t i = 0; i < id.traitTypeArgs.size(); ++i) {
                    if (i > 0) os_ << ", ";
                    if (id.traitTypeArgs[i]) printType(*id.traitTypeArgs[i]);
                }
                os_ << ">";
            }
            os_ << " for ";
            if (id.targetType) printType(*id.targetType);
            else os_ << "<null>";
            os_ << "\n";
            for (const auto& m : id.methods) {
                printMethod(m, indent + 1);
            }
            break;
        }
        case DeclKind::Enum: {
            auto& ed = static_cast<const EnumDecl&>(decl);
            os_ << "EnumDecl";
            if (ed.isPublic) os_ << " public";
            os_ << ": " << ed.name;
            if (!ed.typeParams.empty()) {
                os_ << "<";
                for (size_t i = 0; i < ed.typeParams.size(); ++i) {
                    if (i > 0) os_ << ", ";
                    os_ << ed.typeParams[i];
                }
                os_ << ">";
            }
            os_ << "\n";
            for (const auto& v : ed.variants) {
                pad(indent + 1);
                os_ << v.name;
                if (!v.payloadTypes.empty()) {
                    os_ << "(";
                    for (size_t i = 0; i < v.payloadTypes.size(); ++i) {
                        if (i > 0) os_ << ", ";
                        if (v.payloadTypes[i]) printType(*v.payloadTypes[i]);
                    }
                    os_ << ")";
                }
                os_ << "\n";
            }
            break;
        }
        case DeclKind::Var: {
            auto& vd = static_cast<const GlobalVarDecl&>(decl);
            os_ << "GlobalVarDecl";
            if (vd.isPublic) os_ << " public";
            if (vd.isExtern) os_ << " extern(\"" << vd.linkage << "\")";
            if (vd.isConst) os_ << " const";
            os_ << ": ";
            if (vd.type) printType(*vd.type);
            else os_ << "<null>";
            if (vd.isArray) os_ << "[]";
            os_ << " " << vd.name << "\n";
            if (vd.arraySize) {
                pad(indent + 1); os_ << "ArraySize:\n";
                printExpr(*vd.arraySize, indent + 2);
            }
            if (vd.initializer) {
                pad(indent + 1); os_ << "Init:\n";
                printExpr(*vd.initializer, indent + 2);
            }
            break;
        }
    }
}

void ASTPrinter::printStmt(const Stmt& stmt, int indent) {
    pad(indent);
    auto printMatchCases = [&](const std::vector<MatchCase>& cases) {
        for (const auto& c : cases) {
            pad(indent + 1);
            os_ << "Case(";
            switch (c.pattern.kind) {
                case MatchPatternKind::Wildcard:
                    os_ << "_";
                    break;
                case MatchPatternKind::Literal:
                    os_ << "literal";
                    break;
                case MatchPatternKind::Variant:
                    if (!c.pattern.enumName.empty()) os_ << c.pattern.enumName << "::";
                    os_ << c.pattern.variantName;
                    if (!c.pattern.bindings.empty()) {
                        os_ << "(";
                        for (size_t i = 0; i < c.pattern.bindings.size(); ++i) {
                            if (i > 0) os_ << ", ";
                            os_ << c.pattern.bindings[i];
                        }
                        os_ << ")";
                    }
                    break;
                case MatchPatternKind::Binding:
                    os_ << (c.pattern.bindings.empty() ? "" : c.pattern.bindings[0]);
                    break;
            }
            os_ << ")\n";
            if (c.pattern.kind == MatchPatternKind::Literal && c.pattern.literalExpr) {
                pad(indent + 2); os_ << "PatternExpr:\n";
                printExpr(*c.pattern.literalExpr, indent + 3);
            }
            if (c.guard) {
                pad(indent + 2); os_ << "Guard:\n";
                printExpr(*c.guard, indent + 3);
            }
            if (c.body) printStmt(*c.body, indent + 2);
        }
    };

    switch (stmt.kind) {
        case StmtKind::Block: {
            auto& b = static_cast<const BlockStmt&>(stmt);
            os_ << "Block\n";
            for (const auto& s : b.stmts) {
                if (s) printStmt(*s, indent + 1);
            }
            break;
        }
        case StmtKind::VarDecl: {
            auto& v = static_cast<const VarDeclStmt&>(stmt);
            os_ << "VarDecl: ";
            if (v.isConst) os_ << "const ";
            if (v.type) printType(*v.type);
            else os_ << "<null>";
            if (v.isArray) os_ << "[]";
            os_ << " " << v.name << "\n";
            if (v.initializer) printExpr(*v.initializer, indent + 1);
            break;
        }
        case StmtKind::DestructureVarDecl: {
            auto& d = static_cast<const DestructureVarDeclStmt&>(stmt);
            os_ << "DestructureVarDecl: ";
            if (d.isConst) os_ << "const ";
            os_ << "(";
            for (size_t i = 0; i < d.names.size(); ++i) {
                if (i > 0) os_ << ", ";
                os_ << d.names[i];
            }
            os_ << ")\n";
            if (d.initializer) printExpr(*d.initializer, indent + 1);
            break;
        }
        case StmtKind::Expr: {
            auto& e = static_cast<const ExprStmt&>(stmt);
            os_ << "ExprStmt\n";
            if (e.expr) printExpr(*e.expr, indent + 1);
            break;
        }
        case StmtKind::Return: {
            auto& r = static_cast<const ReturnStmt&>(stmt);
            os_ << "Return\n";
            if (r.value) printExpr(*r.value, indent + 1);
            break;
        }
        case StmtKind::If: {
            auto& i = static_cast<const IfStmt&>(stmt);
            os_ << "If\n";
            if (i.condition) { pad(indent + 1); os_ << "Cond:\n"; printExpr(*i.condition, indent + 2); }
            if (i.thenBlock) { pad(indent + 1); os_ << "Then:\n"; printStmt(*i.thenBlock, indent + 2); }
            if (i.elseBlock) { pad(indent + 1); os_ << "Else:\n"; printStmt(*i.elseBlock, indent + 2); }
            break;
        }
        case StmtKind::While: {
            auto& w = static_cast<const WhileStmt&>(stmt);
            os_ << "While\n";
            if (w.condition) printExpr(*w.condition, indent + 1);
            if (w.body) printStmt(*w.body, indent + 1);
            break;
        }
        case StmtKind::For: {
            auto& f = static_cast<const ForStmt&>(stmt);
            os_ << "For\n";
            if (f.init) printStmt(*f.init, indent + 1);
            if (f.condition) { pad(indent + 1); os_ << "Cond:\n"; printExpr(*f.condition, indent + 2); }
            if (f.increment) { pad(indent + 1); os_ << "Inc:\n"; printExpr(*f.increment, indent + 2); }
            if (f.body) printStmt(*f.body, indent + 1);
            break;
        }
        case StmtKind::Break: os_ << "Break\n"; break;
        case StmtKind::Continue: os_ << "Continue\n"; break;
        case StmtKind::Switch: {
            auto& sw = static_cast<const SwitchStmt&>(stmt);
            os_ << "Switch\n";
            if (sw.condition) {
                pad(indent + 1); os_ << "Cond:\n";
                printExpr(*sw.condition, indent + 2);
            }
            for (const auto& c : sw.cases) {
                pad(indent + 1);
                if (c.value) {
                    os_ << "Case:\n";
                    printExpr(*c.value, indent + 2);
                } else {
                    os_ << "Default:\n";
                }
                for (const auto& s : c.body) {
                    if (s) printStmt(*s, indent + 2);
                }
            }
            break;
        }
        case StmtKind::Match: {
            auto& m = static_cast<const MatchStmt&>(stmt);
            os_ << "MatchStmt\n";
            if (m.expr) {
                pad(indent + 1); os_ << "Target:\n";
                printExpr(*m.expr, indent + 2);
            }
            printMatchCases(m.cases);
            break;
        }
        case StmtKind::Defer: {
            auto& df = static_cast<const DeferStmt&>(stmt);
            os_ << "Defer\n";
            if (df.body) printStmt(*df.body, indent + 1);
            break;
        }
        case StmtKind::Region: {
            auto& r = static_cast<const RegionStmt&>(stmt);
            os_ << "Region " << r.name << "\n";
            if (r.capacityExpr) {
                pad(indent + 1);
                os_ << "Capacity:\n";
                printExpr(*r.capacityExpr, indent + 2);
            }
            if (r.body) printStmt(*r.body, indent + 1);
            break;
        }
        case StmtKind::ParallelFor: {
            auto& pf = static_cast<const ParallelForStmt&>(stmt);
            os_ << "ParallelFor";
            if (!pf.reductions.empty()) {
                os_ << " reductions(";
                for (size_t i = 0; i < pf.reductions.size(); ++i) {
                    if (i > 0) os_ << ", ";
                    os_ << reductionOpToString(pf.reductions[i].op) << ":" << pf.reductions[i].varName;
                }
                os_ << ")";
            }
            os_ << "\n";
            if (pf.grainSize) {
                pad(indent + 1); os_ << "GrainSize:\n";
                printExpr(*pf.grainSize, indent + 2);
            }
            if (pf.init) printStmt(*pf.init, indent + 1);
            if (pf.condition) printExpr(*pf.condition, indent + 1);
            if (pf.increment) printExpr(*pf.increment, indent + 1);
            if (pf.body) printStmt(*pf.body, indent + 1);
            break;
        }
        case StmtKind::TaskScope: {
            auto& ts = static_cast<const TaskScopeStmt&>(stmt);
            os_ << "TaskScope\n";
            if (ts.body) printStmt(*ts.body, indent + 1);
            break;
        }
        case StmtKind::Spawn: {
            auto& sp = static_cast<const SpawnStmt&>(stmt);
            os_ << "Spawn\n";
            if (sp.body) printStmt(*sp.body, indent + 1);
            break;
        }
        case StmtKind::Select: {
            auto& s = static_cast<const SelectStmt&>(stmt);
            os_ << "Select\n";
            for (const auto& c : s.cases) {
                pad(indent + 1);
                os_ << "Case:\n";
                if (c.condition) printExpr(*c.condition, indent + 2);
                for (const auto& st : c.body) {
                    if (st) printStmt(*st, indent + 2);
                }
            }
            if (s.hasDefault) {
                pad(indent + 1);
                os_ << "Default:\n";
                for (const auto& st : s.defaultBody) {
                    if (st) printStmt(*st, indent + 2);
                }
            }
            break;
        }
    }
}

void ASTPrinter::printExpr(const Expr& expr, int indent) {
    pad(indent);
    switch (expr.kind) {
        case ExprKind::IntLiteral:
            os_ << "Int(" << static_cast<const IntLiteralExpr&>(expr).value << ")\n"; break;
        case ExprKind::FloatLiteral:
            os_ << "Float(" << static_cast<const FloatLiteralExpr&>(expr).value << ")\n"; break;
        case ExprKind::BoolLiteral:
            os_ << "Bool(" << (static_cast<const BoolLiteralExpr&>(expr).value ? "true" : "false") << ")\n"; break;
        case ExprKind::StringLiteral:
            os_ << "String(\"" << static_cast<const StringLiteralExpr&>(expr).value << "\")\n"; break;
        case ExprKind::Identifier:
            os_ << "Id(" << static_cast<const IdentifierExpr&>(expr).name << ")\n"; break;
        case ExprKind::Binary: {
            auto& b = static_cast<const BinaryExpr&>(expr);
            static const char* ops[] = {"+","-","*","/","%","<",">","<=",">=","==","!=","&&","||","&","|","^","<<",">>"};
            os_ << "BinOp(" << ops[static_cast<int>(b.op)] << ")\n";
            if (b.lhs) printExpr(*b.lhs, indent + 1);
            if (b.rhs) printExpr(*b.rhs, indent + 1);
            break;
        }
        case ExprKind::Unary: {
            auto& u = static_cast<const UnaryExpr&>(expr);
            os_ << "UnaryOp(" << unaryOpToString(u.op) << ")\n";
            if (u.operand) printExpr(*u.operand, indent + 1);
            break;
        }
        case ExprKind::Assign: {
            auto& a = static_cast<const AssignExpr&>(expr);
            os_ << "Assign(" << assignOpToString(a.op) << ")\n";
            if (a.target) printExpr(*a.target, indent + 1);
            if (a.value) printExpr(*a.value, indent + 1);
            break;
        }
        case ExprKind::Call: {
            auto& c = static_cast<const CallExpr&>(expr);
            os_ << "Call(" << c.callee;
            if (!c.typeArgs.empty()) {
                os_ << "<";
                for (size_t i = 0; i < c.typeArgs.size(); ++i) {
                    if (i > 0) os_ << ", ";
                    if (c.typeArgs[i]) printType(*c.typeArgs[i]);
                }
                os_ << ">";
            }
            os_ << ")\n";
            if (c.calleeExpr) {
                pad(indent + 1); os_ << "Callee:\n";
                printExpr(*c.calleeExpr, indent + 2);
            }
            for (const auto& a : c.args) {
                if (a) printExpr(*a, indent + 1);
            }
            break;
        }
        case ExprKind::MethodCall: {
            auto& mc = static_cast<const MethodCallExpr&>(expr);
            os_ << "MethodCall(" << (mc.isArrow ? "->" : ".") << mc.methodName;
            if (!mc.typeArgs.empty()) {
                os_ << "<";
                for (size_t i = 0; i < mc.typeArgs.size(); ++i) {
                    if (i > 0) os_ << ", ";
                    if (mc.typeArgs[i]) printType(*mc.typeArgs[i]);
                }
                os_ << ">";
            }
            os_ << ")\n";
            if (mc.object) printExpr(*mc.object, indent + 1);
            for (const auto& a : mc.args) {
                if (a) printExpr(*a, indent + 1);
            }
            break;
        }
        case ExprKind::Index: {
            auto& i = static_cast<const IndexExpr&>(expr);
            os_ << "Index\n";
            if (i.array) printExpr(*i.array, indent + 1);
            if (i.index) printExpr(*i.index, indent + 1);
            break;
        }
        case ExprKind::Field: {
            auto& f = static_cast<const FieldExpr&>(expr);
            os_ << "Field(" << (f.isArrow ? "->" : ".") << f.fieldName << ")\n";
            if (f.object) printExpr(*f.object, indent + 1);
            break;
        }
        case ExprKind::Cast: {
            auto& c = static_cast<const CastExpr&>(expr);
            os_ << "Cast(";
            if (c.targetType) printType(*c.targetType);
            else os_ << "<null>";
            os_ << ")\n";
            if (c.operand) printExpr(*c.operand, indent + 1);
            break;
        }
        case ExprKind::ArrayInit: {
            auto& a = static_cast<const ArrayInitExpr&>(expr);
            os_ << "ArrayInit\n";
            for (const auto& e : a.elements) {
                if (e) printExpr(*e, indent + 1);
            }
            break;
        }
        case ExprKind::CompoundInit: {
            auto& ci = static_cast<const CompoundInitExpr&>(expr);
            os_ << "CompoundInit";
            if (ci.type) { os_ << " "; printType(*ci.type); }
            os_ << "\n";
            for (const auto& f : ci.fields) {
                pad(indent + 1);
                if (!f.fieldName.empty()) os_ << "." << f.fieldName << " = ";
                os_ << "\n";
                if (f.value) printExpr(*f.value, indent + 2);
            }
            break;
        }
        case ExprKind::This: {
            os_ << "This\n";
            break;
        }
        case ExprKind::Construct: {
            auto& c = static_cast<const ConstructExpr&>(expr);
            os_ << "Construct(" << c.typeName;
            if (!c.typeArgs.empty()) {
                os_ << "<";
                for (size_t i = 0; i < c.typeArgs.size(); ++i) {
                    if (i > 0) os_ << ", ";
                    if (c.typeArgs[i]) printType(*c.typeArgs[i]);
                }
                os_ << ">";
            }
            os_ << ")\n";
            for (const auto& a : c.args) {
                if (a) printExpr(*a, indent + 1);
            }
            break;
        }
        case ExprKind::Match: {
            auto& m = static_cast<const MatchExpr&>(expr);
            os_ << "MatchExpr\n";
            if (m.expr) {
                pad(indent + 1); os_ << "Target:\n";
                printExpr(*m.expr, indent + 2);
            }
            for (const auto& c : m.cases) {
                pad(indent + 1);
                os_ << "Case(";
                switch (c.pattern.kind) {
                    case MatchPatternKind::Wildcard: os_ << "_"; break;
                    case MatchPatternKind::Literal: os_ << "literal"; break;
                    case MatchPatternKind::Variant:
                        if (!c.pattern.enumName.empty()) os_ << c.pattern.enumName << "::";
                        os_ << c.pattern.variantName;
                        break;
                    case MatchPatternKind::Binding:
                        os_ << (c.pattern.bindings.empty() ? "" : c.pattern.bindings[0]);
                        break;
                }
                os_ << ")\n";
                if (c.pattern.kind == MatchPatternKind::Literal && c.pattern.literalExpr) {
                    pad(indent + 2); os_ << "PatternExpr:\n";
                    printExpr(*c.pattern.literalExpr, indent + 3);
                }
                if (c.guard) {
                    pad(indent + 2); os_ << "Guard:\n";
                    printExpr(*c.guard, indent + 3);
                }
                if (c.body) printStmt(*c.body, indent + 2);
            }
            break;
        }
        case ExprKind::Try: {
            auto& t = static_cast<const TryExpr&>(expr);
            os_ << "TryExpr\n";
            if (t.operand) printExpr(*t.operand, indent + 1);
            break;
        }
        case ExprKind::Ternary: {
            auto& t = static_cast<const TernaryExpr&>(expr);
            os_ << "TernaryExpr\n";
            if (t.condition) {
                pad(indent + 1); os_ << "Cond:\n";
                printExpr(*t.condition, indent + 2);
            }
            if (t.thenExpr) {
                pad(indent + 1); os_ << "Then:\n";
                printExpr(*t.thenExpr, indent + 2);
            }
            if (t.elseExpr) {
                pad(indent + 1); os_ << "Else:\n";
                printExpr(*t.elseExpr, indent + 2);
            }
            break;
        }
        case ExprKind::Tuple: {
            auto& te = static_cast<const TupleExpr&>(expr);
            os_ << "TupleExpr\n";
            for (const auto& el : te.elements) {
                if (el) printExpr(*el, indent + 1);
            }
            break;
        }
        case ExprKind::TupleIndex: {
            auto& tie = static_cast<const TupleIndexExpr&>(expr);
            os_ << "TupleIndex(" << tie.index << ")\n";
            if (tie.tuple) printExpr(*tie.tuple, indent + 1);
            break;
        }
        case ExprKind::Lambda: {
            auto& le = static_cast<const LambdaExpr&>(expr);
            os_ << "Lambda(";
            for (size_t i = 0; i < le.params.size(); ++i) {
                if (i > 0) os_ << ", ";
                os_ << le.params[i].name;
            }
            os_ << ")";
            if (le.returnType) {
                os_ << " -> ";
                printType(*le.returnType);
            }
            os_ << "\n";
            if (le.exprBody) printExpr(*le.exprBody, indent + 1);
            if (le.blockBody) printStmt(*le.blockBody, indent + 1);
            break;
        }
        case ExprKind::Range: {
            auto& re = static_cast<const RangeExpr&>(expr);
            os_ << "Range\n";
            if (re.start) {
                pad(indent + 1); os_ << "Start:\n";
                printExpr(*re.start, indent + 2);
            }
            if (re.end) {
                pad(indent + 1); os_ << "End:\n";
                printExpr(*re.end, indent + 2);
            }
            break;
        }
        case ExprKind::Await: {
            auto& aw = static_cast<const AwaitExpr&>(expr);
            os_ << "Await\n";
            if (aw.operand) printExpr(*aw.operand, indent + 1);
            break;
        }
        case ExprKind::Sizeof: {
            auto& se = static_cast<const SizeofExpr&>(expr);
            os_ << "Sizeof(" << se.evaluatedSize << ")\n";
            if (se.targetType) printType(*se.targetType);
            else if (se.targetExpr) printExpr(*se.targetExpr, indent + 1);
            break;
        }
    }
}

} // namespace tamarin::ast
