// SPDX-License-Identifier: MIT
// virtio-gpu 3D on amdgpu: the DRM native context of virglrenderer's amdgpu protocol, served on an amdgpu render node by
// raw ioctls (no libdrm): the Galaxy S24's Xclipse 940 (Exynos 2400, Samsung's "sgpu" driver, an amdgpu with its own
// name, /dev/dri/renderD128). The second renderer behind gpu3d.h, beside gpu3d_kgsl.c (drm2kgsl on the Adreno's KGSL).
//
// A C port of OneiOS's Rust renderer (YumikoHayamato/OneiOS runtime/xnuhost/src/gpu3d_amdgpu.rs, MIT), which is itself a
// rewrite of virglrenderer's src/drm/amdgpu/amdgpu_renderer.c (Copyright 2024 Advanced Micro Devices, Inc., MIT) and its
// drm_context.c / drm_fence.c (Copyright 2022 Google LLC, MIT), serving what Mesa's guest sends (src/amd/common/virtio,
// src/virtio/vdrm). Only the way of guest pages that an app on the S24 can use is kept: AMDGPU_GEM_USERPTR on this
// process's own mapping of the RAM memfd (gpu3d.h's "addr" way, as KGSL_USER_MEM_TYPE_ADDR is for drm2kgsl). The S24
// passed GEM_USERPTR on a sealed memfd and a GFX write through it (asoft-xclipse probe, 2026-12-13).
//
// Where this differs from upstream (the Rust file's K2 contract):
//   - Guest-allocated BOs: the host allocates no BO memory. GEM_NEW only records what the guest asked for; the
//     RESOURCE_CREATE_BLOB that follows (HOST3D_GUEST, the same blob_id and size) brings the guest's pages. Each context
//     registers the RAM's mapping once per 2 MiB piece with GEM_USERPTR, on first use; a BO is a list of places in those
//     pieces. BO_VA_OP maps each place at its offset in the BO's range, CS_SUBMIT's BO list names each piece handle once,
//     a user fence's BO is the piece that holds its offset.
//   - The capset says has_vm_always_valid = 0: a userptr BO cannot be a per-VM always-valid one.
//   - BO_QUERY_INFO answers from the guest's GEM_NEW and SET_METADATA.
//   - The shmem's heap figures are written once, when the shmem is made.
//   - The response shmem is carved from the drm-host pool (its first 2 MiB stay unused, as drm2kgsl leaves them).
//   - One syncobj per ring of a context, kept, exported as a sync_file only when the guest fences the ring; one waiter
//     thread for every ring. A fence with no GPU work since the ring's previous fence retires after that one.
// Every context opens the render node again: its own DRM file and GPU VM.
#define _GNU_SOURCE
#include "gpu3d.h"
#include "amdgpu_uapi.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#define QUERY_MAX (1u << 20)
#define PENDING_MAX (1u << 16)
#define POOL_GUARD (2ull << 20)
#define USERPTR_SHIFT 21

// ---- the system calls (a stand-in replaces them in tests/test_amdgpu.c) ----
static int sys_open(const char *path) { return open(path, O_RDWR | O_CLOEXEC); }
static int sys_ioctl(int fd, unsigned long request, void *arg) { return ioctl(fd, request, arg); }
static const xh_amdgpu_sys system_sys = { sys_open, sys_ioctl };
static const xh_amdgpu_sys *sys = &system_sys;
void xh_gpu3d_amdgpu_set_sys(const xh_amdgpu_sys *s) { sys = s ? s : &system_sys; }

// 0 or -errno; EINTR and EAGAIN are tried again (libdrm's drmIoctl).
static int call(int fd, unsigned long request, void *arg)
{
  for (;;) {
    if (sys->ioctl(fd, request, arg) == 0) return 0;
    if (errno != EINTR && errno != EAGAIN) return -errno;
  }
}

static int info(int fd, uint32_t query, const uint32_t arg[4], void *out, uint32_t size)
{
  struct xa_info q = { .return_pointer = (uint64_t)(uintptr_t)out, .return_size = size, .query = query };
  if (arg) memcpy(q.arg, arg, sizeof q.arg);
  return call(fd, XA_IOCTL_AMDGPU_INFO, &q);
}

static uint64_t now_us(void)
{
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec; }

int xh_amdgpu_driver(int fd, char name[64], int version[3])
{
  char buf[64] = "";
  struct xa_drm_version v = { .name_len = sizeof buf - 1, .name = buf };
  int r = call(fd, XA_IOCTL_VERSION, &v);
  if (r) return r;
  size_t n = v.name_len < sizeof buf - 1 ? v.name_len : sizeof buf - 1;
  memcpy(name, buf, n);
  name[n] = 0;
  version[0] = v.version_major; version[1] = v.version_minor; version[2] = v.version_patchlevel;
  return 0;
}

bool xh_amdgpu_driver_ok(const char *name) { return !strcmp(name, "amdgpu") || !strcmp(name, "sgpu"); }

static int gem_userptr(int fd, uint64_t addr, uint64_t size, uint32_t *handle)
{
  struct xa_gem_userptr u = { .addr = addr, .size = size, .flags = XA_GEM_USERPTR_REGISTER | XA_GEM_USERPTR_VALIDATE };
  int r = call(fd, XA_IOCTL_AMDGPU_GEM_USERPTR, &u);
  if (!r) *handle = u.handle;
  return r;
}

// ---- a map of u32 keys (resource ids, blob ids, GEM handles) to pointers: open addressing ----
typedef struct { uint32_t *k; void **v; uint8_t *s; uint32_t cap, n, used; } umap;   // s: 0 empty, 1 full, 2 gone

static uint32_t mix(uint32_t k) { k ^= k >> 16; k *= 0x7feb352du; k ^= k >> 15; k *= 0x846ca68bu; return k ^ (k >> 16); }

static void **umap_slot(const umap *m, uint32_t key)
{
  if (!m->cap) return NULL;
  for (uint32_t i = mix(key) & (m->cap - 1), step = 0; step < m->cap; i = (i + 1) & (m->cap - 1), step++) {
    if (m->s[i] == 0) return NULL;
    if (m->s[i] == 1 && m->k[i] == key) return &m->v[i];
  }
  return NULL;
}
static void *umap_get(const umap *m, uint32_t key) { void **p = umap_slot(m, key); return p ? *p : NULL; }

static int umap_put(umap *m, uint32_t key, void *val);
static int umap_grow(umap *m)
{
  umap old = *m, nm = { 0 };
  nm.cap = old.cap ? (old.n * 4 >= old.cap ? old.cap * 2 : old.cap) : 16;
  if (!(nm.k = calloc(nm.cap, sizeof *nm.k)) || !(nm.v = calloc(nm.cap, sizeof *nm.v)) || !(nm.s = calloc(nm.cap, 1))) {
    free(nm.k); free(nm.v); free(nm.s);
    return -ENOMEM;
  }
  *m = nm;
  for (uint32_t i = 0; i < old.cap; i++) if (old.s[i] == 1) umap_put(m, old.k[i], old.v[i]);
  free(old.k); free(old.v); free(old.s);
  return 0;
}
static int umap_put(umap *m, uint32_t key, void *val)
{
  void **p = umap_slot(m, key);
  if (p) { *p = val; return 0; }
  if ((m->used + 1) * 4 >= m->cap * 3 && umap_grow(m)) return -ENOMEM;
  uint32_t i = mix(key) & (m->cap - 1);
  while (m->s[i] == 1) i = (i + 1) & (m->cap - 1);
  if (m->s[i] == 0) m->used++;
  m->s[i] = 1; m->k[i] = key; m->v[i] = val; m->n++;
  return 0;
}
static void *umap_del(umap *m, uint32_t key)
{
  void **p = umap_slot(m, key);
  if (!p) return NULL;
  size_t i = (size_t)(p - m->v);
  void *v = *p;
  m->s[i] = 2; m->v[i] = NULL; m->n--;
  return v;
}
static void umap_free(umap *m) { free(m->k); free(m->v); free(m->s); memset(m, 0, sizeof *m); }
#define UMAP_EACH(m, i) for (uint32_t i = 0; i < (m)->cap; i++) if ((m)->s[i] == 1)

// ---- the renderer's state ----
typedef struct { uint64_t alloc_size, phys_alignment, flags; uint32_t heap; } gem_new;
typedef struct { uint32_t handle; uint64_t base, offset, size; } piece;        // `base`: in the handle's object; `offset`: in the BO
typedef struct { piece *p; unsigned n; uint64_t size; } obj;
typedef struct { uint32_t chunk; uint64_t base, size; } run;                   // a place in the RAM's 2 MiB piece `chunk`
typedef struct { uint64_t flags, tiling; uint32_t size; uint8_t data[256]; } metadata;
typedef struct {
  bool shmem; uint64_t off;                  // shmem: its offset in the pool
  run *runs; unsigned nruns;                 // pages
  uint64_t size;
  bool has_gem, has_md; gem_new gem; metadata md;
} res;
typedef struct { uint32_t syncobj; bool fresh; } ring;
typedef struct {
  int fd;
  char name[64];
  bool has_shmem; uint32_t shmem_res; uint64_t shmem_off, shmem_size;
  umap objects;                              // res id -> obj
  umap pending;                              // blob_id -> gem_new
  uint32_t *amd; unsigned namd, roomamd;      // amdgpu context ids
  ring *rings;
  uint32_t *ram;                             // GEM handle of each RAM piece, 0 = not registered yet
} context;

typedef struct fnode { struct fnode *next; uint64_t fence, at_us; int fd; } fnode;
typedef struct { uint32_t ctx, ring; fnode *head, *tail; } fqueue;

typedef struct {
  xh_gpu3d b;
  char node[64];
  char driver[64]; int version[3];
  struct xa_info_device dev;
  uint32_t rings[XA_HW_IP_NUM];              // rings of each IP
  uint32_t timelines;
  uint8_t capset[XA_CAP_SIZE];
  uint8_t *ram_host; uint64_t ram_phys, ram_size; unsigned npieces;
  uint8_t *pool_host; uint64_t pool_size;
  uint64_t *pool_free; unsigned npool, roompool;   // (offset, size) pairs, sorted
  xh_gpu3d_log log;
  unsigned errors;
  pthread_mutex_t st;                        // contexts, resources, the pool
  umap ctx, res;
  // the fence waiter
  pthread_mutex_t fl;
  fqueue *queues; unsigned nqueues, roomqueues;
  bool stop;
  int wake;
  pthread_t thread;
  uint64_t retired, retired_sum_us, retired_max_us;
  // figures for the 10 s line
  uint64_t since, retired_said, cs_n, cs_sum, cs_max, blob_n, blob_sum, blob_max, pieces;
  unsigned context_lines;
} amd;

