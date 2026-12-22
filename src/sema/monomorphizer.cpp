// monomorphizer.cpp - Generic AST cloning, type substitution, and name mangling.

#include "tamarin/sema/monomorphizer.h"
#include <algorithm>

namespace tamarin::sema {

using namespace ast;

// Mangling and recursion-depth guards.
// Guard recursive AST/type walks so cyclic generic expansions terminate cleanly.
static constexpr int MAX_MONO_DEPTH = 256;

static ast::TypePtr typeToASTTypeNodeImpl(const Type* type, SourceLocation loc, int depth);
static ast::TypePtr substituteTypeImpl(const ast::TypeNode* node, const TypeSubstMap& subst, int depth);
static ast::ExprPtr substituteExprImpl(const ast::Expr* expr, const TypeSubstMap& subst, int depth);
static ast::StmtPtr substituteStmtImpl(const ast::Stmt* stmt, const TypeSubstMap& subst, int depth);

// Encode punctuation into alphanumeric tokens so specialized names stay valid C/LLVM identifiers.
static std::string sanitizeMangleIdent(const std::string& str) {
    std::string out;
    out.reserve(str.size() + 8);
    for (char c : str) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_') {
            out += c;
        } else {
            switch (c) {
                case '*': out += "_P_"; break;
                case '&': out += "_A_"; break;
                case '[': out += "_L_"; break;
                case ']': out += "_R_"; break;
                case '<': out += "_LT_"; break;
                case '>': out += "_GT_"; break;
                case ':': out += "_C_"; break;
                case ',': out += "_"; break;
                case ' ': out += "_"; break;
                case '.': out += "_"; break;
                case '(': out += "_LP_"; break;
                case ')': out += "_RP_"; break;
                default:  out += '_'; break;
            }
        }
    }
    return out;
}

static std::string mangleTypeImpl(const Type* type, int depth) {
    if (!type || depth > MAX_MONO_DEPTH) return "unknown";
    switch (type->kind) {
        case TypeKind::Void:       return "void";
        case TypeKind::Bool:       return "bool";
        case TypeKind::I8:         return "i8";
        case TypeKind::I16:        return "i16";
        case TypeKind::I32:        return "int";
        case TypeKind::I64:        return "long";
        case TypeKind::I128:       return "i128";
        case TypeKind::Isize:      return "isize";
        case TypeKind::U8:         return "u8";
        case TypeKind::U16:        return "u16";
        case TypeKind::U32:        return "uint";
        case TypeKind::U64:        return "ulong";
        case TypeKind::U128:       return "u128";
        case TypeKind::Usize:      return "usize";
        case TypeKind::F32:        return "float";
        case TypeKind::F64:        return "double";
        case TypeKind::Struct:
        case TypeKind::Class:
        case TypeKind::Interface:  return sanitizeMangleIdent(type->structName);
        case TypeKind::Enum:       return sanitizeMangleIdent(type->enumName);
        case TypeKind::Named:      return sanitizeMangleIdent(type->name);
        case TypeKind::Reference:
            return std::string(type->isPointer() ? "ptr_" : "ref_") +
                   (type->isConstRef ? "c_" : "") +
                   mangleTypeImpl(type->elementType, depth + 1);
        case TypeKind::Array:
            return "arr_" + std::to_string(type->arraySize) + "_" +
                   (type->isConst ? "c_" : "") +
                   mangleTypeImpl(type->elementType, depth + 1);
        case TypeKind::ArrayView:
            return std::string("slice_") +
                   (type->isConst ? "c_" : "") +
                   mangleTypeImpl(type->elementType, depth + 1);
        case TypeKind::Handle:
            return "Handle_" + mangleTypeImpl(type->elementType, depth + 1);
        case TypeKind::Task:
            return "Task_" + (type->elementType ? mangleTypeImpl(type->elementType, depth + 1) : std::string("void"));
        case TypeKind::Slab:
            return "Slab_" + std::to_string(type->arraySize) + "_" + mangleTypeImpl(type->elementType, depth + 1);
        case TypeKind::Tuple: {
            std::string s = "tup_" + std::to_string(type->tupleElements.size()) + "_";
            for (const auto* el : type->tupleElements) {
                s += mangleTypeImpl(el, depth + 1) + "_";
            }
            return s + "end";
        }
        case TypeKind::Function: {
            std::string s = "fn_" + std::to_string(type->paramTypes.size()) + "_";
            for (const auto* p : type->paramTypes) {
                s += mangleTypeImpl(p, depth + 1) + "_";
            }
            return s + "ret_" + mangleTypeImpl(type->returnType, depth + 1);
        }
        case TypeKind::SIMDVector:
            return mangleTypeImpl(type->elementType, depth + 1) + std::to_string(type->vectorWidth);
    }
    return "unknown";
}

