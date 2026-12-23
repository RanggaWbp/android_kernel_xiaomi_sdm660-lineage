#!/usr/bin/env bash
# Fetch NoMount, BakaSU and Baseband-guard at upstream HEAD.
# These directories are gitignored: the kernel tree keeps only the symlinks
# (fs/nomount, drivers/KernelSU, security/baseband-guard) plus the Kconfig/
# Makefile integration. No submodule sync needed.
set -euo pipefail

cd "$(git rev-parse --show-toplevel)"

sync() { # <dir> <url> [ref]
  local dir="$1" url="$2" ref="${3:-HEAD}"
  if [ -e "$dir/.git" ]; then
    echo "==> $dir: update to $ref"
    git -C "$dir" fetch origin HEAD
    git -C "$dir" reset --hard "$ref"
  else
    echo "==> $dir: clone $url"
    # No --depth: BakaSU's Kbuild counts commits (git rev-list --count HEAD)
    # for its version code, and a shallow clone makes it unshallow at build.
    git clone --filter=blob:none "$url" "$dir"
    [ "$ref" = HEAD ] || git -C "$dir" checkout --detach "$ref"
  fi
}

ensure_link() { # <target> <link>
  local target="$1" link="$2"
  if [ -L "$link" ]; then
    rm "$link"
  elif [ -e "$link" ]; then
    echo "ERROR: $link is a real path, not a symlink; migrate it manually" >&2
    exit 1
  fi
  ln -s "$target" "$link"
}

sync NoMount        https://github.com/maxsteeel/nomount
sync Baseband-guard https://github.com/vc-teahouse/Baseband-guard
sync BakaSU         https://github.com/RanggaWbp/BakaSU-MultiManager

# NoMount tracks upstream HEAD; its HEAD targets Linux 4.13+, so the 4.4 port
# is applied on top with a three-way merge against the recorded base blobs.
if ! git -C NoMount apply -3 "$PWD/ci/nomount-4.4.diff"; then
  echo "ERROR: NoMount 4.4 port conflicted with NoMount HEAD; re-port ci/nomount-4.4.diff" >&2
  exit 1
fi
if grep -Rq '^<<<<<<< ' NoMount/kernel/src; then
  echo "ERROR: NoMount 4.4 port left conflict markers; re-port ci/nomount-4.4.diff" >&2
  exit 1
fi

# The external sources live at the repository root and are reached through
# tracked symlinks; BakaSU's integration paths already include /kernel.
ensure_link ../NoMount/kernel/src fs/nomount
ensure_link ../BakaSU            drivers/KernelSU
ensure_link ../Baseband-guard     security/baseband-guard
ensure_link ../../../Baseband-guard/tracing/tracing.h security/selinux/include/bbg_tracing.h

test -d NoMount/kernel/src
test -d Baseband-guard/tracing
test -d BakaSU/kernel