static void say(amd *a, int level, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void say(amd *a, int level, const char *fmt, ...)
{
  char line[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  if (a->log) a->log(level, line);
}
#define ERR(a, ...) do { unsigned k_ = __atomic_fetch_add(&(a)->errors, 1, __ATOMIC_RELAXED); \
                         if (k_ < 64 || k_ % 1000 == 0) say((a), 0, __VA_ARGS__); } while (0)

// ---- the pool: first fit, whole pages, past the guard ----
static int pool_alloc(amd *a, uint64_t size, uint64_t *off)
{
  size = (size + 0xfff) & ~0xfffull;
  for (unsigned i = 0; i < a->npool; i++) {
    uint64_t *f = &a->pool_free[2 * i];
    if (f[1] < size) continue;
    *off = f[0];
    if (f[1] == size) { memmove(f, f + 2, (a->npool - i - 1) * 2 * sizeof *f); a->npool--; }
    else { f[0] += size; f[1] -= size; }
    return 0;
  }
  return -ENOMEM;
}

static void pool_release(amd *a, uint64_t off, uint64_t size)
{
  size = (size + 0xfff) & ~0xfffull;
  if (a->npool == a->roompool) {
    unsigned room = a->roompool ? a->roompool * 2 : 8;
    uint64_t *more = realloc(a->pool_free, room * 2 * sizeof *more);
    if (!more) return;                       // lost, never handed out again
    a->pool_free = more; a->roompool = room;
  }
  unsigned i = 0;
  while (i < a->npool && a->pool_free[2 * i] < off) i++;
  memmove(&a->pool_free[2 * (i + 1)], &a->pool_free[2 * i], (a->npool - i) * 2 * sizeof *a->pool_free);
  a->pool_free[2 * i] = off; a->pool_free[2 * i + 1] = size; a->npool++;
  if (i + 1 < a->npool && a->pool_free[2 * i] + a->pool_free[2 * i + 1] == a->pool_free[2 * (i + 1)]) {
    a->pool_free[2 * i + 1] += a->pool_free[2 * (i + 1) + 1];
    memmove(&a->pool_free[2 * (i + 1)], &a->pool_free[2 * (i + 2)], (a->npool - i - 2) * 2 * sizeof *a->pool_free);
    a->npool--;
  }
  if (i > 0 && a->pool_free[2 * (i - 1)] + a->pool_free[2 * (i - 1) + 1] == a->pool_free[2 * i]) {
    a->pool_free[2 * (i - 1) + 1] += a->pool_free[2 * i + 1];
    memmove(&a->pool_free[2 * i], &a->pool_free[2 * (i + 1)], (a->npool - i - 1) * 2 * sizeof *a->pool_free);
    a->npool--;
  }
}

static uint8_t *pool_ptr(amd *a, uint64_t off, uint64_t len)
{
  return off <= a->pool_size && len <= a->pool_size - off ? a->pool_host + off : NULL;
}

static uint32_t *pool_word(amd *a, uint64_t off)
{
  uint8_t *p = pool_ptr(a, off, 4);
  return p && !((uintptr_t)p & 3) ? (uint32_t *)p : NULL;
}

// ---- the fence waiter: one thread for every ring of every context ----
static void retire(amd *a, uint32_t ctx, uint32_t ring, uint64_t fence, uint64_t took_us)
{
  __atomic_fetch_add(&a->retired, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add(&a->retired_sum_us, took_us, __ATOMIC_RELAXED);
  uint64_t max = __atomic_load_n(&a->retired_max_us, __ATOMIC_RELAXED);
  while (took_us > max && !__atomic_compare_exchange_n(&a->retired_max_us, &max, took_us, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
  if (a->b.retire) a->b.retire(a->b.dev, ctx, ring, fence);
}

static void kick(amd *a) { uint64_t one = 1; ssize_t w = write(a->wake, &one, 8); (void)w; }

static fqueue *queue_of(amd *a, uint32_t ctx, uint32_t ring, bool make)
{
  for (unsigned i = 0; i < a->nqueues; i++) if (a->queues[i].ctx == ctx && a->queues[i].ring == ring) return &a->queues[i];
  if (!make) return NULL;
  if (a->nqueues == a->roomqueues) {
    unsigned room = a->roomqueues ? a->roomqueues * 2 : 16;
    fqueue *more = realloc(a->queues, room * sizeof *more);
    if (!more) return NULL;
    a->queues = more; a->roomqueues = room;
  }
  a->queues[a->nqueues] = (fqueue){ .ctx = ctx, .ring = ring };
  return &a->queues[a->nqueues++];
}

static void fence_add(amd *a, uint32_t ctx, uint32_t ring, uint64_t fence, int fd)
{
  pthread_mutex_lock(&a->fl);
  fqueue *q = queue_of(a, ctx, ring, fd >= 0);
  if (q && (q->head || fd >= 0)) {
    fnode *n = malloc(sizeof *n);
    if (n) {
      *n = (fnode){ .fence = fence, .fd = fd, .at_us = now_us() };
      if (q->tail) q->tail->next = n; else q->head = n;
      q->tail = n;
      pthread_mutex_unlock(&a->fl);
      kick(a);
      return;
    }
  }
  pthread_mutex_unlock(&a->fl);
  if (fd >= 0) close(fd);                    // no memory for the node: retired now (the guest sees it early, not never)
  retire(a, ctx, ring, fence, 0);            // nothing before it on the ring
}

static void queue_drop(fqueue *q)
{
  for (fnode *n = q->head, *next; n; n = next) { next = n->next; if (n->fd >= 0) close(n->fd); free(n); }
  q->head = q->tail = NULL;
}

static void fence_forget(amd *a, uint32_t ctx)
{
  pthread_mutex_lock(&a->fl);
  for (unsigned i = 0; i < a->nqueues;) {
    if (a->queues[i].ctx == ctx) { queue_drop(&a->queues[i]); a->queues[i] = a->queues[--a->nqueues]; }
    else i++;
  }
  pthread_mutex_unlock(&a->fl);
  kick(a);
}

typedef struct { uint32_t ctx, ring; uint64_t fence, took; } done_t;

static void *waiter(void *arg)
{
  amd *a = arg;
  struct pollfd *fds = NULL;
  done_t *keys = NULL, *done = NULL;
  unsigned room = 0;
  for (;;) {
    unsigned nfds = 1, ndone = 0;
    pthread_mutex_lock(&a->fl);
    if (a->stop) { pthread_mutex_unlock(&a->fl); break; }
    // Room for every queue's head and every fence without a sync_file.
    unsigned need = 1;
    for (unsigned i = 0; i < a->nqueues; i++) for (fnode *n = a->queues[i].head; n; n = n->next) need++;
    if (need > room) {
      unsigned r = need * 2;
      struct pollfd *f = realloc(fds, r * sizeof *f);
      if (f) fds = f;
      done_t *k = realloc(keys, r * sizeof *k);
      if (k) keys = k;
      done_t *d = realloc(done, r * sizeof *d);
      if (d) done = d;
      if (!f || !k || !d) { pthread_mutex_unlock(&a->fl); usleep(1000); continue; }
      room = r;
    }
    fds[0] = (struct pollfd){ .fd = a->wake, .events = POLLIN };
    uint64_t now = now_us();
    for (unsigned i = 0; i < a->nqueues;) {
      fqueue *q = &a->queues[i];
      while (q->head && q->head->fd < 0) {   // fences with no work since the one before: done once that one is
        fnode *n = q->head;
        done[ndone++] = (done_t){ q->ctx, q->ring, n->fence, now - n->at_us };
        if (!(q->head = n->next)) q->tail = NULL;
        free(n);
      }
      if (q->head) {
        fds[nfds] = (struct pollfd){ .fd = q->head->fd, .events = POLLIN };
        keys[nfds++] = (done_t){ q->ctx, q->ring, q->head->fence, 0 };
        i++;
      } else {
        a->queues[i] = a->queues[--a->nqueues];
      }
    }
    pthread_mutex_unlock(&a->fl);
    for (unsigned i = 0; i < ndone; i++) retire(a, done[i].ctx, done[i].ring, done[i].fence, done[i].took);
    if (poll(fds, nfds, -1) < 0) continue;   // EINTR
    if (fds[0].revents) { uint64_t v; ssize_t r = read(a->wake, &v, 8); (void)r; }
    now = now_us();
    ndone = 0;
    pthread_mutex_lock(&a->fl);
    for (unsigned i = 1; i < nfds; i++) {
      if (!fds[i].revents) continue;
      fqueue *q = queue_of(a, keys[i].ctx, keys[i].ring, false);
      if (!q || !q->head || q->head->fence != keys[i].fence) continue;   // the context went meanwhile
      fnode *n = q->head;
      done[ndone++] = (done_t){ q->ctx, q->ring, n->fence, now - n->at_us };
      if (!(q->head = n->next)) q->tail = NULL;
      close(n->fd);
      free(n);
    }
    pthread_mutex_unlock(&a->fl);
    for (unsigned i = 0; i < ndone; i++) retire(a, done[i].ctx, done[i].ring, done[i].fence, done[i].took);
  }
  free(fds); free(keys); free(done);
  return NULL;
}

unsigned xh_gpu3d_amdgpu_fences_pending(xh_gpu3d *b)
{
  amd *a = b->opaque;
  unsigned n = 0;
  pthread_mutex_lock(&a->fl);
  for (unsigned i = 0; i < a->nqueues; i++) for (fnode *f = a->queues[i].head; f; f = f->next) n++;
  pthread_mutex_unlock(&a->fl);
  return n;
}

// ---- the probe: the device, its rings, the capset a guest gets ----
static uint32_t address32_hi(const struct xa_info_device *d)
{
  uint64_t cap = (d->high_va_offset & ~0xffffffffull) + 0x100000000ull;
  uint64_t high_max = d->high_va_max < cap ? d->high_va_max : cap;
  if (high_max) return (uint32_t)((high_max - 1) >> 32);
  uint64_t max = d->virtual_address_max < 0x100000000ull ? d->virtual_address_max : 0x100000000ull;
  return (uint32_t)((max - 1) >> 32);
}

static const char *ip_name(unsigned ip)
{
  static const char *const names[] = { "GFX", "COMPUTE", "DMA", "UVD", "VCE", "UVD_ENC", "VCN_DEC", "VCN_ENC", "VCN_JPEG", "VPE" };
  return ip < 10 ? names[ip] : "?";
}

static int reg(int fd, uint32_t offset, uint32_t count, uint32_t instance, uint32_t *out)
{
  const uint32_t arg[4] = { offset, count, instance, 0 };
  return info(fd, XA_INFO_READ_MMR_REG, arg, out, count * 4);
}

static int probe(amd *a, int fd, char *why, size_t whylen)
{
  int r;
  if ((r = xh_amdgpu_driver(fd, a->driver, a->version))) { snprintf(why, whylen, "DRM_IOCTL_VERSION: %s", strerror(-r)); return r; }
  struct xa_info_device *d = &a->dev;
  if ((r = info(fd, XA_INFO_DEV_INFO, NULL, d, sizeof *d))) { snprintf(why, whylen, "AMDGPU_INFO_DEV_INFO: %s", strerror(-r)); return r; }
  uint8_t *c = a->capset;
  const size_t g = XA_CAP_GPU_INFO;
  memset(c, 0, XA_CAP_SIZE);
  xa_put32(c, g + XA_GI_ASIC_ID, d->device_id);
  xa_put32(c, g + XA_GI_CHIP_REV, d->chip_rev);
  xa_put32(c, g + XA_GI_CHIP_EXTERNAL_REV, d->external_rev);
  xa_put32(c, g + XA_GI_FAMILY_ID, d->family);
  xa_put64(c, g + XA_GI_MAX_ENGINE_CLK, d->max_engine_clock);
  xa_put64(c, g + XA_GI_MAX_MEMORY_CLK, d->max_memory_clock);
  xa_put32(c, g + XA_GI_GPU_COUNTER_FREQ, d->gpu_counter_freq);
  xa_put32(c, g + XA_GI_ENABLED_RB_PIPES_MASK, d->enabled_rb_pipes_mask);
  xa_put32(c, g + XA_GI_RB_PIPES, d->num_rb_pipes);
  xa_put64(c, g + XA_GI_IDS_FLAGS, d->ids_flags);
  xa_put32(c, g + XA_GI_NUM_HW_GFX_CONTEXTS, d->num_hw_gfx_contexts);
  xa_put32(c, g + XA_GI_NUM_SHADER_ENGINES, d->num_shader_engines);
  xa_put32(c, g + XA_GI_NUM_SHADER_ARRAYS_PER_ENGINE, d->num_shader_arrays_per_engine);
  xa_put32(c, g + XA_GI_VRAM_TYPE, d->vram_type);
  xa_put32(c, g + XA_GI_VRAM_BIT_WIDTH, d->vram_bit_width);
  xa_put32(c, g + XA_GI_CE_RAM_SIZE, d->ce_ram_size);
  xa_put32(c, g + XA_GI_VCE_HARVEST_CONFIG, d->vce_harvest_config);
  xa_put32(c, g + XA_GI_PCI_REV_ID, d->pci_rev);
#define REG(off, n, inst, out, what) do { if ((r = reg(fd, off, n, inst, out))) { \
    snprintf(why, whylen, "AMDGPU_INFO_READ_MMR_REG %s: %s", what, strerror(-r)); return r; } } while (0)
  if (d->family < XA_FAMILY_AI) {
    for (uint32_t se = 0; se < d->num_shader_engines && se < 4; se++) {
      uint32_t inst = se | 0xffu << 8, v;
      REG(0x263d, 1, inst, &v, "CC_RB_BACKEND_DISABLE");
      xa_put32(c, g + XA_GI_BACKEND_DISABLE + se * 4, (v >> 16) & 0xff);
      REG(0xa0d4, 1, inst, &v, "PA_SC_RASTER_CONFIG");
      xa_put32(c, g + XA_GI_PA_SC_RASTER_CFG + se * 4, v);
      if (d->family >= XA_FAMILY_CI) {
        REG(0xa0d5, 1, inst, &v, "PA_SC_RASTER_CONFIG_1");
        xa_put32(c, g + XA_GI_PA_SC_RASTER_CFG1 + se * 4, v);
      }
    }
  }
  uint32_t gb;
  REG(0x263e, 1, 0xffffffffu, &gb, "GB_ADDR_CONFIG");
  xa_put32(c, g + XA_GI_GB_ADDR_CFG, gb);
  if (d->family < XA_FAMILY_AI) {
    uint32_t tiles[32], macros[16], v;
    REG(0x2644, 32, 0xffffffffu, tiles, "GB_TILE_MODE");
    for (unsigned k = 0; k < 32; k++) xa_put32(c, g + XA_GI_GB_TILE_MODE + k * 4, tiles[k]);
    if (d->family >= XA_FAMILY_CI) {
      REG(0x2664, 16, 0xffffffffu, macros, "GB_MACROTILE_MODE");
      for (unsigned k = 0; k < 16; k++) xa_put32(c, g + XA_GI_GB_MACRO_TILE_MODE + k * 4, macros[k]);
    }
    REG(0x9d8, 1, 0xffffffffu, &v, "MC_ARB_RAMCFG");
    xa_put32(c, g + XA_GI_MC_ARB_RAMCFG, v);
  }
#undef REG
  xa_put32(c, g + XA_GI_CU_ACTIVE_NUMBER, d->cu_active_number);
  xa_put32(c, g + XA_GI_CU_AO_MASK, d->cu_ao_mask);
  for (unsigned k = 0; k < 16; k++) xa_put32(c, g + XA_GI_CU_BITMAP + k * 4, d->cu_bitmap[k / 4][k % 4]);
  xa_put32(c, XA_CAP_VERSION_MAJOR, (uint32_t)a->version[0]);
  xa_put32(c, XA_CAP_VERSION_MINOR, (uint32_t)a->version[1]);
  xa_put32(c, XA_CAP_VERSION_PATCHLEVEL, (uint32_t)a->version[2]);
  xa_put32(c, XA_CAP_CONTEXT_TYPE, XA_CAP_CONTEXT_AMDGPU);
  xa_put32(c, XA_CAP_ADDRESS32_HI, address32_hi(d));
  xa_put32(c, XA_CAP_FLAGS, 0);              // has_vm_always_valid = 0 (the file's head)
  xa_put64(c, XA_CAP_SIZE_LOCAL, d->pte_fragment_size);   // libdrm's amdgpu_query_buffer_size_alignment
  xa_put64(c, XA_CAP_SIZE_REMOTE, d->gart_page_size);
  char marketing[XA_CAP_MARKETING_NAME_LEN];
  if (!strcmp(a->driver, "sgpu") || d->family == XA_FAMILY_XCLIPSE) snprintf(marketing, sizeof marketing, "Samsung Xclipse (%04x)", d->device_id);
  else snprintf(marketing, sizeof marketing, "AMD Radeon (%04x)", d->device_id);
  memcpy(c + XA_CAP_MARKETING_NAME, marketing, strlen(marketing));
  a->timelines = 0;
  for (uint32_t ip = 0; ip < XA_HW_IP_NUM; ip++) {
    struct xa_info_hw_ip hw = { 0 };
    const uint32_t arg[4] = { ip, 0, 0, 0 };
    a->rings[ip] = 0;
    if (info(fd, XA_INFO_HW_IP_INFO, arg, &hw, sizeof hw) || !hw.available_rings) continue;
    a->rings[ip] = (uint32_t)__builtin_popcount(hw.available_rings);
    a->timelines += a->rings[ip];
  }
  if (!a->timelines) { snprintf(why, whylen, "no IP has rings (AMDGPU_INFO_HW_IP_INFO)"); return -ENODEV; }
  return 0;
}

uint32_t xh_gpu3d_amdgpu_gfx_ring(xh_gpu3d *b)
{
  amd *a = b->opaque;
  uint32_t next = 1;
  for (uint32_t ip = 0; ip < XA_HW_IP_NUM; ip++) { if (ip == XA_HW_IP_GFX && a->rings[ip]) return next; next += a->rings[ip]; }
  return 0;
}

const struct xa_info_device *xh_gpu3d_amdgpu_device(xh_gpu3d *b) { return &((amd *)b->opaque)->dev; }

static void heaps(int fd, uint64_t out[3][3])
{
  struct xa_info_vram_gtt vg = { 0 };
  uint64_t u[3] = { 0, 0, 0 };
  info(fd, XA_INFO_VRAM_GTT, NULL, &vg, sizeof vg);
  info(fd, XA_INFO_VIS_VRAM_USAGE, NULL, &u[0], 8);
  info(fd, XA_INFO_VRAM_USAGE, NULL, &u[1], 8);
  info(fd, XA_INFO_GTT_USAGE, NULL, &u[2], 8);
  const uint64_t max = vg.vram_cpu_accessible_size;
  const uint64_t t[3] = { vg.vram_cpu_accessible_size, vg.vram_size, vg.gtt_size };
  for (int k = 0; k < 3; k++) { out[k][0] = t[k]; out[k][1] = u[k]; out[k][2] = max; }
}

// ---- guest pages: runs of the RAM split at its 2 MiB pieces, each piece registered once per context ----
static int runs_of(amd *a, const xh_gpu_entry *entries, unsigned n, run **out, unsigned *count, uint64_t *bytes)
{
  *out = NULL; *count = 0; *bytes = 0;
  if (!n) return -EINVAL;
  uint64_t total = 0, pieces = 0;
  for (unsigned i = 0; i < n; i++) {
    uint64_t addr = entries[i].addr, length = entries[i].length;
    if (!length || ((addr | length) & 0xfff) || addr < a->ram_phys || addr - a->ram_phys > a->ram_size ||
        length > a->ram_size - (addr - a->ram_phys)) return -EINVAL;
    total += length;
    pieces += (length >> USERPTR_SHIFT) + 2;
  }
  run *r = malloc(pieces * sizeof *r);
  if (!r) return -ENOMEM;
  unsigned k = 0;
  const uint64_t piece = 1ull << USERPTR_SHIFT;
  uint64_t jb = 0, js = 0;                   // the run being joined, as an offset in the RAM
  for (unsigned i = 0; i <= n; i++) {
    if (i < n && js && jb + js == entries[i].addr - a->ram_phys) { js += entries[i].length; continue; }
    for (uint64_t base = jb, size = js; size;) {
      uint64_t take = piece - (base & (piece - 1));
      if (take > size) take = size;
      r[k++] = (run){ .chunk = (uint32_t)(base >> USERPTR_SHIFT), .base = base & (piece - 1), .size = take };
      base += take; size -= take;
    }
    if (i < n) { jb = entries[i].addr - a->ram_phys; js = entries[i].length; }
  }
  *out = r; *count = k; *bytes = total;
  return 0;
}

static int import_pages(amd *a, context *c, const run *runs, unsigned n, obj *o)
{
  o->p = malloc((n ? n : 1) * sizeof *o->p);
  o->n = 0; o->size = 0;
  if (!o->p) return -ENOMEM;
  for (unsigned i = 0; i < n; i++) {
    uint32_t ch = runs[i].chunk;
    if (ch >= a->npieces) { free(o->p); o->p = NULL; return -EINVAL; }
    if (!c->ram[ch]) {
      uint64_t start = (uint64_t)ch << USERPTR_SHIFT, len = a->ram_size - start;
      if (len > 1ull << USERPTR_SHIFT) len = 1ull << USERPTR_SHIFT;
      int r = gem_userptr(c->fd, (uint64_t)(uintptr_t)(a->ram_host + start), len, &c->ram[ch]);
      if (r) { free(o->p); o->p = NULL; return r; }
      a->pieces++;
    }
    o->p[o->n++] = (piece){ .handle = c->ram[ch], .base = runs[i].base, .offset = o->size, .size = runs[i].size };
    o->size += runs[i].size;
  }
  return 0;
}

// The pieces are the context's (its DRM file frees them): a BO only drops its list.
static void obj_free(obj *o) { if (o) { free(o->p); free(o); } }
static void res_free(res *r) { if (r) { free(r->runs); free(r); } }

// ---- responses in the context's shmem ----
typedef struct { uint8_t *b; size_t len; } rsp_t;

static int rsp_new(amd *a, context *c, const uint8_t *req, size_t len, rsp_t *out)
{
  out->b = NULL;
  if (!c->has_shmem) return -ENOMEM;
  uint64_t room = c->shmem_size - XA_SHMEM_SIZE, off = xa_u32(req, 12);
  if (off > room || len > room - off) {
    ERR(a, "gpu: amdgpu: a response at %llu of %zu bytes is outside the shmem (%llu bytes)", (unsigned long long)off, len, (unsigned long long)room);
    return -ENOMEM;
  }
  if (!(out->b = calloc(1, len))) return -ENOMEM;
  out->len = len;
  xa_put32(out->b, 0, (uint32_t)len);
  return 0;
}
static void set_ret(rsp_t *r, int ret) { xa_put32(r->b, XA_RSP_RET, (uint32_t)ret); }

// At most the length the guest put there (read once), then the seqno.
static void respond(amd *a, context *c, const uint8_t *req, rsp_t *r)
{
  if (!c->has_shmem) return;
  if (r && r->b) {
    uint64_t at = c->shmem_off + XA_SHMEM_SIZE + xa_u32(req, 12);
    uint32_t *w = pool_word(a, at);
    size_t theirs = w ? __atomic_load_n(w, __ATOMIC_RELAXED) : 0, n = r->len < theirs ? r->len : theirs;
    uint8_t *p = pool_ptr(a, at, n);
    if (n >= 4 && p) { xa_put32(r->b, 0, (uint32_t)n); memcpy(p, r->b, n); }
  }
  uint32_t *seq = pool_word(a, c->shmem_off + XA_SHMEM_SEQNO);
  if (seq) __atomic_store_n(seq, xa_u32(req, 8), __ATOMIC_SEQ_CST);
}

static void async_error(amd *a, context *c)
{
  uint32_t *w = c->has_shmem ? pool_word(a, c->shmem_off + XA_SHMEM_ASYNC_ERROR) : NULL;
  if (w) __atomic_fetch_add(w, 1, __ATOMIC_SEQ_CST);
}

static bool amd_has(const context *c, uint32_t id) { for (unsigned i = 0; i < c->namd; i++) if (c->amd[i] == id) return true; return false; }

// ---- the commands ----
static int query_info(amd *a, context *c, const uint8_t *req, rsp_t *rsp)
{
  const size_t i = XA_QUERY_INFO_INFO;
  uint32_t size = xa_u32(req, i + 8), query = xa_u32(req, i + 12);
  if (size > QUERY_MAX) { ERR(a, "gpu: amdgpu: context %s: QUERY_INFO of %u bytes refused", c->name, size); return -EINVAL; }
  int r = rsp_new(a, c, req, XA_RSP + size, rsp);
  if (r) return r;
  const uint32_t arg[4] = { xa_u32(req, i + 16), xa_u32(req, i + 20), xa_u32(req, i + 24), xa_u32(req, i + 28) };
  r = info(c->fd, query, arg, rsp->b + XA_RSP, size);
  if (r < 0 && query == XA_INFO_MEMORY) {
    struct xa_info_vram_gtt vg;
    if (!info(c->fd, XA_INFO_VRAM_GTT, NULL, &vg, sizeof vg)) {
      uint64_t u[3] = { 0, 0, 0 };
      info(c->fd, XA_INFO_VRAM_USAGE, NULL, &u[0], 8);
      info(c->fd, XA_INFO_VIS_VRAM_USAGE, NULL, &u[1], 8);
      info(c->fd, XA_INFO_GTT_USAGE, NULL, &u[2], 8);
      uint64_t max = vg.vram_cpu_accessible_size;
      struct xa_memory_info m = {
        .vram = { vg.vram_size, vg.vram_size, u[0], max },
        .cpu_accessible_vram = { vg.vram_cpu_accessible_size, vg.vram_cpu_accessible_size, u[1], max },
        .gtt = { vg.gtt_size, vg.gtt_size, u[2], max },
      };
      memcpy(rsp->b + XA_RSP, &m, size < sizeof m ? size : sizeof m);
      r = 0;
    }
  }
  if (r < 0 && query != XA_INFO_HW_IP_INFO) say(a, 2, "gpu: amdgpu: context %s: AMDGPU_INFO 0x%x: %s", c->name, query, strerror(-r));
  set_ret(rsp, r);
  return 0;
}

static int gem_new_cmd(amd *a, context *c, const uint8_t *req)
{
  uint64_t blob_id = xa_u64(req, XA_GEM_NEW_BLOB_ID);
  gem_new g = { .alloc_size = xa_u64(req, XA_GEM_NEW_ALLOC_SIZE), .phys_alignment = xa_u64(req, XA_GEM_NEW_PHYS_ALIGNMENT),
                .heap = xa_u32(req, XA_GEM_NEW_PREFERRED_HEAP), .flags = xa_u64(req, XA_GEM_NEW_FLAGS) };
  const char *why = NULL;
  if (xa_u32(req, XA_GEM_NEW_PAD)) why = "its padding is not zero";
  else if (!blob_id || blob_id > UINT32_MAX || umap_get(&c->pending, (uint32_t)blob_id)) why = "its blob_id is 0, over 32 bits, or in use";
  else if (!g.alloc_size) why = "its size is 0";
  else if (c->pending.n >= PENDING_MAX) why = "too many GEM_NEWs without their blobs";
  if (why) {
    ERR(a, "gpu: amdgpu: context %s: GEM_NEW blob_id %llu refused: %s", c->name, (unsigned long long)blob_id, why);
    async_error(a, c);
    return -EINVAL;
  }
  gem_new *p = malloc(sizeof *p);
  if (!p) return -ENOMEM;
  *p = g;
  if (umap_put(&c->pending, (uint32_t)blob_id, p)) { free(p); return -ENOMEM; }
  return 0;
}

static int va_one(context *c, uint32_t handle, uint64_t va, uint64_t offset, uint64_t size, uint32_t op, uint32_t flags)
{
  struct xa_gem_va v = { .handle = handle, .operation = op, .flags = flags, .va_address = va, .offset_in_bo = offset, .map_size = size };
  return call(c->fd, XA_IOCTL_AMDGPU_GEM_VA, &v);
}

static int bo_va_op(amd *a, context *c, const uint8_t *req, rsp_t *rsp)
{
  int r = rsp_new(a, c, req, XA_RSP, rsp);
  if (r) return r;
  uint64_t va = xa_u64(req, XA_VA_OP_VA), size = xa_u64(req, XA_VA_OP_SIZE), flags = xa_u64(req, XA_VA_OP_FLAGS),
           flags2 = xa_u64(req, XA_VA_OP_FLAGS2), offset = xa_u64(req, XA_VA_OP_OFFSET);
  uint32_t id = xa_u32(req, XA_VA_OP_RES_ID), op = xa_u32(req, XA_VA_OP_OP);
  if (flags2 & ~XA_VA_OP_SPARSE_BO) { ERR(a, "gpu: amdgpu: context %s: BO_VA_OP flags2 0x%llx refused", c->name, (unsigned long long)flags2); return -EINVAL; }
  if (op != XA_VA_OP_MAP && op != XA_VA_OP_UNMAP && op != XA_VA_OP_CLEAR && op != XA_VA_OP_REPLACE) r = -EINVAL;
  else if (flags2 & XA_VA_OP_SPARSE_BO) r = va_one(c, 0, va, offset, size, op, (uint32_t)flags);
  else {
    obj *o = umap_get(&c->objects, id);
    if (!o) { ERR(a, "gpu: amdgpu: context %s: BO_VA_OP op %u of resource %u: no such BO here", c->name, op, id); return -EINVAL; }
    if (op == XA_VA_OP_CLEAR || ((uint32_t)flags & XA_VM_PAGE_PRT)) r = va_one(c, o->p[0].handle, va, offset, size, op, (uint32_t)flags);
    else if (!size || offset + size < offset || offset + size > o->size) r = -EINVAL;
    else {
      // One GEM_VA for each piece the range covers, at its place from `va`; a failed map takes back the ones before it.
      unsigned done = 0;
      for (unsigned k = 0; k < o->n && !r; k++) {
        const piece *p = &o->p[k];
        uint64_t s = offset > p->offset ? offset : p->offset, e = offset + size < p->offset + p->size ? offset + size : p->offset + p->size;
        if (s >= e) continue;
        r = va_one(c, p->handle, va + (s - offset), p->base + (s - p->offset), e - s, op, (uint32_t)flags);
        if (!r) done = k + 1;
      }
      if (r && op == XA_VA_OP_MAP) {
        for (unsigned k = 0; k < done; k++) {
          const piece *p = &o->p[k];
          uint64_t s = offset > p->offset ? offset : p->offset, e = offset + size < p->offset + p->size ? offset + size : p->offset + p->size;
          if (s < e) va_one(c, p->handle, va + (s - offset), p->base + (s - p->offset), e - s, XA_VA_OP_UNMAP, (uint32_t)flags);
        }
      }
    }
  }
  if (r) {
    async_error(a, c);
    ERR(a, "gpu: amdgpu: context %s: GEM_VA op %u of resource %u offset 0x%llx size 0x%llx at 0x%llx: %s", c->name, op, id,
        (unsigned long long)offset, (unsigned long long)size, (unsigned long long)va, strerror(-r));
  }
  set_ret(rsp, r);
  return 0;
}

static int cs_submit_now(amd *a, context *c, const uint8_t *req, size_t len)
{
  uint32_t ctx_id = xa_u32(req, XA_CS_CTX_ID), n = xa_u32(req, XA_CS_NUM_CHUNKS), ring_idx = xa_u32(req, XA_CS_RING_IDX);
#define BAD(fmt, ...) do { ERR(a, "gpu: amdgpu: context %s: CS_SUBMIT refused: " fmt, c->name, ##__VA_ARGS__); r = -EINVAL; goto out; } while (0)
  int r = 0;
  struct xa_cs_chunk *chunks = NULL;
  uint64_t **datas = NULL, *ptrs = NULL;
  struct xa_bo_list_entry *list = NULL;
  unsigned ndatas = 0, nchunks = 0, nlist = 0;
  umap seen = { 0 };
  struct xa_bo_list_in list_in = { 0 };
  struct xa_cs_chunk_fence fence = { 0 };
  bool have_list = false;
  if (n > XA_CS_MAX_NUM_CHUNKS) BAD("%u chunks (at most %u)", n, XA_CS_MAX_NUM_CHUNKS);
  if (!ring_idx || ring_idx > a->timelines) BAD("ring %u (1-%u)", ring_idx, a->timelines);
  if (!amd_has(c, ctx_id)) BAD("no amdgpu context %u", ctx_id);
  const size_t descs = XA_CS_PAYLOAD + (size_t)n * XA_CS_DESC;
  if (descs > len) BAD("%u descriptors past the request's %zu bytes", n, len);
  chunks = calloc(n + 1, sizeof *chunks);
  datas = calloc(n + 1, sizeof *datas);
  ptrs = calloc(n + 1, sizeof *ptrs);
  if (!chunks || !datas || !ptrs) { r = -ENOMEM; goto out; }
  for (uint32_t k = 0; k < n; k++) {
    size_t d = XA_CS_PAYLOAD + (size_t)k * XA_CS_DESC;
    uint32_t id = xa_u16(req, d);
    size_t dw = xa_u16(req, d + 2), off = xa_u32(req, d + 4), at = descs + off, size = dw * 4;
    if (at < descs || at + size < at || at + size > len) BAD("chunk %u at %zu of %zu bytes past the request's %zu", k, at, size, len);
    const uint8_t *data = req + at;
    if (id == XA_CHUNK_ID_BO_HANDLES) {
      if (at % 4 || have_list) BAD("a second or misaligned BO list");
      // Each resource's pieces, each handle once, with the highest priority asked.
      for (size_t e = 0; e + 8 <= size; e += 8) {
        uint32_t id2 = xa_u32(data, e), prio = xa_u32(data, e + 4);
        obj *o = umap_get(&c->objects, id2);
        if (!o) BAD("BO list: no resource %u", id2);
        for (unsigned p = 0; p < o->n; p++) {
          uintptr_t at1 = (uintptr_t)umap_get(&seen, o->p[p].handle);
          if (at1) { if (list[at1 - 1].bo_priority < prio) list[at1 - 1].bo_priority = prio; continue; }
          struct xa_bo_list_entry *more = realloc(list, (nlist + 1) * sizeof *list);
          if (!more || umap_put(&seen, o->p[p].handle, (void *)(uintptr_t)(nlist + 1))) { if (more) list = more; r = -ENOMEM; goto out; }
          list = more;
          list[nlist++] = (struct xa_bo_list_entry){ o->p[p].handle, prio };
        }
      }
      have_list = true;
      chunks[nchunks++] = (struct xa_cs_chunk){ .chunk_id = id };    // filled below
      continue;
    }
    if (id == XA_CHUNK_ID_FENCE) {
      if (size < 8 || at % 4) BAD("a fence chunk under 8 bytes");
      uint32_t id2 = xa_u32(data, 0);
      uint64_t offset = xa_u32(data, 4);
      if (offset % 8) BAD("user fence offset %llu is not a multiple of 8", (unsigned long long)offset);
      obj *o = umap_get(&c->objects, id2);
      const piece *hit = NULL;
      for (unsigned p = 0; o && p < o->n && !hit; p++) if (offset >= o->p[p].offset && offset + 8 <= o->p[p].offset + o->p[p].size) hit = &o->p[p];
      if (!hit) BAD("user fence: no resource %u or offset %llu outside it", id2, (unsigned long long)offset);
      uint64_t in = hit->base + (offset - hit->offset);
      if (in > UINT32_MAX) BAD("user fence offset %llu over 32 bits", (unsigned long long)in);
      fence = (struct xa_cs_chunk_fence){ hit->handle, (uint32_t)in };
      chunks[nchunks++] = (struct xa_cs_chunk){ .chunk_id = id, .length_dw = 2, .chunk_data = (uint64_t)(uintptr_t)&fence };
      continue;
    }
    if (id == XA_CHUNK_ID_DEPENDENCIES) { if (at % 8) BAD("misaligned dependencies"); }
    else if (id == XA_CHUNK_ID_IB) { if (dw != sizeof(struct xa_cs_chunk_ib) / 4 || at % 8) BAD("an IB chunk of %zu words", dw); }
    else BAD("chunk id %u", id);
    uint64_t *w = calloc((size + 7) / 8 + 1, 8);
    if (!w) { r = -ENOMEM; goto out; }
    memcpy(w, data, size);
    datas[ndatas++] = w;
    chunks[nchunks++] = (struct xa_cs_chunk){ .chunk_id = id, .length_dw = (uint32_t)dw, .chunk_data = (uint64_t)(uintptr_t)w };
  }
  if (have_list) list_in = (struct xa_bo_list_in){ .operation = ~0u, .list_handle = ~0u, .bo_number = nlist, .bo_info_size = 8,
                                                 .bo_info_ptr = (uint64_t)(uintptr_t)list };
  for (unsigned k = 0; k < nchunks; k++)
    if (chunks[k].chunk_id == XA_CHUNK_ID_BO_HANDLES) { chunks[k].length_dw = sizeof list_in / 4; chunks[k].chunk_data = (uint64_t)(uintptr_t)&list_in; }
  // The ring's syncobj takes the submission's fence; submit_fence exports it.
  ring *rg = &c->rings[ring_idx - 1];
  if (!rg->syncobj) {
    struct xa_syncobj s = { 0 };
    if ((r = call(c->fd, XA_IOCTL_SYNCOBJ_CREATE, &s))) goto out;
    rg->syncobj = s.handle;
  }
  struct xa_cs_chunk_sem sem = { rg->syncobj };
  chunks[nchunks++] = (struct xa_cs_chunk){ .chunk_id = XA_CHUNK_ID_SYNCOBJ_OUT, .length_dw = 1, .chunk_data = (uint64_t)(uintptr_t)&sem };
  for (unsigned k = 0; k < nchunks; k++) ptrs[k] = (uint64_t)(uintptr_t)&chunks[k];
  struct xa_cs cs = { .ctx_id = ctx_id, .num_chunks = nchunks, .chunks = (uint64_t)(uintptr_t)ptrs };
  r = call(c->fd, XA_IOCTL_AMDGPU_CS, &cs);
  if (r) ERR(a, "gpu: amdgpu: context %s: the submission failed: %s (ring %u, %u chunks, %u BOs)", c->name, strerror(-r), ring_idx, nchunks, nlist);
  else rg->fresh = true;
out:
#undef BAD
  for (unsigned k = 0; k < ndatas; k++) free(datas[k]);
  free(datas); free(chunks); free(ptrs); free(list);
  umap_free(&seen);
  return r;
}

static int cs_submit(amd *a, context *c, const uint8_t *req, size_t len, rsp_t *rsp)
{
  int r = rsp_new(a, c, req, XA_RSP, rsp);
  if (r) return r;
  uint64_t start = now_us();
  r = cs_submit_now(a, c, req, len);
  uint64_t took = now_us() - start;
  a->cs_n++; a->cs_sum += took; if (took > a->cs_max) a->cs_max = took;
  if (r) { async_error(a, c); return r; }
  return 0;
}

static int set_metadata(amd *a, context *c, const uint8_t *req, size_t len, rsp_t *rsp)
{
  int r = rsp_new(a, c, req, XA_RSP, rsp);
  if (r) return r;
  uint32_t id = xa_u32(req, XA_MD_RES_ID), size = xa_u32(req, XA_MD_SIZE);
  obj *o = umap_get(&c->objects, id);
  if (!o) { ERR(a, "gpu: amdgpu: context %s: SET_METADATA of resource %u: no such BO here", c->name, id); return -EINVAL; }
  if (size > 256 || XA_MD_DATA + (size_t)size > len) return -EINVAL;
  metadata md = { .flags = xa_u64(req, XA_MD_FLAGS), .tiling = xa_u64(req, XA_MD_TILING), .size = size };
  memcpy(md.data, req + XA_MD_DATA, size);
  for (unsigned k = 0; k < o->n && !r; k++) {
    struct xa_gem_metadata m = { .handle = o->p[k].handle, .op = XA_GEM_METADATA_OP_SET_METADATA, .flags = md.flags,
                                 .tiling_info = md.tiling, .data_size_bytes = size };
    memcpy(m.data, md.data, size);
    r = call(c->fd, XA_IOCTL_AMDGPU_GEM_METADATA, &m);
  }
  res *rs = umap_get(&a->res, id);
  if (rs) { rs->md = md; rs->has_md = true; }
  set_ret(rsp, r);
  return 0;
}

static int bo_query_info(amd *a, context *c, const uint8_t *req, rsp_t *rsp)
{
  int r = rsp_new(a, c, req, XA_BQ_RSP_SIZE, rsp);
  if (r) return r;
  if (xa_u32(req, XA_BQ_PAD)) return -EINVAL;
  uint32_t id = xa_u32(req, XA_BQ_RES_ID);
  res *rs = umap_get(&a->res, id);
  if (!umap_get(&c->objects, id) || !rs) {
    ERR(a, "gpu: amdgpu: context %s: BO_QUERY_INFO of resource %u: no such BO here", c->name, id);
    set_ret(rsp, -EINVAL);
    return 0;
  }
  // A blob with no GEM_NEW (a display surface): guest pages, the GTT of a UMA GPU.
  gem_new g = rs->has_gem ? rs->gem : (gem_new){ .alloc_size = rs->size, .phys_alignment = 4096, .heap = XA_GEM_DOMAIN_GTT };
  uint8_t *b = rsp->b;
  xa_put64(b, XA_BQ_RSP_ALLOC_SIZE, g.alloc_size);
  xa_put64(b, XA_BQ_RSP_PHYS_ALIGNMENT, g.phys_alignment);
  xa_put32(b, XA_BQ_RSP_PREFERRED_HEAP, g.heap);
  xa_put64(b, XA_BQ_RSP_ALLOC_FLAGS, g.flags);
  if (rs->has_md) {
    xa_put64(b, XA_BQ_RSP_MD_FLAGS, rs->md.flags);
    xa_put64(b, XA_BQ_RSP_MD_TILING, rs->md.tiling);
    xa_put32(b, XA_BQ_RSP_MD_SIZE, rs->md.size);
    memcpy(b + XA_BQ_RSP_MD_DATA, rs->md.data, rs->md.size);
  }
  return 0;
}

static int create_ctx(amd *a, context *c, const uint8_t *req, rsp_t *rsp)
{
  int r = rsp_new(a, c, req, XA_CTX_RSP_SIZE, rsp);
  if (r) return r;
  uint32_t flags = xa_u32(req, XA_CTX_FLAGS);
  if (flags & ~(uint32_t)XA_CTX_DESTROY) return -EINVAL;
  if (!(flags & XA_CTX_DESTROY)) {
    if (c->namd == c->roomamd) {
      unsigned room = c->roomamd ? c->roomamd * 2 : 4;
      uint32_t *more = realloc(c->amd, room * sizeof *more);
      if (!more) return -ENOMEM;
      c->amd = more; c->roomamd = room;
    }
    struct xa_ctx x = { .op = XA_CTX_OP_ALLOC_CTX, .priority = (int32_t)xa_u32(req, XA_CTX_PRIORITY) };
    r = call(c->fd, XA_IOCTL_AMDGPU_CTX, &x);
    set_ret(rsp, r);
    if (r) { ERR(a, "gpu: amdgpu: context %s: an amdgpu context (priority %d): %s", c->name, (int32_t)xa_u32(req, XA_CTX_PRIORITY), strerror(-r)); return 0; }
    xa_put32(rsp->b, XA_CTX_RSP_ID, x.op);   // out.alloc.ctx_id is the union's first word
    c->amd[c->namd++] = x.op;
  } else {
    uint32_t id = xa_u32(req, XA_CTX_PRIORITY);
    unsigned i = 0;
    while (i < c->namd && c->amd[i] != id) i++;
    if (i < c->namd) {
      c->amd[i] = c->amd[--c->namd];
      struct xa_ctx x = { .op = XA_CTX_OP_FREE_CTX, .ctx_id = id };
      call(c->fd, XA_IOCTL_AMDGPU_CTX, &x);
    } else ERR(a, "gpu: amdgpu: context %s: no amdgpu context %u to free", c->name, id);
  }
  return 0;
}

static int reserve_vmid(amd *a, context *c, const uint8_t *req, rsp_t *rsp)
{
  int r = rsp_new(a, c, req, XA_RSP, rsp);
  if (r) return r;
  uint64_t flags = xa_u64(req, XA_VMID_FLAGS);
  if (flags & ~XA_VMID_UNRESERVE) return -EINVAL;
  struct xa_vm v = { .op = (flags & XA_VMID_UNRESERVE) ? XA_VM_OP_UNRESERVE_VMID : XA_VM_OP_RESERVE_VMID };
  set_ret(rsp, call(c->fd, XA_IOCTL_AMDGPU_VM, &v));
  return 0;
}

static int set_pstate(amd *a, context *c, const uint8_t *req, rsp_t *rsp)
{
  int r = rsp_new(a, c, req, XA_PSTATE_RSP_SIZE, rsp);
  if (r) return r;
  uint32_t id = xa_u32(req, XA_PSTATE_CTX_ID), op = xa_u32(req, XA_PSTATE_OP), flags = xa_u32(req, XA_PSTATE_FLAGS);
  if (xa_u32(req, XA_PSTATE_PAD) || !amd_has(c, id)) return -EINVAL;
  if (op != XA_CTX_OP_GET_STABLE_PSTATE && op != XA_CTX_OP_SET_STABLE_PSTATE) { set_ret(rsp, -EINVAL); return 0; }
  struct xa_ctx x = { .op = op, .flags = flags, .ctx_id = id };
  r = call(c->fd, XA_IOCTL_AMDGPU_CTX, &x);
  set_ret(rsp, r);
  if (!r) xa_put32(rsp->b, XA_RSP, x.op);    // out.pstate.flags is the union's first word
  return 0;
}

static int query_fence(amd *a, context *c, const uint8_t *req, rsp_t *rsp)
{
  int r = rsp_new(a, c, req, XA_QF_RSP_SIZE, rsp);
  if (r) return r;
  uint32_t id = xa_u32(req, XA_QF_CTX_ID);
  if (!amd_has(c, id)) return -EINVAL;
  uint32_t ip = xa_u32(req, XA_QF_IP_TYPE), inst = xa_u32(req, XA_QF_IP_INSTANCE), rg = xa_u32(req, XA_QF_RING);
  uint64_t fence = xa_u64(req, XA_QF_FENCE), timeout = xa_u64(req, XA_QF_TIMEOUT), flags = xa_u64(req, XA_QF_FLAGS);
  // libdrm's amdgpu_cs_query_fence_status and amdgpu_ioctl_wait_cs.
  if (ip >= XA_HW_IP_NUM || rg >= XA_CS_MAX_RINGS) { set_ret(rsp, -EINVAL); return 0; }
  if (!fence) { xa_put32(rsp->b, XA_RSP, 1); return 0; }
  uint64_t deadline = timeout;
  if (!(flags & XA_QUERY_FENCE_TIMEOUT_IS_ABSOLUTE) && timeout != XA_TIMEOUT_INFINITE) {
    uint64_t now = now_ns();
    deadline = timeout + now < timeout ? XA_TIMEOUT_INFINITE : timeout + now;
  }
  struct xa_wait_cs w = { .handle = fence, .timeout = deadline, .ip_type = ip, .ip_instance = inst, .ring = rg, .ctx_id = id };
  r = call(c->fd, XA_IOCTL_AMDGPU_WAIT_CS, &w);
  set_ret(rsp, r);
  if (!r && !w.handle) xa_put32(rsp->b, XA_RSP, 1);   // out.status 0: done
  return 0;
}

static int dispatch(amd *a, context *c, uint32_t cmd, const uint8_t *req, size_t len, rsp_t *rsp)
{
  switch (cmd) {
  case XA_CCMD_QUERY_INFO: return query_info(a, c, req, rsp);
  case XA_CCMD_GEM_NEW: return gem_new_cmd(a, c, req);
  case XA_CCMD_BO_VA_OP: return bo_va_op(a, c, req, rsp);
  case XA_CCMD_CS_SUBMIT: return cs_submit(a, c, req, len, rsp);
  case XA_CCMD_SET_METADATA: return set_metadata(a, c, req, len, rsp);
  case XA_CCMD_BO_QUERY_INFO: return bo_query_info(a, c, req, rsp);
  case XA_CCMD_CREATE_CTX: return create_ctx(a, c, req, rsp);
  case XA_CCMD_RESERVE_VMID: return reserve_vmid(a, c, req, rsp);
  case XA_CCMD_SET_PSTATE: return set_pstate(a, c, req, rsp);
  case XA_CCMD_CS_QUERY_FENCE_STATUS: return query_fence(a, c, req, rsp);
  default: return -EINVAL;
  }
}

static void report(amd *a)
{
  uint64_t now = now_us();
  if (!a->since) { a->since = now; return; }
  if (now - a->since < 10000000u) return;
  uint64_t retired = __atomic_load_n(&a->retired, __ATOMIC_RELAXED);
  uint64_t sum = __atomic_exchange_n(&a->retired_sum_us, 0, __ATOMIC_RELAXED), max = __atomic_exchange_n(&a->retired_max_us, 0, __ATOMIC_RELAXED);
  uint64_t n = retired - a->retired_said;
  if (a->cs_n || n || a->blob_n)
    say(a, 1, "gpu: %llu s host: amdgpu fences %llu, fence->retired mean %llu us max %llu us; submissions %llu, mean %llu us max %llu us; "
        "blobs made %llu, mean %llu us max %llu us (%llu pieces registered)",
        (unsigned long long)((now - a->since) / 1000000u), (unsigned long long)n, (unsigned long long)(n ? sum / n : 0), (unsigned long long)max,
        (unsigned long long)a->cs_n, (unsigned long long)(a->cs_n ? a->cs_sum / a->cs_n : 0), (unsigned long long)a->cs_max,
        (unsigned long long)a->blob_n, (unsigned long long)(a->blob_n ? a->blob_sum / a->blob_n : 0), (unsigned long long)a->blob_max,
        (unsigned long long)a->pieces);
  a->cs_n = a->cs_sum = a->cs_max = a->blob_n = a->blob_sum = a->blob_max = a->pieces = 0;
  a->retired_said = retired;
  a->since = now;
}

// ---- xh_gpu3d ----
static unsigned capset_count(xh_gpu3d *b) { (void)b; return 1; }

static bool capset_info(xh_gpu3d *b, unsigned index, uint32_t *id, uint32_t *version, uint32_t *size)
{
  (void)b;
  if (index) return false;
  *id = XH_GPU_CAPSET_DRM; *version = 0; *size = XA_CAP_SIZE;
  return true;
}

static size_t capset(xh_gpu3d *b, uint32_t id, uint32_t version, void *out, size_t max)
{
  (void)version;
  amd *a = b->opaque;
  if (id != XH_GPU_CAPSET_DRM || max < XA_CAP_SIZE) return 0;
  memcpy(out, a->capset, XA_CAP_SIZE);
  return XA_CAP_SIZE;
}

static void context_free(context *c)
{
  UMAP_EACH(&c->objects, i) obj_free(c->objects.v[i]);
  UMAP_EACH(&c->pending, i) free(c->pending.v[i]);
  umap_free(&c->objects); umap_free(&c->pending);
  if (c->fd >= 0) close(c->fd);              // its GEM handles, amdgpu contexts, syncobjs and VM go with it
  free(c->amd); free(c->rings); free(c->ram); free(c);
}

static int ctx_create(xh_gpu3d *b, uint32_t id, uint32_t cap, const char *name, size_t name_length)
{
  amd *a = b->opaque;
  if (cap != XH_GPU_CAPSET_DRM) return -EINVAL;
  pthread_mutex_lock(&a->st);
  int r = 0;
  context *c = NULL;
  if (umap_get(&a->ctx, id)) { r = -EEXIST; goto out; }
  if (!(c = calloc(1, sizeof *c)) || !(c->rings = calloc(a->timelines, sizeof *c->rings)) || !(c->ram = calloc(a->npieces, sizeof *c->ram))) {
    r = -ENOMEM; goto out;
  }
  // Each context its own DRM file and GPU VM (amdgpu_renderer_create: no device sharing).
  if ((c->fd = sys->open(a->node)) < 0) { r = -errno; ERR(a, "gpu: amdgpu: context %u: %s: %s", id, a->node, strerror(errno)); goto out; }
  size_t n = name_length < sizeof c->name - 1 ? name_length : sizeof c->name - 1;
  memcpy(c->name, name, n);
  c->name[n] = 0;
  if ((r = umap_put(&a->ctx, id, c))) goto out;
  unsigned k = ++a->context_lines;
  if (k <= 400 || k % 100 == 0) say(a, 1, "gpu: context %u %s: amdgpu, its own GPU VM on %s, %u rings", id, c->name, a->node, a->timelines);
  c = NULL;
out:
  if (c) { if (!c->rings || !c->ram) c->fd = -1; context_free(c); }
  pthread_mutex_unlock(&a->st);
  return r;
}

static void ctx_destroy(xh_gpu3d *b, uint32_t id)
{
  amd *a = b->opaque;
  pthread_mutex_lock(&a->st);
  context *c = umap_del(&a->ctx, id);
  pthread_mutex_unlock(&a->st);
  if (!c) return;
  fence_forget(a, id);
  context_free(c);
}

static int submit(xh_gpu3d *b, uint32_t id, const void *commands, size_t size)
{
  amd *a = b->opaque;
  const uint8_t *cmds = commands;
  int r = 0;
  pthread_mutex_lock(&a->st);
  context *c = umap_get(&a->ctx, id);
  if (!c) { pthread_mutex_unlock(&a->st); return -EINVAL; }
  size_t at = 0;
  while (size - at >= XA_HDR) {
    const uint8_t *h = cmds + at;
    uint32_t cmd = xa_u32(h, 0), rsp_off = xa_u32(h, 12);
    size_t len = xa_u32(h, 4);
    if (len > size - at || len < XA_HDR || len % 8 || rsp_off % 8) {
      ERR(a, "gpu: amdgpu: context %u: a command of %zu bytes (rsp_off %u) in %zu left", id, len, rsp_off, size - at);
      r = -EINVAL; break;
    }
    if (cmd >= XA_CCMD_COUNT || !xa_req_size[cmd]) { ERR(a, "gpu: amdgpu: context %u: unknown command %u", id, cmd); r = -EINVAL; break; }
    // A copy (the guest may change its own while this runs), zero-extended to the request's size.
    size_t need = len > xa_req_size[cmd] ? len : xa_req_size[cmd];
    uint8_t *req = calloc(1, need);
    if (!req) { r = -ENOMEM; break; }
    memcpy(req, h, len);
    rsp_t rsp = { 0 };
    r = dispatch(a, c, cmd, req, len, &rsp);
    if (!r) respond(a, c, req, &rsp);
    else say(a, 2, "gpu: amdgpu: context %u: %s failed: %s", id, xa_ccmd_name[cmd], strerror(-r));
    free(rsp.b);
    free(req);
    if (r) break;
    at += len;
  }
  if (!r && at != size) { ERR(a, "gpu: amdgpu: context %u: %zu bytes after the last command", id, size - at); r = -EINVAL; }
  if (!r) report(a);
  pthread_mutex_unlock(&a->st);
  return r;
}

static int submit_fence(xh_gpu3d *b, uint32_t id, uint32_t rg, uint64_t fence)
{
  amd *a = b->opaque;
  int fd = -1;
  pthread_mutex_lock(&a->st);
  context *c = umap_get(&a->ctx, id);
  if (!c || rg > a->timelines) { pthread_mutex_unlock(&a->st); return -EINVAL; }
  if (rg) {                                  // ring 0: the guest's CPU timeline, done by now
    ring *q = &c->rings[rg - 1];
    if (q->fresh) {
      q->fresh = false;
      struct xa_syncobj_handle h = { .handle = q->syncobj, .flags = XA_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE, .fd = -1 };
      int r = call(c->fd, XA_IOCTL_SYNCOBJ_HANDLE_TO_FD, &h);
      if (!r && h.fd >= 0) fd = h.fd;
      else ERR(a, "gpu: amdgpu: context %u: ring %u's fence as a sync_file: %s", id, rg, strerror(r ? -r : EBADF));
    }
  }
  pthread_mutex_unlock(&a->st);
  fence_add(a, id, rg, fence, fd);
  return 0;
}

static int create_blob_now(amd *a, uint32_t id, uint32_t rid, uint32_t mem, uint32_t flags, uint64_t blob_id, uint64_t size,
                           const xh_gpu_entry *entries, unsigned nentries)
{
  if (!rid || umap_get(&a->res, rid)) return -EINVAL;
#define REFUSE(why) do { ERR(a, "gpu: amdgpu: blob %u of context %u refused: %s (mem %u, blob_id %llu, %llu bytes)", rid, id, why, mem, \
                             (unsigned long long)blob_id, (unsigned long long)size); return -EINVAL; } while (0)
  res *rs = calloc(1, sizeof *rs);
  if (!rs) return -ENOMEM;
  rs->size = size;
  int r = 0;
  if (mem == XH_GPU_BLOB_HOST3D) {
    context *c = umap_get(&a->ctx, id);
    if (!c) { free(rs); return -EINVAL; }
    if (blob_id) { free(rs); REFUSE("a host blob other than the shmem (the host allocates no BO)"); }
    if (flags != XH_GPU_BLOB_FLAG_MAPPABLE || c->has_shmem || size < XA_SHMEM_SIZE || size > UINT32_MAX) { free(rs); REFUSE("a second shmem, or not MAPPABLE alone, or its size"); }
    uint64_t off;
    if ((r = pool_alloc(a, size, &off))) { free(rs); return r; }
    // The range was another context's: zeroed, then the header (drm_context_get_shmem_blob).
    uint8_t *p = pool_ptr(a, off, size);
    memset(p, 0, size);
    xa_put32(p, XA_SHMEM_RSP_MEM_OFFSET, XA_SHMEM_SIZE);
    uint64_t h[3][3];
    heaps(c->fd, h);
    const size_t at[3] = { XA_SHMEM_VIS_VRAM, XA_SHMEM_VRAM, XA_SHMEM_GTT };
    for (int k = 0; k < 3; k++) for (int j = 0; j < 3; j++) xa_put64(p, at[k] + (size_t)j * 8, h[k][j]);
    rs->shmem = true; rs->off = off;
    if ((r = umap_put(&a->res, rid, rs))) { pool_release(a, off, size); free(rs); return r; }
    c->has_shmem = true; c->shmem_res = rid; c->shmem_off = off; c->shmem_size = size;
    return 0;
  }
  if (mem == XH_GPU_BLOB_HOST3D_GUEST) {
    context *c = umap_get(&a->ctx, id);
    if (!c) { free(rs); return -EINVAL; }
    if (!blob_id || blob_id > UINT32_MAX) { free(rs); REFUSE("blob_id 0 or over 32 bits"); }
    gem_new *g = umap_get(&c->pending, (uint32_t)blob_id);
    if (!g) { free(rs); REFUSE("no GEM_NEW with this blob_id"); }
    if (g->alloc_size != size) { free(rs); ERR(a, "gpu: amdgpu: blob %u of context %u refused: its GEM_NEW asked for %llu bytes, the blob is %llu", rid, id,
                                              (unsigned long long)g->alloc_size, (unsigned long long)size); return -EINVAL; }
    uint64_t bytes;
    if ((r = runs_of(a, entries, nentries, &rs->runs, &rs->nruns, &bytes))) {
      ERR(a, "gpu: amdgpu: guest pages over %u segments of a %llu byte blob: %s", nentries, (unsigned long long)size, strerror(-r));
      res_free(rs); return r;
    }
    obj *o = calloc(1, sizeof *o);
    if (!o) { res_free(rs); return -ENOMEM; }
    if ((r = import_pages(a, c, rs->runs, rs->nruns, o))) {
      ERR(a, "gpu: amdgpu: context %s: GEM_USERPTR of blob %u: %s", c->name, rid, strerror(-r));
      free(o); res_free(rs); return r;
    }
    rs->has_gem = true; rs->gem = *g;
    if ((r = umap_put(&c->objects, rid, o))) { obj_free(o); res_free(rs); return r; }
    if ((r = umap_put(&a->res, rid, rs))) { obj_free(umap_del(&c->objects, rid)); res_free(rs); return r; }
    free(umap_del(&c->pending, (uint32_t)blob_id));
    return 0;
  }
  if (mem == XH_GPU_BLOB_GUEST) {
    // A display surface (ctx 0): known, registered when a context attaches it.
    uint64_t bytes;
    if ((r = runs_of(a, entries, nentries, &rs->runs, &rs->nruns, &bytes)) || (r = umap_put(&a->res, rid, rs))) { res_free(rs); return r; }
    return 0;
  }
#undef REFUSE
  free(rs);
  return -EINVAL;
}

