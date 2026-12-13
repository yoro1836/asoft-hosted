// SPDX-License-Identifier: MIT
// gpu3d_amdgpu.c on the build host, against a stand-in amdgpu (the Galaxy S24's sgpu as it answered on 2026-12-13:
// driver sgpu 3.42.0, device 0x73a0, family 147) put in through xh_gpu3d_amdgpu_set_sys(). The stand-in keeps what a
// DRM file registered (USERPTR ranges, GEM_VA mappings, contexts, syncobjs) and runs a CS's IB by reading its dwords
// through that chain from this process's memory, so a wrong piece, offset or handle shows up as a failed submission.
#define _GNU_SOURCE
#include "gpu3d.h"
#include "amdgpu_uapi.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/eventfd.h>
#include <sys/mman.h>

static int failures, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
                              fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

// ---- the stand-in amdgpu ----
#define FILES 32
#define MAX 256
typedef struct { uint32_t handle; uint64_t addr, size; } uptr;
typedef struct { uint32_t handle; uint64_t va, offset, size; } vmap;
typedef struct {
  int fd;
  uptr up[MAX]; unsigned nup;
  vmap map[MAX]; unsigned nmap;
  uint32_t next_handle, next_ctx, next_syncobj;
  uint64_t seq;
} file;

static struct {
  pthread_mutex_t m;
  file f[FILES];
  unsigned opens;
  bool fail_memory;                          // AMDGPU_INFO_MEMORY answers EINVAL (the fallback)
  bool hold;                                 // sync_files are not signalled until the test says so
  int held[16]; unsigned nheld;
  unsigned cs, ib_ok;
  struct xa_bo_list_entry last_list[MAX]; unsigned nlast;
  unsigned gem_va_calls;
} fake = { .m = PTHREAD_MUTEX_INITIALIZER };

static file *file_of(int fd)
{
  for (unsigned i = 0; i < FILES; i++) if (fake.f[i].fd == fd) return &fake.f[i];
  return NULL;
}

static int fake_open(const char *path)
{
  (void)path;
  pthread_mutex_lock(&fake.m);
  int fd = eventfd(0, EFD_CLOEXEC);          // a descriptor the renderer may close
  for (unsigned i = 0; i < FILES; i++) if (fake.f[i].fd == fd) fake.f[i].fd = 0;   // its number was a closed DRM file's
  for (unsigned i = 0; i < FILES; i++)
    if (!fake.f[i].fd || fcntl(fake.f[i].fd, F_GETFD) < 0) {   // a closed DRM file's slot is free again
      memset(&fake.f[i], 0, sizeof fake.f[i]);
      fake.f[i].fd = fd;
      fake.opens++;
      break;
    }
  pthread_mutex_unlock(&fake.m);
  return fd;
}

static int fail(int e) { errno = e; return -1; }

static void put(uint64_t ptr, const void *v, size_t n, size_t room) { memcpy((void *)(uintptr_t)ptr, v, n < room ? n : room); }

static int fake_info(struct xa_info *q)
{
  switch (q->query) {
  case XA_INFO_DEV_INFO: {
    struct xa_info_device d = { .device_id = 0x73a0, .chip_rev = 1, .family = XA_FAMILY_XCLIPSE, .num_shader_engines = 1,
                                .num_shader_arrays_per_engine = 2, .cu_active_number = 12, .virtual_address_offset = 0x200000,
                                .virtual_address_max = 0x8000000000ull, .high_va_offset = 0xffff800000000000ull,
                                .high_va_max = 0xffffffffffe00000ull, .pte_fragment_size = 2 << 20, .gart_page_size = 4096 };
    put(q->return_pointer, &d, sizeof d, q->return_size);
    return 0;
  }
  case XA_INFO_HW_IP_INFO: {
    struct xa_info_hw_ip h = { 0 };
    if (q->arg[0] == 0) h = (struct xa_info_hw_ip){ .hw_ip_version_major = 10, .hw_ip_version_minor = 3, .available_rings = 1, .ip_discovery_version = 0x0a0300 };
    else if (q->arg[0] == 1) h = (struct xa_info_hw_ip){ .hw_ip_version_major = 10, .available_rings = 0xf };
    else if (q->arg[0] == 2) h = (struct xa_info_hw_ip){ .hw_ip_version_major = 5, .available_rings = 1 };
    put(q->return_pointer, &h, sizeof h, q->return_size);
    return 0;
  }
  case XA_INFO_READ_MMR_REG: {
    if (q->arg[0] != 0x263e) return fail(EINVAL);   // only GB_ADDR_CONFIG on family 147
    uint32_t v = 0x26010011;
    put(q->return_pointer, &v, 4, q->return_size);
    return 0;
  }
  case XA_INFO_VRAM_GTT: {
    struct xa_info_vram_gtt v = { 256ull << 20, 256ull << 20, 6ull << 30 };
    put(q->return_pointer, &v, sizeof v, q->return_size);
    return 0;
  }
  case XA_INFO_VRAM_USAGE: case XA_INFO_GTT_USAGE: case XA_INFO_VIS_VRAM_USAGE: {
    uint64_t v = 1 << 20;
    put(q->return_pointer, &v, 8, q->return_size);
    return 0;
  }
  case XA_INFO_MEMORY:
    if (fake.fail_memory) return fail(EINVAL);
    return fail(EINVAL);
  default: return fail(EINVAL);
  }
}

