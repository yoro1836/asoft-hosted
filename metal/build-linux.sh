#!/usr/bin/env bash
# build-linux.sh - build the iOS 27 arm64e Metal plug-in bundle on Linux, without Xcode.
#
# Wrapper around userland/metal/build.sh (which already supports Linux through
# scripts/ios/env.sh). Headers come from Apple's Command Line Tools macOS SDK;
# the target stays arm64e-apple-ios27.0 (env.sh default, IOS_TARGET is not set);
# linking goes against the guest's stubs in out/ios27-tbd.
#
# Usage: userland/metal/build-linux.sh [--turnip-patches DIR | --xclipse] [stage|turnip|radv|plugin|finish|addon|all]
#   default step is "all" (stage, turnip, plugin, finish; finish also runs addon).
#   --xclipse: the bundle for Samsung Xclipse phones (Galaxy S24's Xclipse 940). Mesa's RADV from radv-xclipse
#   (userland/metal/radv/build-radv.sh) takes Turnip's place: "all" is stage, radv, plugin, finish, and the turnip step
#   is refused. The staged build-adreno-metal-plugin.py is edited to copy RADV in. The file keeps the name
#   libvulkan_freedreno.dylib inside the bundle, because that is the name the plug-in's loader opens
#   (NativeTurnipSmoke.h libraryPath, PrimeShaders.h buildId) and the name finish and addon look for. Work and output
#   default to out/metal-xclipse and out/userland-xclipse, so the Adreno bundle is kept apart.
#   --turnip-patches DIR: DIR holds a file "series" (one patch file name per line,
#   apply order, "#" comments and blank lines ignored). The patches are added to the
#   staged Mesa tree right after the stage step.
# Environment overrides: IOS_SDK, IOS_LD, IOS_CLANG, METAL_VENV, JOBS (max 6),
#   METAL_WORK, METAL_OUT, METAL_DISK (default /mnt/d), METAL_MIN_FREE_GB (default 5).
# Optional folder userland/metal/linux-include: headers the macOS SDK lacks for an
#   iOS target; put in front of CPATH when it holds a file (empty or absent = unused).
# No network access, no sudo.
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
BUILD="$ROOT/userland/metal/build.sh"

say() { echo "metal-linux: $*"; }
die() { echo "metal-linux: $*" >&2; exit 1; }
usage() {
  echo "metal-linux: usage: userland/metal/build-linux.sh [--turnip-patches DIR | --xclipse] [stage|turnip|radv|plugin|finish|addon|all]" >&2
  echo "metal-linux: default step is all; see the header of this script for details" >&2
  exit 2
}

# ---- arguments ----
STEP=""
PATCH_DIR=""
XCLIPSE=0
while [ $# -gt 0 ]; do
  case "$1" in
    --turnip-patches)
      [ $# -ge 2 ] || usage
      PATCH_DIR="$2"
      shift 2
      ;;
    --xclipse)
      XCLIPSE=1
      shift
      ;;
    stage|turnip|radv|plugin|finish|addon|all)
      [ -z "$STEP" ] || usage
      STEP="$1"
      shift
      ;;
    *) usage ;;
  esac
done
STEP=${STEP:-all}
[ "$XCLIPSE" = 0 ] || [ -z "$PATCH_DIR" ] || die "--turnip-patches and --xclipse do not go together"
[ "$XCLIPSE" = 1 ] || [ "$STEP" != radv ] || die "the radv step is for --xclipse"
[ "$XCLIPSE" = 0 ] || [ "$STEP" != turnip ] || die "--xclipse builds RADV, not Turnip: use the radv step"

# ---- settings ----
IOS_SDK=${IOS_SDK:-/root/asoft-macos/clt/x/Library/Developer/CommandLineTools/SDKs/MacOSX27.2.sdk}
[ -f "$IOS_SDK/usr/include/stdio.h" ] || die "IOS_SDK has no usr/include/stdio.h: $IOS_SDK"