static int create_blob(xh_gpu3d *b, uint32_t ctx, uint32_t rid, uint32_t blob_mem, uint32_t flags, uint64_t blob_id, uint64_t size,
                       const xh_gpu_entry *entries, unsigned nentries)
{
  amd *a = b->opaque;
  uint64_t start = now_us();
  pthread_mutex_lock(&a->st);
  int r = create_blob_now(a, ctx, rid, blob_mem, flags, blob_id, size, entries, nentries);
  uint64_t took = now_us() - start;
  a->blob_n++; a->blob_sum += took; if (took > a->blob_max) a->blob_max = took;
  pthread_mutex_unlock(&a->st);
  return r;
}

static int map_blob(xh_gpu3d *b, uint32_t rid, uint64_t *pool_offset, uint32_t *map_info)
{
  amd *a = b->opaque;
  pthread_mutex_lock(&a->st);
  res *rs = umap_get(&a->res, rid);
  int r = rs && rs->shmem ? 0 : -EINVAL;
  if (!r) { *pool_offset = rs->off; *map_info = XH_GPU_MAP_CACHE_CACHED; }
  pthread_mutex_unlock(&a->st);
  return r;
}

static int attach(xh_gpu3d *b, uint32_t ctx, uint32_t rid, bool on)
{
  amd *a = b->opaque;
  int r = 0;
  pthread_mutex_lock(&a->st);
  context *c = umap_get(&a->ctx, ctx);
  res *rs = umap_get(&a->res, rid);
  if (!c || !rs) r = -EINVAL;
  else if (rs->shmem) r = 0;                 // a shmem: nothing to register
  else if (!on) obj_free(umap_del(&c->objects, rid));
  else if (!umap_get(&c->objects, rid)) {
    obj *o = calloc(1, sizeof *o);
    if (!o) r = -ENOMEM;
    else if ((r = import_pages(a, c, rs->runs, rs->nruns, o))) { ERR(a, "gpu: amdgpu: context %s: GEM_USERPTR of resource %u: %s", c->name, rid, strerror(-r)); free(o); }
    else if ((r = umap_put(&c->objects, rid, o))) obj_free(o);
  }
  pthread_mutex_unlock(&a->st);
  return r;
}

