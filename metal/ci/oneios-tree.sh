#!/usr/bin/env bash
# oneios-tree.sh - the OneiOS tree the Metal plug-in is built in, with this repository's metal/ changes put in.
#
#   metal/ci/oneios-tree.sh DEST
#
# DEST gets OneiOS at ONEIOS_PIN (the base this repository's README names), then:
#   metal/tree-edits/*.diff   applied (build.sh, scripts/ios/ios-clang, scripts/ios/ios-ld)
#   metal/build-linux.sh      as userland/metal/build-linux.sh
#   metal/radv/               as userland/metal/radv/ (the Xclipse bundle's RADV)
#   metal/m2v/                as userland/metal/m2v/ (metal2vulkan patches the Xclipse bridge adds)
# Used by .github/workflows/metal-xclipse.yml; works the same on a PC. The pinned sources the build compiles are
# fetched afterwards by OneiOS's own scripts (kernel/fetch.sh, scripts/setup/get-references.sh).
set -euo pipefail
ONEIOS_URL=${ONEIOS_URL:-https://github.com/akshaynexus/OneiOS.git}
ONEIOS_PIN=c2d281a69b14915bc153c54b5120e30de7526a9d
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
say() { echo "oneios-tree: $*"; }
die() { echo "oneios-tree: $*" >&2; exit 1; }
[ $# -eq 1 ] || die "usage: metal/ci/oneios-tree.sh DEST"
DEST=$1

if [ ! -d "$DEST/.git" ]; then
  mkdir -p "$DEST"
  git -C "$DEST" init -q
  git -C "$DEST" remote add origin "$ONEIOS_URL"
  say "fetching OneiOS $ONEIOS_PIN"
  GIT_LFS_SKIP_SMUDGE=1 git -C "$DEST" fetch -q --depth 1 origin "$ONEIOS_PIN"
  GIT_LFS_SKIP_SMUDGE=1 git -C "$DEST" checkout -q --detach FETCH_HEAD
fi
[ "$(git -C "$DEST" rev-parse HEAD)" = "$ONEIOS_PIN" ] || die "$DEST is not OneiOS $ONEIOS_PIN"

# The edits are applied once; a tree that has them already is left alone.
for d in "$HERE"/tree-edits/*.diff; do
  if patch -s -d "$DEST" -p0 --dry-run -R -f < "$d" > /dev/null 2>&1; then
    say "$(basename "$d"): already applied"
  else
    patch -s -d "$DEST" -p0 -f < "$d" || die "$(basename "$d") does not apply"
    say "$(basename "$d"): applied"
  fi
done

install -m 755 "$HERE/build-linux.sh" "$DEST/userland/metal/build-linux.sh"
rm -rf "$DEST/userland/metal/radv"
cp -R "$HERE/radv" "$DEST/userland/metal/radv"
chmod 755 "$DEST/userland/metal/radv/build-radv.sh"
rm -rf "$DEST/userland/metal/m2v"
cp -R "$HERE/m2v" "$DEST/userland/metal/m2v"
say "userland/metal/build-linux.sh, userland/metal/radv/ and userland/metal/m2v/ put in"
say "OneiOS $(git -C "$DEST" rev-parse --short HEAD) ready in $DEST"
