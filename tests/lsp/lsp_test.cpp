// ============================================================================
// lsp_test.cpp - Unit tests for tamarin-lsp JSON, Protocol, Transport, Server
// ============================================================================

#include "test_harness.h"
#include "lsp/json.h"
#include "lsp/protocol.h"
#include "lsp/transport.h"
#include "lsp/server.h"
#include "lsp/vfs.h"
#include "lsp/navigation.h"
#include "lsp/completion.h"
#include "tamarin/source/source_manager.h"
#include "tamarin/lexer/lexer.h"
#include "tamarin/parser/parser.h"
#include "tamarin/diagnostics/diagnostic_engine.h"

#include <fstream>
#include <sstream>
#include <filesystem>

using namespace tamarin::lsp;

TAMARIN_TEST(Lsp, JsonPrimitives) {
    // Null
    auto jNull = JsonValue::parse("null");
    EXPECT_TRUE(jNull.has_value());
    EXPECT_TRUE(jNull->isNull());
    EXPECT_EQ(jNull->serialize(), "null");

    // Bool
    auto jTrue = JsonValue::parse("true");
    auto jFalse = JsonValue::parse("false");
    EXPECT_TRUE(jTrue.has_value() && jTrue->isBool() && jTrue->asBool());
    EXPECT_TRUE(jFalse.has_value() && jFalse->isBool() && !jFalse->asBool());

    // Numbers
    auto jInt = JsonValue::parse("12345");
    EXPECT_TRUE(jInt.has_value() && jInt->isInt());
    EXPECT_EQ(jInt->asInt(), 12345);

    auto jNeg = JsonValue::parse("-987");
    EXPECT_TRUE(jNeg.has_value() && jNeg->isInt());
    EXPECT_EQ(jNeg->asInt(), -987);

    auto jFloat = JsonValue::parse("3.14159");
    EXPECT_TRUE(jFloat.has_value() && jFloat->isFloat());
    EXPECT_TRUE(std::abs(jFloat->asFloat() - 3.14159) < 0.0001);

    // String with escapes
    auto jStr = JsonValue::parse("\"hello \\\"world\\\"\\n\\t\\\\\"");
    EXPECT_TRUE(jStr.has_value() && jStr->isString());
    EXPECT_EQ(jStr->asString(), "hello \"world\"\n\t\\");
    EXPECT_EQ(jStr->serialize(), "\"hello \\\"world\\\"\\n\\t\\\\\"");

    // Unicode escape \u0041 -> 'A'
    auto jUni = JsonValue::parse("\"\\u0041\\u0042\\u0043\"");
    EXPECT_TRUE(jUni.has_value() && jUni->isString());
    EXPECT_EQ(jUni->asString(), "ABC");

    return true;
}

TAMARIN_TEST(Lsp, JsonArraysAndObjects) {
    // Array
    auto jArr = JsonValue::parse("[1, 2, \"three\", true, null]");
    EXPECT_TRUE(jArr.has_value() && jArr->isArray());
    EXPECT_EQ(jArr->asArray().size(), 5);
    EXPECT_EQ((*jArr)[0].asInt(), 1);
    EXPECT_EQ((*jArr)[1].asInt(), 2);
    EXPECT_EQ((*jArr)[2].asString(), "three");
    EXPECT_TRUE((*jArr)[3].asBool());
    EXPECT_TRUE((*jArr)[4].isNull());

    // Object
    auto jObj = JsonValue::parse("{\"name\": \"tamarin\", \"version\": 18, \"enabled\": true}");
    EXPECT_TRUE(jObj.has_value() && jObj->isObject());
    EXPECT_TRUE(jObj->contains("name"));
    EXPECT_EQ((*jObj)["name"].asString(), "tamarin");
    EXPECT_EQ((*jObj)["version"].asInt(), 18);
    EXPECT_TRUE((*jObj)["enabled"].asBool());
    EXPECT_FALSE(jObj->contains("nonexistent"));

    // Builder API
    JsonValue built = JsonValue::object();
    built["key"] = "value";
    built["items"] = JsonValue::array();
    built["items"].push_back(10);
    built["items"].push_back(20);

    EXPECT_TRUE(built.isObject());
    EXPECT_EQ(built["key"].asString(), "value");
    EXPECT_EQ(built["items"].asArray().size(), 2);

    return true;
}

TAMARIN_TEST(Lsp, ProtocolSerialization) {
    Position pos{10, 5};
    JsonValue jPos = pos.toJson();
    Position restoredPos = Position::fromJson(jPos);
    EXPECT_EQ(pos, restoredPos);

    Range range{Position{1, 0}, Position{1, 10}};
    JsonValue jRange = range.toJson();
    Range restoredRange = Range::fromJson(jRange);
    EXPECT_EQ(range, restoredRange);
    EXPECT_TRUE(range.contains(Position{1, 5}));
    EXPECT_FALSE(range.contains(Position{2, 0}));

    Location loc{"file:///test.tam", range};
    JsonValue jLoc = loc.toJson();
    Location restoredLoc = Location::fromJson(jLoc);
    EXPECT_EQ(restoredLoc.uri, "file:///test.tam");
    EXPECT_EQ(restoredLoc.range, range);

    Diagnostic diag{range, DiagnosticSeverity::Error, "type mismatch", "tamarin", "E001"};
    JsonValue jDiag = diag.toJson();
    EXPECT_EQ(jDiag["severity"].asInt(), 1);
    EXPECT_EQ(jDiag["message"].asString(), "type mismatch");
    EXPECT_EQ(jDiag["code"].asString(), "E001");

    return true;
}

TAMARIN_TEST(Lsp, TransportFraming) {
    std::string body = "{\"jsonrpc\": \"2.0\"}";
    std::string framedData = "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    std::istringstream in(framedData);
    std::ostringstream out;

    LspTransport transport(in, out);
    std::string err;
    auto msg = transport.readMessage(&err);
    EXPECT_TRUE(msg.has_value());
    EXPECT_EQ(*msg, body);

    // Writing
    std::string sendBody = "{\"result\": 42}";
    std::string expectedWritten = "Content-Length: " + std::to_string(sendBody.size()) + "\r\n\r\n" + sendBody;
    EXPECT_TRUE(transport.sendMessage(sendBody));
    std::string written = out.str();
    EXPECT_TRUE(written.find(expectedWritten) != std::string::npos);

    return true;
}

