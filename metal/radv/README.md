# RADV for Xclipse phones

This folder builds the Vulkan driver of the iOS 27 Metal plug-in for Samsung Xclipse phones (first target: the
Galaxy S24, Exynos 2400, Xclipse 940). It takes the place of Turnip, which the Adreno bundle uses.

Install it beside `build-linux.sh`, as `userland/metal/radv/` in the OneiOS tree, then run
`userland/metal/build-linux.sh --xclipse`. The steps are stage, radv, plugin and finish (finish also makes the
gpuaddon). Work and output go to `out/metal-xclipse` and `out/userland-xclipse`.

## What is in it

- `build-radv.sh`: clones github.com/JimVulkan/radv-xclipse at `1fb017bd6fd0`, applies `series` with `git am`,
  unpacks the libdrm release that radv-xclipse's `subprojects/libdrm.wrap` pins (2.4.133, sha256 checked) with its
  two Xclipse libdrm patches, and cross builds `libvulkan_radeon.dylib` for arm64e iOS 27 with meson
  (`-Dvulkan-drivers=amd -Damdgpu-virtio=true -Dllvm=disabled -Doneios-libdrm-dir=...`).
- `patches/`: the patches that make radv-xclipse build and run on Darwin. 0001 and 0007 bring back Mesa's vdrm
  and virtgpu files from mesa-droidvm `cecc0e9` (radv-xclipse removed them). 0002 to 0005 are OneiOS's radeonsi Darwin
  patches (oneios_drm, ac_rtld without libelf, the vdrm Darwin backend, ACO without `system()`), cut down to what RADV
  needs. 0006 and 0008 are the RADV side: device listing, sync type, emulated timelines, host memory import, Metal
  WSI, and every BO in every submission because Darwin has no `VM_ALWAYS_VALID`.
  0009 puts back the platform headers `vulkan.h` includes (the Darwin build needs `vulkan_macos.h`, `vulkan_metal.h`
  and `vulkan_beta.h`) from Vulkan-Headers v1.4.368, whose `vulkan_core.h` is radv-xclipse's.
  0010 leaves CAMetalLayer's macOS-only `displaySyncEnabled` out of the Metal layer WSI on iOS.
  0011 gives the Darwin build radv-xclipse's stand-ins for `<android/log.h>` and `<sys/system_properties.h>`
  (stderr logging, properties from environment variables), as its glibc Linux build has.
- `patches.sha256`: the build refuses patches that differ from these.

The vdrm Darwin backend's ABI (`DroidVMVirtgpuABI.h`) is the same as NativeAdreno `627836d`'s, so the guest kernel's
virtgpu driver needs no change. The host end is the engine's amdgpu renderer
(`engine/runtime/xnuhost/src/gpu3d_amdgpu.c`), which passed its six checks on a Galaxy S24 on 2026-12-14.

## How it is put in the bundle

The plug-in's loader opens `libvulkan_freedreno.dylib` next to its own image (NativeMetal `NativeTurnipSmoke.h`
`libraryPath`), and `finish`, the gpuaddon and `PrimeShaders.h` all use that name. So the RADV library keeps that
file name inside the bundle. Only the staged `build-adreno-metal-plugin.py` changes: it copies RADV in and signs it
as `org.mesa.radv-xclipse`. The plug-in's smoke test needs `vk_icdGetInstanceProcAddr`; the metal2vulkan runtime behind the Metal device opens the same
library as its Vulkan loader and needs `vkGetInstanceProcAddr`, which patch 0014 exports on Darwin (OneiOS's Turnip patch does the same).
Patch 0015 makes the Darwin vdrm syncobj provider set `errno` when a call fails: Mesa's syncobj layer reads `ETIME` from errno to tell a poll that timed out (`VK_TIMEOUT`) from a failure (`VK_ERROR_UNKNOWN`), and without it the metal2vulkan runtime's device bring-up failed with -13.

## Known gaps

- The build runs in CI (`.github/workflows/metal-xclipse.yml`, macOS runner, Xcode's iPhoneOS SDK stubs); the bundle
  has not run on the phone yet. A PC build needs the macOS SDK, ld64, clang 23 and the iOS 27 stubs that the Adreno bundle needs.
- Framebuffer fetch. metal2vulkan `624bab3` (what the plug-in uses) refuses a pipeline that reads the framebuffer
  unless the device has rasterization order attachment access or fragment shader interlock. radv-xclipse turns
  interlock off on the Xclipse 940, so those pipelines are refused and their draws are skipped: some UI effects will
  be missing. The fix is to port the ordered-fetch change (written for OneiOS's metal2vulkan) to `624bab3`.
- The app does not pin an Xclipse gpuaddon yet. That needs the bundle's CDHashes from a real build.