// The host address of GPU address `va` in DRM file `f`, through its mappings and USERPTR ranges; 0 if none. `handle` set.
static uint64_t resolve(file *f, uint64_t va, uint32_t *handle)
{
  for (unsigned i = 0; i < f->nmap; i++) {
    vmap *m = &f->map[i];
    if (va < m->va || va >= m->va + m->size) continue;
    for (unsigned k = 0; k < f->nup; k++)
      if (f->up[k].handle == m->handle) { *handle = m->handle; return f->up[k].addr + m->offset + (va - m->va); }
  }
  return 0;
}

static int fake_cs(file *f, struct xa_cs *cs)
{
  const uint64_t *ptrs = (const uint64_t *)(uintptr_t)cs->chunks;
  const struct xa_bo_list_in *list = NULL;
  const struct xa_cs_chunk_ib *ib = NULL;
  bool syncobj = false;
  for (uint32_t k = 0; k < cs->num_chunks; k++) {
    const struct xa_cs_chunk *c = (const struct xa_cs_chunk *)(uintptr_t)ptrs[k];
    if (c->chunk_id == XA_CHUNK_ID_BO_HANDLES) list = (const void *)(uintptr_t)c->chunk_data;
    else if (c->chunk_id == XA_CHUNK_ID_IB) ib = (const void *)(uintptr_t)c->chunk_data;
    else if (c->chunk_id == XA_CHUNK_ID_SYNCOBJ_OUT) syncobj = true;
  }
  fake.cs++;
  fake.nlast = 0;
  if (list) {
    const struct xa_bo_list_entry *e = (const void *)(uintptr_t)list->bo_info_ptr;
    for (uint32_t i = 0; i < list->bo_number && i < MAX; i++) {
      bool known = false;
      for (unsigned k = 0; k < f->nup; k++) known |= f->up[k].handle == e[i].bo_handle;
      if (!known) return fail(ENOENT);
      fake.last_list[fake.nlast++] = e[i];
    }
  }
  if (ib) {
    uint32_t h = 0;
    uint64_t host = resolve(f, ib->va_start, &h);
    if (!host) return fail(EFAULT);           // a VM fault: the IB is not mapped
    bool in_list = false;
    for (unsigned i = 0; i < fake.nlast; i++) in_list |= fake.last_list[i].bo_handle == h;
    if (!in_list) return fail(EINVAL);
    const uint32_t *w = (const uint32_t *)(uintptr_t)host;
    bool nops = ib->ib_bytes == 32;
    for (int i = 0; i < 8 && nops; i++) nops = w[i] == 0x80000000u;
    if (nops) fake.ib_ok++;
  }
  (void)syncobj;
  uint64_t seq = ++f->seq;
  memcpy(cs, &seq, 8);
  return 0;
}

static int fake_ioctl(int fd, unsigned long request, void *arg)
{
  pthread_mutex_lock(&fake.m);
  file *f = file_of(fd);
  int r = 0;
  if (!f) { r = fail(EBADF); goto out; }
  if (request == XA_IOCTL_VERSION) {
    struct xa_drm_version *v = arg;
    v->version_major = 3; v->version_minor = 42; v->version_patchlevel = 0;
    if (v->name && v->name_len) memcpy(v->name, "sgpu", v->name_len < 4 ? v->name_len : 4);
    v->name_len = 4;
  } else if (request == XA_IOCTL_AMDGPU_INFO) r = fake_info(arg);
  else if (request == XA_IOCTL_AMDGPU_GEM_USERPTR) {
    struct xa_gem_userptr *u = arg;
    if ((u->addr | u->size) & 0xfff || !u->size || f->nup == MAX) { r = fail(EINVAL); goto out; }
    u->handle = ++f->next_handle;
    f->up[f->nup++] = (uptr){ u->handle, u->addr, u->size };
  } else if (request == XA_IOCTL_AMDGPU_GEM_VA) {
    struct xa_gem_va *v = arg;
    fake.gem_va_calls++;
    if (v->operation == XA_VA_OP_MAP) {
      uint64_t size = 0;
      for (unsigned k = 0; k < f->nup; k++) if (f->up[k].handle == v->handle) size = f->up[k].size;
      if (!size || v->offset_in_bo + v->map_size > size || f->nmap == MAX) { r = fail(EINVAL); goto out; }
      f->map[f->nmap++] = (vmap){ v->handle, v->va_address, v->offset_in_bo, v->map_size };
    } else if (v->operation == XA_VA_OP_UNMAP) {
      unsigned i = 0;
      while (i < f->nmap && !(f->map[i].handle == v->handle && f->map[i].va == v->va_address)) i++;
      if (i == f->nmap) { r = fail(ENOENT); goto out; }
      f->map[i] = f->map[--f->nmap];
    }
  } else if (request == XA_IOCTL_AMDGPU_CTX) {
    struct xa_ctx *x = arg;
    if (x->op == XA_CTX_OP_ALLOC_CTX) x->op = ++f->next_ctx;
    else if (x->op == XA_CTX_OP_FREE_CTX) x->op = 0;
  } else if (request == XA_IOCTL_SYNCOBJ_CREATE) ((struct xa_syncobj *)arg)->handle = ++f->next_syncobj;
  else if (request == XA_IOCTL_SYNCOBJ_HANDLE_TO_FD) {
    struct xa_syncobj_handle *h = arg;
    h->fd = eventfd(fake.hold ? 0 : 1, EFD_CLOEXEC);
    if (fake.hold && fake.nheld < 16) fake.held[fake.nheld++] = dup(h->fd);
  } else if (request == XA_IOCTL_AMDGPU_CS) r = fake_cs(f, arg);
  else if (request == XA_IOCTL_AMDGPU_WAIT_CS) { struct xa_wait_cs *w = arg; w->handle = 0; }
  else if (request == XA_IOCTL_AMDGPU_GEM_METADATA || request == XA_IOCTL_AMDGPU_VM) {}
  else r = fail(ENOTTY);
out:
  pthread_mutex_unlock(&fake.m);
  return r;
}

