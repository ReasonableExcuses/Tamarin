// Core LSP lifecycle orchestrator and request/notification dispatcher.
#pragma once

#include "lsp/json.h"
#include "lsp/protocol.h"
#include "lsp/transport.h"
#include "lsp/vfs.h"
#include "lsp/analyzer.h"

#include <string>
#include <vector>
#include <unordered_map>
#include <functional>
#include <atomic>

namespace tamarin::lsp {

/// LSP session lifecycle states (`initialize` -> `shutdown` -> `exit`).
enum class ServerState {
    Uninitialized,
    Initialized,
    ShuttingDown,
    Exited
};

/// Runs the JSON-RPC 2.0 session loop over an `LspTransport`.
class LspServer {
public:
    explicit LspServer(LspTransport& transport);
    ~LspServer() = default;

    /// Runs the blocking message loop; returns 0 after `shutdown`+`exit`, or 1 otherwise.
    int run();

    /// Dispatches one raw JSON-RPC payload (object or batch array); exposed for direct testing.
    bool processMessage(std::string_view payload);

    /// Current lifecycle state.
    [[nodiscard]] ServerState state() const noexcept { return state_; }

    [[nodiscard]] const Vfs& vfs() const noexcept { return vfs_; }
    [[nodiscard]] Vfs& vfs() noexcept { return vfs_; }

    [[nodiscard]] const DocumentAnalyzer& analyzer() const noexcept { return analyzer_; }
    [[nodiscard]] DocumentAnalyzer& analyzer() noexcept { return analyzer_; }

    /// Re-analyzes `uri` with VFS overlays, publishes diagnostics, and refreshes the cache.
    void analyzeAndPublish(const std::string& uri);

    /// Emits `textDocument/publishDiagnostics` for `uri`.
    bool publishDiagnostics(const std::string& uri, const std::vector<Diagnostic>& diagnostics);

    /// Serializes and sends a JSON-RPC notification.
    bool sendNotification(const JsonRpcNotification& notif);

    /// Serializes and sends a JSON-RPC response.
    bool sendResponse(const JsonRpcResponse& resp);

private:
    LspTransport& transport_;
    Vfs vfs_;
    DocumentAnalyzer analyzer_;
    ServerState state_ = ServerState::Uninitialized;
    int exitCode_ = 0;

    // Dispatch router
    std::optional<JsonRpcResponse> processSingleJson(const JsonValue& msg);
    std::optional<JsonRpcResponse> handleRequest(const JsonRpcRequest& req);
    void handleNotification(const JsonRpcRequest& notif);
    std::shared_ptr<AnalysisResult> getOrAnalyze(const VfsDocument& doc);

    // Request handlers
    JsonRpcResponse handleInitialize(const JsonRpcRequest& req);
    JsonRpcResponse handleShutdown(const JsonRpcRequest& req);
    JsonRpcResponse handleHover(const JsonRpcRequest& req);
    JsonRpcResponse handleDefinition(const JsonRpcRequest& req);
    JsonRpcResponse handleReferences(const JsonRpcRequest& req);
    JsonRpcResponse handleCompletion(const JsonRpcRequest& req);
    JsonRpcResponse handleSignatureHelp(const JsonRpcRequest& req);
    JsonRpcResponse handleDocumentSymbol(const JsonRpcRequest& req);

    // Notification handlers
    void handleInitialized(const JsonRpcRequest& notif);
    void handleExit(const JsonRpcRequest& notif);
    void handleDidOpen(const JsonRpcRequest& notif);
    void handleDidChange(const JsonRpcRequest& notif);
    void handleDidClose(const JsonRpcRequest& notif);
    void handleDidSave(const JsonRpcRequest& notif);
};

} // namespace tamarin::lsp
