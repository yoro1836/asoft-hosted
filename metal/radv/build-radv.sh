#!/usr/bin/env bash
# build-radv.sh - Mesa's RADV for the Galaxy S24's Xclipse 940, as an arm64e iOS 27 dylib for the Metal plug-in.
#
#   userland/metal/radv/build-radv.sh            source, libdrm, configure, build (the library lands in the staged root)
#   userland/metal/radv/build-radv.sh source     only the patched source tree and libdrm
#
# What is built: $METAL_WORK/root/build/mesa-radv-ios27/src/amd/vulkan/libvulkan_radeon.dylib, RADV (ACO, no LLVM) with
# the amdgpu virtio native context over the Darwin vdrm backend. In the guest it reaches the S24's sgpu through the same
# DroidVM virtgpu tunnel that Turnip uses on Adreno phones; the host end is the engine's amdgpu renderer
# (asoft-hosted engine/runtime/xnuhost src/gpu3d_amdgpu.c).
#
# Source: github.com/JimVulkan/radv-xclipse at RADV_PIN (Mesa with the Xclipse changes), cloned once into
# $METAL_WORK/radv/src (or RADV_XCLIPSE_SRC, a local clone that has the pin), then patches/*.patch from the series
# file applied with git am. The tree is made again when the pin or the patch set changes.
# libdrm: the release radv-xclipse's own subprojects/libdrm.wrap pins (2.4.133, sha256 checked), unpacked once into
# $METAL_WORK/radv and patched with radv-xclipse's two Xclipse libdrm patches (subprojects/packagefiles). Darwin has no
# DRM: patch 0002's src/oneios/oneios_drm.c answers the DRM calls and libdrm's amdgpu library is compiled from that
# folder (-Doneios-libdrm-dir).
#
# Needs what userland/metal/build.sh needs (scripts/ios/env.sh's toolchain and the iOS 27 stubs, meson, ninja, bison,
# flex, python3 with mako and PyYAML), the stage step already run (it puts scripts/macho-weak-self-binds.py in the
# staged root), git, and curl or an already fetched libdrm tarball in $METAL_WORK/radv/dl. Disk: about 2 GB.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
RADV_PIN=1fb017bd6fd0509b82f08463b89b53d05409b35f
RADV_URL=${RADV_XCLIPSE_URL:-https://github.com/JimVulkan/radv-xclipse.git}
W=${METAL_WORK:-$ROOT/out/metal}
R=$W/root
OUT=$W/radv
SRC=$OUT/src
BUILD=$R/build/mesa-radv-ios27
LIB=$BUILD/src/amd/vulkan/libvulkan_radeon.dylib
JOBS=${JOBS:-6}

say() { echo "metal-radv: $*"; }
die() { echo "metal-radv: $*" >&2; exit 1; }

# The series file: one patch name a line, in apply order; '#' comments and blank lines are skipped.
patch_names() {
  local line
  while IFS= read -r line || [ -n "$line" ]; do
    line=${line%$'\r'}
    case "$line" in ''|'#'*) continue ;; esac
    printf '%s\n' "$line"
  done < "$HERE/series"
}
patch_sum() {
  echo "$RADV_PIN"
  patch_names | while read -r p; do printf '%s ' "$p"; sha256sum < "$HERE/patches/$p" | cut -d' ' -f1; done
}

