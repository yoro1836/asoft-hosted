// SPDX-License-Identifier: MIT
// The amdgpu DRM uapi that gpu3d_amdgpu.c uses (Linux include/uapi/drm/amdgpu_drm.h and drm.h, MIT), and the wire of
// virglrenderer's amdgpu native context (src/drm/amdgpu/amdgpu_virtio_proto.h, MIT) as Mesa's guest sends it. Written
// out here (no libdrm, no kernel headers beyond linux/ioctl.h) so that the NDK build and the host tests agree, and the
// tests' stand-in amdgpu (tests/test_amdgpu.c) reads the same structures.
#ifndef XNUHOST_AMDGPU_UAPI_H
#define XNUHOST_AMDGPU_UAPI_H
#include <stddef.h>
#include <stdint.h>
#include <linux/ioctl.h>

struct xa_drm_version {
  int version_major, version_minor, version_patchlevel;
  size_t name_len; char *name;
  size_t date_len; char *date;
  size_t desc_len; char *desc;
};
struct xa_prime_handle { uint32_t handle, flags; int32_t fd; };
struct xa_gem_close { uint32_t handle, pad; };
struct xa_syncobj { uint32_t handle, flags; };
struct xa_syncobj_handle { uint32_t handle, flags; int32_t fd; uint32_t pad; };
#define XA_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE 1u

struct xa_info { uint64_t return_pointer; uint32_t return_size, query; uint32_t arg[4]; };
struct xa_gem_va { uint32_t handle, pad, operation, flags; uint64_t va_address, offset_in_bo, map_size; };
struct xa_ctx { uint32_t op, flags, ctx_id; int32_t priority; };           // out: alloc.ctx_id / pstate.flags in `op`
struct xa_bo_list_in { uint32_t operation, list_handle, bo_number, bo_info_size; uint64_t bo_info_ptr; };   // out: list_handle in `operation`
struct xa_bo_list_entry { uint32_t bo_handle, bo_priority; };
struct xa_cs_chunk { uint32_t chunk_id, length_dw; uint64_t chunk_data; };
struct xa_cs { uint32_t ctx_id, bo_list_handle, num_chunks, flags; uint64_t chunks; };   // out: handle (u64) over the first 8 bytes
struct xa_cs_chunk_ib { uint32_t pad, flags; uint64_t va_start; uint32_t ib_bytes, ip_type, ip_instance, ring; };
struct xa_cs_chunk_fence { uint32_t handle, offset; };
struct xa_cs_chunk_sem { uint32_t handle; };
struct xa_wait_cs { uint64_t handle, timeout; uint32_t ip_type, ip_instance, ring, ctx_id; };   // out: status (u64) over `handle`
struct xa_gem_metadata { uint32_t handle, op; uint64_t flags, tiling_info; uint32_t data_size_bytes; uint32_t data[64]; };
struct xa_vm { uint32_t op, flags; };
struct xa_gem_userptr { uint64_t addr, size; uint32_t flags, handle; };

struct xa_info_device {
  uint32_t device_id, chip_rev, external_rev, pci_rev, family, num_shader_engines, num_shader_arrays_per_engine, gpu_counter_freq;
  uint64_t max_engine_clock, max_memory_clock;
  uint32_t cu_active_number, cu_ao_mask, cu_bitmap[4][4];
  uint32_t enabled_rb_pipes_mask, num_rb_pipes, num_hw_gfx_contexts, pcie_gen;
  uint64_t ids_flags, virtual_address_offset, virtual_address_max;
  uint32_t virtual_address_alignment, pte_fragment_size, gart_page_size, ce_ram_size, vram_type, vram_bit_width, vce_harvest_config,
           gc_double_offchip_lds_buf;
  uint64_t prim_buf_gpu_addr, pos_buf_gpu_addr, cntl_sb_buf_gpu_addr, param_buf_gpu_addr;
  uint32_t prim_buf_size, pos_buf_size, cntl_sb_buf_size, param_buf_size, wave_front_size, num_shader_visible_vgprs, num_cu_per_sh,
           num_tcc_blocks, gs_vgt_table_depth, gs_prim_buffer_depth, max_gs_waves_per_vgt, pcie_num_lanes;
  uint32_t cu_ao_bitmap[4][4];
  uint64_t high_va_offset, high_va_max;
  uint32_t pa_sc_tile_steering_override;
  uint64_t tcc_disabled_mask, min_engine_clock, min_memory_clock;
  uint32_t tcp_cache_size, num_sqc_per_wgp, sqc_data_cache_size, sqc_inst_cache_size, gl1c_cache_size, gl2c_cache_size;
  uint64_t mall_size;
  uint32_t enabled_rb_pipes_mask_hi, shadow_size, shadow_alignment, csa_size, csa_alignment, userq_ip_mask, pad;
};
struct xa_info_hw_ip {
  uint32_t hw_ip_version_major, hw_ip_version_minor;
  uint64_t capabilities_flags;
  uint32_t ib_start_alignment, ib_size_alignment, available_rings, ip_discovery_version;
};
struct xa_info_vram_gtt { uint64_t vram_size, vram_cpu_accessible_size, gtt_size; };
struct xa_heap_info { uint64_t total_heap_size, usable_heap_size, heap_usage, max_allocation; };
struct xa_memory_info { struct xa_heap_info vram, cpu_accessible_vram, gtt; };

