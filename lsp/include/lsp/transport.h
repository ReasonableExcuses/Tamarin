// Content-Length framed JSON-RPC 2.0 stream transport.
#pragma once

#include <iostream>
#include <string>
#include <optional>
#include <mutex>

namespace tamarin::lsp {

/// Reads and writes Content-Length framed messages over arbitrary byte streams.
class LspTransport {
public:
    explicit LspTransport(std::istream& in = std::cin, std::ostream& out = std::cout);

    /// Reads the next framed payload, blocking until complete, EOF, or framing error.
    [[nodiscard]] std::optional<std::string> readMessage(std::string* error = nullptr);

    /// Frames and flushes `payload` under `writeMutex_` so concurrent sends never interleave.
    bool sendMessage(const std::string& payload);

private:
    std::istream& in_;
    std::ostream& out_;
    std::mutex writeMutex_;
};

} // namespace tamarin::lsp
