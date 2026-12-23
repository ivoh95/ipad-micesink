#!/usr/bin/env bash
# Install Theos with its Linux iOS toolchain and the iOS 10.3 SDK into
# tools/theos (git-ignored, ~650 MB). Nothing is installed system-wide.
# Versions are pinned to the ones the app was built and tested with.
#
# The 10.3 SDK is used because the 9.3 one Theos offers has incomplete link
# stubs; ios/Makefile still targets iOS 9.0 and warns about newer APIs.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
theos="$root/tools/theos"
theos_commit=8167f59de02fd32cf45b16bfcb1330dfa5c9974c
toolchain_release=test-210562a
sdk_release=master-146e41f

if [[ ! -d "$theos/.git" ]]; then
    git init -q "$theos"
    git -C "$theos" fetch -q --depth 1 https://github.com/theos/theos.git "$theos_commit"
    git -C "$theos" checkout -q FETCH_HEAD
    git -C "$theos" submodule update -q --init --recursive --depth 1
fi
if [[ ! -x "$theos/toolchain/linux/iphone/bin/clang" ]]; then
    mkdir -p "$theos/toolchain"
    curl -fsSL "https://github.com/L1ghtmann/llvm-project/releases/download/$toolchain_release/iOSToolchain-$(uname -m).tar.xz" |
        tar -xJ -C "$theos/toolchain"
fi
if [[ ! -d "$theos/sdks/iPhoneOS10.3.sdk" ]]; then
    mkdir -p "$theos/sdks"
    curl -fsSL "https://github.com/theos/sdks/releases/download/$sdk_release/iPhoneOS10.3.sdk.tar.xz" |
        tar -xJ -C "$theos/sdks"
fi
echo "Theos ready in $theos; build with: make -C ios package"