IOS_LD=${IOS_LD:-/root/asoft-macos/oneios/out/ios-toolchain/cctools/bin/ld}
[ -x "$IOS_LD" ] || die "IOS_LD is not an executable file: $IOS_LD"

TOOLS="$ROOT/out/linux-tools/bin"
mkdir -p "$TOOLS"
# clang 23 and its LLVM tools by their plain names, where the host has them (a Linux PC). A macOS runner
# (.github/workflows/metal-xclipse.yml) has none: it gives IOS_SDK, IOS_LD and IOS_CLANG from Xcode and Homebrew's LLVM.
if [ -x /usr/bin/clang-23 ]; then
  ln -sfn /usr/bin/clang-23 "$TOOLS/clang"
  ln -sfn /usr/bin/clang++-23 "$TOOLS/clang++"
  for t in llvm-ar llvm-objcopy llvm-as llvm-nm; do
    ln -sfn "/usr/bin/$t-23" "$TOOLS/$t"
  done
fi
IOS_CLANG=${IOS_CLANG:-$TOOLS/clang}
[ -x "$IOS_CLANG" ] || die "IOS_CLANG is not an executable file: $IOS_CLANG"

PATH="$TOOLS:${METAL_VENV:-/root/asoft-macos/venv}/bin:$PATH"
export PATH

JOBS=${JOBS:-6}
if [ "$JOBS" -gt 6 ]; then
  say "JOBS=$JOBS is above 6, using 6"
  JOBS=6
fi

# Optional extra headers for an iOS target that the macOS SDK lacks.
INC="$ROOT/userland/metal/linux-include"
if [ -d "$INC" ] && [ -n "$(find "$INC" -type f -print -quit)" ]; then
  export CPATH="$INC${CPATH:+:$CPATH}"
  say "using extra headers from $INC"
fi

export IOS_SDK IOS_LD IOS_CLANG JOBS

if [ "$XCLIPSE" = 1 ]; then
  W=${METAL_WORK:-$ROOT/out/metal-xclipse}
  OUT=${METAL_OUT:-$ROOT/out/userland-xclipse}
else
  W=${METAL_WORK:-$ROOT/out/metal}
  OUT=${METAL_OUT:-$ROOT/out/userland}
fi
R=$W/root
# userland/metal/build.sh reads both.
export METAL_WORK=$W METAL_OUT=$OUT
MESA="$R/.cache/mesa-work"
MARKER="$MESA/.git/oneios-extra-applied"

# ---- disk guard ----
room() {
  local disk=${METAL_DISK:-/mnt/d} min=${METAL_MIN_FREE_GB:-5} free
  free=$(df --output=avail -BG "$disk" | tail -n 1 | tr -dc '0-9')
  [ -n "$free" ] || die "cannot read free space of $disk"
  if [ "$free" -lt "$min" ]; then
    echo "metal-linux: only ${free} GB free on $disk, need at least ${min} GB" >&2
    exit 1
  fi
}

# ---- extra Turnip patches ----
NAMES=()
read_series() {
  local series="$PATCH_DIR/series" line
  [ -d "$PATCH_DIR" ] || die "patches folder not found: $PATCH_DIR"
  [ -f "$series" ] || die "no series file in $PATCH_DIR"
  while IFS= read -r line || [ -n "$line" ]; do
    line=${line%$'\r'}
    line=${line#"${line%%[![:space:]]*}"}
    line=${line%"${line##*[![:space:]]}"}
    case "$line" in ''|'#'*) continue ;; esac
    [ -f "$PATCH_DIR/$line" ] || die "series names a missing file: $PATCH_DIR/$line"
    NAMES+=("$line")
  done < "$series"
}