static std::string mangleTypeNodeImpl(const ast::TypeNode* node, int depth) {
    if (!node || depth > MAX_MONO_DEPTH) return "unknown";
    switch (node->kind) {
        case TypeNodeKind::Primitive: {
            auto& pt = static_cast<const PrimitiveTypeNode&>(*node);
            switch (pt.primKind) {
                case PrimitiveKind::Void: return "void";
                case PrimitiveKind::Bool: return "bool";
                case PrimitiveKind::Char: return "char";
                case PrimitiveKind::Byte: return "byte";
                case PrimitiveKind::Short: return "short";
                case PrimitiveKind::Int: return "int";
                case PrimitiveKind::Long: return "long";
                case PrimitiveKind::UnsignedChar: return "uchar";
                case PrimitiveKind::UnsignedShort: return "ushort";
                case PrimitiveKind::UnsignedInt: return "uint";
                case PrimitiveKind::UnsignedLong: return "ulong";
                case PrimitiveKind::Float: return "float";
                case PrimitiveKind::Double: return "double";
                case PrimitiveKind::SizeT: return "size_t";
                case PrimitiveKind::PtrdiffT: return "ptrdiff_t";
                case PrimitiveKind::U8: return "u8";
                case PrimitiveKind::U16: return "u16";
                case PrimitiveKind::U32: return "u32";
                case PrimitiveKind::U64: return "u64";
                case PrimitiveKind::U128: return "u128";
                case PrimitiveKind::Usize: return "usize";
                case PrimitiveKind::I8: return "i8";
                case PrimitiveKind::I16: return "i16";
                case PrimitiveKind::I32: return "i32";
                case PrimitiveKind::I64: return "i64";
                case PrimitiveKind::I128: return "i128";
                case PrimitiveKind::Isize: return "isize";
                case PrimitiveKind::Float4: return "float4";
                case PrimitiveKind::Float8: return "float8";
                case PrimitiveKind::Int4: return "int4";
                case PrimitiveKind::Int8: return "int8";
                case PrimitiveKind::Int16: return "int16";
            }
            return "prim";
        }
        case TypeNodeKind::Array: {
            auto& at = static_cast<const ArrayTypeNode&>(*node);
            if (!at.sizeExpr) {
                return std::string("slice_") + (at.isConst ? "c_" : "") +
                       mangleTypeNodeImpl(at.elementType.get(), depth + 1);
            }
            std::string szPart;
            if (at.sizeExpr->kind == ExprKind::IntLiteral) {
                szPart = std::to_string(static_cast<const IntLiteralExpr&>(*at.sizeExpr).value) + "_";
            }
            return "arr_" + szPart + (at.isConst ? "c_" : "") +
                   mangleTypeNodeImpl(at.elementType.get(), depth + 1);
        }
        case TypeNodeKind::Named: {
            auto& nt = static_cast<const NamedTypeNode&>(*node);
            std::string res = sanitizeMangleIdent(nt.name);
            for (const auto& a : nt.typeArgs) {
                res += "__" + mangleTypeNodeImpl(a.get(), depth + 1);
            }
            return res;
        }
        case TypeNodeKind::Reference: {
            auto& rt = static_cast<const ReferenceTypeNode&>(*node);
            return std::string(rt.isPointer ? "ptr_" : "ref_") +
                   (rt.isConst ? "c_" : "") +
                   mangleTypeNodeImpl(rt.referentType.get(), depth + 1);
        }
        case TypeNodeKind::Handle: {
            auto& ht = static_cast<const HandleTypeNode&>(*node);
            return "Handle_" + mangleTypeNodeImpl(ht.innerType.get(), depth + 1);
        }
        case TypeNodeKind::Slab: {
            auto& st = static_cast<const SlabTypeNode&>(*node);
            std::string capPart;
            if (st.capacityExpr && st.capacityExpr->kind == ExprKind::IntLiteral) {
                capPart = std::to_string(static_cast<const IntLiteralExpr&>(*st.capacityExpr).value) + "_";
            }
            return "Slab_" + capPart + mangleTypeNodeImpl(st.elementType.get(), depth + 1);
        }
        case TypeNodeKind::Auto: {
            return "auto";
        }
        case TypeNodeKind::Tuple: {
            auto& tt = static_cast<const TupleTypeNode&>(*node);
            std::string s = "tup_" + std::to_string(tt.elements.size()) + "_";
            for (const auto& el : tt.elements) s += mangleTypeNodeImpl(el.get(), depth + 1) + "_";
            return s + "end";
        }
        case TypeNodeKind::Function: {
            auto& ft = static_cast<const FunctionTypeNode&>(*node);
            std::string s = "fn_" + std::to_string(ft.paramTypes.size()) + "_";
            for (const auto& p : ft.paramTypes) s += mangleTypeNodeImpl(p.get(), depth + 1) + "_";
            return s + "ret_" + mangleTypeNodeImpl(ft.returnType.get(), depth + 1);
        }
        case TypeNodeKind::Task: {
            auto& tt = static_cast<const TaskTypeNode&>(*node);
            return "Task_" + (tt.elementType ? mangleTypeNodeImpl(tt.elementType.get(), depth + 1) : "void");
        }
    }
    return "unknown";
}

// Canonical specialization name: <baseName>__<mangledArg1>__<mangledArg2>...
std::string Monomorphizer::mangleSpecialization(
    const std::string& baseName,
    const std::vector<const Type*>& typeArgs) {
    std::string mangled = baseName;
    for (const auto* t : typeArgs) {
        mangled += "__";
        if (t) {
            mangled += mangleTypeImpl(t, 0);
        } else {
            mangled += "unknown";
        }
    }
    return mangled;
}

std::string Monomorphizer::mangleTypeNode(const ast::TypeNode* node) {
    return mangleTypeNodeImpl(node, 0);
}

ast::TypePtr Monomorphizer::typeToASTTypeNode(const Type* type, SourceLocation loc) {
    return typeToASTTypeNodeImpl(type, loc, 0);
}

