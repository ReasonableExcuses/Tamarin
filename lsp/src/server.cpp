// JSON-RPC 2.0 session loop, lifecycle state machine, and LSP handler dispatch.

#include "lsp/server.h"
#include "lsp/navigation.h"
#include "lsp/completion.h"

#include <iostream>

namespace tamarin::lsp {

LspServer::LspServer(LspTransport& transport)
    : transport_(transport) {}

int LspServer::run() {
    while (state_ != ServerState::Exited) {
        std::string err;
        auto payload = transport_.readMessage(&err);
        if (!payload) {
            // EOF or unrecoverable transport error
            break;
        }
        processMessage(*payload);
    }
    return exitCode_;
}

std::optional<JsonRpcResponse> LspServer::processSingleJson(const JsonValue& msg) {
    // Preserve any valid scalar id so -32600 responses correlate with the failing request.
    JsonValue preservedId;
    if (msg.isObject()) {
        if (const auto* pid = msg.get("id")) {
            if (pid->isNull() || pid->isString() || pid->isNumber()) {
                preservedId = *pid;
            }
        }
    }

    auto reqOpt = JsonRpcRequest::fromJson(msg);
    if (!reqOpt) {
        return JsonRpcResponse::makeError(preservedId, kInvalidRequest, "Invalid JSON-RPC 2.0 Request");
    }

    const auto& req = *reqOpt;
    if (req.isNotification()) {
        handleNotification(req);
        return std::nullopt;
    }
    return handleRequest(req);
}

bool LspServer::processMessage(std::string_view payload) {
    std::string err;
    auto jsonOpt = JsonValue::parse(payload, &err);
    if (!jsonOpt) {
        // Parse error
        JsonRpcResponse resp = JsonRpcResponse::makeError(JsonValue(), kParseError, "Parse error: " + err);
        return sendResponse(resp);
    }

    // JSON-RPC batch arrays execute sequentially and reply only if at least one item has an id.
    if (jsonOpt->isArray()) {
        const auto& batch = jsonOpt->asArray();
        if (batch.empty()) {
            JsonRpcResponse resp = JsonRpcResponse::makeError(JsonValue(), kInvalidRequest, "Invalid Request: empty batch");
            return sendResponse(resp);
        }
        JsonValue respArray = JsonValue::array();
        for (const auto& item : batch) {
            auto resp = processSingleJson(item);
            if (resp) {
                respArray.push_back(resp->toJson());
            }
        }
        if (!respArray.asArray().empty()) {
            return transport_.sendMessage(respArray.serialize());
        }
        return true;
    }

    auto resp = processSingleJson(*jsonOpt);
    if (resp) {
        return sendResponse(*resp);
    }
    return true;
}

// Lifecycle gate: only `initialize` is accepted while Uninitialized (-32002 otherwise),
// all requests are rejected while ShuttingDown (-32600), and duplicate `initialize` fails.
std::optional<JsonRpcResponse> LspServer::handleRequest(const JsonRpcRequest& req) {
    if (state_ == ServerState::Uninitialized) {
        if (req.method == "initialize") {
            return handleInitialize(req);
        }
        return JsonRpcResponse::makeError(req.id, kServerNotInitialized, "Server is not initialized yet");
    }

    if (state_ == ServerState::ShuttingDown) {
        return JsonRpcResponse::makeError(req.id, kInvalidRequest, "Server is shutting down");
    }

    if (req.method == "initialize") {
        return JsonRpcResponse::makeError(req.id, kInvalidRequest, "Server is already initialized");
    }
    if (req.method == "shutdown") {
        return handleShutdown(req);
    }
    if (req.method == "textDocument/hover") {
        return handleHover(req);
    }
    if (req.method == "textDocument/definition") {
        return handleDefinition(req);
    }
    if (req.method == "textDocument/references") {
        return handleReferences(req);
    }
    if (req.method == "textDocument/completion") {
        return handleCompletion(req);
    }
    if (req.method == "textDocument/signatureHelp") {
        return handleSignatureHelp(req);
    }
    if (req.method == "textDocument/documentSymbol") {
        return handleDocumentSymbol(req);
    }

    return JsonRpcResponse::makeError(req.id, kMethodNotFound, "Method '" + req.method + "' not found");
}

// Always honor `exit`; drop other notifications outside Initialized.
// Unknown notifications (including `$/cancelRequest`) are ignored since requests run synchronously.
void LspServer::handleNotification(const JsonRpcRequest& notif) {
    if (notif.method == "exit") {
        handleExit(notif);
        return;
    }
    if (state_ == ServerState::Uninitialized ||
        state_ == ServerState::ShuttingDown ||
        state_ == ServerState::Exited) {
        // Ignore non-exit notifications prior to initialization or after shutdown
        return;
    }

    if (notif.method == "initialized") {
        handleInitialized(notif);
    } else if (notif.method == "textDocument/didOpen") {
        handleDidOpen(notif);
    } else if (notif.method == "textDocument/didChange") {
        handleDidChange(notif);
    } else if (notif.method == "textDocument/didClose") {
        handleDidClose(notif);
    } else if (notif.method == "textDocument/didSave") {
        handleDidSave(notif);
    }
}

// Request and notification handlers.

JsonRpcResponse LspServer::handleInitialize(const JsonRpcRequest& req) {
    state_ = ServerState::Initialized;

    JsonValue capabilities = JsonValue::object();
    // TextDocumentSyncKind: 2 = Incremental
    capabilities["textDocumentSync"] = 2;
    capabilities["hoverProvider"] = true;
    capabilities["definitionProvider"] = true;
    capabilities["referencesProvider"] = true;
    capabilities["documentSymbolProvider"] = true;

    JsonValue completionProvider = JsonValue::object();
    completionProvider["resolveProvider"] = false;
    JsonValue triggerChars = JsonValue::array();
    triggerChars.push_back(".");
    triggerChars.push_back(":");
    completionProvider["triggerCharacters"] = std::move(triggerChars);
    capabilities["completionProvider"] = std::move(completionProvider);

    JsonValue sigProvider = JsonValue::object();
    JsonValue sigTriggers = JsonValue::array();
    sigTriggers.push_back("(");
    sigTriggers.push_back(",");
    sigProvider["triggerCharacters"] = std::move(sigTriggers);
    capabilities["signatureHelpProvider"] = std::move(sigProvider);

    JsonValue serverInfo = JsonValue::object();
    serverInfo["name"] = "tamarin-lsp";
    serverInfo["version"] = "0.18.5";

    JsonValue result = JsonValue::object();
    result["capabilities"] = std::move(capabilities);
    result["serverInfo"] = std::move(serverInfo);

    return JsonRpcResponse::makeResult(req.id, std::move(result));
}

JsonRpcResponse LspServer::handleShutdown(const JsonRpcRequest& req) {
    state_ = ServerState::ShuttingDown;
    return JsonRpcResponse::makeResult(req.id, nullptr);
}

void LspServer::handleInitialized(const JsonRpcRequest& /*notif*/) {
    // Client acknowledged server capabilities
}

// LSP exit status: 0 only if `shutdown` ran first, 1 on premature exit.
void LspServer::handleExit(const JsonRpcRequest& /*notif*/) {
    if (state_ == ServerState::ShuttingDown) {
        exitCode_ = 0;
    } else {
        exitCode_ = 1;
    }
    state_ = ServerState::Exited;
}

void LspServer::handleDidOpen(const JsonRpcRequest& notif) {
    if (notif.params.isNull()) return;
    auto params = DidOpenTextDocumentParams::fromJson(notif.params);
    vfs_.openDocument(params.textDocument);
    analyzeAndPublish(params.textDocument.uri);
}

void LspServer::handleDidChange(const JsonRpcRequest& notif) {
    if (notif.params.isNull()) return;
    auto params = DidChangeTextDocumentParams::fromJson(notif.params);
    if (vfs_.applyChanges(params)) {
        analyzeAndPublish(params.textDocument.uri);
    }
}

void LspServer::handleDidClose(const JsonRpcRequest& notif) {
    if (notif.params.isNull()) return;
    auto params = DidCloseTextDocumentParams::fromJson(notif.params);
    vfs_.closeDocument(params.textDocument.uri);
    analyzer_.evictCache(params.textDocument.uri);
    publishDiagnostics(params.textDocument.uri, {});
}

void LspServer::handleDidSave(const JsonRpcRequest& /*notif*/) {
    // Diagnostics are recomputed on didOpen/didChange; nothing extra is needed on save.
}

std::shared_ptr<AnalysisResult> LspServer::getOrAnalyze(const VfsDocument& doc) {
    auto analysis = analyzer_.getCached(doc.uri(), doc.version());
    if (!analysis) {
        auto res = analyzer_.analyze(doc, &vfs_);
        analyzer_.updateCache(doc.uri(), std::move(res));
        analysis = analyzer_.getCached(doc.uri(), doc.version());
    }
    return analysis;
}

void LspServer::analyzeAndPublish(const std::string& uri) {
    auto docOpt = vfs_.getDocument(uri);
    if (!docOpt.has_value()) return;

    auto result = analyzer_.analyze(*docOpt, &vfs_);
    publishDiagnostics(uri, result.diagnostics);
    analyzer_.updateCache(uri, std::move(result));
}

JsonRpcResponse LspServer::handleHover(const JsonRpcRequest& req) {
    if (req.params.isNull()) return JsonRpcResponse::makeResult(req.id, nullptr);
    auto params = TextDocumentPositionParams::fromJson(req.params);
    auto docOpt = vfs_.getDocument(params.textDocument.uri);
    if (!docOpt.has_value()) return JsonRpcResponse::makeResult(req.id, nullptr);

    auto analysis = getOrAnalyze(*docOpt);
    auto hover = getHover(*docOpt, *analysis, params.position);
    if (hover.has_value()) {
        return JsonRpcResponse::makeResult(req.id, hover->toJson());
    }
    return JsonRpcResponse::makeResult(req.id, nullptr);
}

JsonRpcResponse LspServer::handleDefinition(const JsonRpcRequest& req) {
    if (req.params.isNull()) return JsonRpcResponse::makeResult(req.id, nullptr);
    auto params = TextDocumentPositionParams::fromJson(req.params);
    auto docOpt = vfs_.getDocument(params.textDocument.uri);
    if (!docOpt.has_value()) return JsonRpcResponse::makeResult(req.id, nullptr);

    auto analysis = getOrAnalyze(*docOpt);
    auto loc = getDefinition(*docOpt, *analysis, params.position);
    if (loc.has_value()) {
        return JsonRpcResponse::makeResult(req.id, loc->toJson());
    }
    return JsonRpcResponse::makeResult(req.id, nullptr);
}

JsonRpcResponse LspServer::handleReferences(const JsonRpcRequest& req) {
    if (req.params.isNull()) return JsonRpcResponse::makeResult(req.id, JsonValue::array());
    auto params = TextDocumentPositionParams::fromJson(req.params);
    auto docOpt = vfs_.getDocument(params.textDocument.uri);
    if (!docOpt.has_value()) return JsonRpcResponse::makeResult(req.id, JsonValue::array());

    auto analysis = getOrAnalyze(*docOpt);
    auto refs = getReferences(*docOpt, *analysis, params.position);
    JsonValue arr = JsonValue::array();
    for (const auto& r : refs) {
        arr.push_back(r.toJson());
    }
    return JsonRpcResponse::makeResult(req.id, std::move(arr));
}

JsonRpcResponse LspServer::handleCompletion(const JsonRpcRequest& req) {
    if (req.params.isNull()) return JsonRpcResponse::makeResult(req.id, JsonValue::array());
    auto params = TextDocumentPositionParams::fromJson(req.params);
    auto docOpt = vfs_.getDocument(params.textDocument.uri);
    if (!docOpt.has_value()) return JsonRpcResponse::makeResult(req.id, JsonValue::array());

    auto analysis = getOrAnalyze(*docOpt);
    auto items = getCompletions(*docOpt, *analysis, params.position);
    JsonValue arr = JsonValue::array();
    for (const auto& item : items) {
        arr.push_back(item.toJson());
    }
    return JsonRpcResponse::makeResult(req.id, std::move(arr));
}

JsonRpcResponse LspServer::handleSignatureHelp(const JsonRpcRequest& req) {
    if (req.params.isNull()) return JsonRpcResponse::makeResult(req.id, nullptr);
    auto params = TextDocumentPositionParams::fromJson(req.params);
    auto docOpt = vfs_.getDocument(params.textDocument.uri);
    if (!docOpt.has_value()) return JsonRpcResponse::makeResult(req.id, nullptr);

    auto analysis = getOrAnalyze(*docOpt);
    auto sig = getSignatureHelp(*docOpt, *analysis, params.position);
    if (sig.has_value()) {
        return JsonRpcResponse::makeResult(req.id, sig->toJson());
    }
    return JsonRpcResponse::makeResult(req.id, nullptr);
}

JsonRpcResponse LspServer::handleDocumentSymbol(const JsonRpcRequest& req) {
    if (req.params.isNull()) return JsonRpcResponse::makeResult(req.id, JsonValue::array());
    auto params = DocumentSymbolParams::fromJson(req.params);
    auto docOpt = vfs_.getDocument(params.textDocument.uri);
    if (!docOpt.has_value()) return JsonRpcResponse::makeResult(req.id, JsonValue::array());

    auto analysis = getOrAnalyze(*docOpt);
    auto syms = getDocumentSymbols(*docOpt, *analysis);
    JsonValue arr = JsonValue::array();
    for (const auto& s : syms) {
        arr.push_back(s.toJson());
    }
    return JsonRpcResponse::makeResult(req.id, std::move(arr));
}

bool LspServer::publishDiagnostics(const std::string& uri, const std::vector<Diagnostic>& diagnostics) {
    JsonValue diagsArr = JsonValue::array();
    for (const auto& d : diagnostics) {
        diagsArr.push_back(d.toJson());
    }

    JsonValue params = JsonValue::object();
    params["uri"] = uri;
    params["diagnostics"] = std::move(diagsArr);

    return sendNotification(JsonRpcNotification::make("textDocument/publishDiagnostics", std::move(params)));
}

bool LspServer::sendNotification(const JsonRpcNotification& notif) {
    return transport_.sendMessage(notif.toJson().serialize());
}

bool LspServer::sendResponse(const JsonRpcResponse& resp) {
    return transport_.sendMessage(resp.toJson().serialize());
}

} // namespace tamarin::lsp