_Static_assert(sizeof(struct xa_gem_userptr) == 24, "drm_amdgpu_gem_userptr");
_Static_assert(sizeof(struct xa_cs_chunk_ib) == 32, "drm_amdgpu_cs_chunk_ib");
_Static_assert(sizeof(struct xa_wait_cs) == 32, "drm_amdgpu_wait_cs_in");
_Static_assert(sizeof(struct xa_gem_va) == 40, "drm_amdgpu_gem_va");

#define XA_DRM_CMD 0x40
#define XA_IOCTL_VERSION             _IOWR('d', 0x00, struct xa_drm_version)
#define XA_IOCTL_GEM_CLOSE           _IOW('d', 0x09, struct xa_gem_close)
#define XA_IOCTL_PRIME_FD_TO_HANDLE  _IOWR('d', 0x2e, struct xa_prime_handle)
#define XA_IOCTL_SYNCOBJ_CREATE      _IOWR('d', 0xbf, struct xa_syncobj)
#define XA_IOCTL_SYNCOBJ_DESTROY     _IOWR('d', 0xc0, struct xa_syncobj)
#define XA_IOCTL_SYNCOBJ_HANDLE_TO_FD _IOWR('d', 0xc1, struct xa_syncobj_handle)
#define XA_IOCTL_AMDGPU_CTX          _IOWR('d', XA_DRM_CMD + 0x02, struct xa_ctx)
#define XA_IOCTL_AMDGPU_BO_LIST      _IOWR('d', XA_DRM_CMD + 0x03, struct xa_bo_list_in)
#define XA_IOCTL_AMDGPU_CS           _IOWR('d', XA_DRM_CMD + 0x04, struct xa_cs)
#define XA_IOCTL_AMDGPU_INFO         _IOW('d', XA_DRM_CMD + 0x05, struct xa_info)
#define XA_IOCTL_AMDGPU_GEM_METADATA _IOWR('d', XA_DRM_CMD + 0x06, struct xa_gem_metadata)
#define XA_IOCTL_AMDGPU_GEM_VA       _IOW('d', XA_DRM_CMD + 0x08, struct xa_gem_va)
#define XA_IOCTL_AMDGPU_WAIT_CS      _IOWR('d', XA_DRM_CMD + 0x09, struct xa_wait_cs)
#define XA_IOCTL_AMDGPU_GEM_USERPTR  _IOWR('d', XA_DRM_CMD + 0x11, struct xa_gem_userptr)
#define XA_IOCTL_AMDGPU_VM           _IOWR('d', XA_DRM_CMD + 0x13, struct xa_vm)

enum {
  XA_GEM_USERPTR_VALIDATE = 1u << 2, XA_GEM_USERPTR_REGISTER = 1u << 3,
  XA_GEM_DOMAIN_GTT = 2,
  XA_BO_LIST_OP_CREATE = 0, XA_BO_LIST_OP_DESTROY = 1,
  XA_CTX_OP_ALLOC_CTX = 1, XA_CTX_OP_FREE_CTX = 2, XA_CTX_OP_GET_STABLE_PSTATE = 5, XA_CTX_OP_SET_STABLE_PSTATE = 6,
  XA_VM_OP_RESERVE_VMID = 1, XA_VM_OP_UNRESERVE_VMID = 2,
  XA_GEM_METADATA_OP_SET_METADATA = 1,
  XA_VA_OP_MAP = 1, XA_VA_OP_UNMAP = 2, XA_VA_OP_CLEAR = 3, XA_VA_OP_REPLACE = 4,
  XA_VM_PAGE_READABLE = 1u << 1, XA_VM_PAGE_EXECUTABLE = 1u << 3, XA_VM_PAGE_PRT = 1u << 4,
  XA_HW_IP_GFX = 0, XA_HW_IP_NUM = 10,
  XA_CHUNK_ID_IB = 1, XA_CHUNK_ID_FENCE = 2, XA_CHUNK_ID_DEPENDENCIES = 3, XA_CHUNK_ID_SYNCOBJ_OUT = 5, XA_CHUNK_ID_BO_HANDLES = 6,
  XA_INFO_HW_IP_INFO = 0x02, XA_INFO_VRAM_USAGE = 0x10, XA_INFO_GTT_USAGE = 0x11, XA_INFO_VRAM_GTT = 0x14, XA_INFO_READ_MMR_REG = 0x15,
  XA_INFO_DEV_INFO = 0x16, XA_INFO_VIS_VRAM_USAGE = 0x17, XA_INFO_MEMORY = 0x19,
  XA_FAMILY_CI = 120, XA_FAMILY_AI = 141, XA_FAMILY_XCLIPSE = 147,
  XA_CS_MAX_RINGS = 8,
};
#define XA_TIMEOUT_INFINITE UINT64_MAX
#define XA_QUERY_FENCE_TIMEOUT_IS_ABSOLUTE 1ull