static ast::TypePtr typeToASTTypeNodeImpl(const Type* type, SourceLocation loc, int depth) {
    if (!type || depth > MAX_MONO_DEPTH) return std::make_unique<PrimitiveTypeNode>(PrimitiveKind::Int, loc);

    switch (type->kind) {
        case TypeKind::Void:  return std::make_unique<PrimitiveTypeNode>(PrimitiveKind::Void, loc);
        case TypeKind::Bool:  return std::make_unique<PrimitiveTypeNode>(PrimitiveKind::Bool, loc);
        case TypeKind::I8:    return std::make_unique<PrimitiveTypeNode>(PrimitiveKind::I8, loc);
        case TypeKind::I16:   return std::make_unique<PrimitiveTypeNode>(PrimitiveKind::I16, loc);
        case TypeKind::I32:   return std::make_unique<PrimitiveTypeNode>(PrimitiveKind::I32, loc);
        case TypeKind::I64:   return std::make_unique<PrimitiveTypeNode>(PrimitiveKind::I64, loc);
        case TypeKind::I128:  return std::make_unique<PrimitiveTypeNode>(PrimitiveKind::I128, loc);
        case TypeKind::Isize: return std::make_unique<PrimitiveTypeNode>(PrimitiveKind::Isize, loc);
        case TypeKind::U8:    return std::make_unique<PrimitiveTypeNode>(PrimitiveKind::U8, loc);
        case TypeKind::U16:   return std::make_unique<PrimitiveTypeNode>(PrimitiveKind::U16, loc);
        case TypeKind::U32:   return std::make_unique<PrimitiveTypeNode>(PrimitiveKind::U32, loc);
        case TypeKind::U64:   return std::make_unique<PrimitiveTypeNode>(PrimitiveKind::U64, loc);
        case TypeKind::U128:  return std::make_unique<PrimitiveTypeNode>(PrimitiveKind::U128, loc);
        case TypeKind::Usize: return std::make_unique<PrimitiveTypeNode>(PrimitiveKind::Usize, loc);
        case TypeKind::F32:   return std::make_unique<PrimitiveTypeNode>(PrimitiveKind::Float, loc);
        case TypeKind::F64:   return std::make_unique<PrimitiveTypeNode>(PrimitiveKind::Double, loc);
        case TypeKind::Struct:
        case TypeKind::Class:
        case TypeKind::Interface:
            return std::make_unique<NamedTypeNode>(type->structName, loc);
        case TypeKind::Enum:
            return std::make_unique<NamedTypeNode>(type->enumName, loc);
        case TypeKind::Reference:
            return std::make_unique<ReferenceTypeNode>(
                typeToASTTypeNodeImpl(type->elementType, loc, depth + 1), type->isConstRef, loc, type->isPointer());
        case TypeKind::Handle:
            return std::make_unique<HandleTypeNode>(typeToASTTypeNodeImpl(type->elementType, loc, depth + 1), loc);
        case TypeKind::Slab: {
            ast::ExprPtr cap = (type->arraySize > 0)
                ? std::make_unique<IntLiteralExpr>(type->arraySize, loc)
                : nullptr;
            return std::make_unique<SlabTypeNode>(
                typeToASTTypeNodeImpl(type->elementType, loc, depth + 1), std::move(cap), loc);
        }
        case TypeKind::Array:
            return std::make_unique<ArrayTypeNode>(typeToASTTypeNodeImpl(type->elementType, loc, depth + 1),
                                                   std::make_unique<IntLiteralExpr>(type->arraySize, loc), loc, type->isConst);
        case TypeKind::ArrayView:
            return std::make_unique<ArrayTypeNode>(typeToASTTypeNodeImpl(type->elementType, loc, depth + 1), nullptr, loc, type->isConst);
        case TypeKind::Tuple: {
            std::vector<TypePtr> elems;
            for (auto el : type->tupleElements) elems.push_back(typeToASTTypeNodeImpl(el, loc, depth + 1));
            return std::make_unique<TupleTypeNode>(std::move(elems), loc);
        }
        case TypeKind::Task:
            return std::make_unique<TaskTypeNode>(typeToASTTypeNodeImpl(type->elementType, loc, depth + 1), loc);
        case TypeKind::Function: {
            std::vector<TypePtr> params;
            for (auto p : type->paramTypes) params.push_back(typeToASTTypeNodeImpl(p, loc, depth + 1));
            return std::make_unique<FunctionTypeNode>(std::move(params), typeToASTTypeNodeImpl(type->returnType, loc, depth + 1), loc);
        }
        case TypeKind::SIMDVector: {
            if (type->elementType && type->elementType->isFloat()) {
                if (type->vectorWidth == 4) return std::make_unique<PrimitiveTypeNode>(PrimitiveKind::Float4, loc);
                if (type->vectorWidth == 8) return std::make_unique<PrimitiveTypeNode>(PrimitiveKind::Float8, loc);
            } else if (type->elementType && type->elementType->isInteger()) {
                if (type->vectorWidth == 4) return std::make_unique<PrimitiveTypeNode>(PrimitiveKind::Int4, loc);
                if (type->vectorWidth == 8) return std::make_unique<PrimitiveTypeNode>(PrimitiveKind::Int8, loc);
                if (type->vectorWidth == 16) return std::make_unique<PrimitiveTypeNode>(PrimitiveKind::Int16, loc);
            }
            return std::make_unique<NamedTypeNode>(type->toString(), loc);
        }
        default:
            return std::make_unique<NamedTypeNode>(type->toString(), loc);
    }
}

// Type substitution.

ast::TypePtr Monomorphizer::substituteType(const ast::TypeNode* node, const TypeSubstMap& subst) {
    return substituteTypeImpl(node, subst, 0);
}

static ast::TypePtr substituteTypeImpl(const ast::TypeNode* node, const TypeSubstMap& subst, int depth) {
    if (!node || depth > MAX_MONO_DEPTH) return nullptr;

    switch (node->kind) {
        case TypeNodeKind::Primitive: {
            auto& pt = static_cast<const PrimitiveTypeNode&>(*node);
            return std::make_unique<PrimitiveTypeNode>(pt.primKind, pt.loc);
        }
        case TypeNodeKind::Array: {
            auto& at = static_cast<const ArrayTypeNode&>(*node);
            auto elem = substituteTypeImpl(at.elementType.get(), subst, depth + 1);
            auto sz = substituteExprImpl(at.sizeExpr.get(), subst, depth + 1);
            return std::make_unique<ArrayTypeNode>(std::move(elem), std::move(sz), at.loc, at.isConst);
        }
        case TypeNodeKind::Named: {
            auto& nt = static_cast<const NamedTypeNode&>(*node);
            // Check if nt.name is a type parameter being replaced
            auto it = subst.find(nt.name);
            if (it != subst.end() && it->second) {
                // Return a clone of the substituted concrete type node
                return substituteTypeImpl(it->second, {}, depth + 1);
            }
            // Otherwise, recursively substitute any nested typeArgs
            std::vector<TypePtr> specializedArgs;
            for (const auto& arg : nt.typeArgs) {
                specializedArgs.push_back(substituteTypeImpl(arg.get(), subst, depth + 1));
            }
            return std::make_unique<NamedTypeNode>(nt.name, std::move(specializedArgs), nt.loc);
        }
        case TypeNodeKind::Reference: {
            auto& rt = static_cast<const ReferenceTypeNode&>(*node);
            auto elem = substituteTypeImpl(rt.referentType.get(), subst, depth + 1);
            return std::make_unique<ReferenceTypeNode>(std::move(elem), rt.isConst, rt.loc, rt.isPointer);
        }
        case TypeNodeKind::Handle: {
            auto& ht = static_cast<const HandleTypeNode&>(*node);
            auto inner = substituteTypeImpl(ht.innerType.get(), subst, depth + 1);
            return std::make_unique<HandleTypeNode>(std::move(inner), ht.loc);
        }
        case TypeNodeKind::Slab: {
            auto& st = static_cast<const SlabTypeNode&>(*node);
            auto elem = substituteTypeImpl(st.elementType.get(), subst, depth + 1);
            auto cap = substituteExprImpl(st.capacityExpr.get(), subst, depth + 1);
            return std::make_unique<SlabTypeNode>(std::move(elem), std::move(cap), st.loc);
        }
        case TypeNodeKind::Auto: {
            auto& at = static_cast<const AutoTypeNode&>(*node);
            return std::make_unique<AutoTypeNode>(at.loc, at.isConst);
        }
        case TypeNodeKind::Tuple: {
            auto& tt = static_cast<const TupleTypeNode&>(*node);
            std::vector<TypePtr> elems;
            for (const auto& el : tt.elements) {
                elems.push_back(substituteTypeImpl(el.get(), subst, depth + 1));
            }
            return std::make_unique<TupleTypeNode>(std::move(elems), tt.loc);
        }
        case TypeNodeKind::Function: {
            auto& ft = static_cast<const FunctionTypeNode&>(*node);
            std::vector<TypePtr> params;
            for (const auto& p : ft.paramTypes) {
                params.push_back(substituteTypeImpl(p.get(), subst, depth + 1));
            }
            auto ret = substituteTypeImpl(ft.returnType.get(), subst, depth + 1);
            return std::make_unique<FunctionTypeNode>(std::move(params), std::move(ret), ft.loc);
        }
        case TypeNodeKind::Task: {
            auto& tt = static_cast<const TaskTypeNode&>(*node);
            auto elem = substituteTypeImpl(tt.elementType.get(), subst, depth + 1);
            return std::make_unique<TaskTypeNode>(std::move(elem), tt.loc);
        }
    }
    return nullptr;
}

