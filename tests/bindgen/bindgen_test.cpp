// ============================================================================
// bindgen_test.cpp - Unit tests for tamarin-bindgen
// ============================================================================

#include "test_harness.h"
#include "bindgen/c_parser.h"
#include "bindgen/tamarin_emitter.h"

#include <fstream>
#include <sstream>
#include <filesystem>

using namespace tamarin::bindgen;

namespace {

struct TempHeader {
    std::string path;
    explicit TempHeader(const std::string& filename, const std::string& content) : path(filename) {
        std::ofstream f(filename);
        f << content;
    }
    ~TempHeader() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

} // namespace

TAMARIN_TEST(Bindgen, ParseStructAndFields) {
    TempHeader th("test_bindgen_struct.h", R"(
        typedef struct Vector3 {
            float x;
            float y;
            float z;
        } Vector3;
    )");

    ParserOptions opts;
    opts.headerPath = th.path;
    CParser parser(opts);
    CHeaderModel model;
    std::string err;

    EXPECT_TRUE(parser.parse(model, err));
    EXPECT_EQ(model.structs.size(), 1);
    if (!model.structs.empty()) {
        EXPECT_EQ(model.structs[0].name, "Vector3");
        EXPECT_EQ(model.structs[0].fields.size(), 3);
        if (model.structs[0].fields.size() >= 3) {
            EXPECT_EQ(model.structs[0].fields[0].name, "x");
            EXPECT_EQ(model.structs[0].fields[0].type.tamarinType, "float");
            EXPECT_EQ(model.structs[0].fields[1].name, "y");
            EXPECT_EQ(model.structs[0].fields[2].name, "z");
        }
    }

    std::ostringstream ss;
    TamarinEmitter emitter;
    emitter.emit(model, ss);
    std::string out = ss.str();
    EXPECT_TRUE(out.find("@c_layout") != std::string::npos);
    EXPECT_TRUE(out.find("struct Vector3") != std::string::npos);
    EXPECT_TRUE(out.find("float x;") != std::string::npos);

    return true;
}

TAMARIN_TEST(Bindgen, ParseEnumsAndConstants) {
    TempHeader th("test_bindgen_enum.h", R"(
        #define MAX_BUFFER_SIZE 1024
        typedef enum {
            FLAG_NONE = 0,
            FLAG_READ = 1,
            FLAG_WRITE = 2
        } FileFlags;
    )");

    ParserOptions opts;
    opts.headerPath = th.path;
    CParser parser(opts);
    CHeaderModel model;
    std::string err;

    EXPECT_TRUE(parser.parse(model, err));
    EXPECT_EQ(model.enums.size(), 1);
    if (!model.enums.empty()) {
        EXPECT_EQ(model.enums[0].name, "FileFlags");
        EXPECT_EQ(model.enums[0].constants.size(), 3);
        if (model.enums[0].constants.size() >= 3) {
            EXPECT_EQ(model.enums[0].constants[0].name, "FLAG_NONE");
            EXPECT_EQ(model.enums[0].constants[0].value, 0);
            EXPECT_EQ(model.enums[0].constants[1].name, "FLAG_READ");
            EXPECT_EQ(model.enums[0].constants[1].value, 1);
        }
    }

    bool foundMacro = false;
    for (const auto& c : model.constants) {
        if (c.name == "MAX_BUFFER_SIZE") {
            foundMacro = true;
            EXPECT_EQ(c.value, "1024");
            break;
        }
    }
    EXPECT_TRUE(foundMacro);

    std::ostringstream ss;
    TamarinEmitter emitter;
    emitter.emit(model, ss);
    std::string out = ss.str();
    EXPECT_TRUE(out.find("enum FileFlags") != std::string::npos);
    EXPECT_TRUE(out.find("const int MAX_BUFFER_SIZE = 1024;") != std::string::npos);

    return true;
}

TAMARIN_TEST(Bindgen, ParseFunctionsAndPointers) {
    TempHeader th("test_bindgen_fn.h", R"(
        void InitWindow(int width, int height, const char* title);
        int AddNumbers(int a, int b);
        void SetUserData(void* data);
        typedef int (*LogCallback)(int level);
        void RegisterLogger(LogCallback cb);
    )");

    ParserOptions opts;
    opts.headerPath = th.path;
    CParser parser(opts);
    CHeaderModel model;
    std::string err;

    EXPECT_TRUE(parser.parse(model, err));
    EXPECT_EQ(model.functions.size(), 4);

    std::ostringstream ss;
    TamarinEmitter emitter;
    emitter.emit(model, ss);
    std::string out = ss.str();

    EXPECT_TRUE(out.find("extern \"C\" {") != std::string::npos);
    EXPECT_TRUE(out.find("void InitWindow(int width, int height, *const u8 title);") != std::string::npos);
    EXPECT_TRUE(out.find("int AddNumbers(int a, int b);") != std::string::npos);
    EXPECT_TRUE(out.find("void SetUserData(*void data);") != std::string::npos);
    EXPECT_TRUE(out.find("void RegisterLogger(*void") != std::string::npos);

    return true;
}

TAMARIN_TEST(Bindgen, KeywordSanitization) {
    TempHeader th("test_bindgen_kw.h", R"(
        typedef struct Event {
            int type;
            int trait;
            int fn;
        } Event;
    )");

    ParserOptions opts;
    opts.headerPath = th.path;
    CParser parser(opts);
    CHeaderModel model;
    std::string err;

    EXPECT_TRUE(parser.parse(model, err));
    EXPECT_TRUE(model.structs.size() == 1);
    if (!model.structs.empty() && model.structs[0].fields.size() >= 3) {
        EXPECT_EQ(model.structs[0].fields[0].name, "type_");
        EXPECT_EQ(model.structs[0].fields[1].name, "trait_");
        EXPECT_EQ(model.structs[0].fields[2].name, "fn_");
    }

    return true;
}

TAMARIN_TEST(Bindgen, HexFloatDoubleAndDeduplication) {
    TempHeader th("test_bindgen_hex_float.h", R"(
        #define HEX_F 0x7F
        #define HEX_CLAMP 0x812F
        #define HEX_U32 0xFFFFFFFF
        #define HEX_U64 0xFFFFFFFFFFFFFFFFULL
        #define HEX_TILDE ~0x7FFFFFFFFFFFFFFF
        #define ONE_ULL 1ULL
        #define ONE_LL 1LL
        #define DBL_PI 3.14159265358979323846
        #define FLT_PI 3.14159265f
        #define DUP_VAL 10
        #undef DUP_VAL
        #define DUP_VAL 10
    )");

    ParserOptions opts;
    opts.headerPath = th.path;
    CParser parser(opts);
    CHeaderModel model;
    std::string err;

    EXPECT_TRUE(parser.parse(model, err));

    std::ostringstream ss;
    TamarinEmitter emitter;
    emitter.emit(model, ss);
    std::string out = ss.str();

    EXPECT_TRUE(out.find("const int HEX_F = 0x7F;") != std::string::npos);
    EXPECT_TRUE(out.find("const int HEX_CLAMP = 0x812F;") != std::string::npos);
    EXPECT_TRUE(out.find("const u32 HEX_U32 = 0xFFFFFFFF;") != std::string::npos);
    EXPECT_TRUE(out.find("const u64 HEX_U64 = 0xFFFFFFFFFFFFFFFF;") != std::string::npos);
    EXPECT_TRUE(out.find("const i64 HEX_TILDE = ~0x7FFFFFFFFFFFFFFF;") != std::string::npos);
    EXPECT_TRUE(out.find("const u64 ONE_ULL = 1;") != std::string::npos);
    EXPECT_TRUE(out.find("const i64 ONE_LL = 1;") != std::string::npos);
    EXPECT_TRUE(out.find("const double DBL_PI = 3.14159265358979323846;") != std::string::npos);
    EXPECT_TRUE(out.find("const float FLT_PI = 3.14159265f;") != std::string::npos);

    size_t firstDup = out.find("const int DUP_VAL = 10;");
    EXPECT_TRUE(firstDup != std::string::npos);
    EXPECT_TRUE(out.find("const int DUP_VAL", firstDup + 1) == std::string::npos);

    return true;
}

TAMARIN_TEST(Bindgen, MacroFilteringAndCasts) {
    TempHeader th("test_bindgen_macro_filter.h", R"(
        int real_func(int x);
        #define RMAPI inline
        #define FN_ALIAS real_func
        #define BAD_CALL FOO_MACRO(1, 2)
        #define BAD_IDENT UNKNOWN_SYM
        #define ICONV_ERR (size_t)-1
        #define LATE_ALIAS LATE_CONST
        #define LATE_CONST 42
    )");

    ParserOptions opts;
    opts.headerPath = th.path;
    CParser parser(opts);
    CHeaderModel model;
    std::string err;

    EXPECT_TRUE(parser.parse(model, err));

    std::ostringstream ss;
    TamarinEmitter emitter;
    emitter.emit(model, ss);
    std::string out = ss.str();

    EXPECT_TRUE(out.find("RMAPI") == std::string::npos);
    EXPECT_TRUE(out.find("FN_ALIAS") == std::string::npos);
    EXPECT_TRUE(out.find("BAD_CALL") == std::string::npos);
    EXPECT_TRUE(out.find("BAD_IDENT") == std::string::npos);
    EXPECT_TRUE(out.find("const usize ICONV_ERR = -1;") != std::string::npos);
    EXPECT_TRUE(out.find("const int LATE_ALIAS = LATE_CONST;") != std::string::npos);
    EXPECT_TRUE(out.find("const int LATE_CONST = 42;") != std::string::npos);

    return true;
}

TAMARIN_TEST(Bindgen, NonSeqEnumAndStructAbiAndArrayDecay) {
    TempHeader th("test_bindgen_abi.h", R"(
        typedef enum {
            NS_A = 1,
            NS_B = 5
        } NonSeqEnum;

        NonSeqEnum take_nonseq(NonSeqEnum e);

        struct BitStruct {
            unsigned int a : 4;
            unsigned int b : 28;
        };

        union BigU {
            double d;
        };

        union EvU {
            unsigned int type;
            unsigned long long common_ts;
            unsigned char pad[128];
        };

        struct FlexS {
            int count;
            char data[];
        };

        typedef struct RealTag AliasName;
        struct RealTag {
            int x;
        };

        typedef struct {
            int y;
        } AnonTypedef;

        void take_alias(const AliasName* a, AnonTypedef b);
        void take_arrays(int arr[4], const char msg[], int open[]);
        void log_var(const char* fmt, ...);
    )");

    ParserOptions opts;
    opts.headerPath = th.path;
    CParser parser(opts);
    CHeaderModel model;
    std::string err;

    EXPECT_TRUE(parser.parse(model, err));

    std::ostringstream ssDefault;
    TamarinEmitter emitterDefault;
    emitterDefault.emit(model, ssDefault);
    std::string out = ssDefault.str();

    // Non-sequential enum mapped to int
    EXPECT_TRUE(out.find("int take_nonseq(int e);") != std::string::npos);
    // Packed bitfield single u32 field
    EXPECT_TRUE(out.find("u32 _bf0;") != std::string::npos);
    // Aligned unions
    EXPECT_TRUE(out.find("u64[1] _raw;") != std::string::npos);
    EXPECT_TRUE(out.find("u32 type_;") != std::string::npos);
    EXPECT_TRUE(out.find("u64[15] _raw;") != std::string::npos);
    // Flexible array omitted
    EXPECT_TRUE(out.find("*i8 data;") == std::string::npos);
    // Forward typedef resolved without _opaque AliasName
    EXPECT_TRUE(out.find("struct AliasName") == std::string::npos);
    EXPECT_TRUE(out.find("take_alias(*const RealTag a, AnonTypedef b);") != std::string::npos);
    EXPECT_TRUE(out.find("struct AnonTypedef") != std::string::npos);
    // Array parameter decay
    EXPECT_TRUE(out.find("take_arrays(*int arr, *const u8 msg, *int open);") != std::string::npos);
    // Default variadic comment (Wave 1 compat)
    EXPECT_TRUE(out.find("void log_var(*const u8 fmt);") != std::string::npos);

    // Variadic enabled mode (Wave 2)
    EmitterOptions varOpts;
    varOpts.emitVariadic = true;
    std::ostringstream ssVar;
    TamarinEmitter emitterVar(varOpts);
    emitterVar.emit(model, ssVar);
    EXPECT_TRUE(ssVar.str().find("void log_var(*const u8 fmt, ...);") != std::string::npos);

    return true;
}

TAMARIN_TEST(Bindgen, PrefixStrippingAndExternalOpaque) {
    TempHeader th("test_bindgen_prefix_ext.h", R"(
        struct ExtHandle_T;
        struct MY_Widget {
            int id;
        };
        void MY_UseWidget(const struct MY_Widget* w, struct MY_Widget** out, struct MY_Widget arr[4], struct ExtHandle_T* ext);
    )");

    ParserOptions opts;
    opts.headerPath = th.path;
    opts.prefixFilter = "MY_";
    opts.externalOpaqueAsVoid = true;
    CParser parser(opts);
    CHeaderModel model;
    std::string err;

    EXPECT_TRUE(parser.parse(model, err));

    EmitterOptions emitOpts;
    emitOpts.stripPrefix = "MY_";
    std::ostringstream ss;
    TamarinEmitter emitter(emitOpts);
    emitter.emit(model, ss);
    std::string out = ss.str();

    EXPECT_TRUE(out.find("struct Widget") != std::string::npos);
    EXPECT_TRUE(out.find("struct ExtHandle_T") == std::string::npos);
    EXPECT_TRUE(out.find("MY_UseWidget(*const Widget w, **Widget out, *Widget arr, *void ext);") != std::string::npos);

    // Test array field prefix stripping directly
    EmitterOptions stripOnly;
    stripOnly.stripPrefix = "MY_";
    CHeaderModel arrModel;
    CStruct holder;
    holder.name = "MY_Holder";
    CField fld;
    fld.name = "items";
    fld.type.tamarinType = "MY_Widget[4]";
    holder.fields.push_back(fld);
    arrModel.structs.push_back(holder);
    std::ostringstream ssArr;
    TamarinEmitter(stripOnly).emit(arrModel, ssArr);
    EXPECT_TRUE(ssArr.str().find("Widget[4] items;") != std::string::npos);

    return true;
}
