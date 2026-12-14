# metal2vulkan patches for the Xclipse bridge

`build-linux.sh --xclipse` copies these into the staged `patches/metal2vulkan/` and adds them to the end of the
bridge build's patch list (`scripts/build-adreno-metal-bridge.py`), after NativeMetal's `bridge/patches` and
Droid-VM-UniXNU's `patches/metal2vulkan`. Each applies on the source those leave (metal2vulkan 624bab3).

- `9001-asoft-xclipse-fetch-through-unordered-inputs.patch`: framebuffer fetch on a device with neither
  `rasterizationOrderColorAttachmentAccess` nor `fragmentShaderPixelInterlock` (RADV on Xclipse 940). Fetches read
  input attachments without rasterization order, and a fetching draw records after a barrier from the earlier draws
  of its render pass instance. Inside one draw, a point, line or triangle list of up to 256 primitives
  records one primitive at a time with that barrier between them (as OneiOS rt 0044 did); other draws record whole. Builds in CI; not run on a phone yet.