// ---- the native context's wire (little-endian; offsets into a request, which starts with its 16-byte header) ----
enum { XA_CCMD_QUERY_INFO = 1, XA_CCMD_GEM_NEW, XA_CCMD_BO_VA_OP, XA_CCMD_CS_SUBMIT, XA_CCMD_SET_METADATA, XA_CCMD_BO_QUERY_INFO,
       XA_CCMD_CREATE_CTX, XA_CCMD_RESERVE_VMID, XA_CCMD_SET_PSTATE, XA_CCMD_CS_QUERY_FENCE_STATUS, XA_CCMD_COUNT };
// header: cmd, len, seqno, rsp_off; a response starts with len, ret
enum { XA_HDR = 16, XA_RSP = 8, XA_RSP_RET = 4 };
enum {
  XA_QUERY_INFO_INFO = 16,
  XA_GEM_NEW_BLOB_ID = 16, XA_GEM_NEW_ALLOC_SIZE = 24, XA_GEM_NEW_PHYS_ALIGNMENT = 32, XA_GEM_NEW_PREFERRED_HEAP = 40, XA_GEM_NEW_PAD = 44,
  XA_GEM_NEW_FLAGS = 48,
  XA_VA_OP_VA = 16, XA_VA_OP_SIZE = 24, XA_VA_OP_FLAGS = 32, XA_VA_OP_FLAGS2 = 40, XA_VA_OP_OFFSET = 48, XA_VA_OP_RES_ID = 56, XA_VA_OP_OP = 60,
  XA_CS_CTX_ID = 16, XA_CS_NUM_CHUNKS = 20, XA_CS_RING_IDX = 28, XA_CS_PAYLOAD = 32, XA_CS_DESC = 8, XA_CS_MAX_NUM_CHUNKS = 128,
  XA_MD_FLAGS = 16, XA_MD_TILING = 24, XA_MD_RES_ID = 32, XA_MD_SIZE = 36, XA_MD_DATA = 40,
  XA_BQ_RES_ID = 16, XA_BQ_PAD = 20, XA_BQ_RSP_ALLOC_SIZE = 8, XA_BQ_RSP_PHYS_ALIGNMENT = 16, XA_BQ_RSP_PREFERRED_HEAP = 24,
  XA_BQ_RSP_ALLOC_FLAGS = 32, XA_BQ_RSP_MD_FLAGS = 40, XA_BQ_RSP_MD_TILING = 48, XA_BQ_RSP_MD_SIZE = 56, XA_BQ_RSP_MD_DATA = 60,
  XA_BQ_RSP_SIZE = 320,
  XA_CTX_PRIORITY = 16, XA_CTX_FLAGS = 20, XA_CTX_DESTROY = 1, XA_CTX_RSP_ID = 8, XA_CTX_RSP_SIZE = 16,
  XA_VMID_FLAGS = 16,
  XA_PSTATE_CTX_ID = 16, XA_PSTATE_OP = 20, XA_PSTATE_FLAGS = 24, XA_PSTATE_PAD = 28, XA_PSTATE_RSP_SIZE = 16,
  XA_QF_CTX_ID = 16, XA_QF_IP_TYPE = 20, XA_QF_IP_INSTANCE = 24, XA_QF_RING = 28, XA_QF_FENCE = 32, XA_QF_TIMEOUT = 40, XA_QF_FLAGS = 48,
  XA_QF_RSP_SIZE = 16,
};
#define XA_VA_OP_SPARSE_BO 1ull
#define XA_VMID_UNRESERVE 1ull
// The smallest size of each command's request (shorter ones are zero-extended to it).
__attribute__((unused)) static const unsigned xa_req_size[XA_CCMD_COUNT] = { 0, 48, 56, 64, 32, 40, 24, 24, 24, 32, 56 };
__attribute__((unused)) static const char *const xa_ccmd_name[XA_CCMD_COUNT] = { "?", "QUERY_INFO", "GEM_NEW", "BO_VA_OP", "CS_SUBMIT", "SET_METADATA",
  "BO_QUERY_INFO", "CREATE_CTX", "RESERVE_VMID", "SET_PSTATE", "CS_QUERY_FENCE_STATUS" };

