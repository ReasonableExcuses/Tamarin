// Executable entry point for tamarin-lsp.

#include "lsp/cli.h"

int main(int argc, char* argv[]) {
    return tamarin::lsp::cliMain(argc, argv);
}