static const xh_amdgpu_sys fake_sys = { fake_open, fake_ioctl };

static void signal_held(unsigned i) { uint64_t one = 1; if (write(fake.held[i], &one, 8) != 8) abort(); }

// ---- the log and the retire callback ----
static char lines[64][512];
static unsigned nlines;
static void log_line(int level, const char *line)
{
  (void)level;
  if (nlines < 64) snprintf(lines[nlines++], sizeof lines[0], "%s", line);
  if (getenv("VERBOSE")) fprintf(stderr, "%s\n", line);
}
static unsigned lines_with(const char *s) { unsigned n = 0; for (unsigned i = 0; i < nlines; i++) n += strstr(lines[i], s) != NULL; return n; }

static struct { pthread_mutex_t m; pthread_cond_t c; uint64_t got[64]; unsigned n; } ret = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, { 0 }, 0 };
static void on_retire(xh_virtio *dev, uint32_t ctx, uint32_t ring, uint64_t fence)
{
  (void)dev;
  pthread_mutex_lock(&ret.m);
  if (ret.n < 64) ret.got[ret.n++] = (uint64_t)ctx << 48 | (uint64_t)ring << 40 | fence;
  pthread_cond_broadcast(&ret.c);
  pthread_mutex_unlock(&ret.m);
}
static void ret_reset(void) { pthread_mutex_lock(&ret.m); ret.n = 0; pthread_mutex_unlock(&ret.m); }
// Waits (at most 2 s) until `n` fences retired; how many did.
static unsigned ret_wait(unsigned n)
{
  struct timespec until;
  clock_gettime(CLOCK_REALTIME, &until);
  until.tv_sec += 2;
  pthread_mutex_lock(&ret.m);
  while (ret.n < n && pthread_cond_timedwait(&ret.c, &ret.m, &until) == 0) {}
  unsigned got = ret.n;
  pthread_mutex_unlock(&ret.m);
  return got;
}
#define FENCE(ctx, ring, fence) ((uint64_t)(ctx) << 48 | (uint64_t)(ring) << 40 | (fence))

// ---- a guest ----
#define PHYS 0x80000000ull
#define RAM (8ull << 20)
#define POOL_OFF (4ull << 20)
#define POOL (4ull << 20)
#define PAGE 4096ull
static uint8_t *ram;

typedef struct { xh_gpu3d *b; uint32_t ctx; uint8_t *shmem; uint32_t size, next, seq; } guest;

static int send(guest *g, uint32_t cmd, const uint8_t *body, size_t n, uint8_t *rsp, size_t rsp_len)
{
  uint8_t req[2048] = { 0 };
  size_t len = (XA_HDR + n + 7) & ~(size_t)7;
  xa_put32(req, 0, cmd);
  xa_put32(req, 4, (uint32_t)len);
  xa_put32(req, 8, ++g->seq);
  memcpy(req + XA_HDR, body, n);
  size_t abs = 0;
  if (rsp_len) {
    uint32_t l = (uint32_t)((rsp_len + 7) & ~(size_t)7);
    if (g->next + l >= g->size - XA_SHMEM_SIZE) g->next = 0;
    xa_put32(req, 12, g->next);
    abs = XA_SHMEM_SIZE + g->next;
    g->next += l;
    xa_put32(g->shmem, abs, l);
  }
  int r = g->b->submit(g->b, g->ctx, req, len);
  if (!r && rsp_len) memcpy(rsp, g->shmem + abs, rsp_len);
  return r;
}

static int rret(const uint8_t *rsp) { return (int32_t)xa_u32(rsp, XA_RSP_RET); }

