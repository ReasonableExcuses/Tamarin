// types.cpp - TypeContext interning, record/enum layout, and type property queries.

#include "tamarin/sema/types.h"
#include <unordered_map>
#include <cstdint>

namespace tamarin::sema {

TypeContext::TypeContext() {
    float4Ty_.elementType = &f32Ty_;
    float4Ty_.vectorWidth = 4;

    float8Ty_.elementType = &f32Ty_;
    float8Ty_.vectorWidth = 8;

    int4Ty_.elementType = &i32Ty_;
    int4Ty_.vectorWidth = 4;

    int8Ty_.elementType = &i32Ty_;
    int8Ty_.vectorWidth = 8;

    int16Ty_.elementType = &i32Ty_;
    int16Ty_.vectorWidth = 16;
}

TypeContext::TypeContext(TypeContext&& other) noexcept
    : voidTy_(std::move(other.voidTy_)),
      boolTy_(std::move(other.boolTy_)),
      i8Ty_(std::move(other.i8Ty_)),
      i16Ty_(std::move(other.i16Ty_)),
      i32Ty_(std::move(other.i32Ty_)),
      i64Ty_(std::move(other.i64Ty_)),
      i128Ty_(std::move(other.i128Ty_)),
      isizeTy_(std::move(other.isizeTy_)),
      u8Ty_(std::move(other.u8Ty_)),
      u16Ty_(std::move(other.u16Ty_)),
      u32Ty_(std::move(other.u32Ty_)),
      u64Ty_(std::move(other.u64Ty_)),
      u128Ty_(std::move(other.u128Ty_)),
      usizeTy_(std::move(other.usizeTy_)),
      f32Ty_(std::move(other.f32Ty_)),
      f64Ty_(std::move(other.f64Ty_)),
      float4Ty_(std::move(other.float4Ty_)),
      float8Ty_(std::move(other.float8Ty_)),
      int4Ty_(std::move(other.int4Ty_)),
      int8Ty_(std::move(other.int8Ty_)),
      int16Ty_(std::move(other.int16Ty_)),
      arena_(std::move(other.arena_)),
      recordMap_(std::move(other.recordMap_)),
      enumMap_(std::move(other.enumMap_)),
      simdCache_(std::move(other.simdCache_)),
      arrayCache_(std::move(other.arrayCache_)),
      viewCache_(std::move(other.viewCache_)),
      refCache_(std::move(other.refCache_)),
      slabCache_(std::move(other.slabCache_)),
      funcCache_(std::move(other.funcCache_)),
      tupleCache_(std::move(other.tupleCache_)),
      handleCache_(std::move(other.handleCache_)),
      taskCache_(std::move(other.taskCache_)) {
    float4Ty_.elementType = &f32Ty_;
    float8Ty_.elementType = &f32Ty_;
    int4Ty_.elementType = &i32Ty_;
    int8Ty_.elementType = &i32Ty_;
    int16Ty_.elementType = &i32Ty_;
}

TypeContext& TypeContext::operator=(TypeContext&& other) noexcept {
    if (this == &other) return *this;
    voidTy_ = std::move(other.voidTy_);
    boolTy_ = std::move(other.boolTy_);
    i8Ty_ = std::move(other.i8Ty_);
    i16Ty_ = std::move(other.i16Ty_);
    i32Ty_ = std::move(other.i32Ty_);
    i64Ty_ = std::move(other.i64Ty_);
    i128Ty_ = std::move(other.i128Ty_);
    isizeTy_ = std::move(other.isizeTy_);
    u8Ty_ = std::move(other.u8Ty_);
    u16Ty_ = std::move(other.u16Ty_);
    u32Ty_ = std::move(other.u32Ty_);
    u64Ty_ = std::move(other.u64Ty_);
    u128Ty_ = std::move(other.u128Ty_);
    usizeTy_ = std::move(other.usizeTy_);
    f32Ty_ = std::move(other.f32Ty_);
    f64Ty_ = std::move(other.f64Ty_);
    float4Ty_ = std::move(other.float4Ty_);
    float8Ty_ = std::move(other.float8Ty_);
    int4Ty_ = std::move(other.int4Ty_);
    int8Ty_ = std::move(other.int8Ty_);
    int16Ty_ = std::move(other.int16Ty_);
    arena_ = std::move(other.arena_);
    recordMap_ = std::move(other.recordMap_);
    enumMap_ = std::move(other.enumMap_);
    simdCache_ = std::move(other.simdCache_);
    arrayCache_ = std::move(other.arrayCache_);
    viewCache_ = std::move(other.viewCache_);
    refCache_ = std::move(other.refCache_);
    slabCache_ = std::move(other.slabCache_);
    funcCache_ = std::move(other.funcCache_);
    tupleCache_ = std::move(other.tupleCache_);
    handleCache_ = std::move(other.handleCache_);
    taskCache_ = std::move(other.taskCache_);
    float4Ty_.elementType = &f32Ty_;
    float8Ty_.elementType = &f32Ty_;
    int4Ty_.elementType = &i32Ty_;
    int8Ty_.elementType = &i32Ty_;
    int16Ty_.elementType = &i32Ty_;
    return *this;
}

const Type* TypeContext::getSIMDVector(const Type* elem, uint32_t width) {
    if (elem == &f32Ty_) {
        if (width == 4) return &float4Ty_;
        if (width == 8) return &float8Ty_;
    } else if (elem == &i32Ty_) {
        if (width == 4) return &int4Ty_;
        if (width == 8) return &int8Ty_;
        if (width == 16) return &int16Ty_;
    }
    SIMDKey key{elem, width};
    auto it = simdCache_.find(key);
    if (it != simdCache_.end()) return it->second;
    auto t = std::make_unique<Type>();
    t->kind = TypeKind::SIMDVector;
    t->elementType = elem;
    t->vectorWidth = width;
    const Type* ptr = t.get();
    arena_.push_back(std::move(t));
    simdCache_.emplace(key, ptr);
    return ptr;
}



const Type* TypeContext::getArray(const Type* elem, int64_t size, bool isConst) {
    ArrayKey key{elem, size, isConst};
    auto it = arrayCache_.find(key);
    if (it != arrayCache_.end()) return it->second;
    auto t = std::make_unique<Type>();
    t->kind = TypeKind::Array;
    t->elementType = elem;
    t->arraySize = size;
    t->isConst = isConst;
    const Type* ptr = t.get();
    arena_.push_back(std::move(t));
    arrayCache_.emplace(key, ptr);
    return ptr;
}



const Type* TypeContext::getArrayView(const Type* elem, bool isConst) {
    ViewKey key{elem, isConst};
    auto it = viewCache_.find(key);
    if (it != viewCache_.end()) return it->second;
    auto t = std::make_unique<Type>();
    t->kind = TypeKind::ArrayView;
    t->elementType = elem;
    t->isConst = isConst;
    const Type* ptr = t.get();
    arena_.push_back(std::move(t));
    viewCache_.emplace(key, ptr);
    return ptr;
}



const Type* TypeContext::getFunction(const Type* ret, std::vector<const Type*> params,
                                     std::vector<const ast::Expr*> defaultArgs, bool isVariadic) {
    FuncKey key{ret, params, defaultArgs, isVariadic};
    auto it = funcCache_.find(key);
    if (it != funcCache_.end()) return it->second;
    auto t = std::make_unique<Type>();
    t->kind = TypeKind::Function;
    t->returnType = ret;
    t->paramTypes = std::move(params);
    t->defaultArgs = std::move(defaultArgs);
    t->isVariadic = isVariadic;
    const Type* ptr = t.get();
    arena_.push_back(std::move(t));
    funcCache_.emplace(std::move(key), ptr);
    return ptr;
}

const Type* TypeContext::getTuple(std::vector<const Type*> elements) {
    TupleKey key{elements};
    auto it = tupleCache_.find(key);
    if (it != tupleCache_.end()) return it->second;
    auto t = std::make_unique<Type>();
    t->kind = TypeKind::Tuple;
    t->tupleElements = std::move(elements);
    const Type* ptr = t.get();
    arena_.push_back(std::move(t));
    tupleCache_.emplace(std::move(key), ptr);
    return ptr;
}



const Type* TypeContext::getReference(const Type* elem, bool isConst, bool isPointer) {
    RefKey key{elem, isConst, isPointer};
    auto it = refCache_.find(key);
    if (it != refCache_.end()) return it->second;
    auto t = std::make_unique<Type>();
    t->kind = TypeKind::Reference;
    t->elementType = elem;
    t->isConstRef = isConst;
    t->isRawPointer = isPointer;
    const Type* ptr = t.get();
    arena_.push_back(std::move(t));
    refCache_.emplace(key, ptr);
    return ptr;
}



const Type* TypeContext::getHandle(const Type* elem) {
    auto it = handleCache_.find(elem);
    if (it != handleCache_.end()) return it->second;
    auto t = std::make_unique<Type>();
    t->kind = TypeKind::Handle;
    t->elementType = elem;
    const Type* ptr = t.get();
    arena_.push_back(std::move(t));
    handleCache_.emplace(elem, ptr);
    return ptr;
}

const Type* TypeContext::getTask(const Type* elem) {
    auto it = taskCache_.find(elem);
    if (it != taskCache_.end()) return it->second;
    auto t = std::make_unique<Type>();
    t->kind = TypeKind::Task;
    t->elementType = elem;
    const Type* ptr = t.get();
    arena_.push_back(std::move(t));
    taskCache_.emplace(elem, ptr);
    return ptr;
}



const Type* TypeContext::getSlab(const Type* elem, int64_t capacity) {
    SlabKey key{elem, capacity};
    auto it = slabCache_.find(key);
    if (it != slabCache_.end()) return it->second;
    auto t = std::make_unique<Type>();
    t->kind = TypeKind::Slab;
    t->elementType = elem;
    t->arraySize = capacity;
    const Type* ptr = t.get();
    arena_.push_back(std::move(t));
    slabCache_.emplace(key, ptr);
    return ptr;
}



// Compute natural AoS field offsets and alignment; polymorphic records reserve
// an 8-byte _vptr slot at offset 0. @layout(scan) SoA lowering happens later,
// while sema enforces restrictions on taking element addresses and region storage.
static void computeRecordLayout(Type* t) {
    size_t currentOffset = 0;
    size_t maxAlign = 1;
    if (t->isPolymorphic) {
        currentOffset = 8;
        maxAlign = 8;
    }
    for (auto& f : t->structFields) {
        size_t fAlign = f.type ? f.type->alignment() : 1;
        size_t fSize = f.type ? f.type->size() : 0;
        if (fAlign > maxAlign) maxAlign = fAlign;
        size_t rem = currentOffset % fAlign;
        if (rem != 0) currentOffset += (fAlign - rem);
        f.offset = currentOffset;
        f.size = fSize;
        f.alignment = fAlign;
        currentOffset += fSize;
    }
    size_t rem = currentOffset % maxAlign;
    t->structSize = (rem != 0) ? currentOffset + (maxAlign - rem) : currentOffset;
    if (t->structSize == 0) t->structSize = 1;
    t->structAlignment = maxAlign;
}

const Type* TypeContext::getStruct(std::string name, std::vector<StructFieldType> fields, int layout) {
    auto it = recordMap_.find(name);
    if (it != recordMap_.end()) {
        Type* existing = const_cast<Type*>(it->second);
        if (existing->structFields.empty() && !fields.empty()) {
            existing->structFields = std::move(fields);
            existing->layoutDirective = layout;
            computeRecordLayout(existing);
        }
        return existing;
    }

    auto t = std::make_unique<Type>();
    t->kind = TypeKind::Struct;
    t->structName = std::move(name);
    t->structFields = std::move(fields);
    t->layoutDirective = layout;
    computeRecordLayout(t.get());

    auto* retPtr = t.get();
    recordMap_[retPtr->structName] = retPtr;
    arena_.push_back(std::move(t));
    return retPtr;
}



const Type* TypeContext::getClass(std::string name, std::vector<StructFieldType> fields,
                                  int layout, std::string baseClass,
                                  bool isClass, bool isInterface) {
    auto it = recordMap_.find(name);
    if (it != recordMap_.end()) {
        Type* existing = const_cast<Type*>(it->second);
        existing->structFields = std::move(fields);
        existing->layoutDirective = layout;
        existing->baseClassName = std::move(baseClass);
        existing->isClassType = isClass;
        existing->isInterfaceType = isInterface;
        if (isClass) existing->kind = TypeKind::Class;
        else if (isInterface) existing->kind = TypeKind::Interface;
        else existing->kind = TypeKind::Struct;
        computeRecordLayout(existing);
        return existing;
    }

    auto t = std::make_unique<Type>();
    t->kind = isClass ? TypeKind::Class : (isInterface ? TypeKind::Interface : TypeKind::Struct);
    t->structName = std::move(name);
    t->structFields = std::move(fields);
    t->layoutDirective = layout;
    t->baseClassName = std::move(baseClass);
    t->isClassType = isClass;
    t->isInterfaceType = isInterface;
    computeRecordLayout(t.get());

    auto* retPtr = t.get();
    recordMap_[retPtr->structName] = retPtr;
    arena_.push_back(std::move(t));
    return retPtr;
}



const Type* TypeContext::findRecord(const std::string& name) const {
    auto it = recordMap_.find(name);
    if (it != recordMap_.end()) return it->second;
    return nullptr;
}

const Type* TypeContext::findStruct(const std::string& name) const {
    return findRecord(name);
}

const Type* TypeContext::findClass(const std::string& name) const {
    return findRecord(name);
}

std::vector<const Type*> TypeContext::getRecordTypes() const {
    std::vector<const Type*> res;
    for (const auto& t : arena_) {
        if (t->isRecord()) {
            res.push_back(t.get());
        }
    }
    return res;
}

std::vector<const Type*> TypeContext::getStructTypes() const {
    return getRecordTypes();
}

// Assign sequential variant tags and pack each variant payload with natural
// alignment; record the maximum payload size/alignment for tagged-union sizing.
static void computeEnumLayout(Type* ty, std::vector<EnumVariantType> variants) {
    size_t maxPayload = 0;
    size_t maxAlign = 1;

    for (int32_t i = 0; i < static_cast<int32_t>(variants.size()); ++i) {
        auto& v = variants[i];
        v.tag = i;
        size_t currentOffset = 0;
        size_t varMaxAlign = 1;
        for (const auto* pTy : v.payloadTypes) {
            if (pTy) {
                size_t a = pTy->alignment();
                if (a == 0) a = 1;
                currentOffset = (currentOffset + a - 1) & ~(a - 1);
                currentOffset += pTy->size();
                if (a > varMaxAlign) varMaxAlign = a;
            }
        }
        if (varMaxAlign > 0) {
            currentOffset = (currentOffset + varMaxAlign - 1) & ~(varMaxAlign - 1);
        }
        v.payloadSize = currentOffset;
        v.payloadAlignment = varMaxAlign;

        if (v.payloadSize > maxPayload) maxPayload = v.payloadSize;
        if (v.payloadAlignment > maxAlign) maxAlign = v.payloadAlignment;
    }

    ty->enumVariants = std::move(variants);
    ty->maxPayloadSize = maxPayload;
    ty->maxPayloadAlignment = maxAlign;
}

const Type* TypeContext::getEnum(std::string name, std::vector<EnumVariantType> variants, bool isNiche) {
    auto it = enumMap_.find(name);
    if (it != enumMap_.end()) {
        auto* t = const_cast<Type*>(it->second);
        if (!variants.empty() && (t->enumVariants.empty() || t->maxPayloadSize == 0)) {
            computeEnumLayout(t, std::move(variants));
        }
        return t;
    }
    for (const auto& t : arena_) {
        if (t->kind == TypeKind::Enum && t->enumName == name) {
            if (!variants.empty() && (t->enumVariants.empty() || t->maxPayloadSize == 0)) {
                computeEnumLayout(t.get(), std::move(variants));
            }
            enumMap_[name] = t.get();
            return t.get();
        }
    }
    auto ty = std::make_unique<Type>();
    ty->kind = TypeKind::Enum;
    ty->enumName = name;
    ty->isNicheOptimized = isNiche;
    computeEnumLayout(ty.get(), std::move(variants));

    auto* ptr = ty.get();
    enumMap_[ptr->enumName] = ptr;
    arena_.push_back(std::move(ty));
    return ptr;
}

const Type* TypeContext::findEnum(const std::string& name) const {
    auto it = enumMap_.find(name);
    if (it != enumMap_.end()) return it->second;
    return nullptr;
}

std::vector<const Type*> TypeContext::getEnumTypes() const {
    std::vector<const Type*> res;
    for (const auto& t : arena_) {
        if (t->kind == TypeKind::Enum) {
            res.push_back(t.get());
        }
    }
    return res;
}

const Type* TypeContext::getCommonArithmeticType(const Type* lhs, const Type* rhs) const noexcept {
    if (!lhs && !rhs) return getI32();
    if (!lhs) return rhs;
    if (!rhs) return lhs;
    if (lhs == rhs || *lhs == *rhs) return lhs;

    // Floating-point operations
    if (lhs->isFloat() || rhs->isFloat()) {
        if (lhs->isFloat() && rhs->isFloat()) {
            return (lhs->bitWidth() >= rhs->bitWidth()) ? lhs : rhs;
        }
        const Type* floatTy = lhs->isFloat() ? lhs : rhs;
        const Type* intTy   = lhs->isFloat() ? rhs : lhs;
        if (intTy->bitWidth() > floatTy->bitWidth()) {
            return getF64();
        }
        return floatTy;
    }

    // Integer operations
    if (lhs->isInteger() && rhs->isInteger()) {
        int lBits = lhs->bitWidth();
        int rBits = rhs->bitWidth();
        bool lSigned = lhs->isSigned();
        bool rSigned = rhs->isSigned();

        // Same signedness: wider integer wins; if same bit width, use canonical kind tie-break
        if (lSigned == rSigned) {
            if (lBits != rBits) {
                return (lBits > rBits) ? lhs : rhs;
            }
            return (lhs->kind <= rhs->kind) ? lhs : rhs;
        }

        // Mixed signedness:
        const Type* signedTy   = lSigned ? lhs : rhs;
        const Type* unsignedTy = lSigned ? rhs : lhs;
        int sBits = signedTy->bitWidth();
        int uBits = unsignedTy->bitWidth();

        // If unsigned operand is >= width of signed operand, promote to unsigned
        // (modular arithmetic: e.g. u32 + i32 -> u32; u64 + i32 -> u64; u64 + i64 -> u64)
        if (uBits >= sBits) {
            return unsignedTy;
        }

        // If signed operand is strictly wider than unsigned operand (e.g. i64 vs u32),
        // the wider signed type can represent all positive values of unsigned without truncation.
        return signedTy;
    }

    return lhs->size() >= rhs->size() ? lhs : rhs;
}

// Iterative 3-color DFS (Gray = active path, Black = verified trivial) so
// self-referential types terminate; cycles fail conservatively as non-trivial.
bool Type::hasNonTrivialDestructor() const noexcept {
    if (isReference()) return false;
    if (isSlab()) return true;
    if (destructor != nullptr) return true;
    if (!isRecord() && !isArray() && !isEnum() && !isTuple()) return false;

    try {
        enum class Color : uint8_t { Gray, Black };
        std::unordered_map<const Type*, Color> visited;

        struct StackFrame {
            const Type* node;
            size_t childIdx;
        };

        std::vector<StackFrame> stack;
        visited[this] = Color::Gray;
        stack.push_back({this, 0});

        auto getChildCount = [](const Type* t) -> size_t {
            if (t->isRecord()) {
                size_t count = (t->baseClass != nullptr) ? 1 : 0;
                for (const auto& f : t->structFields) {
                    if (f.name == "_vptr") continue;
                    if (!f.type || f.type->isReference()) continue;
                    count++;
                }
                return count;
            }
            if (t->isArray()) {
                return (t->elementType && !t->elementType->isReference()) ? 1 : 0;
            }
            if (t->isEnum()) {
                size_t count = 0;
                for (const auto& v : t->enumVariants) {
                    for (const auto* pTy : v.payloadTypes) {
                        if (pTy && !pTy->isReference()) count++;
                    }
                }
                return count;
            }
            if (t->isTuple()) {
                size_t count = 0;
                for (const auto* elem : t->tupleElements) {
                    if (elem && !elem->isReference()) count++;
                }
                return count;
            }
            return 0;
        };

        auto getChild = [](const Type* t, size_t idx) -> const Type* {
            if (t->isRecord()) {
                size_t current = 0;
                if (t->baseClass) {
                    if (idx == current) return t->baseClass;
                    current++;
                }
                for (const auto& f : t->structFields) {
                    if (f.name == "_vptr") continue;
                    if (!f.type || f.type->isReference()) continue;
                    if (idx == current) return f.type;
                    current++;
                }
                return nullptr;
            }
            if (t->isArray()) {
                if (idx == 0 && t->elementType && !t->elementType->isReference()) {
                    return t->elementType;
                }
                return nullptr;
            }
            if (t->isEnum()) {
                size_t current = 0;
                for (const auto& v : t->enumVariants) {
                    for (const auto* pTy : v.payloadTypes) {
                        if (pTy && !pTy->isReference()) {
                            if (idx == current) return pTy;
                            current++;
                        }
                    }
                }
                return nullptr;
            }
            if (t->isTuple()) {
                size_t current = 0;
                for (const auto* elem : t->tupleElements) {
                    if (elem && !elem->isReference()) {
                        if (idx == current) return elem;
                        current++;
                    }
                }
                return nullptr;
            }
            return nullptr;
        };

        while (!stack.empty()) {
            StackFrame& frame = stack.back();
            const Type* curr = frame.node;
            size_t numChildren = getChildCount(curr);

            if (frame.childIdx < numChildren) {
                const Type* child = getChild(curr, frame.childIdx);
                frame.childIdx++;

                if (!child || child->isReference()) {
                    continue;
                }

                if (child->destructor != nullptr || child->isSlab()) {
                    // Child has an explicit destructor or owns slab memory -> whole composite is non-trivial
                    return true;
                }

                if (!child->isRecord() && !child->isArray() && !child->isEnum() && !child->isTuple()) {
                    // Primitive or non-composite leaf -> trivial
                    continue;
                }

                auto it = visited.find(child);
                if (it != visited.end()) {
                    if (it->second == Color::Gray) {
                        // Cycle detected in active exploration path -> conservative non-trivial
                        return true;
                    }
                    // Color is Black -> previously explored and verified trivial
                    continue;
                }

                // Node is White -> mark Gray and push to explore
                visited[child] = Color::Gray;
                stack.push_back({child, 0});
            } else {
                // All children of curr verified trivial without cycles
                visited[curr] = Color::Black;
                stack.pop_back();
            }
        }

        return false;
    } catch (...) {
        // Any host allocation exception: fail conservatively
        return true;
    }
}

// Iterative 3-color DFS over owned children (skipping _vptr); cycles fail
// conservatively as potentially containing borrows.
bool Type::canContainBorrow() const noexcept {
    if (isReference() || isArrayView() || isFunction()) return true;
    if (!isRecord() && !isArray() && !isEnum() && !isTuple()) return false;

    try {
        enum class Color : uint8_t { Gray, Black };
        std::unordered_map<const Type*, Color> visited;

        struct StackFrame {
            const Type* node;
            size_t childIdx;
        };

        std::vector<StackFrame> stack;
        visited[this] = Color::Gray;
        stack.push_back({this, 0});

        while (!stack.empty()) {
            auto& [curr, childIdx] = stack.back();

            size_t numChildren = 0;
            if (curr->isRecord()) {
                numChildren = curr->structFields.size() + (curr->baseClass ? 1 : 0);
            } else if (curr->isArray() && curr->elementType) {
                numChildren = 1;
            } else if (curr->isEnum()) {
                for (const auto& v : curr->enumVariants) {
                    numChildren += v.payloadTypes.size();
                }
            } else if (curr->isTuple()) {
                numChildren = curr->tupleElements.size();
            }

            if (childIdx < numChildren) {
                const Type* child = nullptr;
                if (curr->isRecord()) {
                    if (childIdx < curr->structFields.size()) {
                        const auto& f = curr->structFields[childIdx];
                        childIdx++;
                        if (f.name == "_vptr") continue;
                        child = f.type;
                    } else {
                        childIdx++;
                        child = curr->baseClass;
                    }
                } else if (curr->isArray()) {
                    childIdx++;
                    child = curr->elementType;
                } else if (curr->isEnum()) {
                    size_t cur = 0;
                    size_t targetIdx = childIdx++;
                    for (const auto& v : curr->enumVariants) {
                        for (const auto* pTy : v.payloadTypes) {
                            if (cur == targetIdx) {
                                child = pTy;
                                break;
                            }
                            cur++;
                        }
                        if (child) break;
                    }
                } else if (curr->isTuple()) {
                    child = curr->tupleElements[childIdx++];
                }

                if (!child) continue;

                if (child->isReference() || child->isArrayView() || child->isFunction()) {
                    return true;
                }

                if (!child->isRecord() && !child->isArray() && !child->isEnum() && !child->isTuple()) {
                    continue;
                }

                auto it = visited.find(child);
                if (it != visited.end()) {
                    if (it->second == Color::Gray) {
                        // Cycle detected in active exploration path -> conservative true
                        return true;
                    }
                    continue; // Black -> already verified
                }

                visited[child] = Color::Gray;
                stack.push_back({child, 0});
            } else {
                visited[curr] = Color::Black;
                stack.pop_back();
            }
        }

        return false;
    } catch (...) {
        return true;
    }
}

} // namespace tamarin::sema

