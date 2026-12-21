#!/usr/bin/env sh
# Install the latest (or specified) Tamarin prebuilt release on Linux/macOS.
set -eu

REPO="ReasonableExcuses/Tamarin"
VERSION="${TAMARIN_VERSION:-latest}"
PREFIX="${TAMARIN_PREFIX:-$HOME/.tamarin}"

OS=$(uname -s)
ARCH=$(uname -m)

case "$OS-$ARCH" in
    Linux-x86_64|Linux-amd64) ASSET="tamarin-linux-x86_64" ;;
    Darwin-arm64|Darwin-aarch64) ASSET="tamarin-macos-arm64" ;;
    *)
        echo "Unsupported platform: $OS-$ARCH" >&2
        exit 1
        ;;
esac

if [ "$VERSION" = "latest" ]; then
    BASE_URL="https://github.com/${REPO}/releases/latest/download"
else
    BASE_URL="https://github.com/${REPO}/releases/download/${VERSION}"
fi

TMP_DIR=$(mktemp -d)
trap 'rm -rf "$TMP_DIR"' EXIT

echo "Downloading ${ASSET}.tar.gz from ${BASE_URL}..."
curl -fsSL "${BASE_URL}/${ASSET}.tar.gz" -o "${TMP_DIR}/${ASSET}.tar.gz"
curl -fsSL "${BASE_URL}/${ASSET}.tar.gz.sha256" -o "${TMP_DIR}/${ASSET}.tar.gz.sha256"

(
    cd "$TMP_DIR"
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum -c "${ASSET}.tar.gz.sha256"
    else
        shasum -a 256 -c "${ASSET}.tar.gz.sha256"
    fi
)

mkdir -p "$PREFIX"
rm -rf "${PREFIX:?}/bin" "${PREFIX:?}/lib"
tar -xzf "${TMP_DIR}/${ASSET}.tar.gz" -C "$TMP_DIR"
mv "${TMP_DIR}/${ASSET}/bin" "$PREFIX/bin"
mv "${TMP_DIR}/${ASSET}/lib" "$PREFIX/lib"

echo "Installed Tamarin to ${PREFIX}"
echo "Add to PATH: export PATH=\"${PREFIX}/bin:\$PATH\""
