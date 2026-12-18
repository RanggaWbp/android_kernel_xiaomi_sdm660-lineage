#!/usr/bin/env bash
# Fetch NoMount, BakaSU and Baseband-guard at upstream HEAD.
# These directories are gitignored: the kernel tree keeps only the symlinks
# (fs/nomount, drivers/KernelSU, security/baseband-guard) plus the Kconfig/
# Makefile integration. No submodule sync needed.
set -euo pipefail

cd "$(git rev-parse --show-toplevel)"

sync() { # <dir> <url>
  local dir="$1" url="$2"
  if [ -e "$dir/.git" ]; then
    echo "==> $dir: update to origin HEAD"
    git -C "$dir" fetch origin HEAD
    git -C "$dir" reset --hard FETCH_HEAD
  else
    echo "==> $dir: clone $url"
    # No --depth: BakaSU's Kbuild counts commits (git rev-list --count HEAD)
    # for its version code, and a shallow clone makes it unshallow at build.
    git clone --filter=blob:none "$url" "$dir"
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
sync BakaSU         https://github.com/Baka-SU/BakaSU

# NoMount HEAD targets Linux 4.13+; keep the reviewed 4.4 port on top.
git -C NoMount apply "$PWD/ci/nomount-4.4.diff"

# The external sources live at the repository root and are reached through
# tracked symlinks; BakaSU's integration paths already include /kernel.
ensure_link ../NoMount/kernel/src fs/nomount
ensure_link ../BakaSU            drivers/KernelSU
ensure_link ../Baseband-guard     security/baseband-guard
ensure_link ../../../Baseband-guard/tracing/tracing.h security/selinux/include/bbg_tracing.h

test -d NoMount/kernel/src
test -d Baseband-guard/tracing
test -d BakaSU/kernel
