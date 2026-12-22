// CLI entry point for tamarin-lsp.
#pragma once

namespace tamarin::lsp {

/// Parses CLI flags, configures binary stdio on Windows, and runs the server loop.
int cliMain(int argc, char* argv[]);

} // namespace tamarin::lsp