static void unref(xh_gpu3d *b, uint32_t rid)
{
  amd *a = b->opaque;
  pthread_mutex_lock(&a->st);
  res *rs = umap_del(&a->res, rid);
  if (rs) {
    UMAP_EACH(&a->ctx, i) {
      context *c = a->ctx.v[i];
      obj_free(umap_del(&c->objects, rid));
      if (c->has_shmem && c->shmem_res == rid) c->has_shmem = false;
    }
    if (rs->shmem) pool_release(a, rs->off, rs->size);
    res_free(rs);
  }
  pthread_mutex_unlock(&a->st);
}

// ---- opening ----
int xh_amdgpu_node_check(const char *node, char *what, size_t whatlen)
{
  int fd = sys->open(node);
  if (fd < 0) { snprintf(what, whatlen, "%s: %s", node, strerror(errno)); return -1; }
  char name[64]; int v[3];
  int r = xh_amdgpu_driver(fd, name, v);
  close(fd);
  if (r) { snprintf(what, whatlen, "%s: DRM_IOCTL_VERSION: %s", node, strerror(-r)); return -1; }
  if (!xh_amdgpu_driver_ok(name)) { snprintf(what, whatlen, "%s is the %s driver, not amdgpu", node, name); return -1; }
  snprintf(what, whatlen, "%s %d.%d.%d", name, v[0], v[1], v[2]);
  return 0;
}