extras() {
  [ -n "$PATCH_DIR" ] || return 0
  local json="$R/scripts/data/adreno-compiler-inputs.json" name done_name n found
  [ -f "$json" ] || die "missing $json (run the stage step first)"
  [ -d "$MESA/.git" ] || die "missing git tree $MESA (run the stage step first)"
  mkdir -p "$R/patches/mesa"

  # A patch applied earlier but dropped from the series cannot be undone alone.
  if [ -f "$MARKER" ]; then
    while IFS= read -r done_name || [ -n "$done_name" ]; do
      [ -n "$done_name" ] || continue
      found=0
      for n in "${NAMES[@]}"; do
        [ "$n" = "$done_name" ] && found=1
      done
      [ "$found" = 1 ] || die "patch $done_name was applied before but is no longer in the series; delete $MESA and stage again"
    done < "$MARKER"
  fi

  for name in "${NAMES[@]}"; do
    cp -f "$PATCH_DIR/$name" "$R/patches/mesa/$name"
    python3 - "$json" "patches/mesa/$name" <<'PY'
import json, sys
path, entry = sys.argv[1], sys.argv[2]
with open(path) as f:
    pins = json.load(f)
if not isinstance(pins.get("patches"), list):
    sys.exit("metal-linux: 'patches' is missing or not a list in " + path)
if entry not in pins["patches"]:
    pins["patches"].append(entry)
    with open(path, "w") as f:
        f.write(json.dumps(pins, indent=2) + "\n")
PY
    if [ -f "$MARKER" ] && grep -qxF -- "$name" "$MARKER"; then
      say "Turnip patch $name: already applied"
    else
      git -C "$MESA" apply "$R/patches/mesa/$name" || die "git apply failed for $name"
      echo "$name" >> "$MARKER"
      say "Turnip patch $name: applied"
    fi
  done
}

