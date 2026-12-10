#!/bin/sh
# Installs the latest CopperLang release on Linux, macOS or Android (Termux):
#
#     curl -fsSL https://raw.githubusercontent.com/Gubir34/CopperLang/main/install.sh | sh
#
# COPPER_VERSION=v0.1.0 picks a release, COPPER_INSTALL=/some/dir the folder that gets copper
# (default: $PREFIX/bin in Termux, else ~/.copper/bin). The archive is checked against the
# release's SHA256SUMS before anything is installed.
set -eu

repo="Gubir34/CopperLang"
version="${COPPER_VERSION:-latest}"
base="${COPPER_BASE_URL:-https://github.com/$repo/releases}"

fail() {
    echo "copper install: $*" >&2
    exit 1
}

os=$(uname -s)
arch=$(uname -m)
case "$os" in
    Linux)
        if [ -n "${TERMUX_VERSION:-}" ] || [ "$(uname -o 2>/dev/null)" = "Android" ]; then
            platform=android
        else
            platform=linux
        fi
        ;;
    Darwin) platform=macos ;;
    *) fail "no prebuilt copper for $os (on Windows, use install.ps1)" ;;
esac
case "$arch" in
    x86_64 | amd64) arch=x86_64 ;;
    aarch64 | arm64) arch=arm64 ;;
    *) fail "no prebuilt copper for $arch: build it from source (see the README)" ;;
esac
if [ "$platform" = macos ]; then
    arch=universal
fi
name="copper-$platform-$arch.tar.gz"
if [ "$version" = latest ]; then
    url="$base/latest/download"
else
    url="$base/download/$version"
fi

if [ -n "${COPPER_INSTALL:-}" ]; then
    dest=$COPPER_INSTALL
elif [ "$platform" = android ] && [ -n "${PREFIX:-}" ]; then
    dest=$PREFIX/bin
else
    dest=$HOME/.copper/bin
fi

if command -v curl > /dev/null 2>&1; then
    fetch() { curl -fsSL "$1" -o "$2"; }
elif command -v wget > /dev/null 2>&1; then
    fetch() { wget -q "$1" -O "$2"; }
else
    fail "curl or wget is needed (Termux: pkg install curl)"
fi
if command -v sha256sum > /dev/null 2>&1; then
    sha256() { sha256sum "$1" | cut -d ' ' -f 1; }
elif command -v shasum > /dev/null 2>&1; then
    sha256() { shasum -a 256 "$1" | cut -d ' ' -f 1; }
else
    fail "sha256sum or shasum is needed to check the download"
fi

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
echo "downloading $name ($version)"
fetch "$url/$name" "$tmp/$name" || fail "could not download $url/$name"
fetch "$url/SHA256SUMS" "$tmp/SHA256SUMS" || fail "could not download $url/SHA256SUMS"
expected=$(grep " $name\$" "$tmp/SHA256SUMS" | cut -d ' ' -f 1)
[ -n "$expected" ] || fail "$name is not in SHA256SUMS"
actual=$(sha256 "$tmp/$name")
[ "$expected" = "$actual" ] || fail "checksum mismatch for $name: the download is damaged or not the release"

tar xzf "$tmp/$name" -C "$tmp"
mkdir -p "$dest"
cp "$tmp/copper/copper" "$dest/copper"
chmod 755 "$dest/copper"
if [ -f "$tmp/copper/libcopper_gui.so" ]; then
    cp "$tmp/copper/libcopper_gui.so" "$dest/"      # the gui module, loaded on import gui
fi
echo "installed $("$dest/copper" version) in $dest"

case ":$PATH:" in
    *":$dest:"*) ;;
    *)
        case "${SHELL:-}" in
            */zsh) rc="$HOME/.zshrc" ;;
            */bash) rc="$HOME/.bashrc" ;;
            *) rc="$HOME/.profile" ;;
        esac
        echo "add it to your PATH, then open a new terminal:"
        echo "    echo 'export PATH=\"$dest:\$PATH\"' >> $rc"
        ;;
esac