static xh_gpu3d *open_renderer(void)
{
  const char *why = NULL;
  xh_gpu3d *b = xh_gpu3d_amdgpu_open(NULL, PHYS, RAM, ram + POOL_OFF, PHYS + POOL_OFF, POOL, log_line, &why);
  CHECK(b, "open: %s", why ? why : "?");
  if (b) b->retire = on_retire;
  return b;
}

// A context with a 16 KiB shmem.
static guest new_guest(xh_gpu3d *b, uint32_t ctx, uint32_t shmem_res)
{
  guest g = { .b = b, .ctx = ctx, .size = 16384 };
  CHECK(!b->ctx_create(b, ctx, XH_GPU_CAPSET_DRM, "test", 4), "ctx_create");
  CHECK(!b->create_blob(b, ctx, shmem_res, XH_GPU_BLOB_HOST3D, XH_GPU_BLOB_FLAG_MAPPABLE, 0, 16384, NULL, 0), "shmem");
  uint64_t off = 0;
  uint32_t info = 0;
  CHECK(!b->map_blob(b, shmem_res, &off, &info) && info == XH_GPU_MAP_CACHE_CACHED, "map_blob");
  g.shmem = ram + POOL_OFF + off;
  return g;
}

static int gem_new(guest *g, uint64_t blob_id, uint64_t size)
{
  uint8_t body[40] = { 0 };
  xa_put64(body, 0, blob_id);
  xa_put64(body, 8, size);
  xa_put64(body, 16, PAGE);
  xa_put32(body, 24, XA_GEM_DOMAIN_GTT);
  return send(g, XA_CCMD_GEM_NEW, body, sizeof body, NULL, 0);
}

static uint32_t amd_ctx(guest *g)
{
  uint8_t body[8] = { 0 }, rsp[XA_CTX_RSP_SIZE];
  CHECK(!send(g, XA_CCMD_CREATE_CTX, body, sizeof body, rsp, sizeof rsp) && !rret(rsp), "CREATE_CTX");
  return xa_u32(rsp, XA_CTX_RSP_ID);
}

static int va_map(guest *g, uint32_t res, uint64_t va, uint64_t size, uint32_t op)
{
  uint8_t body[48] = { 0 }, rsp[XA_RSP];
  xa_put64(body, 0, va);
  xa_put64(body, 8, size);
  xa_put64(body, 16, XA_VM_PAGE_READABLE | XA_VM_PAGE_EXECUTABLE);
  xa_put32(body, 40, res);
  xa_put32(body, 44, op);
  int r = send(g, XA_CCMD_BO_VA_OP, body, sizeof body, rsp, sizeof rsp);
  return r ? r : rret(rsp);
}

// CS_SUBMIT of a BO list (res, prio) and an IB of 32 bytes at `ib_va`.
static int cs(guest *g, uint32_t ctx, uint32_t ring, const uint32_t (*list)[2], unsigned n, uint64_t ib_va)
{
  uint8_t body[512] = { 0 }, rsp[XA_RSP];
  xa_put32(body, 0, ctx);
  xa_put32(body, 4, 2);
  xa_put32(body, 12, ring);
  xa_put32(body, 16, XA_CHUNK_ID_BO_HANDLES | (n * 2) << 16);
  xa_put32(body, 20, 0);
  uint32_t ib_off = (n * 8 + 7) & ~7u;
  xa_put32(body, 24, XA_CHUNK_ID_IB | 8u << 16);
  xa_put32(body, 28, ib_off);
  for (unsigned i = 0; i < n; i++) { xa_put32(body, 32 + i * 8, list[i][0]); xa_put32(body, 36 + i * 8, list[i][1]); }
  xa_put64(body, 32 + ib_off + 8, ib_va);
  xa_put32(body, 32 + ib_off + 16, 32);
  int r = send(g, XA_CCMD_CS_SUBMIT, body, 32 + ib_off + 32, rsp, sizeof rsp);
  return r ? r : rret(rsp);
}

static void nops(uint64_t ram_off) { for (int i = 0; i < 8; i++) xa_put32(ram, ram_off + (uint64_t)i * 4, 0x80000000u); }

// ---- the tests ----
static void test_selftest(void)
{
  nlines = 0;
  const char *why = NULL;
  unsigned ok = fake.ib_ok;
  int r = xh_gpu3d_amdgpu_selftest(NULL, log_line, &why);
  CHECK(r == 0, "self-test: %s", why);
  CHECK(lines_with("gpu: self-test: PASS") == 6, "self-test PASS lines: %u", lines_with("gpu: self-test: PASS"));
  CHECK(fake.ib_ok == ok + 2, "the stand-in ran %u NOP IBs (2 wanted)", fake.ib_ok - ok);
}