xh_gpu3d *xh_gpu3d_amdgpu_open(const char *node, uint64_t ram_phys, uint64_t ram_size, void *pool_host, uint64_t pool_pa,
                               uint64_t pool_size, xh_gpu3d_log log, const char **why)
{
  static char reason[256];
  *why = reason;
  if (!node || !*node) node = XH_AMDGPU_NODE;
  if (pool_pa < ram_phys || pool_size > ram_size || pool_pa - ram_phys > ram_size - pool_size || pool_size <= POOL_GUARD || !pool_host) {
    snprintf(reason, sizeof reason, "the pool must lie in the RAM, be mapped and be larger than 2 MiB");
    return NULL;
  }
  if (xh_gpu3d_pages_setting() == XH_GPU_PAGES_UDMABUF) {
    snprintf(reason, sizeof reason, "gpu-pages=udmabuf: the amdgpu renderer takes guest pages by address only (AMDGPU_GEM_USERPTR)");
    return NULL;
  }
  amd *a = calloc(1, sizeof *a);
  if (!a) { snprintf(reason, sizeof reason, "no memory"); return NULL; }
  snprintf(a->node, sizeof a->node, "%s", node);
  a->log = log;
  a->wake = -1;
  int fd = sys->open(node);
  if (fd < 0) { snprintf(reason, sizeof reason, "%s: %s", node, strerror(errno)); free(a); return NULL; }
  int r = probe(a, fd, reason, sizeof reason);
  close(fd);
  if (r) { free(a); return NULL; }
  if (!xh_amdgpu_driver_ok(a->driver)) { snprintf(reason, sizeof reason, "%s is the %s driver, not amdgpu", node, a->driver); free(a); return NULL; }
  a->ram_phys = ram_phys; a->ram_size = ram_size;
  a->ram_host = (uint8_t *)pool_host - (pool_pa - ram_phys);
  if ((uintptr_t)a->ram_host & 0xfff) { snprintf(reason, sizeof reason, "the RAM's mapping is not page aligned"); free(a); return NULL; }
  a->npieces = (unsigned)((ram_size + (1ull << USERPTR_SHIFT) - 1) >> USERPTR_SHIFT);
  a->pool_host = pool_host; a->pool_size = pool_size;
  pool_release(a, POOL_GUARD, pool_size - POOL_GUARD);
  if (!a->npool) { snprintf(reason, sizeof reason, "no memory"); free(a); return NULL; }
  pthread_mutex_init(&a->st, NULL);
  pthread_mutex_init(&a->fl, NULL);
  if ((a->wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) < 0) { snprintf(reason, sizeof reason, "eventfd: %s", strerror(errno)); free(a->pool_free); free(a); return NULL; }
  if ((r = pthread_create(&a->thread, NULL, waiter, a))) {
    snprintf(reason, sizeof reason, "the fence thread: %s", strerror(r));
    close(a->wake); free(a->pool_free); free(a); return NULL;
  }
  a->b = (xh_gpu3d){ .opaque = a, .capset_count = capset_count, .capset_info = capset_info, .capset = capset, .ctx_create = ctx_create,
                     .ctx_destroy = ctx_destroy, .submit = submit, .submit_fence = submit_fence, .create_blob = create_blob,
                     .map_blob = map_blob, .attach = attach, .unref = unref };
  xh_gpu3d_pages_set_used(XH_GPU_PAGES_ADDR);
  char rings[160] = "";
  for (unsigned ip = 0, at = 0; ip < XA_HW_IP_NUM; ip++)
    if (a->rings[ip] && at < sizeof rings) at += (unsigned)snprintf(rings + at, sizeof rings - at, "%s%sx%u", at ? " " : "", ip_name(ip), a->rings[ip]);
  const struct xa_info_device *d = &a->dev;
  say(a, 1, "gpu: amdgpu on %s: %s %d.%d.%d, device 0x%04x rev 0x%02x ext_rev 0x%02x family %u, GPU addresses 0x%llx-0x%llx "
      "(high 0x%llx-0x%llx), GB_ADDR_CONFIG 0x%08x, rings %s (%u virtio rings); pool %llu MiB; guest pages registered from the RAM's "
      "mapping with AMDGPU_GEM_USERPTR, %u KiB pieces, each once per context",
      a->node, a->driver, a->version[0], a->version[1], a->version[2], d->device_id, d->pci_rev, d->external_rev, d->family,
      (unsigned long long)d->virtual_address_offset, (unsigned long long)d->virtual_address_max, (unsigned long long)d->high_va_offset,
      (unsigned long long)d->high_va_max, xa_u32(a->capset, XA_CAP_GPU_INFO + XA_GI_GB_ADDR_CFG), rings, a->timelines,
      (unsigned long long)(pool_size >> 20), (1u << USERPTR_SHIFT) >> 10);
  return &a->b;
}