source_tree() {
  local want
  want=$(patch_sum)
  ( cd "$HERE/patches" && sha256sum -c --quiet ../patches.sha256 ) || die "patches/ does not match patches.sha256"
  if [ -d "$SRC/.git" ] && [ "$(cat "$OUT/src.patches" 2>/dev/null)" != "$want" ]; then
    say "the pin or the patch set changed: $SRC made again"
    rm -rf "${SRC:?}" "${BUILD:?}"
  fi
  if [ ! -d "$SRC/.git" ]; then
    mkdir -p "$OUT"
    if [ -n "${RADV_XCLIPSE_SRC:-}" ]; then
      git clone -q --no-checkout "$RADV_XCLIPSE_SRC" "$SRC"
    else
      git init -q "$SRC"
      git -C "$SRC" remote add origin "$RADV_URL"
      say "fetching radv-xclipse $RADV_PIN"
      git -C "$SRC" fetch -q --depth 1 origin "$RADV_PIN"
    fi
    git -C "$SRC" checkout -q --detach "$RADV_PIN"
    patch_names | while read -r p; do
      [ -f "$HERE/patches/$p" ] || die "series names a missing patch: $p"
      git -C "$SRC" -c user.name=asoft -c user.email=asoft@localhost am -q --keep-cr "$HERE/patches/$p" \
        || die "$p does not apply to radv-xclipse $RADV_PIN"
      say "applied $p"
    done
    printf '%s\n' "$want" > "$OUT/src.patches"
  fi
  [ "$(git -C "$SRC" rev-parse 'HEAD~'"$(patch_names | wc -l)")" = "$RADV_PIN" ] \
    || die "$SRC is not radv-xclipse $RADV_PIN with the series on top"
}

# libdrm: radv-xclipse's own pin, with its Xclipse patches (the same ones its Linux build applies through the wrap).
libdrm() {
  local wrap=$SRC/subprojects/libdrm.wrap dir url fallback sum file p
  dir=$(sed -n 's/^directory = //p' "$wrap")
  url=$(sed -n 's/^source_url = //p' "$wrap")
  fallback=$(sed -n 's/^source_fallback_url = //p' "$wrap")
  sum=$(sed -n 's/^source_hash = //p' "$wrap")
  file=$OUT/dl/$(sed -n 's/^source_filename = //p' "$wrap")
  LIBDRM=$OUT/$dir
  [ -f "$LIBDRM/.xclipse-patched" ] && return 0
  mkdir -p "$OUT/dl"
  if [ ! -f "$file" ]; then
    say "fetching $url"
    curl -sSLfo "$file.part" "$url" || { say "fetching $fallback"; curl -sSLfo "$file.part" "$fallback"; }
    mv "$file.part" "$file"
  fi
  echo "$sum  $file" | sha256sum -c --quiet - || die "$file: not the sha256 radv-xclipse's wrap pins"
  rm -rf "${LIBDRM:?}"
  tar -C "$OUT" -xf "$file"
  for p in $(sed -n 's/^diff_files = //p' "$wrap" | tr ',' ' '); do
    patch -s -d "$LIBDRM" -p1 < "$SRC/subprojects/packagefiles/$p" || die "libdrm: $p does not apply"
    say "libdrm: applied $p"
  done
  touch "$LIBDRM/.xclipse-patched"
  say "libdrm $dir unpacked and patched in $LIBDRM"
}

cross_file() {
  local ar
  ar=$(command -v llvm-ar || true)
  [ "$IOS_HOST" = Darwin ] && [ -z "$ar" ] && ar=$(/usr/bin/xcrun --sdk iphoneos --find ar)
  [ -n "$ar" ] || die "no llvm-ar"
  # The link: Mesa leaves the entrypoints a driver doesn't implement (the annotate layer's, wsi's) as weak imports, which
  # need -undefined dynamic_lookup on Mach-O, as Droid-VM's Turnip build has; macho-weak-self-binds.py then binds them to
  # the library itself after the link. CoreGraphics: wsi's Metal layer code calls CGColorSpaceCreateWithName.
  # -D_DARWIN_C_SOURCE: flex's scanners define _POSIX_C_SOURCE, which hides Darwin's extensions.
  cat <<EOF
[binaries]
c = '$IOS_DIR/ios-clang'
cpp = '$IOS_DIR/ios-clang++'
objc = '$IOS_DIR/ios-clang'
ar = '$ar'
strip = '$IOS_CCTOOLS/strip'
pkg-config = '/usr/bin/false'
[host_machine]
system = 'darwin'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'
[properties]
needs_exe_wrapper = true
[built-in options]
c_args = ['-D_DARWIN_C_SOURCE', '-fstack-protector-strong']
cpp_args = ['-D_DARWIN_C_SOURCE', '-fstack-protector-strong']
objc_args = ['-D_DARWIN_C_SOURCE']
c_link_args = ['-Wl,-undefined,dynamic_lookup', '-framework', 'CoreGraphics']
cpp_link_args = ['-Wl,-undefined,dynamic_lookup', '-framework', 'CoreGraphics']
objc_link_args = ['-Wl,-undefined,dynamic_lookup', '-framework', 'CoreGraphics']
EOF
  printf '# %s %s %s %s %s\n' "$IOS_SDK" "$IOS_TARGET" "$IOS_TBD" "$("$IOS_CLANG" --version | head -1)" "${IOS_LD_VERSION:-}"
}