static void test_capset(xh_gpu3d *b)
{
  uint8_t cap[XA_CAP_SIZE];
  uint32_t id, version, size;
  CHECK(b->capset_count(b) == 1 && b->capset_info(b, 0, &id, &version, &size) && id == XH_GPU_CAPSET_DRM && size == XA_CAP_SIZE, "capset info");
  CHECK(b->capset(b, XH_GPU_CAPSET_DRM, 0, cap, sizeof cap) == XA_CAP_SIZE, "capset");
  CHECK(xa_u32(cap, XA_CAP_CONTEXT_TYPE) == XA_CAP_CONTEXT_AMDGPU, "context type");
  CHECK(xa_u32(cap, XA_CAP_VERSION_MAJOR) == 3 && xa_u32(cap, XA_CAP_VERSION_MINOR) == 42, "version");
  CHECK(xa_u32(cap, XA_CAP_GPU_INFO + XA_GI_ASIC_ID) == 0x73a0 && xa_u32(cap, XA_CAP_GPU_INFO + XA_GI_FAMILY_ID) == 147, "device");
  CHECK(xa_u32(cap, XA_CAP_GPU_INFO + XA_GI_GB_ADDR_CFG) == 0x26010011, "GB_ADDR_CONFIG");
  CHECK(xa_u64(cap, XA_CAP_SIZE_LOCAL) == 2 << 20 && xa_u64(cap, XA_CAP_SIZE_REMOTE) == 4096, "alignments");
  CHECK(xa_u32(cap, XA_CAP_FLAGS) == 0, "no always-valid BOs");
  CHECK(!strcmp((char *)cap + XA_CAP_MARKETING_NAME, "Samsung Xclipse (73a0)"), "name %s", cap + XA_CAP_MARKETING_NAME);
  CHECK(xa_u32(cap, XA_CAP_ADDRESS32_HI) == 0xffff8000u, "address32_hi 0x%x", xa_u32(cap, XA_CAP_ADDRESS32_HI));
  CHECK(xh_gpu3d_amdgpu_gfx_ring(b) == 1, "the GFX ring");
  CHECK(lines_with("gpu: amdgpu on /dev/dri/renderD128: sgpu 3.42.0, device 0x73a0") == 1, "the open line");
  CHECK(lines_with("rings GFXx1 COMPUTEx4 DMAx1 (6 virtio rings)") == 1, "the rings in the open line");
}

static void test_query(xh_gpu3d *b)
{
  guest g = new_guest(b, 10, 100);
  CHECK(xa_u32(g.shmem, XA_SHMEM_RSP_MEM_OFFSET) == XA_SHMEM_SIZE, "rsp_mem_offset");
  CHECK(xa_u64(g.shmem, XA_SHMEM_GTT) == 6ull << 30, "the GTT heap in the shmem");
  uint8_t body[32] = { 0 }, rsp[XA_RSP + sizeof(struct xa_memory_info)];
  xa_put32(body, 8, sizeof(struct xa_memory_info));
  xa_put32(body, 12, XA_INFO_MEMORY);
  CHECK(!send(&g, XA_CCMD_QUERY_INFO, body, sizeof body, rsp, sizeof rsp) && !rret(rsp), "MEMORY falls back");
  struct xa_memory_info m;
  memcpy(&m, rsp + XA_RSP, sizeof m);
  CHECK(m.gtt.total_heap_size == 6ull << 30 && m.vram.total_heap_size == 256ull << 20 && m.gtt.heap_usage == 1 << 20, "MEMORY from VRAM_GTT");
  CHECK(xa_u32(g.shmem, XA_SHMEM_SEQNO) == g.seq, "seqno");
  // An unknown query: the kernel's error in the response, not the submission's.
  xa_put32(body, 12, 0x77);
  CHECK(!send(&g, XA_CCMD_QUERY_INFO, body, sizeof body, rsp, sizeof rsp) && rret(rsp) == -EINVAL, "an unknown query");
  b->unref(b, 100);
  b->ctx_destroy(b, 10);
}