void xh_gpu3d_amdgpu_close(xh_gpu3d *b)
{
  if (!b) return;
  amd *a = b->opaque;
  pthread_mutex_lock(&a->fl);
  a->stop = true;
  pthread_mutex_unlock(&a->fl);
  kick(a);
  pthread_join(a->thread, NULL);
  UMAP_EACH(&a->ctx, i) context_free(a->ctx.v[i]);
  UMAP_EACH(&a->res, i) res_free(a->res.v[i]);
  umap_free(&a->ctx); umap_free(&a->res);
  for (unsigned i = 0; i < a->nqueues; i++) queue_drop(&a->queues[i]);
  free(a->queues); free(a->pool_free);
  close(a->wake);
  pthread_mutex_destroy(&a->st); pthread_mutex_destroy(&a->fl);
  free(a);
}

// ---- the self-test: what main.c runs before it gives a guest this renderer (OneiOS's gpu3d_amdgpu/selftest.rs) ----
// Each step logs "gpu: self-test: PASS ..." or one "gpu: self-test: FAIL at ...: why". Nothing outlives it; it never
// waits more than 2 s for the GPU.
#define NOP 0x80000000u                      // a GFX10 PACKET2 NOP; eight of them are the IB alignment's eight dwords
#define PHYS 0x2000000000ull                 // the self-test RAM's "guest physical" base
#define PAGE 4096ull