// Expression substitution.

ast::ExprPtr Monomorphizer::substituteExpr(const ast::Expr* expr, const TypeSubstMap& subst) {
    return substituteExprImpl(expr, subst, 0);
}

static ast::ExprPtr substituteExprImpl(const ast::Expr* expr, const TypeSubstMap& subst, int depth) {
    if (!expr || depth > MAX_MONO_DEPTH) return nullptr;

    switch (expr->kind) {
        case ExprKind::IntLiteral: {
            auto& e = static_cast<const IntLiteralExpr&>(*expr);
            return std::make_unique<IntLiteralExpr>(e.value, e.loc);
        }
        case ExprKind::FloatLiteral: {
            auto& e = static_cast<const FloatLiteralExpr&>(*expr);
            return std::make_unique<FloatLiteralExpr>(e.value, e.loc, e.isSinglePrecision);
        }
        case ExprKind::BoolLiteral: {
            auto& e = static_cast<const BoolLiteralExpr&>(*expr);
            return std::make_unique<BoolLiteralExpr>(e.value, e.loc);
        }
        case ExprKind::StringLiteral: {
            auto& e = static_cast<const StringLiteralExpr&>(*expr);
            return std::make_unique<StringLiteralExpr>(e.value, e.loc);
        }
        case ExprKind::Identifier: {
            auto& e = static_cast<const IdentifierExpr&>(*expr);
            size_t colon = e.name.find("::");
            if (colon != std::string::npos) {
                std::string pfx = e.name.substr(0, colon);
                auto it = subst.find(pfx);
                if (it != subst.end() && it->second && it->second->kind == TypeNodeKind::Named) {
                    std::string resolved = static_cast<const NamedTypeNode&>(*it->second).name;
                    if (!static_cast<const NamedTypeNode&>(*it->second).typeArgs.empty()) {
                        resolved = mangleTypeNodeImpl(it->second, depth + 1);
                    }
                    return std::make_unique<IdentifierExpr>(resolved + e.name.substr(colon), e.loc);
                }
            }
            return std::make_unique<IdentifierExpr>(e.name, e.loc);
        }
        case ExprKind::Binary: {
            auto& e = static_cast<const BinaryExpr&>(*expr);
            auto lhs = substituteExprImpl(e.lhs.get(), subst, depth + 1);
            auto rhs = substituteExprImpl(e.rhs.get(), subst, depth + 1);
            auto res = std::make_unique<BinaryExpr>(e.op, std::move(lhs), std::move(rhs), e.loc);
            res->overloadedMethod = e.overloadedMethod;
            return res;
        }
        case ExprKind::Unary: {
            auto& e = static_cast<const UnaryExpr&>(*expr);
            auto op = substituteExprImpl(e.operand.get(), subst, depth + 1);
            auto res = std::make_unique<UnaryExpr>(e.op, std::move(op), e.loc);
            res->overloadedMethod = e.overloadedMethod;
            return res;
        }
        case ExprKind::Assign: {
            auto& e = static_cast<const AssignExpr&>(*expr);
            auto target = substituteExprImpl(e.target.get(), subst, depth + 1);
            auto val = substituteExprImpl(e.value.get(), subst, depth + 1);
            return std::make_unique<AssignExpr>(e.op, std::move(target), std::move(val), e.loc);
        }
        case ExprKind::Call: {
            auto& e = static_cast<const CallExpr&>(*expr);
            std::vector<TypePtr> typeArgs;
            for (const auto& ta : e.typeArgs) {
                typeArgs.push_back(substituteTypeImpl(ta.get(), subst, depth + 1));
            }
            std::vector<ExprPtr> args;
            for (const auto& a : e.args) {
                args.push_back(substituteExprImpl(a.get(), subst, depth + 1));
            }
            if (e.calleeExpr) {
                auto callee = substituteExprImpl(e.calleeExpr.get(), subst, depth + 1);
                auto res = std::make_unique<CallExpr>(std::move(callee), std::move(args), e.loc);
                res->typeArgs = std::move(typeArgs);
                return res;
            }
            if (typeArgs.empty()) {
                auto it = subst.find(e.callee);
                if (it != subst.end() && it->second && it->second->kind == TypeNodeKind::Named) {
                    const auto& nt = static_cast<const NamedTypeNode&>(*it->second);
                    std::string resolvedName = nt.typeArgs.empty() ? nt.name : mangleTypeNodeImpl(it->second, depth + 1);
                    return std::make_unique<ConstructExpr>(resolvedName, std::move(args), e.loc);
                }
                size_t colon = e.callee.find("::");
                if (colon != std::string::npos) {
                    std::string pfx = e.callee.substr(0, colon);
                    auto pit = subst.find(pfx);
                    if (pit != subst.end() && pit->second && pit->second->kind == TypeNodeKind::Named) {
                        const auto& nt = static_cast<const NamedTypeNode&>(*pit->second);
                        std::string resolved = nt.typeArgs.empty() ? nt.name : mangleTypeNodeImpl(pit->second, depth + 1);
                        return std::make_unique<CallExpr>(resolved + e.callee.substr(colon), std::move(typeArgs), std::move(args), e.loc);
                    }
                }
            }
            return std::make_unique<CallExpr>(e.callee, std::move(typeArgs), std::move(args), e.loc);
        }
        case ExprKind::MethodCall: {
            auto& e = static_cast<const MethodCallExpr&>(*expr);
            auto obj = substituteExprImpl(e.object.get(), subst, depth + 1);
            std::vector<TypePtr> typeArgs;
            for (const auto& ta : e.typeArgs) {
                typeArgs.push_back(substituteTypeImpl(ta.get(), subst, depth + 1));
            }
            std::vector<ExprPtr> args;
            for (const auto& a : e.args) {
                args.push_back(substituteExprImpl(a.get(), subst, depth + 1));
            }
            return std::make_unique<MethodCallExpr>(std::move(obj), e.methodName, std::move(typeArgs), std::move(args), e.isArrow, e.loc);
        }
        case ExprKind::Index: {
            auto& e = static_cast<const IndexExpr&>(*expr);
            auto arr = substituteExprImpl(e.array.get(), subst, depth + 1);
            auto idx = substituteExprImpl(e.index.get(), subst, depth + 1);
            auto res = std::make_unique<IndexExpr>(std::move(arr), std::move(idx), e.loc);
            res->overloadedMethod = e.overloadedMethod;
            return res;
        }
        case ExprKind::Field: {
            auto& e = static_cast<const FieldExpr&>(*expr);
            auto obj = substituteExprImpl(e.object.get(), subst, depth + 1);
            return std::make_unique<FieldExpr>(std::move(obj), e.fieldName, e.isArrow, e.loc);
        }
        case ExprKind::Cast: {
            auto& e = static_cast<const CastExpr&>(*expr);
            auto ty = substituteTypeImpl(e.targetType.get(), subst, depth + 1);
            auto op = substituteExprImpl(e.operand.get(), subst, depth + 1);
            return std::make_unique<CastExpr>(std::move(ty), std::move(op), e.loc);
        }
        case ExprKind::ArrayInit: {
            auto& e = static_cast<const ArrayInitExpr&>(*expr);
            std::vector<ExprPtr> elems;
            for (const auto& el : e.elements) {
                elems.push_back(substituteExprImpl(el.get(), subst, depth + 1));
            }
            return std::make_unique<ArrayInitExpr>(std::move(elems), e.loc);
        }
        case ExprKind::CompoundInit: {
            auto& e = static_cast<const CompoundInitExpr&>(*expr);
            auto ty = substituteTypeImpl(e.type.get(), subst, depth + 1);
            std::vector<StructInitField> fields;
            for (const auto& f : e.fields) {
                fields.push_back(StructInitField{
                    f.fieldName,
                    substituteExprImpl(f.value.get(), subst, depth + 1),
                    f.loc
                });
            }
            return std::make_unique<CompoundInitExpr>(std::move(ty), std::move(fields), e.loc);
        }
        case ExprKind::This: {
            return std::make_unique<ThisExpr>(expr->loc);
        }
        case ExprKind::Construct: {
            auto& e = static_cast<const ConstructExpr&>(*expr);
            std::string typeName = e.typeName;
            auto it = subst.find(typeName);
            if (it != subst.end() && it->second) {
                typeName = mangleTypeNodeImpl(it->second, depth + 1);
            }
            std::vector<ExprPtr> args;
            for (const auto& a : e.args) {
                args.push_back(substituteExprImpl(a.get(), subst, depth + 1));
            }
            return std::make_unique<ConstructExpr>(typeName, std::move(args), e.loc);
        }
        case ExprKind::Match: {
            auto& e = static_cast<const MatchExpr&>(*expr);
            auto matchExpr = substituteExprImpl(e.expr.get(), subst, depth + 1);
            std::vector<MatchCase> cases;
            for (const auto& c : e.cases) {
                MatchCase mc;
                mc.pattern.kind = c.pattern.kind;
                mc.pattern.loc = c.pattern.loc;
                mc.pattern.enumName = c.pattern.enumName;
                auto it = subst.find(mc.pattern.enumName);
                if (it != subst.end() && it->second) {
                    mc.pattern.enumName = mangleTypeNodeImpl(it->second, depth + 1);
                }
                mc.pattern.variantName = c.pattern.variantName;
                mc.pattern.bindings = c.pattern.bindings;
                mc.pattern.literalExpr = substituteExprImpl(c.pattern.literalExpr.get(), subst, depth + 1);
                mc.guard = substituteExprImpl(c.guard.get(), subst, depth + 1);
                mc.body = substituteStmtImpl(c.body.get(), subst, depth + 1);
                mc.loc = c.loc;
                cases.push_back(std::move(mc));
            }
            return std::make_unique<MatchExpr>(std::move(matchExpr), std::move(cases), e.loc);
        }
        case ExprKind::Try: {
            auto& e = static_cast<const TryExpr&>(*expr);
            auto op = substituteExprImpl(e.operand.get(), subst, depth + 1);
            return std::make_unique<TryExpr>(std::move(op), e.loc);
        }
        case ExprKind::Ternary: {
            auto& e = static_cast<const TernaryExpr&>(*expr);
            auto cond = substituteExprImpl(e.condition.get(), subst, depth + 1);
            auto thenE = substituteExprImpl(e.thenExpr.get(), subst, depth + 1);
            auto elseE = substituteExprImpl(e.elseExpr.get(), subst, depth + 1);
            return std::make_unique<TernaryExpr>(std::move(cond), std::move(thenE), std::move(elseE), e.loc);
        }
        case ExprKind::Tuple: {
            auto& e = static_cast<const TupleExpr&>(*expr);
            std::vector<ExprPtr> elems;
            for (const auto& el : e.elements) {
                elems.push_back(substituteExprImpl(el.get(), subst, depth + 1));
            }
            return std::make_unique<TupleExpr>(std::move(elems), e.loc);
        }
        case ExprKind::TupleIndex: {
            auto& e = static_cast<const TupleIndexExpr&>(*expr);
            auto tup = substituteExprImpl(e.tuple.get(), subst, depth + 1);
            return std::make_unique<TupleIndexExpr>(std::move(tup), e.index, e.loc);
        }
        case ExprKind::Lambda: {
            auto& e = static_cast<const LambdaExpr&>(*expr);
            std::vector<ParamDecl> params;
            for (const auto& p : e.params) {
                ParamDecl sp;
                sp.name = p.name;
                sp.isConst = p.isConst;
                sp.isArray = p.isArray;
                sp.loc = p.loc;
                if (p.type) sp.type = substituteTypeImpl(p.type.get(), subst, depth + 1);
                if (p.arraySize) sp.arraySize = substituteExprImpl(p.arraySize.get(), subst, depth + 1);
                if (p.defaultValue) sp.defaultValue = substituteExprImpl(p.defaultValue.get(), subst, depth + 1);
                params.push_back(std::move(sp));
            }
            TypePtr ret = nullptr;
            if (e.returnType) ret = substituteTypeImpl(e.returnType.get(), subst, depth + 1);
            ExprPtr exprB = nullptr;
            if (e.exprBody) exprB = substituteExprImpl(e.exprBody.get(), subst, depth + 1);
            std::unique_ptr<BlockStmt> blkB = nullptr;
            if (e.blockBody) {
                auto s = substituteStmtImpl(e.blockBody.get(), subst, depth + 1);
                blkB = std::unique_ptr<BlockStmt>(static_cast<BlockStmt*>(s.release()));
            }
            auto res = std::make_unique<LambdaExpr>(std::move(params), std::move(ret), std::move(exprB), std::move(blkB), e.loc);
            res->captures = e.captures;
            return res;
        }
        case ExprKind::Range: {
            auto& e = static_cast<const RangeExpr&>(*expr);
            auto s = substituteExprImpl(e.start.get(), subst, depth + 1);
            auto end = substituteExprImpl(e.end.get(), subst, depth + 1);
            return std::make_unique<RangeExpr>(std::move(s), std::move(end), e.loc);
        }
        case ExprKind::Await: {
            auto& e = static_cast<const AwaitExpr&>(*expr);
            auto op = substituteExprImpl(e.operand.get(), subst, depth + 1);
            return std::make_unique<AwaitExpr>(std::move(op), e.loc);
        }
        case ExprKind::Sizeof: {
            auto& e = static_cast<const SizeofExpr&>(*expr);
            if (e.targetType) {
                auto ty = substituteTypeImpl(e.targetType.get(), subst, depth + 1);
                auto res = std::make_unique<SizeofExpr>(std::move(ty), e.loc);
                res->evaluatedSize = e.evaluatedSize;
                return res;
            }
            auto op = substituteExprImpl(e.targetExpr.get(), subst, depth + 1);
            auto res = std::make_unique<SizeofExpr>(std::move(op), e.loc);
            res->evaluatedSize = e.evaluatedSize;
            return res;
        }
    }
    return nullptr;
}