static void test_pieces(xh_gpu3d *b)
{
  guest g = new_guest(b, 11, 110);
  file *f = NULL;
  // Two pages on either side of the RAM's first 2 MiB boundary, and the IB in the second.
  const uint64_t a = (2ull << 20) - PAGE, bpage = 2ull << 20;
  nops(bpage);
  CHECK(!gem_new(&g, 7, 2 * PAGE), "GEM_NEW");
  const xh_gpu_entry e[2] = { { PHYS + a, PAGE, 0 }, { PHYS + bpage, PAGE, 0 } };
  CHECK(!b->create_blob(b, 11, 111, XH_GPU_BLOB_HOST3D_GUEST, XH_GPU_BLOB_FLAG_MAPPABLE, 7, 2 * PAGE, e, 2), "a blob over 2 MiB");
  pthread_mutex_lock(&fake.m);
  for (unsigned i = 0; i < FILES; i++) if (fake.f[i].fd && fake.f[i].nup == 2 && fake.f[i].up[0].size == 2 << 20) f = &fake.f[i];
  pthread_mutex_unlock(&fake.m);
  CHECK(f, "two 2 MiB pieces registered");
  if (f) CHECK(f->up[0].addr == (uint64_t)(uintptr_t)ram && f->up[1].addr == (uint64_t)(uintptr_t)ram + (2 << 20), "the pieces' addresses");
  uint32_t ctx = amd_ctx(&g);
  const uint64_t va = 0x10000000;
  unsigned before = fake.gem_va_calls;
  CHECK(!va_map(&g, 111, va, 2 * PAGE, XA_VA_OP_MAP), "BO_VA_OP");
  CHECK(fake.gem_va_calls == before + 2, "one GEM_VA per piece (%u)", fake.gem_va_calls - before);
  if (f) CHECK(f->nmap == 2 && f->map[0].va == va && f->map[0].offset == a && f->map[1].va == va + PAGE && f->map[1].offset == 0,
               "the mappings: 0x%llx+0x%llx, 0x%llx+0x%llx", (unsigned long long)f->map[0].va, (unsigned long long)f->map[0].offset,
               (unsigned long long)f->map[1].va, (unsigned long long)f->map[1].offset);
  unsigned ok = fake.ib_ok;
  const uint32_t list[1][2] = { { 111, 0 } };
  CHECK(!cs(&g, ctx, 1, list, 1, va + PAGE), "CS_SUBMIT");
  CHECK(fake.ib_ok == ok + 1, "the stand-in read the NOPs through the second piece");
  CHECK(fake.nlast == 2, "both pieces in the BO list (%u)", fake.nlast);
  // A map past the BO's end is refused in the response.
  CHECK(va_map(&g, 111, va + 0x100000, 3 * PAGE, XA_VA_OP_MAP) == -EINVAL, "a map past the end");
  // Unmap: both pieces.
  CHECK(!va_map(&g, 111, va, 2 * PAGE, XA_VA_OP_UNMAP) && f && f->nmap == 0, "unmap");
  // A ring-0 fence retires at once; a GFX fence after the CS through its sync_file.
  ret_reset();
  CHECK(!b->submit_fence(b, 11, 0, 5) && ret_wait(1) == 1 && ret.got[0] == FENCE(11, 0, 5), "ring 0");
  ret_reset();
  CHECK(!b->submit_fence(b, 11, 1, 6) && ret_wait(1) == 1 && ret.got[0] == FENCE(11, 1, 6), "a GFX fence");
  // No work since: retires after the one before (here at once).
  ret_reset();
  CHECK(!b->submit_fence(b, 11, 1, 7) && ret_wait(1) == 1 && ret.got[0] == FENCE(11, 1, 7), "a fence with no work");
  b->unref(b, 111);
  b->unref(b, 110);
  b->ctx_destroy(b, 11);
}

static void test_list_dedup(xh_gpu3d *b)
{
  guest g = new_guest(b, 12, 120);
  nops(5 * PAGE);
  CHECK(!gem_new(&g, 1, PAGE) && !gem_new(&g, 2, PAGE), "GEM_NEWs");
  const xh_gpu_entry e1 = { PHYS + 4 * PAGE, PAGE, 0 }, e2 = { PHYS + 5 * PAGE, PAGE, 0 };
  CHECK(!b->create_blob(b, 12, 121, XH_GPU_BLOB_HOST3D_GUEST, XH_GPU_BLOB_FLAG_MAPPABLE, 1, PAGE, &e1, 1), "blob 1");
  CHECK(!b->create_blob(b, 12, 122, XH_GPU_BLOB_HOST3D_GUEST, XH_GPU_BLOB_FLAG_MAPPABLE, 2, PAGE, &e2, 1), "blob 2");
  uint32_t ctx = amd_ctx(&g);
  CHECK(!va_map(&g, 122, 0x20000000, PAGE, XA_VA_OP_MAP), "map");
  const uint32_t list[2][2] = { { 121, 3 }, { 122, 9 } };
  CHECK(!cs(&g, ctx, 1, list, 2, 0x20000000), "CS");
  CHECK(fake.nlast == 1 && fake.last_list[0].bo_priority == 9, "one handle, the highest priority (%u, %u)", fake.nlast,
        fake.nlast ? fake.last_list[0].bo_priority : 0);
  // BO_QUERY_INFO answers from GEM_NEW.
  uint8_t body[8] = { 0 }, rsp[XA_BQ_RSP_SIZE];
  xa_put32(body, 0, 121);
  CHECK(!send(&g, XA_CCMD_BO_QUERY_INFO, body, sizeof body, rsp, sizeof rsp) && !rret(rsp) && xa_u64(rsp, XA_BQ_RSP_ALLOC_SIZE) == PAGE &&
        xa_u32(rsp, XA_BQ_RSP_PREFERRED_HEAP) == XA_GEM_DOMAIN_GTT, "BO_QUERY_INFO");
  b->unref(b, 121);
  b->unref(b, 122);
  b->unref(b, 120);
  b->ctx_destroy(b, 12);
}