TAMARIN_TEST(Lsp, ServerLifecycle) {
    std::istringstream in("");
    std::ostringstream out;
    LspTransport transport(in, out);
    LspServer server(transport);

    EXPECT_EQ(server.state(), ServerState::Uninitialized);

    // 1. Request prior to initialize fails
    server.processMessage("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"textDocument/hover\",\"params\":{}}");
    std::string out1 = out.str();
    EXPECT_TRUE(out1.find("\"error\":") != std::string::npos);
    EXPECT_TRUE(out1.find(std::to_string(kServerNotInitialized)) != std::string::npos);

    // 2. Initialize request succeeds and transitions to Initialized
    out.str("");
    server.processMessage("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"initialize\",\"params\":{}}");
    std::string out2 = out.str();
    EXPECT_EQ(server.state(), ServerState::Initialized);
    EXPECT_TRUE(out2.find("\"capabilities\":") != std::string::npos);
    EXPECT_TRUE(out2.find("\"tamarin-lsp\"") != std::string::npos);
    EXPECT_TRUE(out2.find("\"hoverProvider\":true") != std::string::npos);

    // 3. Duplicate initialize fails
    out.str("");
    server.processMessage("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"initialize\",\"params\":{}}");
    std::string out3 = out.str();
    EXPECT_TRUE(out3.find("\"error\":") != std::string::npos);

    // 4. Initialized notification
    server.processMessage("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");

    // 5. Shutdown request transitions to ShuttingDown
    out.str("");
    server.processMessage("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"shutdown\"}");
    std::string out5 = out.str();
    EXPECT_EQ(server.state(), ServerState::ShuttingDown);
    EXPECT_TRUE(out5.find("\"result\":null") != std::string::npos);

    // 6. Exit notification transitions to Exited
    server.processMessage("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");
    EXPECT_EQ(server.state(), ServerState::Exited);

    return true;
}

TAMARIN_TEST(Lsp, VfsDocumentLifecycle) {
    Vfs vfs;
    std::string uri = "file:///c:/project/main.tam";
    TextDocumentItem item{uri, "tamarin", 1, "int main() {\n    return 0;\n}\n"};

    EXPECT_FALSE(vfs.hasDocument(uri));
    vfs.openDocument(item);
    EXPECT_TRUE(vfs.hasDocument(uri));

    // Case-insensitivity & drive-letter normalization
    EXPECT_TRUE(vfs.hasDocument("file:///C:/project/main.tam"));

    auto doc = vfs.getDocument(uri);
    EXPECT_TRUE(doc.has_value());
    EXPECT_EQ(doc->version(), 1);
    EXPECT_EQ(doc->lineCount(), 4);
    EXPECT_EQ(doc->text(), item.text);

    // Update
    vfs.updateDocument(uri, 2, "int main() { return 42; }");
    doc = vfs.getDocument(uri);
    EXPECT_TRUE(doc.has_value());
    EXPECT_EQ(doc->version(), 2);
    EXPECT_EQ(doc->text(), "int main() { return 42; }");

    // Close
    vfs.closeDocument(uri);
    EXPECT_FALSE(vfs.hasDocument(uri));

    return true;
}

TAMARIN_TEST(Lsp, VfsUtf16PositionTranslation) {
    // UTF-8 string containing ASCII and an astral-plane emoji:
    // U+1F680 (🚀) is 4 bytes in UTF-8 (\xF0\x9F\x9A\x80) and 2 UTF-16 code units.
    std::string code = "let a = 10;\nlet s = \"hi \xF0\x9F\x9A\x80!\";\n";
    VfsDocument doc("file:///utf.tam", "tamarin", 1, code);

    // Line 0: "let a = 10;\n"
    EXPECT_EQ(doc.positionToOffset(Position{0, 0}), 0);
    EXPECT_EQ(doc.positionToOffset(Position{0, 4}), 4); // 'a'
    EXPECT_EQ(doc.offsetToPosition(4), (Position{0, 4}));

    // Line 1:
    // "let s = \"hi " has 12 ASCII chars (offsets 12..23, UTF-16 units 0..11)
    // 🚀 is at offset 24, UTF-16 units 12 and 13.
    // '!' is at offset 28 (24 + 4), UTF-16 unit 14.
    size_t line1Start = doc.positionToOffset(Position{1, 0});
    EXPECT_EQ(line1Start, 12);

    size_t bangOffset = doc.positionToOffset(Position{1, 14});
    EXPECT_EQ(bangOffset, 28);
    EXPECT_EQ(code[bangOffset], '!');

    Position bangPos = doc.offsetToPosition(bangOffset);
    EXPECT_EQ(bangPos.line, 1);
    EXPECT_EQ(bangPos.character, 14);

    return true;
}

TAMARIN_TEST(Lsp, VfsIncrementalChange) {
    Vfs vfs;
    std::string uri = "file:///change.tam";
    TextDocumentItem item{uri, "tamarin", 1, "int x = 10;\nint y = 20;\n"};
    vfs.openDocument(item);

    // Incremental change: replace "10" with "999"
    // "10" is on Line 0, character 8 to 10
    DidChangeTextDocumentParams changeParams;
    changeParams.textDocument.uri = uri;
    changeParams.textDocument.version = 2;

    TextDocumentContentChangeEvent ev;
    ev.range = Range{Position{0, 8}, Position{0, 10}};
    ev.text = "999";
    changeParams.contentChanges.push_back(ev);

    EXPECT_TRUE(vfs.applyChanges(changeParams));

    auto doc = vfs.getDocument(uri);
    EXPECT_TRUE(doc.has_value());
    EXPECT_EQ(doc->version(), 2);
    EXPECT_EQ(doc->text(), "int x = 999;\nint y = 20;\n");

    // Full document change (range is nullopt)
    DidChangeTextDocumentParams fullParams;
    fullParams.textDocument.uri = uri;
    fullParams.textDocument.version = 3;

    TextDocumentContentChangeEvent fullEv;
    fullEv.text = "int z = 100;\n";
    fullParams.contentChanges.push_back(fullEv);

    EXPECT_TRUE(vfs.applyChanges(fullParams));
    doc = vfs.getDocument(uri);
    EXPECT_TRUE(doc.has_value());
    EXPECT_EQ(doc->version(), 3);
    EXPECT_EQ(doc->text(), "int z = 100;\n");

    return true;
}