static char st_why[256];
static xh_gpu3d_log st_log;

static int st_fail(const char *what, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static int st_fail(const char *what, const char *fmt, ...)
{
  char detail[160];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(detail, sizeof detail, fmt, ap);
  va_end(ap);
  snprintf(st_why, sizeof st_why, "gpu: self-test: FAIL at %s: %s", what, detail);
  if (st_log) st_log(0, st_why);
  return -1;
}

static void st_pass(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void st_pass(const char *fmt, ...)
{
  char line[320], detail[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(detail, sizeof detail, fmt, ap);
  va_end(ap);
  snprintf(line, sizeof line, "gpu: self-test: PASS %s", detail);
  if (st_log) st_log(1, line);
}

typedef struct { int fd; uint8_t *p; uint64_t size; } st_ram;

static int st_ram_new(st_ram *r, uint64_t size)
{
  r->size = size;
  r->p = MAP_FAILED;
  if ((r->fd = memfd_create("asoft-amdgpu-selftest", MFD_CLOEXEC | MFD_ALLOW_SEALING)) < 0) return st_fail("the RAM", "memfd_create: %s", strerror(errno));
  if (ftruncate(r->fd, (off_t)size) || fcntl(r->fd, F_ADD_SEALS, F_SEAL_SHRINK)) return st_fail("the RAM", "a sealed memfd: %s", strerror(errno));
  r->p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, r->fd, 0);
  if (r->p == MAP_FAILED) return st_fail("the RAM", "mmap: %s", strerror(errno));
  return 0;
}

static void st_ram_free(st_ram *r)
{
  if (r->p != MAP_FAILED) munmap(r->p, r->size);
  if (r->fd >= 0) close(r->fd);
}

static void st_nops(uint8_t *at) { for (int k = 0; k < 8; k++) xa_put32(at, (size_t)k * 4, NOP); }

// A GPU address for `size` bytes in the device's low range, 64 KiB aligned; 0 when it is too small.
static uint64_t st_gpu_va(const struct xa_info_device *d, uint64_t size)
{
  uint64_t base = d->virtual_address_offset > (1u << 20) ? d->virtual_address_offset : (1u << 20);
  uint64_t va = (base + 0xffff) & ~0xffffull;
  return d->virtual_address_max >= size && va <= d->virtual_address_max - size ? va : 0;
}

// Part 1: a userptr BO, a GPU VA, a context and 8 NOPs on GFX by raw ioctls (the S24 passed these on 2026-12-13).
static int st_raw(const char *node)
{
  st_ram ram;
  int fd = -1, r = -1;
  if (st_ram_new(&ram, 2 * PAGE)) goto out;
  st_nops(ram.p);
  if ((fd = sys->open(node)) < 0) { st_fail(node, "%s", strerror(errno)); goto out; }
  uint32_t handle;
  int e = gem_userptr(fd, (uint64_t)(uintptr_t)ram.p, 2 * PAGE, &handle);
  if (e) { st_fail("AMDGPU_GEM_USERPTR", "%s", strerror(-e)); goto out; }
  struct xa_info_device d = { 0 };
  if ((e = info(fd, XA_INFO_DEV_INFO, NULL, &d, sizeof d))) { st_fail("AMDGPU_INFO_DEV_INFO", "%s", strerror(-e)); goto out; }
  uint64_t va = st_gpu_va(&d, 2 * PAGE);
  if (!va) { st_fail("the GPU address range", "too small"); goto out; }
  if ((e = va_one(&(context){ .fd = fd }, handle, va, 0, 2 * PAGE, XA_VA_OP_MAP, XA_VM_PAGE_READABLE | XA_VM_PAGE_EXECUTABLE))) {
    st_fail("GEM_VA", "%s", strerror(-e)); goto out;
  }
  st_pass("raw: a sealed memfd's mapping registered with AMDGPU_GEM_USERPTR on %s, mapped at GPU address 0x%llx", node, (unsigned long long)va);
  struct xa_ctx x = { .op = XA_CTX_OP_ALLOC_CTX };
  if ((e = call(fd, XA_IOCTL_AMDGPU_CTX, &x))) { st_fail("AMDGPU_CTX alloc", "%s", strerror(-e)); goto out; }
  uint32_t ctx = x.op;
  struct xa_bo_list_entry entry = { handle, 0 };
  struct xa_bo_list_in list = { .operation = ~0u, .list_handle = ~0u, .bo_number = 1, .bo_info_size = 8, .bo_info_ptr = (uint64_t)(uintptr_t)&entry };
  struct xa_cs_chunk_ib ib = { .va_start = va, .ib_bytes = 32, .ip_type = XA_HW_IP_GFX };
  struct xa_cs_chunk chunks[2] = {
    { .chunk_id = XA_CHUNK_ID_BO_HANDLES, .length_dw = sizeof list / 4, .chunk_data = (uint64_t)(uintptr_t)&list },
    { .chunk_id = XA_CHUNK_ID_IB, .length_dw = sizeof ib / 4, .chunk_data = (uint64_t)(uintptr_t)&ib },
  };
  uint64_t ptrs[2] = { (uint64_t)(uintptr_t)&chunks[0], (uint64_t)(uintptr_t)&chunks[1] };
  struct xa_cs cs = { .ctx_id = ctx, .num_chunks = 2, .chunks = (uint64_t)(uintptr_t)ptrs };
  if ((e = call(fd, XA_IOCTL_AMDGPU_CS, &cs))) { st_fail("AMDGPU_CS", "%s", strerror(-e)); goto out; }
  uint64_t seq = (uint64_t)cs.ctx_id | (uint64_t)cs.bo_list_handle << 32;
  st_pass("raw: an IB of 8 GFX NOPs submitted (context %u, sequence %llu)", ctx, (unsigned long long)seq);
  struct xa_wait_cs w = { .handle = seq, .timeout = now_ns() + 1000000000ull, .ip_type = XA_HW_IP_GFX, .ctx_id = ctx };
  if ((e = call(fd, XA_IOCTL_AMDGPU_WAIT_CS, &w))) { st_fail("WAIT_CS", "%s", strerror(-e)); goto out; }
  if (w.handle) { st_fail("WAIT_CS", "the GPU did not finish it in 1 s"); goto out; }
  st_pass("raw: the GPU ran it (fence %llu done)", (unsigned long long)seq);
  r = 0;                                     // the context, the mapping and the BO go with the DRM file
out:
  if (fd >= 0) close(fd);
  st_ram_free(&ram);
  return r;
}

// The retire callback's record for part 2.
static struct { pthread_mutex_t m; pthread_cond_t c; uint32_t ctx, ring; uint64_t fence; bool got; } st_retired = {
  PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0, 0, false
};

static void st_retire(xh_virtio *dev, uint32_t ctx, uint32_t ring, uint64_t fence)
{
  (void)dev;
  pthread_mutex_lock(&st_retired.m);
  if (ctx == st_retired.ctx && ring == st_retired.ring && fence == st_retired.fence) st_retired.got = true;
  pthread_cond_broadcast(&st_retired.c);
  pthread_mutex_unlock(&st_retired.m);
}

// A guest's Mesa, as far as the self-test needs one: one request into the renderer, its response read back.
typedef struct { xh_gpu3d *b; uint32_t ctx; uint8_t *shmem; uint32_t size, next_rsp, seqno; } st_guest;

static int st_one(st_guest *g, uint32_t cmd, const uint8_t *body, size_t body_len, uint8_t *rsp, size_t rsp_len)
{
  size_t len = (XA_HDR + body_len + 7) & ~(size_t)7;
  uint8_t req[1024] = { 0 };
  if (len > sizeof req) return -EINVAL;
  xa_put32(req, 0, cmd);
  xa_put32(req, 4, (uint32_t)len);
  xa_put32(req, 8, ++g->seqno);
  memcpy(req + XA_HDR, body, body_len);
  size_t abs = 0;
  if (rsp_len) {
    uint32_t room = g->size - XA_SHMEM_SIZE, n = (uint32_t)((rsp_len + 7) & ~(size_t)7);
    if (g->next_rsp + n >= room) g->next_rsp = 0;
    xa_put32(req, 12, g->next_rsp);
    abs = XA_SHMEM_SIZE + g->next_rsp;
    g->next_rsp += n;
    __atomic_store_n((uint32_t *)(g->shmem + abs), n, __ATOMIC_SEQ_CST);
  }
  int r = g->b->submit(g->b, g->ctx, req, len);
  if (!r && rsp_len) memcpy(rsp, g->shmem + abs, rsp_len);
  return r;
}

static int st_ret(const uint8_t *rsp) { return (int32_t)xa_u32(rsp, XA_RSP_RET); }

// Part 2: the same through the renderer's xh_gpu3d calls, as a guest's Mesa drives them.
static int st_renderer(const char *node)
{
  const uint64_t ram_bytes = 8ull << 20, pool_bytes = 4ull << 20, pool_off = ram_bytes - pool_bytes, shmem = 16384, bo = 3 * PAGE;
  const uint32_t ctx = 1, shmem_res = 1, bo_res = 2;
  st_ram ram;
  xh_gpu3d *b = NULL;
  int r = -1, e;
  const char *why;
  if (st_ram_new(&ram, ram_bytes)) goto out;
  if (!(b = xh_gpu3d_amdgpu_open(node, PHYS, ram_bytes, ram.p + pool_off, PHYS + pool_off, pool_bytes, NULL, &why))) {
    st_fail("opening the renderer", "%s", why); goto out;
  }
  uint8_t cap[XA_CAP_SIZE];
  uint32_t id, version, size;
  if (!b->capset_info(b, 0, &id, &version, &size) || id != XH_GPU_CAPSET_DRM || size != XA_CAP_SIZE ||
      b->capset(b, id, 0, cap, sizeof cap) != XA_CAP_SIZE || xa_u32(cap, XA_CAP_CONTEXT_TYPE) != XA_CAP_CONTEXT_AMDGPU) {
    st_fail("the capset", "context type %u", xa_u32(cap, XA_CAP_CONTEXT_TYPE)); goto out;
  }
  b->retire = st_retire;
  if ((e = b->ctx_create(b, ctx, XH_GPU_CAPSET_DRM, "xnu:self-test", 13))) { st_fail("a context", "%s", strerror(-e)); goto out; }
  if ((e = b->create_blob(b, ctx, shmem_res, XH_GPU_BLOB_HOST3D, XH_GPU_BLOB_FLAG_MAPPABLE, 0, shmem, NULL, 0))) {
    st_fail("the shmem blob", "%s", strerror(-e)); goto out;
  }
  uint64_t off;
  uint32_t map_info;
  if ((e = b->map_blob(b, shmem_res, &off, &map_info))) { st_fail("MAP_BLOB of the shmem", "%s", strerror(-e)); goto out; }
  st_guest g = { .b = b, .ctx = ctx, .shmem = ram.p + pool_off + off, .size = (uint32_t)shmem };
  if (xa_u32(g.shmem, XA_SHMEM_RSP_MEM_OFFSET) != XA_SHMEM_SIZE) { st_fail("the shmem's header", "rsp_mem_offset"); goto out; }
  uint8_t body[256] = { 0 }, rsp[XA_RSP + sizeof(struct xa_info_device)] = { 0 };
  xa_put32(body, 8, sizeof(struct xa_info_device));
  xa_put32(body, 12, XA_INFO_DEV_INFO);
  if ((e = st_one(&g, XA_CCMD_QUERY_INFO, body, 32, rsp, sizeof rsp))) { st_fail("QUERY_INFO", "%s", strerror(-e)); goto out; }
  uint32_t device = xa_u32(rsp, XA_RSP);
  if (st_ret(rsp) || device != xh_gpu3d_amdgpu_device(b)->device_id || xa_u32(g.shmem, XA_SHMEM_SEQNO) != g.seqno) {
    st_fail("QUERY_INFO's answer in the shmem", "ret %d, device 0x%x", st_ret(rsp), device); goto out;
  }
  st_pass("renderer: a context, its shmem at pool offset 0x%llx, QUERY_INFO answered there (device 0x%04x)", (unsigned long long)off, device);
  // A BO of three pages, three pages apart in the RAM (one 2 MiB piece); the IB in the last.
  st_nops(ram.p + 22 * PAGE);
  memset(body, 0, sizeof body);
  xa_put64(body, 0, 1);
  xa_put64(body, 8, bo);
  xa_put64(body, 16, PAGE);
  xa_put32(body, 24, XA_GEM_DOMAIN_GTT);
  if ((e = st_one(&g, XA_CCMD_GEM_NEW, body, 40, NULL, 0))) { st_fail("GEM_NEW", "%s", strerror(-e)); goto out; }
  const xh_gpu_entry pages[3] = { { PHYS + 16 * PAGE, PAGE, 0 }, { PHYS + 19 * PAGE, PAGE, 0 }, { PHYS + 22 * PAGE, PAGE, 0 } };
  if ((e = b->create_blob(b, ctx, bo_res, XH_GPU_BLOB_HOST3D_GUEST, XH_GPU_BLOB_FLAG_MAPPABLE | XH_GPU_BLOB_FLAG_GUEST_HANDLE, 1, bo, pages, 3))) {
    st_fail("the guest blob (HOST3D_GUEST)", "%s", strerror(-e)); goto out;
  }
  memset(body, 0, sizeof body);
  if ((e = st_one(&g, XA_CCMD_CREATE_CTX, body, 8, rsp, XA_CTX_RSP_SIZE))) { st_fail("CREATE_CTX", "%s", strerror(-e)); goto out; }
  uint32_t amd_ctx = xa_u32(rsp, XA_CTX_RSP_ID);
  if (st_ret(rsp) || !amd_ctx) { st_fail("CREATE_CTX", "ret %d", st_ret(rsp)); goto out; }
  uint64_t va = st_gpu_va(xh_gpu3d_amdgpu_device(b), bo), flags = XA_VM_PAGE_READABLE | XA_VM_PAGE_EXECUTABLE;
  if (!va) { st_fail("the GPU address range", "too small"); goto out; }
  memset(body, 0, sizeof body);
  xa_put64(body, 0, va);
  xa_put64(body, 8, bo);
  xa_put64(body, 16, flags);
  xa_put32(body, 40, bo_res);
  xa_put32(body, 44, XA_VA_OP_MAP);
  if ((e = st_one(&g, XA_CCMD_BO_VA_OP, body, 48, rsp, XA_RSP)) || st_ret(rsp)) { st_fail("BO_VA_OP", "%s", strerror(e ? -e : -st_ret(rsp))); goto out; }
  st_pass("renderer: GEM_NEW and a guest blob of 3 pages in one AMDGPU_GEM_USERPTR piece, mapped as one BO at GPU address 0x%llx", (unsigned long long)va);
  uint32_t ring = xh_gpu3d_amdgpu_gfx_ring(b);
  if (!ring) { st_fail("the rings", "no GFX ring"); goto out; }
  // CS_SUBMIT: two descriptors, then the BO list (8 bytes) and the IB (32 bytes).
  memset(body, 0, sizeof body);
  xa_put32(body, 0, amd_ctx);
  xa_put32(body, 4, 2);
  xa_put32(body, 12, ring);
  const size_t descs = 16;
  xa_put32(body, descs, XA_CHUNK_ID_BO_HANDLES | 2u << 16);
  xa_put32(body, descs + 4, 0);
  xa_put32(body, descs + 8, XA_CHUNK_ID_IB | 8u << 16);
  xa_put32(body, descs + 12, 8);
  const size_t data = descs + 16;
  xa_put32(body, data, bo_res);
  xa_put64(body, data + 8 + 8, va + 2 * PAGE);
  xa_put32(body, data + 8 + 16, 32);
  xa_put32(body, data + 8 + 20, XA_HW_IP_GFX);
  if ((e = st_one(&g, XA_CCMD_CS_SUBMIT, body, data + 40, rsp, XA_RSP)) || st_ret(rsp)) {
    st_fail("CS_SUBMIT", "%s", strerror(e ? -e : -st_ret(rsp))); goto out;
  }
  pthread_mutex_lock(&st_retired.m);
  st_retired.ctx = ctx; st_retired.ring = ring; st_retired.fence = 1; st_retired.got = false;
  pthread_mutex_unlock(&st_retired.m);
  uint64_t start = now_us();
  if ((e = b->submit_fence(b, ctx, ring, 1))) { st_fail("the virtio fence", "%s", strerror(-e)); goto out; }
  struct timespec until;
  clock_gettime(CLOCK_REALTIME, &until);
  until.tv_sec += 2;
  pthread_mutex_lock(&st_retired.m);
  while (!st_retired.got && pthread_cond_timedwait(&st_retired.c, &st_retired.m, &until) == 0) {}
  bool got = st_retired.got;
  pthread_mutex_unlock(&st_retired.m);
  if (!got) { st_fail("the virtio fence", "not retired in 2 s"); goto out; }
  st_pass("renderer: CS_SUBMIT of the NOP IB on ring %u (GFX), its virtio fence retired through the retire callback in %llu us", ring,
          (unsigned long long)(now_us() - start));
  b->unref(b, bo_res);
  b->unref(b, shmem_res);
  b->ctx_destroy(b, ctx);
  r = 0;
out:
  if (b) xh_gpu3d_amdgpu_close(b);
  st_ram_free(&ram);
  return r;
}

int xh_gpu3d_amdgpu_selftest(const char *node, xh_gpu3d_log log, const char **why)
{
  if (!node || !*node) node = XH_AMDGPU_NODE;
  st_log = log;
  st_why[0] = 0;
  *why = st_why;
  int r = st_raw(node);
  if (!r) r = st_renderer(node);
  st_log = NULL;
  return r;
}