// Statement substitution.

ast::StmtPtr Monomorphizer::substituteStmt(const ast::Stmt* stmt, const TypeSubstMap& subst) {
    return substituteStmtImpl(stmt, subst, 0);
}

static ast::StmtPtr substituteStmtImpl(const ast::Stmt* stmt, const TypeSubstMap& subst, int depth) {
    if (!stmt || depth > MAX_MONO_DEPTH) return nullptr;

    switch (stmt->kind) {
        case StmtKind::Expr: {
            auto& s = static_cast<const ExprStmt&>(*stmt);
            auto e = substituteExprImpl(s.expr.get(), subst, depth + 1);
            return std::make_unique<ExprStmt>(std::move(e), s.loc);
        }
        case StmtKind::VarDecl: {
            auto& s = static_cast<const VarDeclStmt&>(*stmt);
            auto ty = substituteTypeImpl(s.type.get(), subst, depth + 1);
            auto init = substituteExprImpl(s.initializer.get(), subst, depth + 1);
            auto arrSz = substituteExprImpl(s.arraySize.get(), subst, depth + 1);
            return std::make_unique<VarDeclStmt>(std::move(ty), s.name, std::move(init),
                                                 s.isConst, s.isArray, std::move(arrSz), s.loc);
        }
        case StmtKind::Block: {
            auto& s = static_cast<const BlockStmt&>(*stmt);
            std::vector<StmtPtr> stmts;
            for (const auto& child : s.stmts) {
                stmts.push_back(substituteStmtImpl(child.get(), subst, depth + 1));
            }
            return std::make_unique<BlockStmt>(std::move(stmts), s.loc, s.isUnsafe);
        }
        case StmtKind::If: {
            auto& s = static_cast<const IfStmt&>(*stmt);
            auto cond = substituteExprImpl(s.condition.get(), subst, depth + 1);
            auto thenB = substituteStmtImpl(s.thenBlock.get(), subst, depth + 1);
            StmtPtr elseB = nullptr;
            if (s.elseBlock) {
                elseB = substituteStmtImpl(s.elseBlock.get(), subst, depth + 1);
            }
            return std::make_unique<IfStmt>(std::move(cond), std::move(thenB), std::move(elseB), s.loc);
        }
        case StmtKind::While: {
            auto& s = static_cast<const WhileStmt&>(*stmt);
            auto cond = substituteExprImpl(s.condition.get(), subst, depth + 1);
            auto body = substituteStmtImpl(s.body.get(), subst, depth + 1);
            auto res = std::make_unique<WhileStmt>(std::move(cond), std::move(body), s.loc, s.unrollCount);
            res->vectorizeWidth = s.vectorizeWidth;
            res->interleaveCount = s.interleaveCount;
            res->vectorizeEnable = s.vectorizeEnable;
            return res;
        }
        case StmtKind::For: {
            auto& s = static_cast<const ForStmt&>(*stmt);
            auto init = substituteStmtImpl(s.init.get(), subst, depth + 1);
            auto cond = substituteExprImpl(s.condition.get(), subst, depth + 1);
            auto inc = substituteExprImpl(s.increment.get(), subst, depth + 1);
            auto body = substituteStmtImpl(s.body.get(), subst, depth + 1);
            auto res = std::make_unique<ForStmt>(std::move(init), std::move(cond), std::move(inc), std::move(body), s.loc, s.unrollCount);
            res->vectorizeWidth = s.vectorizeWidth;
            res->interleaveCount = s.interleaveCount;
            res->vectorizeEnable = s.vectorizeEnable;
            return res;
        }
        case StmtKind::Return: {
            auto& s = static_cast<const ReturnStmt&>(*stmt);
            auto val = substituteExprImpl(s.value.get(), subst, depth + 1);
            return std::make_unique<ReturnStmt>(std::move(val), s.loc);
        }
        case StmtKind::Break:
            return std::make_unique<BreakStmt>(stmt->loc);
        case StmtKind::Continue:
            return std::make_unique<ContinueStmt>(stmt->loc);
        case StmtKind::Defer: {
            auto& s = static_cast<const DeferStmt&>(*stmt);
            auto body = substituteStmtImpl(s.body.get(), subst, depth + 1);
            return std::make_unique<DeferStmt>(std::move(body), s.loc);
        }
        case StmtKind::Region: {
            auto& s = static_cast<const RegionStmt&>(*stmt);
            auto cap = substituteExprImpl(s.capacityExpr.get(), subst, depth + 1);
            auto body = std::unique_ptr<BlockStmt>(static_cast<BlockStmt*>(substituteStmtImpl(s.body.get(), subst, depth + 1).release()));
            return std::make_unique<RegionStmt>(s.name, std::move(cap), std::move(body), s.loc);
        }
        case StmtKind::Match: {
            auto& s = static_cast<const MatchStmt&>(*stmt);
            auto matchExpr = substituteExprImpl(s.expr.get(), subst, depth + 1);
            std::vector<MatchCase> cases;
            for (const auto& c : s.cases) {
                MatchCase mc;
                mc.pattern.kind = c.pattern.kind;
                mc.pattern.loc = c.pattern.loc;
                mc.pattern.enumName = c.pattern.enumName;
                auto it = subst.find(mc.pattern.enumName);
                if (it != subst.end() && it->second) {
                    mc.pattern.enumName = mangleTypeNodeImpl(it->second, depth + 1);
                }
                mc.pattern.variantName = c.pattern.variantName;
                mc.pattern.bindings = c.pattern.bindings;
                mc.pattern.literalExpr = substituteExprImpl(c.pattern.literalExpr.get(), subst, depth + 1);
                mc.guard = substituteExprImpl(c.guard.get(), subst, depth + 1);
                mc.body = substituteStmtImpl(c.body.get(), subst, depth + 1);
                mc.loc = c.loc;
                cases.push_back(std::move(mc));
            }
            return std::make_unique<MatchStmt>(std::move(matchExpr), std::move(cases), s.loc);
        }
        case StmtKind::ParallelFor: {
            auto& s = static_cast<const ParallelForStmt&>(*stmt);
            auto init = substituteStmtImpl(s.init.get(), subst, depth + 1);
            auto cond = substituteExprImpl(s.condition.get(), subst, depth + 1);
            auto inc = substituteExprImpl(s.increment.get(), subst, depth + 1);
            auto body = substituteStmtImpl(s.body.get(), subst, depth + 1);
            auto grain = substituteExprImpl(s.grainSize.get(), subst, depth + 1);
            std::vector<ReductionClause> reds;
            for (const auto& r : s.reductions) {
                reds.push_back(ReductionClause{r.op, r.varName, r.loc});
            }
            auto res = std::make_unique<ParallelForStmt>(std::move(init), std::move(cond),
                                                    std::move(inc), std::move(body),
                                                    std::move(grain), std::move(reds), s.loc);
            res->unrollCount = s.unrollCount;
            res->vectorizeWidth = s.vectorizeWidth;
            res->interleaveCount = s.interleaveCount;
            res->vectorizeEnable = s.vectorizeEnable;
            return res;
        }
        case StmtKind::TaskScope: {
            auto& s = static_cast<const TaskScopeStmt&>(*stmt);
            auto body = std::unique_ptr<BlockStmt>(static_cast<BlockStmt*>(substituteStmtImpl(s.body.get(), subst, depth + 1).release()));
            return std::make_unique<TaskScopeStmt>(std::move(body), s.loc);
        }
        case StmtKind::Spawn: {
            auto& s = static_cast<const SpawnStmt&>(*stmt);
            auto body = substituteStmtImpl(s.body.get(), subst, depth + 1);
            return std::make_unique<SpawnStmt>(std::move(body), s.loc);
        }
        case StmtKind::Select: {
            auto& s = static_cast<const SelectStmt&>(*stmt);
            std::vector<SelectCase> newCases;
            for (const auto& sc : s.cases) {
                SelectCase nc;
                nc.loc = sc.loc;
                if (sc.condition) nc.condition = substituteExprImpl(sc.condition.get(), subst, depth + 1);
                for (const auto& b : sc.body) {
                    nc.body.push_back(substituteStmtImpl(b.get(), subst, depth + 1));
                }
                newCases.push_back(std::move(nc));
            }
            std::vector<StmtPtr> newDef;
            for (const auto& b : s.defaultBody) {
                newDef.push_back(substituteStmtImpl(b.get(), subst, depth + 1));
            }
            return std::make_unique<SelectStmt>(std::move(newCases), std::move(newDef), s.hasDefault, s.loc);
        }
        case StmtKind::DestructureVarDecl: {
            auto& s = static_cast<const DestructureVarDeclStmt&>(*stmt);
            std::vector<TypePtr> newTypes;
            for (const auto& t : s.types) {
                newTypes.push_back(substituteTypeImpl(t.get(), subst, depth + 1));
            }
            auto init = substituteExprImpl(s.initializer.get(), subst, depth + 1);
            return std::make_unique<DestructureVarDeclStmt>(std::move(newTypes), s.names, std::move(init), s.isConst, s.loc);
        }
        case StmtKind::Switch: {
            auto& s = static_cast<const SwitchStmt&>(*stmt);
            auto cond = substituteExprImpl(s.condition.get(), subst, depth + 1);
            std::vector<CaseClause> newCases;
            for (const auto& c : s.cases) {
                CaseClause nc;
                if (c.value) nc.value = substituteExprImpl(c.value.get(), subst, depth + 1);
                for (const auto& b : c.body) {
                    nc.body.push_back(substituteStmtImpl(b.get(), subst, depth + 1));
                }
                newCases.push_back(std::move(nc));
            }
            return std::make_unique<SwitchStmt>(std::move(cond), std::move(newCases), s.loc);
        }
    }
    return nullptr;
}