build() {
  [ -f "$R/scripts/macho-weak-self-binds.py" ] || die "no staged root in $R: run the stage step first"
  local cross=$OUT/ios27.cross now build_id
  now=$(cross_file)
  # Mach-O has no ELF build-ID: the shader cache key is the pin, the patches and the toolchain.
  build_id=$(printf '%s\n%s\n' "$(patch_sum)" "$now" | sha256sum | cut -c1-40)
  if [ -f "$BUILD/build.ninja" ] && [ "$(cat "$cross" 2>/dev/null)" != "$now" ]; then
    say "the cross file's inputs changed: $BUILD set up again"
    rm -rf "${BUILD:?}"
  fi
  printf '%s\n' "$now" > "$cross"
  local options=(
    -Dbuildtype=release -Db_ndebug=true
    -Dvulkan-drivers=amd -Dgallium-drivers= -Damdgpu-virtio=true -Dllvm=disabled -Damd-use-llvm=false
    -Doneios-libdrm-dir="$LIBDRM" -Dplatforms=macos -Dradv-build-id="$build_id"
    -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled
    -Dxmlconfig=disabled -Dtools= -Dbuild-tests=false -Dvideo-codecs= -Dvalgrind=disabled -Dlibunwind=disabled
    -Dlmsensors=disabled -Dzstd=disabled -Dexpat=disabled -Dvulkan-layers= -Dperfetto=false -Dshader-cache=enabled
  )
  mkdir -p "$BUILD"
  if [ ! -f "$BUILD/build.ninja" ]; then
    meson setup "$BUILD" "$SRC" --cross-file "$cross" --wrap-mode=nodownload "${options[@]}" \
      > "$OUT/meson-setup.log" 2>&1 || { tail -30 "$OUT/meson-setup.log" >&2; exit 1; }
  else
    meson configure "$BUILD" "${options[@]}" > "$OUT/meson-configure.log" 2>&1 \
      || { tail -30 "$OUT/meson-configure.log" >&2; exit 1; }
  fi
  # -k 0: on a failure ninja goes on with everything that does not depend on it, so one build shows every file that
  # does not compile, not only the first.
  ninja -C "$BUILD" -j "$JOBS" -k 0 src/amd/vulkan/libvulkan_radeon.dylib > "$OUT/ninja.log" 2>&1 \
    || { grep -E ': error:|fatal error:|^FAILED:|^ld: |Undefined symbols|referenced from|^  "_' "$OUT/ninja.log" \
           | awk '!seen[$0]++' | head -300 >&2; exit 1; }
  # As for Turnip: the entry points Mesa leaves unimplemented are bound to the library itself, not looked up in
  # every loaded image.
  python3 "$R/scripts/macho-weak-self-binds.py" "$LIB"
  # dynamic_lookup also lets a symbol that is simply missing through the link; it would only fail when dyld loads the
  # library on the phone. List any plain (not weak) import still looked up in the flat namespace.
  local flat
  flat=$(nm -m "$LIB" | grep 'dynamically looked up' | grep -v 'weak external' || true)
  [ -z "$flat" ] || { printf '%s\n' "$flat" | head -100 >&2; die "$LIB still imports these through dynamic_lookup"; }
  nm -gU "$LIB" | grep -q ' T _vk_icdGetInstanceProcAddr$' || die "$LIB does not export vk_icdGetInstanceProcAddr"
  say "built $LIB ($(wc -c < "$LIB") bytes); radv build id $build_id"
}

case "${1:-all}" in
  source)
    source_tree
    libdrm
    ;;
  all)
    . "$ROOT/scripts/ios/env.sh"
    source_tree
    libdrm
    build
    ;;
  *) sed -n '4,5p' "$0" >&2; exit 2 ;;
esac