static void test_refusals(xh_gpu3d *b)
{
  guest g = new_guest(b, 13, 130);
  uint32_t async = xa_u32(g.shmem, XA_SHMEM_ASYNC_ERROR);
  CHECK(gem_new(&g, 0, PAGE) == -EINVAL && xa_u32(g.shmem, XA_SHMEM_ASYNC_ERROR) == async + 1, "GEM_NEW blob_id 0");
  CHECK(gem_new(&g, 3, 0) == -EINVAL, "GEM_NEW of 0 bytes");
  CHECK(!gem_new(&g, 3, 2 * PAGE) && gem_new(&g, 3, PAGE) == -EINVAL, "a blob_id in use");
  const xh_gpu_entry e = { PHYS + 8 * PAGE, PAGE, 0 };
  CHECK(b->create_blob(b, 13, 131, XH_GPU_BLOB_HOST3D_GUEST, 0, 3, PAGE, &e, 1) == -EINVAL, "a blob of another size than its GEM_NEW");
  CHECK(b->create_blob(b, 13, 131, XH_GPU_BLOB_HOST3D_GUEST, 0, 4, PAGE, &e, 1) == -EINVAL, "a blob without GEM_NEW");
  const xh_gpu_entry out = { PHYS + RAM, PAGE, 0 };
  CHECK(!gem_new(&g, 4, PAGE) && b->create_blob(b, 13, 131, XH_GPU_BLOB_HOST3D_GUEST, 0, 4, PAGE, &out, 1) == -EINVAL, "pages outside the RAM");
  CHECK(b->create_blob(b, 13, 132, XH_GPU_BLOB_HOST3D, XH_GPU_BLOB_FLAG_MAPPABLE, 0, 16384, NULL, 0) == -EINVAL, "a second shmem");
  // Bad headers: a length that is not a multiple of 8, past the end, an unknown command.
  uint8_t req[32] = { 0 };
  xa_put32(req, 0, XA_CCMD_QUERY_INFO);
  xa_put32(req, 4, 20);
  CHECK(b->submit(b, 13, req, sizeof req) == -EINVAL, "a length of 20");
  xa_put32(req, 4, 64);
  CHECK(b->submit(b, 13, req, sizeof req) == -EINVAL, "a length past the end");
  xa_put32(req, 0, 99);
  xa_put32(req, 4, 32);
  CHECK(b->submit(b, 13, req, sizeof req) == -EINVAL, "an unknown command");
  // CS: a ring past the last, an unknown amdgpu context.
  const uint32_t list[1][2] = { { 130, 0 } };
  CHECK(cs(&g, 1, 99, list, 1, 0) == -EINVAL, "ring 99");
  CHECK(cs(&g, 42, 1, list, 1, 0) == -EINVAL, "amdgpu context 42");
  CHECK(b->submit(b, 77, req, sizeof req) == -EINVAL, "an unknown context");
  b->unref(b, 130);
  b->ctx_destroy(b, 13);
}

static void test_pool(xh_gpu3d *b)
{
  uint64_t first = 0, again = 0;
  uint32_t info;
  CHECK(!b->ctx_create(b, 14, XH_GPU_CAPSET_DRM, "p", 1), "ctx");
  CHECK(!b->create_blob(b, 14, 140, XH_GPU_BLOB_HOST3D, XH_GPU_BLOB_FLAG_MAPPABLE, 0, 64 << 10, NULL, 0) && !b->map_blob(b, 140, &first, &info), "shmem");
  CHECK(first >= 2 << 20, "past the pool's 2 MiB guard (0x%llx)", (unsigned long long)first);
  memset(ram + POOL_OFF + first, 0xab, 64 << 10);
  b->unref(b, 140);
  CHECK(!b->create_blob(b, 14, 141, XH_GPU_BLOB_HOST3D, XH_GPU_BLOB_FLAG_MAPPABLE, 0, 64 << 10, NULL, 0) && !b->map_blob(b, 141, &again, &info), "shmem again");
  CHECK(again == first, "the same place again (0x%llx, 0x%llx)", (unsigned long long)first, (unsigned long long)again);
  CHECK(ram[POOL_OFF + again + 1000] == 0, "zeroed");
  CHECK(b->map_blob(b, 140, &again, &info) == -EINVAL, "an unref'd blob");
  // 2 MiB of pool past the guard: a 2 MiB shmem does not fit beside the 64 KiB one.
  CHECK(b->create_blob(b, 14, 142, XH_GPU_BLOB_HOST3D, XH_GPU_BLOB_FLAG_MAPPABLE, 0, 2 << 20, NULL, 0) != 0, "the pool is full");
  b->unref(b, 141);
  b->ctx_destroy(b, 14);
}

