// ============================================================================
// fmt_test.cpp - Unit tests for tamarin fmt source code formatter
// ============================================================================

#include "test_harness.h"
#include "tamarin/fmt/formatter.h"

using tamarin::fmt::FormatOptions;
using tamarin::fmt::formatSource;

TAMARIN_TEST(Fmt, EmptyAndWhitespaceOnly) {
    EXPECT_EQ(formatSource(""), "");
    EXPECT_EQ(formatSource("   \n\t\n  "), "");
    return true;
}

TAMARIN_TEST(Fmt, IndentationAndBraces) {
    const char* input =
        "int add(int a,int b){\n"
        "if(a>b){\n"
        "return a+b;\n"
        "}else{\n"
        "return b;\n"
        "}\n"
        "}\n";
    const char* expected =
        "int add(int a, int b) {\n"
        "    if (a>b) {\n"
        "        return a+b;\n"
        "    } else {\n"
        "        return b;\n"
        "    }\n"
        "}\n";
    std::string out = formatSource(input);
    EXPECT_EQ(out, expected);
    // Must be idempotent.
    EXPECT_EQ(formatSource(out), out);
    return true;
}

TAMARIN_TEST(Fmt, PreservesGenericsPointersAndStrings) {
    const char* input =
        "import std.collections.vec;\n"
        "int main(){\n"
        "Vec<int> v;\n"
        "const u8* p = \"hello,   world { not: a brace }  // not comment\";\n"
        "char c = ',';\n"
        "return std :: min(1,2);\n"
        "}\n";
    const char* expected =
        "import std.collections.vec;\n"
        "int main() {\n"
        "    Vec<int> v;\n"
        "    const u8* p = \"hello,   world { not: a brace }  // not comment\";\n"
        "    char c = ',';\n"
        "    return std::min(1, 2);\n"
        "}\n";
    std::string out = formatSource(input);
    EXPECT_EQ(out, expected);
    EXPECT_EQ(formatSource(out), out);
    return true;
}

TAMARIN_TEST(Fmt, BlankLineCollapseAndComments) {
    const char* input =
        "\n\n\n"
        "// Top comment   \n"
        "\n\n\n"
        "int f() {\n"
        "    /* multi\n"
        "     * line comment\n"
        "     */\n"
        "    return 0;   // trailing   \n"
        "}\n\n\n";
    const char* expected =
        "// Top comment\n"
        "\n"
        "int f() {\n"
        "    /* multi\n"
        "     * line comment\n"
        "     */\n"
        "    return 0; // trailing\n"
        "}\n";
    std::string out = formatSource(input);
    EXPECT_EQ(out, expected);
    EXPECT_EQ(formatSource(out), out);
    return true;
}

TAMARIN_TEST(Fmt, MatchArmsAndMemberCallNamedMatch) {
    const char* input =
        "int run(int x){\n"
        "match(x){\n"
        "1=>return 10;\n"
        "_ =>return 0;\n"
        "}\n"
        "}\n";
    const char* expected =
        "int run(int x) {\n"
        "    match (x) {\n"
        "        1 => return 10;\n"
        "        _ => return 0;\n"
        "    }\n"
        "}\n";
    std::string out = formatSource(input);
    EXPECT_EQ(out, expected);
    EXPECT_EQ(formatSource(out), out);
    return true;
}

TAMARIN_TEST(Fmt, CrLfNormalizationAndCustomIndent) {
    FormatOptions opts;
    opts.indentWidth = 2;
    const char* input = "int f(){\r\nreturn 1;\r\n}";
    const char* expected = "int f() {\n  return 1;\n}\n";
    std::string out = formatSource(input, opts);
    EXPECT_EQ(out, expected);
    EXPECT_EQ(formatSource(out, opts), out);
    return true;
}