// Declaration monomorphization (deep-clones templates and clears free type params).

std::unique_ptr<ast::FunctionDecl> Monomorphizer::monomorphizeFunction(
    const ast::FunctionDecl& templateFn,
    const std::string& specializedName,
    const TypeSubstMap& subst) {

    auto retTy = substituteType(templateFn.returnType.get(), subst);
    std::vector<ParamDecl> params;
    for (const auto& p : templateFn.params) {
        auto pTy = substituteType(p.type.get(), subst);
        auto sz = substituteExpr(p.arraySize.get(), subst);
        auto defVal = p.defaultValue ? substituteExpr(p.defaultValue.get(), subst) : nullptr;
        params.push_back(ParamDecl{
            std::move(pTy), p.name, p.isConst, p.isArray, std::move(sz), p.loc, std::move(defVal)
        });
    }

    std::unique_ptr<BlockStmt> body;
    if (templateFn.body) {
        body = std::unique_ptr<BlockStmt>(static_cast<BlockStmt*>(substituteStmt(templateFn.body.get(), subst).release()));
    }

    auto fn = std::make_unique<FunctionDecl>(
        std::move(retTy), specializedName, std::move(params), std::move(body),
        templateFn.loc, templateFn.isPublic, templateFn.isNoInline, templateFn.isAlwaysInline);
    fn->isExtern = templateFn.isExtern;
    fn->linkage = templateFn.linkage;
    fn->isExported = templateFn.isExported;
    fn->isAsync = templateFn.isAsync;
    fn->isUnsafe = templateFn.isUnsafe;
    fn->cfg = templateFn.cfg;
    fn->typeParams.clear(); // Monomorphized specialization has no free type params
    fn->traitBounds.clear();
    return fn;
}