static void test_fence_order(xh_gpu3d *b)
{
  guest g = new_guest(b, 15, 150);
  nops(30 * PAGE);
  CHECK(!gem_new(&g, 1, PAGE), "GEM_NEW");
  const xh_gpu_entry e = { PHYS + 30 * PAGE, PAGE, 0 };
  CHECK(!b->create_blob(b, 15, 151, XH_GPU_BLOB_HOST3D_GUEST, 0, 1, PAGE, &e, 1), "blob");
  uint32_t ctx = amd_ctx(&g);
  CHECK(!va_map(&g, 151, 0x30000000, PAGE, XA_VA_OP_MAP), "map");
  const uint32_t list[1][2] = { { 151, 0 } };
  fake.hold = true;
  fake.nheld = 0;
  ret_reset();
  CHECK(!cs(&g, ctx, 1, list, 1, 0x30000000) && !b->submit_fence(b, 15, 1, 1), "first");
  CHECK(!cs(&g, ctx, 1, list, 1, 0x30000000) && !b->submit_fence(b, 15, 1, 2), "second");
  CHECK(!b->submit_fence(b, 15, 1, 3), "third, no work");
  CHECK(xh_gpu3d_amdgpu_fences_pending(b) == 3 && fake.nheld == 2, "pending %u, held %u", xh_gpu3d_amdgpu_fences_pending(b), fake.nheld);
  signal_held(1);                            // the second's sync_file first: nothing retires before the first
  CHECK(ret_wait(1) == 0, "nothing before the first");
  signal_held(0);
  CHECK(ret_wait(3) == 3 && ret.got[0] == FENCE(15, 1, 1) && ret.got[1] == FENCE(15, 1, 2) && ret.got[2] == FENCE(15, 1, 3), "in order");
  // A context that goes with fences pending forgets them.
  for (unsigned i = 0; i < fake.nheld; i++) close(fake.held[i]);
  fake.nheld = 0;
  ret_reset();
  CHECK(!cs(&g, ctx, 1, list, 1, 0x30000000) && !b->submit_fence(b, 15, 1, 4), "a fourth");
  CHECK(xh_gpu3d_amdgpu_fences_pending(b) == 1, "pending");
  fake.hold = false;
  b->unref(b, 151);
  b->unref(b, 150);
  b->ctx_destroy(b, 15);
  CHECK(xh_gpu3d_amdgpu_fences_pending(b) == 0, "forgotten with the context");
  CHECK(b->submit_fence(b, 15, 1, 5) == -EINVAL, "a fence of a gone context is refused");
  for (unsigned i = 0; i < fake.nheld; i++) close(fake.held[i]);
  fake.nheld = 0;
}

static void test_attach(xh_gpu3d *b)
{
  // A display surface (ctx 0) attached by a context: registered then, mapped and used.
  guest g = new_guest(b, 16, 160);
  nops(40 * PAGE);
  const xh_gpu_entry e = { PHYS + 40 * PAGE, PAGE, 0 };
  CHECK(!b->create_blob(b, 0, 161, XH_GPU_BLOB_GUEST, XH_GPU_BLOB_FLAG_GUEST_HANDLE, 0, PAGE, &e, 1), "a GUEST blob");
  CHECK(va_map(&g, 161, 0x40000000, PAGE, XA_VA_OP_MAP) == -EINVAL, "not this context's before attach");
  CHECK(!b->attach(b, 16, 161, true), "attach");
  CHECK(!va_map(&g, 161, 0x40000000, PAGE, XA_VA_OP_MAP), "map after attach");
  uint32_t ctx = amd_ctx(&g);
  const uint32_t list[1][2] = { { 161, 0 } };
  unsigned ok = fake.ib_ok;
  CHECK(!cs(&g, ctx, 1, list, 1, 0x40000000) && fake.ib_ok == ok + 1, "CS on it");
  CHECK(!b->attach(b, 16, 161, false), "detach");
  CHECK(cs(&g, ctx, 1, list, 1, 0x40000000) == -EINVAL, "gone from the context");
  b->unref(b, 161);
  b->unref(b, 160);
  b->ctx_destroy(b, 16);
}

int main(void)
{
  int fd = memfd_create("test-amdgpu-ram", MFD_CLOEXEC);
  if (fd < 0 || ftruncate(fd, (off_t)RAM)) return 1;
  ram = mmap(NULL, RAM, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (ram == MAP_FAILED) return 1;
  xh_gpu3d_amdgpu_set_sys(&fake_sys);

  test_selftest();
  nlines = 0;
  xh_gpu3d *b = open_renderer();
  if (b) {
    test_capset(b);
    test_query(b);
    test_pieces(b);
    test_list_dedup(b);
    test_refusals(b);
    test_pool(b);
    test_fence_order(b);
    test_attach(b);
    xh_gpu3d_amdgpu_close(b);
  }
  // gpu-pages=udmabuf refuses this renderer.
  CHECK(xh_gpu3d_pages_mode("udmabuf"), "the mode");
  const char *why = NULL;
  CHECK(!xh_gpu3d_amdgpu_open(NULL, PHYS, RAM, ram + POOL_OFF, PHYS + POOL_OFF, POOL, log_line, &why) && strstr(why, "udmabuf"), "udmabuf refused");
  xh_gpu3d_pages_mode("auto");
  // A pool outside the RAM.
  CHECK(!xh_gpu3d_amdgpu_open(NULL, PHYS, RAM, ram + POOL_OFF, PHYS + RAM, POOL, log_line, &why), "a pool outside the RAM");

  munmap(ram, RAM);
  close(fd);
  printf("test_amdgpu: %d of %d checks failed\n", failures, checks);
  return failures != 0;
}