TAMARIN_TEST(Lsp, ParserFaultTolerance) {
    // A source file where the first function has an intentional syntax error,
    // but the second function is completely valid.
    std::string source =
        "int broken(int a {\n"
        "    return 1;\n"
        "}\n"
        "\n"
        "int valid_function() {\n"
        "    int b = 42;\n"
        "    return b;\n"
        "}\n";

    tamarin::SourceManager sm;
    auto fileId = sm.addSource("fault_test.tam", source);
    std::ostringstream errs;
    tamarin::DiagnosticEngine diag(sm, errs);
    tamarin::lexer::Lexer lex(sm, fileId, diag);
    tamarin::parser::Parser parser(lex, diag);

    auto prog = parser.parseProgram();

    // The parser should report errors on the broken function
    EXPECT_TRUE(diag.hasErrors());

    // The parser should have recovered and parsed valid_function
    bool foundValid = false;
    for (const auto& decl : prog.decls) {
        if (decl && decl->kind == tamarin::ast::DeclKind::Function) {
            auto& fn = static_cast<tamarin::ast::FunctionDecl&>(*decl);
            if (fn.name == "valid_function") {
                foundValid = true;
                break;
            }
        }
    }
    EXPECT_TRUE(foundValid);

    return true;
}

TAMARIN_TEST(Lsp, ServerDocumentSync) {
    std::istringstream in("");
    std::ostringstream out;
    LspTransport transport(in, out);
    LspServer server(transport);

    // Initialize server
    server.processMessage("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}");
    server.processMessage("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");

    std::string uri = "file:///workspace/app.tam";
    EXPECT_FALSE(server.vfs().hasDocument(uri));

    // textDocument/didOpen
    std::string openMsg =
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{"
        "\"textDocument\":{\"uri\":\"" + uri + "\",\"languageId\":\"tamarin\",\"version\":1,\"text\":\"fn main() { return 0; }\"}"
        "}}";
    server.processMessage(openMsg);

    EXPECT_TRUE(server.vfs().hasDocument(uri));
    auto doc = server.vfs().getDocument(uri);
    EXPECT_TRUE(doc.has_value());
    EXPECT_EQ(doc->text(), "fn main() { return 0; }");

    // textDocument/didChange (full replacement)
    std::string changeMsg =
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{"
        "\"textDocument\":{\"uri\":\"" + uri + "\",\"version\":2},"
        "\"contentChanges\":[{\"text\":\"fn main() { return 100; }\"}]"
        "}}";
    server.processMessage(changeMsg);

    doc = server.vfs().getDocument(uri);
    EXPECT_TRUE(doc.has_value());
    EXPECT_EQ(doc->version(), 2);
    EXPECT_EQ(doc->text(), "fn main() { return 100; }");

    // textDocument/didClose
    std::string closeMsg =
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didClose\",\"params\":{"
        "\"textDocument\":{\"uri\":\"" + uri + "\"}"
        "}}";
    server.processMessage(closeMsg);
    EXPECT_FALSE(server.vfs().hasDocument(uri));

    return true;
}

TAMARIN_TEST(Lsp, DocumentAnalyzerCleanCode) {
    VfsDocument doc("file:///clean.tam", "tamarin", 1,
                    "int add(int a, int b) {\n"
                    "    return a + b;\n"
                    "}\n");
    DocumentAnalyzer analyzer;
    auto res = analyzer.analyze(doc);

    EXPECT_EQ(res.diagnostics.size(), 0);
    EXPECT_TRUE(res.sema != nullptr);
    EXPECT_EQ(res.program.decls.size(), 1);

    return true;
}

TAMARIN_TEST(Lsp, DocumentAnalyzerSyntaxError) {
    VfsDocument doc("file:///syntax_err.tam", "tamarin", 1,
                    "int broken( {\n"
                    "    return 1;\n"
                    "}\n");
    DocumentAnalyzer analyzer;
    auto res = analyzer.analyze(doc);

    EXPECT_GE(res.diagnostics.size(), 1);
    EXPECT_EQ(res.diagnostics[0].severity, DiagnosticSeverity::Error);
    EXPECT_TRUE(res.diagnostics[0].message.find("expected") != std::string::npos ||
                res.diagnostics[0].message.find("error") != std::string::npos);

    return true;
}

TAMARIN_TEST(Lsp, DocumentAnalyzerTypeMismatch) {
    VfsDocument doc("file:///type_err.tam", "tamarin", 1,
                    "int compute() {\n"
                    "    int x = true;\n"
                    "    return x;\n"
                    "}\n");
    DocumentAnalyzer analyzer;
    auto res = analyzer.analyze(doc);

    EXPECT_GE(res.diagnostics.size(), 1);
    bool foundTypeErr = false;
    for (const auto& d : res.diagnostics) {
        if (d.severity == DiagnosticSeverity::Error) {
            foundTypeErr = true;
            break;
        }
    }
    EXPECT_TRUE(foundTypeErr);

    return true;
}

TAMARIN_TEST(Lsp, DocumentAnalyzerBorrowCheck) {
    // Attempt simultaneous active mutable borrows
    VfsDocument doc("file:///borrow_err.tam", "tamarin", 1,
                    "int test_borrow() {\n"
                    "    int x = 10;\n"
                    "    *int p1 = &x;\n"
                    "    *int p2 = &x;\n"
                    "    *p1 = 20;\n"
                    "    *p2 = 30;\n"
                    "    return x;\n"
                    "}\n");
    DocumentAnalyzer analyzer;
    auto res = analyzer.analyze(doc);

    EXPECT_GE(res.diagnostics.size(), 1);
    bool foundBorrowErr = false;
    for (const auto& d : res.diagnostics) {
        if (d.severity == DiagnosticSeverity::Error &&
            (d.message.find("borrow") != std::string::npos ||
             d.message.find("alias") != std::string::npos ||
             d.message.find("mutable") != std::string::npos)) {
            foundBorrowErr = true;
            break;
        }
    }
    EXPECT_TRUE(foundBorrowErr);

    return true;
}

TAMARIN_TEST(Lsp, ServerPublishDiagnosticsFlow) {
    std::istringstream in("");
    std::ostringstream out;
    LspTransport transport(in, out);
    LspServer server(transport);

    // Initialize
    server.processMessage("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}");
    server.processMessage("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");

    out.str(""); // clear init responses

    // 1. Open document with type mismatch -> should emit textDocument/publishDiagnostics with error
    std::string uri = "file:///diag_test.tam";
    std::string openMsg =
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{"
        "\"textDocument\":{\"uri\":\"" + uri + "\",\"languageId\":\"tamarin\",\"version\":1,"
        "\"text\":\"int foo() { int x = true; return x; }\"}"
        "}}";
    server.processMessage(openMsg);

    std::string outOpen = out.str();
    EXPECT_TRUE(outOpen.find("textDocument/publishDiagnostics") != std::string::npos);
    EXPECT_TRUE(outOpen.find(uri) != std::string::npos);
    EXPECT_TRUE(outOpen.find("\"severity\":1") != std::string::npos); // Error

    // 2. Change document to valid code -> should emit publishDiagnostics with empty array
    out.str("");
    std::string fixMsg =
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{"
        "\"textDocument\":{\"uri\":\"" + uri + "\",\"version\":2},"
        "\"contentChanges\":[{\"text\":\"int foo() { int x = 42; return x; }\"}]"
        "}}";
    server.processMessage(fixMsg);

    std::string outFix = out.str();
    EXPECT_TRUE(outFix.find("textDocument/publishDiagnostics") != std::string::npos);
    EXPECT_TRUE(outFix.find("\"diagnostics\":[]") != std::string::npos); // Cleared squiggles!

    // 3. Close document -> emits empty diagnostics to clear
    out.str("");
    std::string closeMsg =
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didClose\",\"params\":{"
        "\"textDocument\":{\"uri\":\"" + uri + "\"}"
        "}}";
    server.processMessage(closeMsg);

    std::string outClose = out.str();
    EXPECT_TRUE(outClose.find("textDocument/publishDiagnostics") != std::string::npos);
    EXPECT_TRUE(outClose.find("\"diagnostics\":[]") != std::string::npos);

    return true;
}

TAMARIN_TEST(Lsp, NavigationHover) {
    std::string code =
        "struct Point {\n"
        "    int x;\n"
        "    int y;\n"
        "};\n\n"
        "int add(int a, int b) {\n"
        "    int res = a + b;\n"
        "    return res;\n"
        "}\n";
    VfsDocument doc("file:///test.tam", "tamarin", 1, code);
    DocumentAnalyzer analyzer;
    auto analysis = analyzer.analyze(doc);

    // Hover on 'add' (line 5, character 5)
    auto hoverFn = getHover(doc, analysis, Position{5, 5});
    EXPECT_TRUE(hoverFn.has_value());
    EXPECT_TRUE(hoverFn->contents.find("int add(int a, int b)") != std::string::npos);

    // Hover on parameter 'a' (line 5, character 13)
    auto hoverParam = getHover(doc, analysis, Position{5, 13});
    EXPECT_TRUE(hoverParam.has_value());
    EXPECT_TRUE(hoverParam->contents.find("(parameter) int a") != std::string::npos);

    // Hover on local var 'res' (line 6, character 9)
    auto hoverVar = getHover(doc, analysis, Position{6, 9});
    EXPECT_TRUE(hoverVar.has_value());
    EXPECT_TRUE(hoverVar->contents.find("int res") != std::string::npos);

    // Hover on struct 'Point' (line 0, character 8)
    auto hoverStruct = getHover(doc, analysis, Position{0, 8});
    EXPECT_TRUE(hoverStruct.has_value());
    EXPECT_TRUE(hoverStruct->contents.find("struct Point") != std::string::npos);

    return true;
}

TAMARIN_TEST(Lsp, NavigationDefinition) {
    std::string code =
        "int square(int x) {\n"
        "    return x * x;\n"
        "}\n\n"
        "int main() {\n"
        "    int val = square(5);\n"
        "    return val;\n"
        "}\n";
    VfsDocument doc("file:///def_test.tam", "tamarin", 1, code);
    DocumentAnalyzer analyzer;
    auto analysis = analyzer.analyze(doc);

    // Go-to-definition on 'square' in main (line 5, character 16)
    auto defFn = getDefinition(doc, analysis, Position{5, 16});
    EXPECT_TRUE(defFn.has_value());
    EXPECT_EQ(defFn->uri, "file:///def_test.tam");
    // Definition of 'square' starts at line 0
    EXPECT_EQ(defFn->range.start.line, 0);

    // Go-to-definition on 'val' in return (line 6, character 12)
    auto defVal = getDefinition(doc, analysis, Position{6, 12});
    EXPECT_TRUE(defVal.has_value());
    EXPECT_EQ(defVal->range.start.line, 5); // declared on line 5

    return true;
}

TAMARIN_TEST(Lsp, NavigationReferences) {
    std::string code =
        "int compute(int x) {\n"
        "    int y = x + x;\n"
        "    return y;\n"
        "}\n";
    VfsDocument doc("file:///ref_test.tam", "tamarin", 1, code);
    DocumentAnalyzer analyzer;
    auto analysis = analyzer.analyze(doc);

    // References to 'x' (line 0, character 17)
    auto refs = getReferences(doc, analysis, Position{0, 17});
    // 'x' appears: param 'x', and 'x + x' -> 3 occurrences
    EXPECT_EQ(refs.size(), 3);
    for (const auto& r : refs) {
        EXPECT_EQ(r.uri, "file:///ref_test.tam");
    }

    return true;
}

TAMARIN_TEST(Lsp, NavigationDocumentSymbols) {
    std::string code =
        "enum Color {\n"
        "    Red,\n"
        "    Green,\n"
        "    Blue,\n"
        "}\n\n"
        "struct Vector2 {\n"
        "    float x;\n"
        "    float y;\n"
        "};\n\n"
        "int calc() {\n"
        "    return 42;\n"
        "}\n";
    VfsDocument doc("file:///symbols.tam", "tamarin", 1, code);
    DocumentAnalyzer analyzer;
    auto analysis = analyzer.analyze(doc);

    auto syms = getDocumentSymbols(doc, analysis);
    EXPECT_GE(syms.size(), 3);

    bool foundEnum = false;
    bool foundStruct = false;
    bool foundFn = false;

    for (const auto& s : syms) {
        if (s.name == "Color" && s.kind == SymbolKind::Enum) {
            foundEnum = true;
            EXPECT_EQ(s.children.size(), 3); // Red, Green, Blue
        } else if (s.name == "Vector2" && s.kind == SymbolKind::Struct) {
            foundStruct = true;
            EXPECT_EQ(s.children.size(), 2); // x, y
        } else if (s.name == "calc" && s.kind == SymbolKind::Function) {
            foundFn = true;
        }
    }

    EXPECT_TRUE(foundEnum);
    EXPECT_TRUE(foundStruct);
    EXPECT_TRUE(foundFn);

    return true;
}

TAMARIN_TEST(Lsp, ServerNavigationFlow) {
    std::istringstream in("");
    std::ostringstream out;
    LspTransport transport(in, out);
    LspServer server(transport);

    // 1. Initialize
    server.processMessage("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}");
    server.processMessage("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    out.str("");

    // 2. Open doc
    std::string uri = "file:///nav_test.tam";
    std::string openMsg =
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{"
        "\"textDocument\":{\"uri\":\"" + uri + "\",\"languageId\":\"tamarin\",\"version\":1,"
        "\"text\":\"int doubleVal(int x) { return x * 2; }\"}"
        "}}";
    server.processMessage(openMsg);
    out.str("");

    // 3. Hover request
    std::string hoverMsg =
        "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"textDocument/hover\",\"params\":{"
        "\"textDocument\":{\"uri\":\"" + uri + "\"},"
        "\"position\":{\"line\":0,\"character\":6}"
        "}}";
    server.processMessage(hoverMsg);
    std::string hoverOut = out.str();
    EXPECT_TRUE(hoverOut.find("\"id\":10") != std::string::npos);
    EXPECT_TRUE(hoverOut.find("doubleVal") != std::string::npos);
    out.str("");

    // 4. Definition request
    std::string defMsg =
        "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"textDocument/definition\",\"params\":{"
        "\"textDocument\":{\"uri\":\"" + uri + "\"},"
        "\"position\":{\"line\":0,\"character\":6}"
        "}}";
    server.processMessage(defMsg);
    std::string defOut = out.str();
    EXPECT_TRUE(defOut.find("\"id\":11") != std::string::npos);
    EXPECT_TRUE(defOut.find(uri) != std::string::npos);
    out.str("");

    // 5. References request
    std::string refMsg =
        "{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"textDocument/references\",\"params\":{"
        "\"textDocument\":{\"uri\":\"" + uri + "\"},"
        "\"position\":{\"line\":0,\"character\":19},"
        "\"context\":{\"includeDeclaration\":true}"
        "}}";
    server.processMessage(refMsg);
    std::string refOut = out.str();
    EXPECT_TRUE(refOut.find("\"id\":12") != std::string::npos);
    EXPECT_TRUE(refOut.find("\"line\":0") != std::string::npos);
    out.str("");

    // 6. Document symbols request
    std::string symMsg =
        "{\"jsonrpc\":\"2.0\",\"id\":13,\"method\":\"textDocument/documentSymbol\",\"params\":{"
        "\"textDocument\":{\"uri\":\"" + uri + "\"}"
        "}}";
    server.processMessage(symMsg);
    std::string symOut = out.str();
    EXPECT_TRUE(symOut.find("\"id\":13") != std::string::npos);
    EXPECT_TRUE(symOut.find("\"name\":\"doubleVal\"") != std::string::npos);

    return true;
}

TAMARIN_TEST(Lsp, CompletionKeywordsAndTypes) {
    std::string code = "int main() {\n    return 0;\n}\n";
    VfsDocument doc("file:///kw_test.tam", "tamarin", 1, code);
    DocumentAnalyzer analyzer;
    auto analysis = analyzer.analyze(doc);

    auto items = getCompletions(doc, analysis, Position{1, 4});
    EXPECT_GE(items.size(), 30);

    bool hasParallel = false;
    bool hasAsync = false;
    bool hasInt = false;
    bool hasFloat = false;

    for (const auto& item : items) {
        if (item.label == "parallel" && item.kind == CompletionItemKind::Keyword) hasParallel = true;
        if (item.label == "async" && item.kind == CompletionItemKind::Keyword) hasAsync = true;
        if (item.label == "int" && item.kind == CompletionItemKind::Class) hasInt = true;
        if (item.label == "float" && item.kind == CompletionItemKind::Class) hasFloat = true;
    }

    EXPECT_TRUE(hasParallel);
    EXPECT_TRUE(hasAsync);
    EXPECT_TRUE(hasInt);
    EXPECT_TRUE(hasFloat);

    return true;
}

TAMARIN_TEST(Lsp, CompletionInScopeIdentifiers) {
    std::string code =
        "int calculate(int baseVal, int multiplier) {\n"
        "    int accumulatedSum = baseVal * multiplier;\n"
        "    return accumulatedSum;\n"
        "}\n";
    VfsDocument doc("file:///scope_test.tam", "tamarin", 1, code);
    DocumentAnalyzer analyzer;
    auto analysis = analyzer.analyze(doc);

    auto items = getCompletions(doc, analysis, Position{2, 11});

    bool hasBaseVal = false;
    bool hasMultiplier = false;
    bool hasSum = false;
    bool hasCalculate = false;

    for (const auto& item : items) {
        if (item.label == "baseVal") hasBaseVal = true;
        if (item.label == "multiplier") hasMultiplier = true;
        if (item.label == "accumulatedSum") hasSum = true;
        if (item.label == "calculate") hasCalculate = true;
    }

    EXPECT_TRUE(hasBaseVal);
    EXPECT_TRUE(hasMultiplier);
    EXPECT_TRUE(hasSum);
    EXPECT_TRUE(hasCalculate);

    return true;
}

TAMARIN_TEST(Lsp, CompletionStructDot) {
    std::string code =
        "struct Vector2 {\n"
        "    float x;\n"
        "    float y;\n"
        "    float length() { return 0.0; }\n"
        "};\n\n"
        "int main() {\n"
        "    Vector2 v;\n"
        "    v.\n"
        "    return 0;\n"
        "}\n";
    VfsDocument doc("file:///dot_test.tam", "tamarin", 1, code);
    DocumentAnalyzer analyzer;
    auto analysis = analyzer.analyze(doc);

    // Cursor right after "    v." (line 8, character 6)
    auto items = getCompletions(doc, analysis, Position{8, 6});

    bool hasX = false;
    bool hasY = false;
    bool hasLength = false;

    for (const auto& item : items) {
        if (item.label == "x" && item.kind == CompletionItemKind::Field) hasX = true;
        if (item.label == "y" && item.kind == CompletionItemKind::Field) hasY = true;
        if (item.label == "length" && item.kind == CompletionItemKind::Method) hasLength = true;
    }

    EXPECT_TRUE(hasX);
    EXPECT_TRUE(hasY);
    EXPECT_TRUE(hasLength);

    return true;
}

TAMARIN_TEST(Lsp, SignatureHelpBasic) {
    std::string code =
        "int multiply(int a, int b, int c) {\n"
        "    return a * b * c;\n"
        "}\n\n"
        "int main() {\n"
        "    int res = multiply(10, 20, 30);\n"
        "    return res;\n"
        "}\n";
    VfsDocument doc("file:///sig_test.tam", "tamarin", 1, code);
    DocumentAnalyzer analyzer;
    auto analysis = analyzer.analyze(doc);

    // Cursor inside `multiply(10, ` (line 5, character 27, activeParam 1)
    auto sig1 = getSignatureHelp(doc, analysis, Position{5, 27});
    EXPECT_TRUE(sig1.has_value());
    EXPECT_EQ(sig1->signatures.size(), 1);
    EXPECT_EQ(sig1->activeParameter, 1);
    EXPECT_TRUE(sig1->signatures[0].label.find("multiply(int a, int b, int c)") != std::string::npos);
    EXPECT_EQ(sig1->signatures[0].parameters.size(), 3);

    // Cursor right after opening paren `multiply(` (line 5, character 23, activeParam 0)
    auto sig0 = getSignatureHelp(doc, analysis, Position{5, 23});
    EXPECT_TRUE(sig0.has_value());
    EXPECT_EQ(sig0->activeParameter, 0);

    return true;
}

TAMARIN_TEST(Lsp, ServerCompletionAndSignatureFlow) {
    std::istringstream in("");
    std::ostringstream out;
    LspTransport transport(in, out);
    LspServer server(transport);

    // 1. Initialize
    server.processMessage("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}");
    server.processMessage("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    out.str("");

    // 2. Open doc
    std::string uri = "file:///server_comp_test.tam";
    std::string openMsg =
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{"
        "\"textDocument\":{\"uri\":\"" + uri + "\",\"languageId\":\"tamarin\",\"version\":1,"
        "\"text\":\"int add(int x, int y) { return x + y; }\\nint main() { return add(1, 2); }\\n\"}"
        "}}";
    server.processMessage(openMsg);
    out.str("");

    // 3. Completion request
    std::string compMsg =
        "{\"jsonrpc\":\"2.0\",\"id\":20,\"method\":\"textDocument/completion\",\"params\":{"
        "\"textDocument\":{\"uri\":\"" + uri + "\"},"
        "\"position\":{\"line\":0,\"character\":0}"
        "}}";
    server.processMessage(compMsg);
    std::string compOut = out.str();
    EXPECT_TRUE(compOut.find("\"id\":20") != std::string::npos);
    EXPECT_TRUE(compOut.find("\"label\":\"parallel\"") != std::string::npos);
    EXPECT_TRUE(compOut.find("\"label\":\"add\"") != std::string::npos);
    out.str("");

    // 4. Signature Help request inside `add(1, `
    std::string sigMsg =
        "{\"jsonrpc\":\"2.0\",\"id\":21,\"method\":\"textDocument/signatureHelp\",\"params\":{"
        "\"textDocument\":{\"uri\":\"" + uri + "\"},"
        "\"position\":{\"line\":1,\"character\":26}"
        "}}";
    server.processMessage(sigMsg);
    std::string sigOut = out.str();
    EXPECT_TRUE(sigOut.find("\"id\":21") != std::string::npos);
    EXPECT_TRUE(sigOut.find("\"activeParameter\":1") != std::string::npos);
    EXPECT_TRUE(sigOut.find("add(int x, int y)") != std::string::npos);

    return true;
}

TAMARIN_TEST(Lsp, JsonRfc8259AndSurrogatePairs) {
    // Surrogate pair \uD83D\uDE80 -> UTF-8 U+1F680 (\xF0\x9F\x9A\x80)
    auto rocket = JsonValue::parse("\"\\uD83D\\uDE80\"");
    EXPECT_TRUE(rocket.has_value() && rocket->isString());
    EXPECT_EQ(rocket->asString(), "\xF0\x9F\x9A\x80");

    // Lone high and low surrogates -> U+FFFD (\xEF\xBF\xBD)
    auto loneHigh = JsonValue::parse("\"\\uD83D\"");
    EXPECT_TRUE(loneHigh.has_value());
    EXPECT_EQ(loneHigh->asString(), "\xEF\xBF\xBD");

    auto loneLow = JsonValue::parse("\"\\uDE80\"");
    EXPECT_TRUE(loneLow.has_value());
    EXPECT_EQ(loneLow->asString(), "\xEF\xBF\xBD");

    // Invalid escapes & unescaped control chars rejected
    EXPECT_FALSE(JsonValue::parse("\"\\q\"").has_value());
    EXPECT_FALSE(JsonValue::parse(std::string("\"\x01\"", 3)).has_value());

    // Leading zeroes in numbers rejected
    EXPECT_FALSE(JsonValue::parse("0123").has_value());
    EXPECT_FALSE(JsonValue::parse("-01").has_value());
    EXPECT_TRUE(JsonValue::parse("0.5").has_value());

    // Duplicate keys deduplicated (last wins)
    auto dupObj = JsonValue::parse("{\"a\":1,\"a\":2}");
    EXPECT_TRUE(dupObj.has_value());
    EXPECT_EQ((*dupObj)["a"].asInt(), 2);
    EXPECT_EQ(dupObj->asObject().size(), 1u);

    // Max nesting depth 256 enforced
    std::string deep(300, '[');
    deep.append(300, ']');
    EXPECT_FALSE(JsonValue::parse(deep).has_value());

    return true;
}

TAMARIN_TEST(Lsp, TransportCaseInsensitiveAndCapped) {
    // Case-insensitive header and trailing whitespace
    std::string body = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"shutdown\"}";
    std::string framed = "content-length: " + std::to_string(body.size()) + "  \r\nContent-Type: application/json\r\n\r\n" + body;
    std::istringstream in1(framed);
    std::ostringstream out1;
    LspTransport t1(in1, out1);
    std::string err1;
    auto msg1 = t1.readMessage(&err1);
    EXPECT_TRUE(msg1.has_value());
    EXPECT_EQ(*msg1, body);

    // Reject trailing non-digits in Content-Length
    std::istringstream in2("Content-Length: 10abc\r\n\r\n0123456789");
    std::ostringstream out2;
    LspTransport t2(in2, out2);
    std::string err2;
    EXPECT_FALSE(t2.readMessage(&err2).has_value());

    // Reject oversized frame (> 64 MiB)
    std::istringstream in3("Content-Length: 67108865\r\n\r\n");
    std::ostringstream out3;
    LspTransport t3(in3, out3);
    std::string err3;
    EXPECT_FALSE(t3.readMessage(&err3).has_value());
    EXPECT_TRUE(err3.find("64 MiB") != std::string::npos);

    return true;
}

TAMARIN_TEST(Lsp, ProtocolNullIdBatchAndShutdown) {
    std::istringstream in("");
    std::ostringstream out;
    LspTransport transport(in, out);
    LspServer server(transport);

    server.processMessage("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}");
    server.processMessage("{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    out.str("");

    // Request with explicit "id": null MUST receive a response with "id": null
    server.processMessage("{\"jsonrpc\":\"2.0\",\"id\":null,\"method\":\"unknown/op\"}");
    std::string nullIdOut = out.str();
    EXPECT_TRUE(nullIdOut.find("\"id\":null") != std::string::npos);
    EXPECT_TRUE(nullIdOut.find("-32601") != std::string::npos);
    out.str("");

    // Invalid request preserves id
    server.processMessage("{\"jsonrpc\":\"2.0\",\"id\":99}");
    std::string invOut = out.str();
    EXPECT_TRUE(invOut.find("\"id\":99") != std::string::npos);
    EXPECT_TRUE(invOut.find("-32600") != std::string::npos);
    out.str("");

    // Batch request containing notification + request
    server.processMessage(
        "[{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{"
        "\"textDocument\":{\"uri\":\"file:///batch.tam\",\"languageId\":\"tamarin\",\"version\":1,\"text\":\"int f(){return 1;}\"}"
        "}},{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"textDocument/documentSymbol\",\"params\":{\"textDocument\":{\"uri\":\"file:///batch.tam\"}}}]");
    std::string batchOut = out.str();
    EXPECT_TRUE(batchOut.find("\"id\":7") != std::string::npos);
    EXPECT_TRUE(batchOut.find("\"name\":\"f\"") != std::string::npos);
    out.str("");

    // Shutdown rejects non-exit notifications (didOpen must not publish diagnostics)
    server.processMessage("{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"shutdown\"}");
    out.str("");
    server.processMessage(
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{"
        "\"textDocument\":{\"uri\":\"file:///after_shut.tam\",\"languageId\":\"tamarin\",\"version\":1,\"text\":\"int bad(){return true;}\"}"
        "}}");
    EXPECT_TRUE(out.str().empty());
    EXPECT_FALSE(server.vfs().hasDocument("file:///after_shut.tam"));

    return true;
}

TAMARIN_TEST(Lsp, ScopeAwareHoverDefCompAndRefs) {
    std::string code =
        "// x in comment should be ignored\n"
        "int fn1(int x) {\n"
        "    int secret1 = 10;\n"
        "    return x + secret1;\n"
        "}\n\n"
        "int fn2() {\n"
        "    float x = 2.5;\n"
        "    println(\"x\");\n"
        "    return 0;\n"
        "}\n";
    VfsDocument doc("file:///scope_iso.tam", "tamarin", 1, code);
    DocumentAnalyzer analyzer;
    auto analysis = analyzer.analyze(doc);

    // Hover on 'x' in fn2 (line 7, char 10) -> must be float x, NOT fn1's int x
    auto h2 = getHover(doc, analysis, Position{7, 10});
    EXPECT_TRUE(h2.has_value());
    EXPECT_TRUE(h2->contents.find("float x") != std::string::npos);
    EXPECT_TRUE(h2->contents.find("parameter") == std::string::npos);

    // Definition on 'x' in fn2 (line 7, char 10) -> line 7
    auto d2 = getDefinition(doc, analysis, Position{7, 10});
    EXPECT_TRUE(d2.has_value());
    EXPECT_EQ(d2->range.start.line, 7);

    // Completion inside fn2 (line 8, char 4) -> must NOT include fn1's 'secret1'
    auto comps = getCompletions(doc, analysis, Position{8, 4});
    bool hasSecret1 = false;
    bool hasI32 = false;
    bool hasDefer = false;
    for (const auto& c : comps) {
        if (c.label == "secret1") hasSecret1 = true;
        if (c.label == "i32") hasI32 = true;
        if (c.label == "defer") hasDefer = true;
    }
    EXPECT_FALSE(hasSecret1);
    EXPECT_TRUE(hasI32);
    EXPECT_TRUE(hasDefer);

    // References on 'x' in fn1 (line 1, char 12) -> only the 2 occurrences in fn1 (not comment, not string, not fn2)
    auto refs = getReferences(doc, analysis, Position{1, 12});
    EXPECT_EQ(refs.size(), 2u);
    for (const auto& r : refs) {
        EXPECT_TRUE(r.range.start.line == 1 || r.range.start.line == 3);
    }

    // DocumentSymbols selectionRange spans identifier 'fn1', not return type 'int', and range spans full body
    auto syms = getDocumentSymbols(doc, analysis);
    EXPECT_EQ(syms.size(), 2u);
    EXPECT_EQ(syms[0].name, "fn1");
    EXPECT_EQ(syms[0].selectionRange.start.line, 1);
    EXPECT_EQ(syms[0].selectionRange.start.character, 4); // "fn1" starts at col 4, not col 0 ("int")
    EXPECT_EQ(syms[0].selectionRange.end.character, 7);
    EXPECT_EQ(syms[0].range.start.line, 1);
    EXPECT_EQ(syms[0].range.end.line, 4);

    return true;
}

TAMARIN_TEST(Lsp, ChainedDotScopeColonAndSigHelpStrings) {
    std::string code =
        "enum Mode { Fast, Safe }\n"
        "struct Inner { int val; int get() { return this.val; } }\n"
        "struct Outer {\n"
        "    Inner inner;\n"
        "    Inner makeInner() { Inner i; return i; }\n"
        "}\n"
        "int logMsg(int a, int b, int c) { return a + b + c; }\n"
        "int main() {\n"
        "    Outer o;\n"
        "    o.inner.;\n"
        "    o.makeInner().;\n"
        "    Mode::;\n"
        "    logMsg(1, \"a, b\", 3);\n"
        "    return 0;\n"
        "}\n";
    VfsDocument doc("file:///chain.tam", "tamarin", 1, code);
    DocumentAnalyzer analyzer;
    auto analysis = analyzer.analyze(doc);

    // Chained field dot completion: o.inner.
    auto c1 = getCompletions(doc, analysis, Position{9, 12});
    bool hasVal1 = false;
    for (const auto& c : c1) if (c.label == "val") hasVal1 = true;
    EXPECT_TRUE(hasVal1);

    // Chained method call dot completion: o.makeInner().
    auto c2 = getCompletions(doc, analysis, Position{10, 18});
    bool hasGet2 = false;
    for (const auto& c : c2) if (c.label == "get") hasGet2 = true;
    EXPECT_TRUE(hasGet2);

    // Enum :: completion: Mode::
    auto c3 = getCompletions(doc, analysis, Position{11, 10});
    bool hasFast = false, hasSafe = false;
    for (const auto& c : c3) {
        if (c.label == "Fast") hasFast = true;
        if (c.label == "Safe") hasSafe = true;
    }
    EXPECT_TRUE(hasFast && hasSafe);

    // SignatureHelp must ignore comma inside "a, b" (cursor at '3', activeParameter == 2)
    auto sig = getSignatureHelp(doc, analysis, Position{12, 22});
    EXPECT_TRUE(sig.has_value());
    EXPECT_EQ(sig->activeParameter, 2);

    // Vfs edge cases: negative positions, CRLF, mid-UTF-8 byte offset, structural URI encoding
    VfsDocument crlfDoc("file:///c:/my%20dir/a%23b.tmn", "tamarin", 1, "ab\r\nc\xF0\x9F\x9A\x80z\r\n");
    EXPECT_EQ(crlfDoc.positionToOffset(Position{-1, -5}), 0u);
    EXPECT_EQ(crlfDoc.positionToOffset(Position{0, -1}), 0u);
    Position crlfEnd = crlfDoc.offsetToPosition(3); // on '\n' after '\r' on line 0
    EXPECT_EQ(crlfEnd.line, 0);
    EXPECT_EQ(crlfEnd.character, 2);
    // Mid-char offset inside emoji (line 1 starts at offset 4: 'c' at 4, emoji at 5..8)
    Position midEmoji = crlfDoc.offsetToPosition(7);
    EXPECT_EQ(midEmoji.line, 1);
    EXPECT_EQ(midEmoji.character, 1); // clamped before emoji
    EXPECT_EQ(uriToPath("file:///c:/my%20dir/a%23b.tmn"), "c:/my dir/a#b.tmn");
    EXPECT_EQ(pathToUri("C:\\my dir\\a#b.tmn"), "file:///c:/my%20dir/a%23b.tmn");

    return true;
}

TAMARIN_TEST(Lsp, MultiFileImportAndVfsOverlay) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_lsp_multifile_test";
    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
    std::filesystem::create_directories(tempDir / "src", ec);

    {
        std::ofstream toml(tempDir / "troop.toml");
        toml << "[package]\nname = \"app\"\nversion = \"0.1.0\"\n";
        std::ofstream helper(tempDir / "src" / "helper.tmn");
        helper << "public int helper_fn(int v) { return v + 1; }\n";
    }

    Vfs vfs;
    std::string mainUri = pathToUri((tempDir / "src" / "main.tmn").string());
    std::string helperUri = pathToUri((tempDir / "src" / "helper.tmn").string());

    // Open unsaved VFS edit in helper.tmn adding helper_unsaved
    vfs.openDocument(TextDocumentItem{
        helperUri, "tamarin", 1,
        "public int helper_fn(int v) { return v + 1; }\n"
        "public int helper_unsaved(int k) { return k * 2; }\n"
    });
    VfsDocument mainDoc(mainUri, "tamarin", 1,
        "import helper as h;\n"
        "int main() {\n"
        "    return h::helper_unsaved(21);\n"
        "}\n");

    DocumentAnalyzer analyzer;
    auto res = analyzer.analyze(mainDoc, &vfs);
    EXPECT_EQ(res.diagnostics.size(), 0u);

    // Test :: completion on imported module alias `h::`
    VfsDocument compDoc(mainUri, "tamarin", 2,
        "import helper as h;\n"
        "int main() {\n"
        "    return h::\n"
        "}\n");
    auto compRes = analyzer.analyze(compDoc, &vfs);
    auto comps = getCompletions(compDoc, compRes, Position{2, 14});
    bool hasHelperUnsaved = false;
    for (const auto& c : comps) {
        if (c.label == "helper_unsaved") hasHelperUnsaved = true;
    }
    EXPECT_TRUE(hasHelperUnsaved);

    // LSP-10: errors in imported module must not leak mis-mapped line offsets into mainDoc
    vfs.updateDocument(helperUri, 2, "\n\n\n\n\npublic int broken_fn() { return true; }\n");
    auto resWithBadDep = analyzer.analyze(mainDoc, &vfs);
    for (const auto& d : resWithBadDep.diagnostics) {
        EXPECT_LT(d.range.start.line, 4);
    }

    // Also verify Vfs::getDocument resolves canonical vs uncanonicalized paths (e.g. Windows 8.3 / Darwin /var symlink)
    std::string dotdotHelperUri = pathToUri((tempDir / "src" / ".." / "src" / "helper.tmn").string());
    EXPECT_TRUE(vfs.getDocument(dotdotHelperUri).has_value());

    std::filesystem::remove_all(tempDir, ec);
    return true;
}
