// Content-Length framed JSON-RPC 2.0 stream transport.
// Assumes raw binary streams with no \r\n translation (cli.cpp sets _O_BINARY on Windows).

#include "lsp/transport.h"

#include <cctype>
#include <charconv>

namespace tamarin::lsp {

static constexpr size_t kMaxFrameBytes = 64ULL * 1024ULL * 1024ULL; // 64 MiB

static bool iequalsAscii(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

static std::string_view trimAsciiWs(std::string_view sv) {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) {
        sv.remove_suffix(1);
    }
    return sv;
}

LspTransport::LspTransport(std::istream& in, std::ostream& out)
    : in_(in), out_(out) {}

std::optional<std::string> LspTransport::readMessage(std::string* error) {
    size_t contentLength = 0;
    bool hasContentLength = false;

    // Parse ASCII headers until the blank terminator line (\r\n\r\n or \n\n).
    while (true) {
        std::string line;
        while (true) {
            int c = in_.get();
            if (c == EOF) {
                if (hasContentLength) {
                    if (error) *error = "Unexpected EOF while reading headers";
                }
                return std::nullopt;
            }
            if (c == '\n') break;
            if (c != '\r') line.push_back(static_cast<char>(c));
        }

        if (line.empty()) {
            break;
        }

        // Only Content-Length is required; match header names case-insensitively and cap frame size.
        size_t colonPos = line.find(':');
        if (colonPos != std::string::npos) {
            std::string_view headerName = trimAsciiWs(std::string_view(line).substr(0, colonPos));
            if (iequalsAscii(headerName, "content-length")) {
                std::string_view headerVal = trimAsciiWs(std::string_view(line).substr(colonPos + 1));
                if (headerVal.empty()) {
                    if (error) *error = "Empty Content-Length header";
                    return std::nullopt;
                }
                for (char ch : headerVal) {
                    if (ch < '0' || ch > '9') {
                        if (error) *error = "Invalid Content-Length header";
                        return std::nullopt;
                    }
                }
                size_t parsedLen = 0;
                auto [ptr, ec] = std::from_chars(headerVal.data(), headerVal.data() + headerVal.size(), parsedLen);
                if (ec != std::errc() || ptr != headerVal.data() + headerVal.size()) {
                    if (error) *error = "Invalid or overflowing Content-Length header";
                    return std::nullopt;
                }
                if (parsedLen > kMaxFrameBytes) {
                    if (error) *error = "Content-Length exceeds maximum frame size (64 MiB)";
                    return std::nullopt;
                }
                contentLength = parsedLen;
                hasContentLength = true;
            }
        }
    }

    if (!hasContentLength) {
        if (error) *error = "Missing Content-Length header";
        return std::nullopt;
    }

    // Read the exact byte count declared by Content-Length; short reads indicate premature EOF.
    std::string payload;
    payload.resize(contentLength);
    if (contentLength > 0) {
        in_.read(payload.data(), static_cast<std::streamsize>(contentLength));
        std::streamsize bytesRead = in_.gcount();
        if (static_cast<size_t>(bytesRead) < contentLength) {
            if (error) *error = "Premature EOF while reading message body";
            return std::nullopt;
        }
    }

    return payload;
}

// Serialize complete framed writes so concurrent sends never interleave bytes.
bool LspTransport::sendMessage(const std::string& payload) {
    std::lock_guard<std::mutex> lock(writeMutex_);
    out_ << "Content-Length: " << payload.size() << "\r\n\r\n" << payload;
    out_.flush();
    return out_.good();
}

} // namespace tamarin::lsp