// The shmem's header (amdgpu_shmem): seqno, rsp_mem_offset, async_error, then three heaps of three u64 (total, usage, max).
enum { XA_SHMEM_SEQNO = 0, XA_SHMEM_RSP_MEM_OFFSET = 4, XA_SHMEM_ASYNC_ERROR = 8, XA_SHMEM_GTT = 16, XA_SHMEM_VRAM = 40,
       XA_SHMEM_VIS_VRAM = 64, XA_SHMEM_SIZE = 88 };

// The capset (virgl_renderer_capset_drm with its amdgpu part).
enum { XA_CAP_VERSION_MAJOR = 4, XA_CAP_VERSION_MINOR = 8, XA_CAP_VERSION_PATCHLEVEL = 12, XA_CAP_CONTEXT_TYPE = 16, XA_CAP_ADDRESS32_HI = 24,
       XA_CAP_FLAGS = 28, XA_CAP_SIZE_LOCAL = 32, XA_CAP_SIZE_REMOTE = 40, XA_CAP_GPU_INFO = 48, XA_CAP_MARKETING_NAME = 464,
       XA_CAP_MARKETING_NAME_LEN = 128, XA_CAP_SIZE = 592, XA_CAP_CONTEXT_AMDGPU = 2 };
enum { XA_GI_ASIC_ID = 0, XA_GI_CHIP_REV = 4, XA_GI_CHIP_EXTERNAL_REV = 8, XA_GI_FAMILY_ID = 12, XA_GI_IDS_FLAGS = 16, XA_GI_MAX_ENGINE_CLK = 24,
       XA_GI_MAX_MEMORY_CLK = 32, XA_GI_NUM_SHADER_ENGINES = 40, XA_GI_NUM_SHADER_ARRAYS_PER_ENGINE = 44, XA_GI_NUM_HW_GFX_CONTEXTS = 60,
       XA_GI_RB_PIPES = 64, XA_GI_ENABLED_RB_PIPES_MASK = 68, XA_GI_GPU_COUNTER_FREQ = 72, XA_GI_BACKEND_DISABLE = 76, XA_GI_MC_ARB_RAMCFG = 92,
       XA_GI_GB_ADDR_CFG = 96, XA_GI_GB_TILE_MODE = 100, XA_GI_GB_MACRO_TILE_MODE = 228, XA_GI_PA_SC_RASTER_CFG = 292,
       XA_GI_PA_SC_RASTER_CFG1 = 308, XA_GI_CU_ACTIVE_NUMBER = 324, XA_GI_CU_AO_MASK = 328, XA_GI_CU_BITMAP = 332, XA_GI_VRAM_TYPE = 396,
       XA_GI_VRAM_BIT_WIDTH = 400, XA_GI_CE_RAM_SIZE = 404, XA_GI_VCE_HARVEST_CONFIG = 408, XA_GI_PCI_REV_ID = 412 };

static inline uint32_t xa_u32(const uint8_t *b, size_t at) { return (uint32_t)b[at] | (uint32_t)b[at + 1] << 8 | (uint32_t)b[at + 2] << 16 | (uint32_t)b[at + 3] << 24; }
static inline uint16_t xa_u16(const uint8_t *b, size_t at) { return (uint16_t)(b[at] | b[at + 1] << 8); }
static inline uint64_t xa_u64(const uint8_t *b, size_t at) { return xa_u32(b, at) | (uint64_t)xa_u32(b, at + 4) << 32; }
static inline void xa_put32(uint8_t *b, size_t at, uint32_t v) { b[at] = (uint8_t)v; b[at + 1] = (uint8_t)(v >> 8); b[at + 2] = (uint8_t)(v >> 16); b[at + 3] = (uint8_t)(v >> 24); }
static inline void xa_put64(uint8_t *b, size_t at, uint64_t v) { xa_put32(b, at, (uint32_t)v); xa_put32(b, at + 4, (uint32_t)(v >> 32)); }

#endif