std::unique_ptr<ast::StructDecl> Monomorphizer::monomorphizeStruct(
    const ast::StructDecl& templateStruct,
    const std::string& specializedName,
    const TypeSubstMap& subst) {

    std::vector<StructField> fields;
    for (const auto& f : templateStruct.fields) {
        auto fTy = substituteType(f.type.get(), subst);
        fields.push_back(StructField{
            std::move(fTy), f.name, f.isConst, f.isCold, f.access, f.loc
        });
    }

    std::vector<MethodDecl> methods;
    for (const auto& m : templateStruct.methods) {
        auto retTy = substituteType(m.returnType.get(), subst);
        std::vector<ParamDecl> params;
        for (const auto& p : m.params) {
            auto pTy = substituteType(p.type.get(), subst);
            auto sz = substituteExpr(p.arraySize.get(), subst);
            auto defVal = p.defaultValue ? substituteExpr(p.defaultValue.get(), subst) : nullptr;
            params.push_back(ParamDecl{
                std::move(pTy), p.name, p.isConst, p.isArray, std::move(sz), p.loc, std::move(defVal)
            });
        }
        std::unique_ptr<BlockStmt> body;
        if (m.body) {
            body = std::unique_ptr<BlockStmt>(static_cast<BlockStmt*>(substituteStmt(m.body.get(), subst).release()));
        }
        MethodDecl md{
            std::move(retTy), m.name, std::move(params), std::move(body),
            m.isConst, m.isVirtual, m.isOverride, m.isPureVirtual, m.isOperator, m.access, m.loc
        };
        md.isAsync = m.isAsync;
        md.isUnsafe = m.isUnsafe;
        methods.push_back(std::move(md));
    }

    std::vector<ConstructorDecl> constructors;
    for (const auto& c : templateStruct.constructors) {
        std::vector<ParamDecl> params;
        for (const auto& p : c.params) {
            auto pTy = substituteType(p.type.get(), subst);
            auto sz = substituteExpr(p.arraySize.get(), subst);
            auto defVal = p.defaultValue ? substituteExpr(p.defaultValue.get(), subst) : nullptr;
            params.push_back(ParamDecl{
                std::move(pTy), p.name, p.isConst, p.isArray, std::move(sz), p.loc, std::move(defVal)
            });
        }
        std::unique_ptr<BlockStmt> body;
        if (c.body) {
            body = std::unique_ptr<BlockStmt>(static_cast<BlockStmt*>(substituteStmt(c.body.get(), subst).release()));
        }
        constructors.push_back(ConstructorDecl{
            specializedName, std::move(params), std::move(body), c.access, c.loc
        });
    }

    std::unique_ptr<DestructorDecl> destructor;
    if (templateStruct.destructor) {
        std::unique_ptr<BlockStmt> body;
        if (templateStruct.destructor->body) {
            body = std::unique_ptr<BlockStmt>(static_cast<BlockStmt*>(substituteStmt(templateStruct.destructor->body.get(), subst).release()));
        }
        destructor = std::make_unique<DestructorDecl>(DestructorDecl{
            specializedName, std::move(body), templateStruct.destructor->isVirtual,
            templateStruct.destructor->access, templateStruct.destructor->loc
        });
    }

    std::vector<BaseClassSpec> baseClasses;
    for (const auto& bc : templateStruct.baseClasses) {
        std::string bName = bc.name;
        auto it = subst.find(bName);
        if (it != subst.end() && it->second) {
            bName = mangleTypeNode(it->second);
        }
        baseClasses.push_back(BaseClassSpec{std::move(bName), bc.access, bc.loc});
    }

    auto sd = std::make_unique<StructDecl>(
        specializedName, std::move(fields), templateStruct.layout,
        templateStruct.loc, templateStruct.isClass, templateStruct.isInterface, templateStruct.isPublic);
    sd->typeParams.clear();
    sd->traitBounds.clear();
    sd->methods = std::move(methods);
    sd->constructors = std::move(constructors);
    sd->destructor = std::move(destructor);
    sd->baseClasses = std::move(baseClasses);
    sd->cfg = templateStruct.cfg;
    return sd;
}

std::unique_ptr<ast::EnumDecl> Monomorphizer::monomorphizeEnum(
    const ast::EnumDecl& templateEnum,
    const std::string& specializedName,
    const TypeSubstMap& subst) {

    std::vector<EnumVariant> variants;
    for (const auto& v : templateEnum.variants) {
        std::vector<TypePtr> payloads;
        for (const auto& p : v.payloadTypes) {
            payloads.push_back(substituteType(p.get(), subst));
        }
        variants.push_back(EnumVariant(v.name, std::move(payloads), v.loc));
    }

    auto ed = std::make_unique<EnumDecl>(
        specializedName, std::move(variants), templateEnum.loc, templateEnum.isPublic);
    ed->typeParams.clear();
    ed->cfg = templateEnum.cfg;
    return ed;
}

} // namespace tamarin::sema