# ---- Xclipse: RADV in Turnip's place ----
# The staged plug-in script copies RADV's library into the bundle under Turnip's file name and signs it with its own
# identifier. Each edit must match exactly once, so a changed base script stops the build here.
xclipse_stage() {
  [ "$XCLIPSE" = 1 ] || return 0
  python3 -I - "$R/scripts/build-adreno-metal-plugin.py" <<'PY'
import sys
from pathlib import Path
path = Path(sys.argv[1])
text = path.read_text()
pairs = [
    ("TURNIP = ROOT / ('build/mesa-tu-ios27' if IOS27 else 'build/mesa-tu-ios') / 'src/freedreno/vulkan/libvulkan_freedreno.dylib'\n",
     "TURNIP = ROOT / 'build/mesa-radv-ios27/src/amd/vulkan/libvulkan_radeon.dylib'\n",
     "the bundle's Vulkan driver is RADV (radv-xclipse), built by userland/metal/radv/build-radv.sh"),
    ("raise SystemExit('Build Turnip first: python3 scripts/build-turnip-darwin.py --target ' + ('ios27' if IOS27 else 'ios'))",
     "raise SystemExit('Build RADV first: userland/metal/build-linux.sh --xclipse radv')",
     "the message names the RADV step"),
    ("'--identifier', 'org.blu-sharky.turnip',", "'--identifier', 'org.mesa.radv-xclipse',",
     "RADV signed under its own identifier"),
]
for old, new, why in pairs:
    if text.count(new) == 1 and text.count(old) == 0:
        continue
    if text.count(old) != 1:
        sys.exit(f'metal-linux: {path.name} no longer has exactly one {old!r}')
    text = text.replace(old, new)
    print(f'metal-linux: staged {path.name}: {why}')
path.write_text(text)
PY
  # metal2vulkan's framebuffer fetch on a device with neither rasterization-order access nor the pixel interlock
  # (m2v/README.md): the bridge applies it after its recorded patches.
  local m2v
  for m2v in "$ROOT"/userland/metal/m2v/*.patch; do
    cp "$m2v" "$R/patches/metal2vulkan/"
  done
  python3 -I - "$R/scripts/build-adreno-metal-bridge.py" "$ROOT/userland/metal/m2v" <<'PY'
import sys
from pathlib import Path
path, extra = Path(sys.argv[1]), sorted(p.name for p in Path(sys.argv[2]).glob('*.patch'))
text = path.read_text()
anchor = "states = [git_tree(*[['apply', '--cached', str(patch)] for patch in PATCHES[:count]]) for count in range(len(PATCHES) + 1)]\n"
line = 'PATCHES += [ROOT / \'patches/metal2vulkan\' / name for name in %r]  # asoft Xclipse\n' % extra
if line not in text:
    if text.count(anchor) != 1:
        sys.exit(f'metal-linux: {path.name} no longer has exactly one {anchor!r}')
    text = text.replace(anchor, line + anchor)
    print(f'metal-linux: staged {path.name}: metal2vulkan patches after the recorded ones: {", ".join(extra)}')
path.write_text(text)
PY
}

# ---- record ----
record() {
  local f="$OUT/NativeAdrenoMetal.linux-build.txt" sdkver n
  mkdir -p "$OUT"
  sdkver=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["Version"])' "$IOS_SDK/SDKSettings.json" 2>/dev/null || echo unknown)
  {
    echo "date (UTC): $(date -u +%Y-%m-%dT%H:%M:%SZ)"
    echo "IOS_SDK: $IOS_SDK"
    echo "SDK version: $sdkver"
    echo "IOS_LD: $IOS_LD"
    echo "ld version: $("$IOS_LD" -v 2>&1 | sed -n 1p || true)"
    echo "clang: $("$IOS_CLANG" --version | sed -n 1p)"
    echo "rustc: $(rustc +1.98.0 --version 2>&1 | sed -n 1p || true)"
    echo "meson: $(meson --version 2>&1 | sed -n 1p || true)"
    echo "JOBS: $JOBS"
    echo "CPATH: ${CPATH:-none}"
    echo "IOS_LINK_SDK (sdk version written into LC_BUILD_VERSION by scripts/ios/ios-ld): ${IOS_LINK_SDK:-not set}"
    echo "BacklightMode.inc: ${METAL_BACKLIGHT_INC:-$ROOT/drivers/brightness/BacklightMode.inc} $(sha256sum "${METAL_BACKLIGHT_INC:-$ROOT/drivers/brightness/BacklightMode.inc}" | cut -d' ' -f1)"
    if [ ${#NAMES[@]} -eq 0 ]; then
      echo "extra Turnip patches: none"
    else
      echo "extra Turnip patches:"
      for n in "${NAMES[@]}"; do
        echo "  $n $(sha256sum "$PATCH_DIR/$n" | cut -d' ' -f1)"
      done
    fi
    echo "mesa-work HEAD: $(git -C "$MESA" rev-parse HEAD)"
    if [ "$XCLIPSE" = 1 ]; then
      echo "Vulkan driver: RADV, radv-xclipse $(sed -n 's/^RADV_PIN=//p' "$RADV") with:"
      sed 's/^/  /' "$(dirname "$RADV")/patches.sha256"
      echo "radv-xclipse HEAD with the series: $(git -C "$W/radv/src" rev-parse HEAD 2>/dev/null || echo none)"
      echo "metal2vulkan patches after the recorded ones:"
      (cd "$ROOT/userland/metal/m2v" && sha256sum ./*.patch | sed 's|  \./|  |; s/^/  /')
    fi
  } > "$f"
  say "wrote $f"
}

# ---- steps ----
[ -n "$PATCH_DIR" ] && read_series

RADV="$ROOT/userland/metal/radv/build-radv.sh"
do_stage()  { "$BUILD" stage; extras; xclipse_stage; }
do_turnip() { room; "$BUILD" turnip; }
do_radv()   { room; "$RADV"; }
do_plugin() { room; "$BUILD" plugin; }
do_finish() { "$BUILD" finish; record; }
do_addon()  { "$BUILD" addon; }

case "$STEP" in
  stage)  do_stage ;;
  turnip) do_turnip ;;
  radv)   do_radv ;;
  plugin) do_plugin ;;
  finish) do_finish ;;
  addon)  do_addon ;;
  all)
    if [ "$XCLIPSE" = 1 ]; then
      do_stage; do_radv; do_plugin; do_finish
    else
      do_stage; do_turnip; do_plugin; do_finish
    fi
    ;;
esac
say "step $STEP done"
