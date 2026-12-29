/*
 * Pearl MaliService (adapted from xaga): the MT6895 Mali-G610 MC6
 * Panthor DRM UAPI service for Mesa 25.0.7 panfrost/panthor and standalone
 * userland tests.
 *
 * Activated only when boot-arg mali_gpu=1 is set and bsd/dev/pearl.mali610.c has brought
 * up the CSF MCU firmware and global interface. Selector numbers are the low 8 bits of the
 * Linux drm.h and panthor_drm.h ioctl numbers so drmIoctl() maps 1:1 with zero translation.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <pexpert/pexpert.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <mach/mach_time.h>
#include <mach/vm_param.h>
#include <mach/vm_region.h>
#include <kern/task.h>
#include <kern/kalloc.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <vm/pmap.h>
#include <vm/vm_map.h>
#include <machine/machine_routines.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>

/* Verified iPadOS 17.7.11 (21H461) IOSurfaceRoot / IOSurface C bindings
 * (linked from build-mt6896-display.py and build-mt6896-mali.py). */
extern "C" {
extern void proc_selfname(char *buf, int size);
extern kmod_info_t g_kernel_kmod_info;
extern kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern OSObject *mtk_mali_iosurface_root_lookup(IOService *root, uint32_t surfaceID,
    task_t task, void *uc);
extern IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *surface);
extern uint64_t native_legacy_surface_width(OSObject *surface);
extern uint64_t native_legacy_surface_height(OSObject *surface);
extern uint64_t native_legacy_surface_stride(OSObject *surface);
extern uint64_t native_legacy_surface_allocation(OSObject *surface);
extern uint32_t native_legacy_surface_format(OSObject *surface);
extern uint32_t native_legacy_surface_planes(OSObject *surface);
extern uint64_t mtk_mali_surface_offset(OSObject *surface);
}

/* Real Apple 21H461 IOSurface adapter compatible with PearlMali610UserClient. */
struct MtkIosurfaceSharedStub {
	uint32_t seed;
};

struct MtkIosurfaceInfo {
	uint64_t allocSize;
	uint64_t offset;
	uint64_t bytesPerRow;
	uint64_t width;
	uint64_t height;
	uint32_t pixelFormat;
	uint32_t planeCount;
};

struct YukinoSurface {
	IOMemoryDescriptor *memory;
	uint64_t allocSize;
	uint32_t id;
	void release() {}
};

struct MiniIOSurface {
	OSObject *appleSurface;
	IOMemoryDescriptor *memory;
	IOMemoryMap *kmap;
	YukinoSurface *yukino;
	void *client;
	void *kbase;
	uint8_t *kpixels;
	MtkIosurfaceInfo info;
	uint64_t gpuSeq;
	MtkIosurfaceSharedStub sharedStub;
	MtkIosurfaceSharedStub *shared() { return &sharedStub; }
	uint64_t *gpuSequence() { return &gpuSeq; }
};

static IOService *gMtkIosurfaceRoot = nullptr;

static IOService *
mtkGetIosurfaceRoot(void)
{
	IOService *root = __atomic_load_n(&gMtkIosurfaceRoot, __ATOMIC_ACQUIRE);
	if (root != nullptr) {
		return root;
	}
	OSDictionary *match = IOService::serviceMatching("IOSurfaceRoot");
	if (match == nullptr) {
		return nullptr;
	}
	root = IOService::copyMatchingService(match);
	match->release();
	if (root != nullptr) {
		IOService *expected = nullptr;
		if (!__atomic_compare_exchange_n(&gMtkIosurfaceRoot, &expected, root,
		    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			root->release();
			return expected;
		}
	}
	return root;
}

static MiniIOSurface *
MiniIOSurfaceCopy(uint32_t surfaceId)
{
	if (surfaceId == 0u) {
		return nullptr;
	}
	IOService *root = mtkGetIosurfaceRoot();
	if (root == nullptr) {
		return nullptr;
	}
	OSObject *surf = mtk_mali_iosurface_root_lookup(root, surfaceId, current_task(), nullptr);
	if (surf == nullptr) {
		return nullptr;
	}
	IOMemoryDescriptor *mem = native_legacy_surface_descriptor(surf);
	uint64_t allocSize = native_legacy_surface_allocation(surf);
	if (mem == nullptr || allocSize == 0ull) {
		surf->release();
		return nullptr;
	}
	MiniIOSurface *wrap = IONewZero(MiniIOSurface, 1);
	if (wrap == nullptr) {
		surf->release();
		return nullptr;
	}
	wrap->appleSurface = surf;
	wrap->memory = mem;
	wrap->yukino = nullptr;
	wrap->client = nullptr;
	wrap->kbase = nullptr;
	wrap->kmap = mem->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
	wrap->kpixels = wrap->kmap != nullptr
	    ? reinterpret_cast<uint8_t *>(wrap->kmap->getVirtualAddress())
	    : nullptr;
	wrap->info.allocSize = allocSize;
	wrap->info.offset = mtk_mali_surface_offset(surf);
	wrap->info.bytesPerRow = native_legacy_surface_stride(surf);
	wrap->info.width = native_legacy_surface_width(surf);
	wrap->info.height = native_legacy_surface_height(surf);
	wrap->info.pixelFormat = native_legacy_surface_format(surf);
	wrap->info.planeCount = native_legacy_surface_planes(surf);
	wrap->gpuSeq = 0ull;
	return wrap;
}

static void
MiniIOSurfaceDrop(MiniIOSurface *s)
{
	if (s == nullptr) {
		return;
	}
	OSSafeReleaseNULL(s->kmap);
	OSSafeReleaseNULL(s->appleSurface);
	IODelete(s, MiniIOSurface, 1);
}

struct yukino_surface_address_probe {
	uint32_t occupied, task_entries, covering, overlapping;
	uint32_t surface_id, alloc_size, pixel_format, cache_mode;
	uint64_t base, length;
};
static YukinoSurface *
yukino_surface_for_address(task_t task, mach_vm_address_t address,
    mach_vm_size_t size, mach_vm_address_t *base)
{
	(void)task; (void)address; (void)size;
	if (base) *base = 0;
	return NULL;
}
static void
yukino_surface_probe_address(task_t task, mach_vm_address_t address,
    mach_vm_size_t size, struct yukino_surface_address_probe *out)
{
	(void)task; (void)address; (void)size;
	if (out) memset(out, 0, sizeof(*out));
}

/*
 * Mapping a physical range, for the kPearlMmio selector: the display engine's
 * registers live in blocks this driver does not otherwise touch (LARB, MMSYS,
 * OVL0/1, DSI0), and reading one of them is how the scanout layout gets worked
 * out without a kernel build per register.
 */
extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern "C" void ml_io_unmap(vm_offset_t address, vm_size_t size);

extern "C" {
struct mali610_gpu_info {
	uint32_t gpu_id;
	uint32_t gpu_rev;
	uint32_t csf_id;
	uint32_t l2_features;
	uint32_t tiler_features;
	uint32_t mem_features;
	uint32_t mmu_features;
	uint32_t thread_features;
	uint32_t max_threads;
	uint32_t thread_max_workgroup_size;
	uint32_t thread_max_barrier_size;
	uint32_t coherency_features;
	uint32_t texture_features[4];
	uint32_t as_present;
	uint32_t selected_coherency;
	uint64_t shader_present;
	uint64_t l2_present;
	uint64_t tiler_present;
	uint32_t core_features;
	uint32_t pad;
	uint64_t gpu_features;
};

struct mali610_csif_info {
	uint32_t csg_slot_count;
	uint32_t cs_slot_count;
	uint32_t cs_reg_count;
	uint32_t scoreboard_slot_count;
	uint32_t unpreserved_cs_reg_count;
	uint32_t pad;
};

struct mali610_timestamp_info {
	uint64_t timestamp_frequency;
	uint64_t current_timestamp;
	uint64_t timestamp_offset;
	uint32_t flags;
	uint32_t duration_nsec;
	uint64_t cycle_count;
	uint64_t cpu_timestamp_sec;
	uint64_t cpu_timestamp_nsec;
};

struct mali610_queue_spec {
	uint8_t priority;
	uint8_t pad[3];
	uint32_t ringbuf_size;
};

struct mali610_group_create_args {
	uint32_t vm_id;
	uint8_t max_compute;
	uint8_t max_fragment;
	uint8_t max_tiler;
	uint8_t priority;
	uint64_t compute_mask;
	uint64_t fragment_mask;
	uint64_t tiler_mask;
	uint32_t queue_count;
	const struct mali610_queue_spec *queues;
};

bool pearl_mali610_ready(void);
uint32_t pearl_mali610_bump_flush_id(void);
bool pearl_mali610_query_gpu_info(struct mali610_gpu_info *out);
bool pearl_mali610_query_csif_info(struct mali610_csif_info *out);
bool pearl_mali610_query_timestamp_info(struct mali610_timestamp_info *inout);
void pearl_mali610_flush_dcache(void *kva, size_t size);
vm_offset_t phystokv(uint64_t pa);
void pearl_mali610_report_fault(const char *why);
int pearl_mali610_vm_create(uint64_t *inout_user_va_range, uint32_t *out_vm_id);
int pearl_mali610_vm_destroy(uint32_t vm_id);
int pearl_mali610_vm_get_state(uint32_t vm_id, uint32_t *out_state);
int pearl_mali610_vm_map_pas(uint32_t vm_id, uint64_t va, const uint64_t *pas,
    uint32_t count_4k, uint32_t map_flags);
int pearl_mali610_vm_unmap(uint32_t vm_id, uint64_t va, uint64_t size);
int pearl_mali610_vm_alloc_kernel_va(uint32_t vm_id, uint64_t size, uint64_t align,
    uint64_t *out_va);
void pearl_mali610_vm_free_kernel_va(uint32_t vm_id, uint64_t va, uint64_t size);
int pearl_mali610_group_create(const struct mali610_group_create_args *args,
    uint32_t *out_hw_group);
int pearl_mali610_group_destroy(uint32_t hw_group);
int pearl_mali610_group_get_state(uint32_t hw_group, uint32_t *out_state,
    uint32_t *out_fatal_queues);
int pearl_mali610_queue_submit(uint32_t hw_group, uint32_t queue_idx,
    uint64_t stream_addr, uint32_t stream_size, uint32_t latest_flush, uint64_t *out_seq);
int pearl_mali610_queue_poll(uint32_t hw_group, uint32_t queue_idx,
    uint64_t target_seq, bool *out_done);
void pearl_mali610_group_mark_timedout(uint32_t hw_group);

void PearlMali610Start(void);
static inline void MiniIOMobileFramebufferShow(const uint8_t *, uint32_t, uint32_t, uint32_t) {}
bool pearl_mali610_tiler_oom_grow(uint32_t vm_id, uint64_t heap_ctx_va,
    uint64_t *out_encoded_va, uint32_t *out_chunk_count);
}

/* ------------------------------------------------------------------ Linux drm.h & panthor_drm.h ABI */

enum {
	kDrmGemClose                    = 0x09,

	kPanthorDevQuery                = 0x40,
	kPanthorVmCreate                = 0x41,
	kPanthorVmDestroy               = 0x42,
	kPanthorVmBind                  = 0x43,
	kPanthorVmGetState              = 0x44,
	kPanthorBoCreate                = 0x45,
	kPanthorBoMmapOffset            = 0x46,
	kPanthorGroupCreate             = 0x47,
	kPanthorGroupDestroy            = 0x48,
	kPanthorGroupSubmit             = 0x49,
	kPanthorGroupGetState           = 0x4a,
	kPanthorTilerHeapCreate         = 0x4b,
	kPanthorTilerHeapDestroy        = 0x4c,
	kPanthorBoSetLabel              = 0x4d,
	kPanthorSetUserMmioOffset       = 0x4e,
	kPanthorBoSync                  = 0x4f,
	kPanthorBoQueryInfo             = 0x50,
	/* Pearl addition, outside Panthor's numbering: a BO over the caller's own pages. */
	kPanthorBoCreateHost            = 0x51,

	kPearlSurface                  = 0x7e,
	kPearlShow                     = 0x7f,
	/*
	 * Read or write one 32-bit register of a mapped block.
	 *
	 * Working out where the display engine reads its picture from means reading
	 * registers in blocks the driver does not otherwise touch: LARB's port 9
	 * NONSEC_CON (whether this path goes through the display IOMMU), MMSYS_OVL_CON
	 * (whether OVL0/1 feed 4/6 through the cascade), OVL0/1's own l1 address, and
	 * DSI0's frame timing. Each of those is one 32-bit read at an absolute
	 * physical address, and the alternative was a new kernel build for every one.
	 *
	 * The block is ml_io_map()ed, read (or written), and unmapped again, so this
	 * does not keep a mapping alive and cannot be handed a different address
	 * between the read and the write.
	 *
	 *   in:  addr (uint64), value (uint32), write (uint32)
	 *   out: value (uint32), read back after a write
	 *
	 * Only blocks that are already powered are meant to be probed: reading a
	 * register of a block whose clock is off is not a diagnostic, whatever it
	 * returns.
	 */
	kPearlMmio                    = 0x80,

	kDrmSyncobjCreate               = 0xbf,
	kDrmSyncobjDestroy              = 0xc0,
	kDrmSyncobjHandleToFd           = 0xc1,
	kDrmSyncobjFdToHandle           = 0xc2,
	kDrmSyncobjWait                 = 0xc3,
	kDrmSyncobjReset                = 0xc4,
	kDrmSyncobjSignal               = 0xc5,
	kDrmSyncobjTimelineWait         = 0xca,
	kDrmSyncobjQuery                = 0xcb,
	kDrmSyncobjTransfer             = 0xcc,
	kDrmSyncobjTimelineSignal       = 0xcd,
};

#define kPearlFlushIdMemoryType                0x7fff0000u
#define kPearlMmapBaseOffset                   0x100000ull
#define kPearlDescribe                         0xffffffffu

#define DRM_PANTHOR_USER_MMIO_OFFSET_32BIT      (1ull << 43)
#define DRM_PANTHOR_USER_MMIO_OFFSET_64BIT      (1ull << 56)

#define DRM_PANTHOR_DEV_QUERY_GPU_INFO                  0u
#define DRM_PANTHOR_DEV_QUERY_CSIF_INFO                 1u
#define DRM_PANTHOR_DEV_QUERY_TIMESTAMP_INFO            2u
#define DRM_PANTHOR_DEV_QUERY_GROUP_PRIORITIES_INFO     3u
#define DRM_PANTHOR_DEV_QUERY_MMU_INFO                  4u

#define DRM_PANTHOR_BO_NO_MMAP                  (1u << 0)
#define DRM_PANTHOR_BO_WB_MMAP                  (1u << 1)
#define DRM_PANTHOR_BO_IS_IMPORTED              (1u << 0)

#define DRM_PANTHOR_VM_BIND_ASYNC               (1u << 0)
#define DRM_PANTHOR_VM_BIND_OP_MAP_READONLY     (1u << 0)
#define DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC       (1u << 1)
#define DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED     (1u << 2)
#define DRM_PANTHOR_VM_BIND_OP_MAP_SPARSE       (1u << 3)
#define DRM_PANTHOR_VM_BIND_OP_FLAGS_VALID      0x7u
#define DRM_PANTHOR_VM_BIND_OP_TYPE_MASK        (0xfu << 28)
#define DRM_PANTHOR_VM_BIND_OP_TYPE_MAP         (0u << 28)
#define DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP       (1u << 28)
#define DRM_PANTHOR_VM_BIND_OP_TYPE_SYNC_ONLY   (2u << 28)

#define DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK            0xffu
#define DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_SYNCOBJ         0u
#define DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ 1u
#define DRM_PANTHOR_SYNC_OP_SIGNAL                      (1u << 31)

#define DRM_SYNCOBJ_CREATE_SIGNALED             (1u << 0)
#define DRM_SYNCOBJ_FD_TO_HANDLE_IMPORT_SYNC    (1u << 0)
#define DRM_SYNCOBJ_HANDLE_TO_FD_EXPORT_SYNC    (1u << 0)
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL         (1u << 0)
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT  (1u << 1)
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE   (1u << 2)
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE    (1u << 3)
#define DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED  (1u << 0)

struct drm_gem_close {
	uint32_t handle;
	uint32_t pad;
};

struct drm_panthor_obj_array {
	uint32_t stride;
	uint32_t count;
	uint64_t array;
};

struct drm_panthor_sync_op {
	uint32_t flags;
	uint32_t handle;
	uint64_t timeline_value;
};

struct drm_panthor_dev_query {
	uint32_t type;
	uint32_t size;
	uint64_t pointer;
};

struct drm_panthor_group_priorities_info {
	uint8_t allowed_mask;
	uint8_t pad[3];
};

struct drm_panthor_mmu_info {
	uint64_t page_size_bitmap;
};

struct drm_panthor_vm_create {
	uint32_t flags;
	uint32_t id;
	uint64_t user_va_range;
};

struct drm_panthor_vm_destroy {
	uint32_t id;
	uint32_t pad;
};

struct drm_panthor_vm_bind_op {
	uint32_t flags;
	uint32_t bo_handle;
	uint64_t bo_offset;
	uint64_t va;
	uint64_t size;
	struct drm_panthor_obj_array syncs;
};

struct drm_panthor_vm_bind {
	uint32_t vm_id;
	uint32_t flags;
	struct drm_panthor_obj_array ops;
};

struct drm_panthor_vm_get_state {
	uint32_t vm_id;
	uint32_t state;
};

struct drm_panthor_bo_create {
	uint64_t size;
	uint32_t flags;
	uint32_t exclusive_vm_id;
	uint32_t handle;
	uint32_t pad;
};

struct drm_panthor_bo_mmap_offset {
	uint32_t handle;
	uint32_t pad;
	uint64_t offset;
};

/*
 * A buffer object over pages the caller already owns (VK_EXT_external_memory_host).
 *
 * PanVK asks for this when a Metal texture has to be backed by memory it did not allocate: the
 * window server's IOSurface is the case that matters, and without it backboardd has no writable
 * drawable at all. The pages are wired for as long as the BO lives and bound into a VM exactly like
 * a BO from drm_panthor_bo_create, so VM_BIND, the MMU and the submit path need to know nothing
 * about where the memory came from.
 *
 * ptr and size are whole 4 KiB pages, and ptr is the caller's own address: the call runs on the
 * caller's thread, so the kernel resolves them against the calling task.
 */
struct drm_panthor_bo_create_host {
	uint64_t ptr;
	uint64_t size;
	uint32_t flags;
	uint32_t pad;
	uint32_t handle;        /* out */
	uint32_t pad2;
};

struct drm_panthor_group_create {
	struct drm_panthor_obj_array queues;
	uint8_t max_compute_cores;
	uint8_t max_fragment_cores;
	uint8_t max_tiler_cores;
	uint8_t priority;
	uint32_t pad;
	uint64_t compute_core_mask;
	uint64_t fragment_core_mask;
	uint64_t tiler_core_mask;
	uint32_t vm_id;
	uint32_t group_handle;
};

struct drm_panthor_group_destroy {
	uint32_t group_handle;
	uint32_t pad;
};

struct drm_panthor_queue_submit {
	uint32_t queue_index;
	uint32_t stream_size;
	uint64_t stream_addr;
	uint32_t latest_flush;
	uint32_t pad;
	struct drm_panthor_obj_array syncs;
};

struct drm_panthor_group_submit {
	uint32_t group_handle;
	uint32_t pad;
	struct drm_panthor_obj_array queue_submits;
};

struct drm_panthor_group_get_state {
	uint32_t group_handle;
	uint32_t state;
	uint32_t fatal_queues;
	uint32_t pad;
};

struct drm_panthor_tiler_heap_create {
	uint32_t vm_id;
	uint32_t initial_chunk_count;
	uint32_t chunk_size;
	uint32_t max_chunks;
	uint32_t target_in_flight;
	uint32_t handle;
	uint64_t tiler_heap_ctx_gpu_va;
	uint64_t first_heap_chunk_gpu_va;
};

struct drm_panthor_tiler_heap_destroy {
	uint32_t handle;
	uint32_t pad;
};

struct drm_panthor_bo_set_label {
	uint32_t handle;
	uint32_t pad;
	uint64_t label;
};

struct drm_panthor_set_user_mmio_offset {
	uint64_t offset;
};

struct drm_panthor_bo_sync_op {
	uint32_t handle;
	uint32_t type;
	uint64_t offset;
	uint64_t size;
};

struct drm_panthor_bo_sync {
	struct drm_panthor_obj_array ops;
};

struct drm_panthor_bo_query_info {
	uint32_t handle;
	uint32_t extra_flags;
	uint32_t create_flags;
	uint32_t pad;
};

struct drm_syncobj_create {
	uint32_t handle;
	uint32_t flags;
};

struct drm_syncobj_destroy {
	uint32_t handle;
	uint32_t pad;
};

struct drm_syncobj_handle {
	uint32_t handle;
	uint32_t flags;
	int32_t fd;
	uint32_t pad;
};

struct drm_syncobj_transfer {
	uint32_t src_handle;
	uint32_t dst_handle;
	uint64_t src_point;
	uint64_t dst_point;
	uint32_t flags;
	uint32_t pad;
};

struct drm_syncobj_wait {
	uint64_t handles;
	int64_t timeout_nsec;
	uint32_t count_handles;
	uint32_t flags;
	uint32_t first_signaled;
	uint32_t pad;
	uint64_t deadline_nsec;
};

struct drm_syncobj_timeline_wait {
	uint64_t handles;
	uint64_t points;
	int64_t timeout_nsec;
	uint32_t count_handles;
	uint32_t flags;
	uint32_t first_signaled;
	uint32_t pad;
	uint64_t deadline_nsec;
};

struct drm_syncobj_array {
	uint64_t handles;
	uint32_t count_handles;
	uint32_t pad;
};

struct drm_syncobj_timeline_array {
	uint64_t handles;
	uint64_t points;
	uint32_t count_handles;
	uint32_t flags;
};

struct pearl_surface {
	uint32_t surface;
	uint32_t handle;
	uint64_t size;
	uint32_t offset;
	uint32_t rowBytes;
	uint32_t width;
	uint32_t height;
	uint32_t pixelFormat;
	uint32_t planes;
};

struct pearl_show {
	uint64_t pixels;
	uint32_t width;
	uint32_t height;
	uint32_t rowBytes;
	uint32_t pad;
};

struct pearl_mmio {
	uint64_t addr;          /* absolute physical address, 4-byte aligned */
	uint32_t value;         /* the value read, or the value written */
	uint32_t write;         /* 0: read; 1: write, and read back */
};

static_assert(sizeof(struct mali610_gpu_info) == 112, "drm_panthor_gpu_info size");
static_assert(sizeof(struct mali610_csif_info) == 24, "drm_panthor_csif_info size");
static_assert(sizeof(struct mali610_timestamp_info) == 56, "drm_panthor_timestamp_info size");
static_assert(sizeof(struct drm_panthor_vm_bind_op) == 48, "drm_panthor_vm_bind_op size");
static_assert(sizeof(struct drm_panthor_bo_create) == 24, "drm_panthor_bo_create size");
static_assert(sizeof(struct drm_panthor_group_create) == 56, "drm_panthor_group_create size");
static_assert(sizeof(struct drm_panthor_queue_submit) == 40, "drm_panthor_queue_submit size");
static_assert(sizeof(struct drm_panthor_tiler_heap_create) == 40, "tiler_heap_create size");
static_assert(sizeof(struct drm_syncobj_transfer) == 32, "drm_syncobj_transfer size");
static_assert(sizeof(struct drm_syncobj_timeline_wait) == 48, "drm_syncobj_timeline_wait size");

/* ------------------------------------------------------------------ Per-client resource tables */

#define PANTHOR_MAX_BOS                 4096u

/* Host buffer objects, by the wire the GPU will be given: counted in the ioctl's lock. */
static uint32_t gHostBoReadonly;
static uint32_t gHostBoWritable;
static uint32_t gHostBoSurface;        /* found a YukinoSurface and used its own descriptor */
static uint64_t gHostBoWritableBytes;

extern "C" void
pearl_mali610_host_bo_counts(uint32_t *surface, uint32_t *readonly, uint32_t *writable)
{
	if (surface != NULL) *surface = __atomic_load_n(&gHostBoSurface, __ATOMIC_RELAXED);
	if (readonly != NULL) *readonly = __atomic_load_n(&gHostBoReadonly, __ATOMIC_RELAXED);
	if (writable != NULL) *writable = __atomic_load_n(&gHostBoWritable, __ATOMIC_RELAXED);
}

/* The bytes of buffer objects this client holds: a leak here takes the system's physical memory
 * (the allocations are real pages), which is what makes the Metal runtime's host allocations fail
 * with VK_ERROR_OUT_OF_HOST_MEMORY. */
static uint64_t gPearlBoBytes;
#define PANTHOR_MAX_BO_SIZE             (256ull << 20)
#define PANTHOR_MAX_CLIENT_VMS          8u
#define PANTHOR_MAX_CLIENT_GROUPS       4u
#define PANTHOR_MAX_HEAPS               32u
#define PANTHOR_MAX_HEAP_CHUNKS         128u
#define PANTHOR_MAX_HEAP_BYTES          (256ull << 20)
#define PANTHOR_MAX_SURFACE_TRACK       64u
#define PANTHOR_MAX_SYNCOBJS            1024u
#define PANTHOR_MAX_SYNC_FILES          64u
#define PANTHOR_SYNCOBJ_POINTS          16u
#define PANTHOR_MAX_BO_MAPS             16384u
#define PANTHOR_MAX_BIND_OPS            256u
#define PANTHOR_MAX_SYNC_OPS            128u
#define PANTHOR_MAX_WAIT_HANDLES        64u
#define PANTHOR_WAIT_CAP_NS             (5ull * NSEC_PER_SEC)

struct panthor_bo {
	IOMemoryDescriptor *memory;
	void *kva;
	MiniIOSurface *surface;
	uint64_t size;
	uint32_t create_flags;
	uint32_t exclusive_vm_id;
	uint32_t last_clean_seed;
	bool seed_valid;
	bool imported;
	bool host;              /* BO_CREATE_HOST: memory is the caller's, wired until the BO goes */
	bool host_readonly;     /* the caller maps those pages read-only (another process's surface) */
};

/*
 * The most recent bindings, by GPU VA, with the kernel address of the same pages. A stuck queue is
 * diagnosed from the fault report, which runs with the API lock held: reading the command stream
 * through this table needs no mapping call and cannot sleep.
 */
enum { kBindRecordCount = 256 };
struct pearl_bind_record {
	uint32_t vm_id;
	uint64_t va;
	uint64_t size;
	uint64_t kva;
	const struct panthor_bo *bo;
};
static struct pearl_bind_record gBindRecords[kBindRecordCount];
static unsigned gBindRecordNext;

/* All bind-record helpers must be called with gPanthorLock held. */
static void
bindRecordInvalidateVmLocked(uint32_t vm_id)
{
	for (unsigned i = 0; i < kBindRecordCount; i++) {
		struct pearl_bind_record *rec = &gBindRecords[i];
		if (rec->vm_id == vm_id) {
			rec->size = 0ull;
			rec->va = 0ull;
			rec->kva = 0ull;
			rec->vm_id = 0u;
			rec->bo = NULL;
		}
	}
}

static void
bindRecordInvalidateRangeLocked(uint32_t vm_id, uint64_t va, uint64_t size)
{
	if (size == 0ull) {
		return;
	}
	for (unsigned i = 0; i < kBindRecordCount; i++) {
		struct pearl_bind_record *rec = &gBindRecords[i];
		if (rec->size != 0ull && rec->vm_id == vm_id &&
		    rec->va < va + size && va < rec->va + rec->size) {
			rec->size = 0ull;
			rec->va = 0ull;
			rec->kva = 0ull;
			rec->vm_id = 0u;
			rec->bo = NULL;
		}
	}
}

static void
bindRecordInvalidateBoLocked(const struct panthor_bo *bo)
{
	if (bo == NULL) {
		return;
	}
	for (unsigned i = 0; i < kBindRecordCount; i++) {
		struct pearl_bind_record *rec = &gBindRecords[i];
		if (rec->bo == bo) {
			rec->size = 0ull;
			rec->va = 0ull;
			rec->kva = 0ull;
			rec->vm_id = 0u;
			rec->bo = NULL;
		}
	}
}

extern "C" bool
pearl_mali610_bind_lookup(uint32_t vm_id, uint64_t va, uint64_t size, uint64_t *out_kva)
{
	if (out_kva == NULL || size == 0ull) {
		return false;
	}
	for (unsigned i = 0; i < kBindRecordCount; i++) {
		const struct pearl_bind_record *rec = &gBindRecords[i];
		if (rec->size != 0ull && rec->vm_id == vm_id && rec->kva != 0ull &&
		    va >= rec->va && size <= rec->size &&
		    (va - rec->va) <= (rec->size - size)) {
			*out_kva = rec->kva + (va - rec->va);
			return true;
		}
	}
	return false;
}

struct panthor_client_vm {
	bool active;
	uint32_t vm_id;
	uint64_t user_va_range;
};

struct panthor_heap_chunk {
	struct panthor_heap_chunk *next;
	IOBufferMemoryDescriptor *mem;
	uint64_t gpu_va;
	uint64_t alloc_size;
};

struct panthor_tiler_heap {
	bool active;
	uint32_t vm_id;
	uint32_t chunk_size;
	uint32_t chunk_count;
	IOBufferMemoryDescriptor *ctx_mem;
	uint64_t ctx_gpu_va;
	struct panthor_tiler_heap *global_next;
	struct panthor_heap_chunk *chunk_head;
	struct panthor_heap_chunk *chunk_tail;
};

struct panthor_bo_map_entry {
	uint32_t bo_handle;             /* 0 = free slot */
	uint32_t vm_id;
	uint64_t va;
	uint64_t size;
};

struct panthor_sync_fence {
	uint32_t hw_group;              /* 0 = immediate / CPU-signaled */
	uint32_t queue_idx;
	uint64_t target_seq;
};

/*
 * A timeline point is complete only when every signal record with
 * point <= requested is complete.  This is the DRM dma_fence_chain
 * semantics PanVK relies on when it signals the same queue timeline
 * syncobj once per subqueue and then transfers point 0 (the chain head)
 * to the real Vulkan sync objects.
 */
struct panthor_sync_record {
	uint64_t point;
	struct panthor_sync_fence fence;
	bool done;
};

struct panthor_syncobj {
	bool in_use;
	bool binary_signaled;
	uint32_t binary_count;
	uint64_t signaled_point;
	uint64_t max_point;
	struct panthor_sync_record pending[PANTHOR_SYNCOBJ_POINTS];
	struct panthor_sync_fence binary_fences[PANTHOR_SYNCOBJ_POINTS];
};

struct panthor_sync_condition {
	bool available;
	bool signaled;
	uint32_t count;
	uint32_t hw_group;
	struct panthor_sync_fence fences[PANTHOR_SYNCOBJ_POINTS];
};

struct panthor_sync_file {
	bool in_use;
	bool signaled;
	uint32_t count;
	struct panthor_sync_fence fences[PANTHOR_SYNCOBJ_POINTS];
};

static inline bool
panthor_fence_is_immediate(const struct panthor_sync_fence *f)
{
	return f == NULL || f->hw_group == 0u || f->target_seq == 0ull;
}

static void
syncobjResetStateLocked(struct panthor_syncobj *so)
{
	bool in_use = so->in_use;

	memset(so, 0, sizeof(*so));
	so->in_use = in_use;
}

static int
syncobjPollFenceLocked(const struct panthor_sync_fence *f, bool *done)
{
	*done = false;
	if (panthor_fence_is_immediate(f)) {
		*done = true;
		return 0;
	}
	bool d = false;
	int err = pearl_mali610_queue_poll(f->hw_group, f->queue_idx, f->target_seq, &d);
	if (err != 0) {
		return err;
	}
	*done = d;
	return 0;
}

static void
syncobjPruneLocked(struct panthor_syncobj *so)
{
	uint64_t min_pending = ~0ull;
	uint64_t best = so->signaled_point;

	for (unsigned i = 0; i < PANTHOR_SYNCOBJ_POINTS; i++) {
		struct panthor_sync_record *rec = &so->pending[i];
		if (rec->point != 0ull && !rec->done && rec->point < min_pending) {
			min_pending = rec->point;
		}
	}
	for (unsigned i = 0; i < PANTHOR_SYNCOBJ_POINTS; i++) {
		struct panthor_sync_record *rec = &so->pending[i];
		if (rec->point != 0ull && rec->done && rec->point < min_pending &&
		    rec->point > best) {
			best = rec->point;
		}
	}
	if (best > so->signaled_point) {
		so->signaled_point = best;
	}
	for (unsigned i = 0; i < PANTHOR_SYNCOBJ_POINTS; i++) {
		struct panthor_sync_record *rec = &so->pending[i];
		if (rec->point != 0ull && rec->done && rec->point <= so->signaled_point) {
			memset(rec, 0, sizeof(*rec));
		}
	}
}

typedef void (*panthor_fence_done_fn)(void *ctx, struct panthor_sync_fence fence);

static int
syncobjUpdateLocked(struct panthor_syncobj *so,
    panthor_fence_done_fn on_done = NULL, void *on_done_ctx = NULL)
{
	int first_err = 0;

	for (unsigned i = 0; i < PANTHOR_SYNCOBJ_POINTS; i++) {
		struct panthor_sync_record *rec = &so->pending[i];
		if (rec->point == 0ull || rec->done) {
			continue;
		}
		bool done = false;
		int err = syncobjPollFenceLocked(&rec->fence, &done);
		if (err != 0) {
			if (first_err == 0) {
				first_err = err;
			}
			continue;
		}
		if (done) {
			rec->done = true;
			if (on_done != NULL) {
				on_done(on_done_ctx, rec->fence);
			}
		}
	}

	bool had_binary = so->binary_count > 0u;
	uint32_t w = 0u;
	for (uint32_t i = 0; i < so->binary_count; i++) {
		struct panthor_sync_fence f = so->binary_fences[i];
		bool done = false;
		int err = syncobjPollFenceLocked(&f, &done);
		if (err != 0) {
			if (first_err == 0) {
				first_err = err;
			}
			so->binary_fences[w++] = f;
			continue;
		}
		if (done) {
			if (on_done != NULL) {
				on_done(on_done_ctx, f);
			}
		} else {
			so->binary_fences[w++] = f;
		}
	}
	so->binary_count = w;
	if (had_binary && so->binary_count == 0u) {
		so->binary_signaled = true;
	}
	syncobjPruneLocked(so);
	return first_err;
}

static void
syncobjMakeRoomLocked(struct panthor_syncobj *so, uint32_t need)
{
	if (need > PANTHOR_SYNCOBJ_POINTS) {
		need = PANTHOR_SYNCOBJ_POINTS;
	}
	unsigned waits = 0u;
	for (;;) {
		(void)syncobjUpdateLocked(so);
		uint32_t used = 0u;
		for (unsigned i = 0; i < PANTHOR_SYNCOBJ_POINTS; i++) {
			if (so->pending[i].point != 0ull) {
				used++;
			}
		}
		if (used + need <= PANTHOR_SYNCOBJ_POINTS) {
			return;
		}
		unsigned victim = PANTHOR_SYNCOBJ_POINTS;
		uint64_t lowest = ~0ull;
		for (unsigned i = 0; i < PANTHOR_SYNCOBJ_POINTS; i++) {
			struct panthor_sync_record *rec = &so->pending[i];
			if (rec->point != 0ull && !rec->done && rec->point < lowest) {
				lowest = rec->point;
				victim = i;
			}
		}
		if (victim == PANTHOR_SYNCOBJ_POINTS) {
			/* All remaining entries are done; force-drop one slot. */
			for (unsigned i = 0; i < PANTHOR_SYNCOBJ_POINTS; i++) {
				if (so->pending[i].point != 0ull && so->pending[i].done) {
					memset(&so->pending[i], 0, sizeof(so->pending[i]));
					break;
				}
			}
			continue;
		}
		bool done = false;
		int err = syncobjPollFenceLocked(&so->pending[victim].fence, &done);
		if (err == 0 && done) {
			so->pending[victim].done = true;
			continue;
		}
		if (err != 0) {
			/* A destroyed/invalid queue cannot make progress; drop it. */
			so->pending[victim].done = true;
			continue;
		}
		if (++waits >= 2000u) {
			so->pending[victim].done = true;
			continue;
		}
		delay(100);
	}
}

static bool
syncobjGetConditionLocked(struct panthor_syncobj *so, uint64_t point,
    struct panthor_sync_condition *out)
{
	memset(out, 0, sizeof(*out));
	if (point == 0ull) {
		if (so->max_point > 0ull) {
			point = so->max_point;
		} else {
			if (so->binary_signaled) {
				out->available = true;
				out->signaled = true;
				return true;
			}
			if (so->binary_count == 0u) {
				return false;
			}
			out->available = true;
			out->signaled = false;
			out->count = so->binary_count;
			out->hw_group = so->binary_fences[0].hw_group;
			for (uint32_t i = 0; i < so->binary_count; i++) {
				out->fences[i] = so->binary_fences[i];
			}
			return true;
		}
	}
	if (point > so->max_point) {
		return false;
	}
	out->available = true;
	for (unsigned i = 0; i < PANTHOR_SYNCOBJ_POINTS; i++) {
		struct panthor_sync_record *rec = &so->pending[i];
		if (rec->point == 0ull || rec->done || rec->point > point) {
			continue;
		}
		if (out->count < PANTHOR_SYNCOBJ_POINTS) {
			if (out->count == 0u) {
				out->hw_group = rec->fence.hw_group;
			}
			out->fences[out->count++] = rec->fence;
		}
	}
	out->signaled = out->count == 0u;
	return true;
}

static void
syncobjAddTimelinePointLocked(struct panthor_syncobj *so, uint64_t point,
    bool signaled, const struct panthor_sync_fence *fences, uint32_t count)
{
	if (so == NULL || point == 0ull) {
		return;
	}
	if (so->max_point == 0ull) {
		/* Entering timeline mode: binary state is replaced by the chain. */
		so->binary_signaled = false;
		so->binary_count = 0u;
	}
	if (point > so->max_point) {
		so->max_point = point;
	}
	uint32_t need = signaled ? 1u : count;
	if (need == 0u) {
		need = 1u;
		signaled = true;
	}
	syncobjMakeRoomLocked(so, need);
	if (signaled) {
		for (unsigned i = 0; i < PANTHOR_SYNCOBJ_POINTS; i++) {
			struct panthor_sync_record *rec = &so->pending[i];
			if (rec->point == 0ull) {
				rec->point = point;
				rec->done = true;
				break;
			}
		}
	} else {
		for (uint32_t k = 0; k < count && k < need; k++) {
			for (unsigned i = 0; i < PANTHOR_SYNCOBJ_POINTS; i++) {
				struct panthor_sync_record *rec = &so->pending[i];
				if (rec->point == 0ull) {
					rec->point = point;
					rec->fence = fences[k];
					rec->done = panthor_fence_is_immediate(&fences[k]);
					break;
				}
			}
		}
	}
	syncobjPruneLocked(so);
}

static void
syncobjReplaceBinaryLocked(struct panthor_syncobj *so, bool signaled,
    const struct panthor_sync_fence *fences, uint32_t count)
{
	syncobjResetStateLocked(so);
	if (signaled) {
		so->binary_signaled = true;
		return;
	}
	if (count == 0u) {
		so->binary_signaled = false;
		return;
	}
	if (count > PANTHOR_SYNCOBJ_POINTS) {
		count = PANTHOR_SYNCOBJ_POINTS;
	}
	so->binary_signaled = false;
	so->binary_count = count;
	for (uint32_t i = 0; i < count; i++) {
		so->binary_fences[i] = fences[i];
	}
}

static void
syncobjReplaceBinarySingleLocked(struct panthor_syncobj *so,
    const struct panthor_sync_fence *fence)
{
	if (panthor_fence_is_immediate(fence)) {
		syncobjReplaceBinaryLocked(so, true, NULL, 0u);
	} else {
		syncobjReplaceBinaryLocked(so, false, fence, 1u);
	}
}

static bool
syncobjWaitMaySkipLocked(struct panthor_syncobj *so, uint64_t point,
    uint32_t hw_group, uint32_t queue_idx)
{
	if (so == NULL) {
		return false;
	}
	if (point == 0ull) {
		if (so->max_point > 0ull) {
			point = so->max_point;
		} else if (so->binary_signaled) {
			return true;
		} else if (so->binary_count == 0u) {
			return false;
		} else {
			for (uint32_t i = 0; i < so->binary_count; i++) {
				const struct panthor_sync_fence *f = &so->binary_fences[i];
				if (!panthor_fence_is_immediate(f) &&
				    (f->hw_group != hw_group || f->queue_idx != queue_idx)) {
					return false;
				}
			}
			return true;
		}
	}
	if (point > so->max_point) {
		return false;
	}
	for (unsigned i = 0; i < PANTHOR_SYNCOBJ_POINTS; i++) {
		const struct panthor_sync_record *rec = &so->pending[i];
		if (rec->point == 0ull || rec->done || rec->point > point) {
			continue;
		}
		if (rec->fence.hw_group != hw_group || rec->fence.queue_idx != queue_idx) {
			return false;
		}
	}
	return true;
}

static IOLock *gPanthorLock;
static IOBufferMemoryDescriptor *gFlushIdMem;
static volatile uint32_t *gFlushIdPtr;
static struct panthor_tiler_heap *gActiveHeapList;

static inline uint64_t
panthor_pack_surface_seq(uint32_t hw_group, uint32_t queue_idx, uint64_t gpu_seq)
{
	if (hw_group == 0u || gpu_seq == 0ull) {
		return 0ull;
	}
	return ((uint64_t)(hw_group & 0xffu) << 56) |
	    ((uint64_t)(queue_idx & 0xffu) << 48) |
	    (gpu_seq & 0x0000ffffffffffffull);
}

static void
panthor_publish_flush_id(void)
{
	uint32_t id = pearl_mali610_bump_flush_id();
	if (gFlushIdPtr != NULL) {
		__atomic_store_n(&gFlushIdPtr[0], id ? id : 1u, __ATOMIC_RELEASE);
	}
}

static uint64_t
panthor_now_ns(void)
{
	uint64_t ns = 0ull;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns;
}

/* Diagnostic: track UAPI calls that enter and never return (stuck selector). */
volatile uint32_t gMtkMaliUapiInFlight = 0u;
volatile uint32_t gMtkMaliUapiSel = 0u;
volatile uint32_t gMtkMaliUapiPid = 0u;
volatile uint64_t gMtkMaliUapiStartNs = 0ull;

struct MtkMaliUapiTrace {
	uint32_t sel;
	MtkMaliUapiTrace(uint32_t s) : sel(s)
	{
		uint32_t prev = __atomic_add_fetch(&gMtkMaliUapiInFlight, 1u, __ATOMIC_ACQ_REL);
		if (prev == 0u) {
			__atomic_store_n(&gMtkMaliUapiSel, s, __ATOMIC_RELAXED);
			__atomic_store_n(&gMtkMaliUapiPid, (uint32_t)proc_selfpid(), __ATOMIC_RELAXED);
			__atomic_store_n(&gMtkMaliUapiStartNs, panthor_now_ns(), __ATOMIC_RELAXED);
		}
	}
	~MtkMaliUapiTrace()
	{
		uint32_t now = __atomic_sub_fetch(&gMtkMaliUapiInFlight, 1u, __ATOMIC_ACQ_REL);
		if (now == 0u) {
			__atomic_store_n(&gMtkMaliUapiSel, 0u, __ATOMIC_RELAXED);
		}
	}
};

extern "C" void
mtk_mali_uapi_state(uint32_t *inflight, uint32_t *sel, uint32_t *pid,
    uint64_t *age_ms)
{
	uint32_t f = __atomic_load_n(&gMtkMaliUapiInFlight, __ATOMIC_RELAXED);
	uint32_t s = __atomic_load_n(&gMtkMaliUapiSel, __ATOMIC_RELAXED);
	uint32_t p = __atomic_load_n(&gMtkMaliUapiPid, __ATOMIC_RELAXED);
	uint64_t st = __atomic_load_n(&gMtkMaliUapiStartNs, __ATOMIC_RELAXED);
	if (inflight) *inflight = f;
	if (sel) *sel = s;
	if (pid) *pid = p;
	if (age_ms) {
		uint64_t now = panthor_now_ns();
		*age_ms = (st != 0ull && now > st) ? ((now - st) / 1000000ull) : 0ull;
	}
}

static bool
panthor_surface_drawn(uint64_t *sequence, void *pixels, uint32_t bytes, uint64_t milliseconds)
{
	if (sequence == NULL) return true;
	uint64_t start_ns = panthor_now_ns();
	uint64_t budget_ns = milliseconds > PANTHOR_WAIT_CAP_NS / 1000000ull
	    ? PANTHOR_WAIT_CAP_NS : milliseconds * 1000000ull;
	uint64_t deadline_ns = start_ns + budget_ns;
	unsigned spins = 0u;
	for (;;) {
		uint64_t packed = __atomic_load_n(sequence, __ATOMIC_ACQUIRE);
		if (packed == 0ull) return true;
		if (!pearl_mali610_ready()) return false;
		uint32_t hw_group = (uint32_t)(packed >> 56);
		uint32_t queue_idx = (uint32_t)((packed >> 48) & 0xffu);
		uint64_t target_seq = packed & 0x0000ffffffffffffull;
		if (hw_group == 0u || target_seq == 0ull) return false;
		bool done = false;
		int perr = pearl_mali610_queue_poll(hw_group, queue_idx, target_seq, &done);
		if (perr == EINVAL) {
			done = true;
		} else if (perr != 0) {
			return false;
		}
		if (done) {
			if (pixels != NULL && bytes != 0u) {
				pearl_mali610_flush_dcache(pixels, (size_t)round_page_64(bytes));
			}
			uint64_t expected = packed;
			if (__atomic_compare_exchange_n(sequence, &expected, 0ull,
			    false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return true;
		}
		uint64_t now_ns = panthor_now_ns();
		if (now_ns >= deadline_ns) {
			return false;
		}
		if (spins < 4u) {
			delay(25);
		} else {
			uint64_t rem_us = (deadline_ns - now_ns) / 1000ull;
			if (rem_us < 25u) {
				delay(25);
			} else {
				uint64_t sleep_us = rem_us < 250u ? rem_us : 250u;
				uint64_t wake_dl = 0ull;
				clock_interval_to_deadline((uint32_t)sleep_us, NSEC_PER_USEC, &wake_dl);
				(void)assert_wait_deadline((event_t)sequence, THREAD_UNINT, wake_dl);
				thread_block(THREAD_CONTINUE_NULL);
			}
		}
		spins++;
	}
}

extern "C" bool pearl_surface_gpu_drawn(uint64_t *sequence, uint64_t milliseconds)
{return panthor_surface_drawn(sequence,NULL,0,milliseconds);}

bool pearl_mali_surface_drawn(MiniIOSurface *surface, uint64_t milliseconds)
{return surface == NULL || panthor_surface_drawn(surface->gpuSequence(),surface->kpixels,
    surface->info.allocSize,milliseconds);}

/* Must be called with gPanthorLock held; internally calls VM helpers (gMaliApiLock). */
static bool
panthor_alloc_heap_chunk_locked(uint32_t vm_id, uint32_t chunk_size,
    struct panthor_heap_chunk **out_chunk)
{
	struct panthor_heap_chunk *chunk = IONewZero(struct panthor_heap_chunk, 1);
	if (chunk == NULL) {
		return false;
	}
	uint64_t alloc_sz = round_page_64(chunk_size);
	IOBufferMemoryDescriptor *cmem = IOBufferMemoryDescriptor::inTaskWithOptions(
	    kernel_task, kIODirectionInOut, (vm_size_t)alloc_sz, PAGE_SIZE);
	if (cmem == NULL) {
		IODelete(chunk, struct panthor_heap_chunk, 1);
		return false;
	}
	chunk->mem = cmem;
	chunk->alloc_size = alloc_sz;
	void *ckva = cmem->getBytesNoCopy();
	memset(ckva, 0, 64u);
	pearl_mali610_flush_dcache(ckva, 64u);

	uint64_t cva = 0ull;
	if (pearl_mali610_vm_alloc_kernel_va(vm_id, chunk_size, 0x1000ull, &cva) != 0) {
		cmem->release();
		IODelete(chunk, struct panthor_heap_chunk, 1);
		return false;
	}
	chunk->gpu_va = cva;

	uint64_t pas[64];
	uint32_t total_4k = chunk_size >> 12;
	uint32_t done_4k = 0u;
	while (done_4k < total_4k) {
		uint32_t batch = (total_4k - done_4k) > 64u ? 64u : (total_4k - done_4k);
		for (uint32_t p = 0; p < batch; p++) {
			IOByteCount slen = 0;
			pas[p] = (uint64_t)cmem->getPhysicalSegment(
			    (IOByteCount)((done_4k + p) << 12), &slen, kIOMemoryMapperNone);
			if (pas[p] == 0ull) {
				if (done_4k > 0u) {
					(void)pearl_mali610_vm_unmap(vm_id, cva,
					    (uint64_t)done_4k << 12);
				}
				pearl_mali610_vm_free_kernel_va(vm_id, cva, chunk_size);
				cmem->release();
				IODelete(chunk, struct panthor_heap_chunk, 1);
				return false;
			}
		}
		if (pearl_mali610_vm_map_pas(vm_id, cva + ((uint64_t)done_4k << 12),
		    pas, batch, DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC) != 0) {
			if (done_4k > 0u) {
				(void)pearl_mali610_vm_unmap(vm_id, cva,
				    (uint64_t)done_4k << 12);
			}
			pearl_mali610_vm_free_kernel_va(vm_id, cva, chunk_size);
			cmem->release();
			IODelete(chunk, struct panthor_heap_chunk, 1);
			return false;
		}
		done_4k += batch;
	}
	*out_chunk = chunk;
	return true;
}

extern "C" bool
pearl_mali610_tiler_oom_grow(uint32_t vm_id, uint64_t heap_ctx_va,
    uint64_t *out_encoded_va, uint32_t *out_chunk_count)
{
	if (gPanthorLock == NULL || vm_id == 0u || heap_ctx_va == 0ull ||
	    out_encoded_va == NULL || !pearl_mali610_ready()) {
		return false;
	}

	IOLockLock(gPanthorLock);
	struct panthor_tiler_heap *h = NULL;
	for (struct panthor_tiler_heap *cur = gActiveHeapList; cur != NULL; cur = cur->global_next) {
		if (cur->active && cur->vm_id == vm_id && cur->ctx_gpu_va == heap_ctx_va) {
			h = cur;
			break;
		}
	}
	if (h == NULL || h->chunk_count >= PANTHOR_MAX_HEAP_CHUNKS ||
	    (uint64_t)(h->chunk_count + 1u) * h->chunk_size > PANTHOR_MAX_HEAP_BYTES) {
		IOLockUnlock(gPanthorLock);
		return false;
	}

	struct panthor_heap_chunk *chunk = NULL;
	if (!panthor_alloc_heap_chunk_locked(vm_id, h->chunk_size, &chunk)) {
		IOLockUnlock(gPanthorLock);
		return false;
	}
	if (h->chunk_tail != NULL) {
		h->chunk_tail->next = chunk;
	} else {
		h->chunk_head = chunk;
	}
	h->chunk_tail = chunk;
	h->chunk_count++;
	panthor_publish_flush_id();

	*out_encoded_va = (chunk->gpu_va & ~0xfffull) | ((uint64_t)h->chunk_size >> 12);
	if (out_chunk_count != NULL) {
		*out_chunk_count = h->chunk_count;
	}
	IOLockUnlock(gPanthorLock);
	return true;
}

static IOReturn
panthor_errno_to_ior(int err)
{
	switch (err) {
	case 0:
		return kIOReturnSuccess;
	case EINVAL:
		return kIOReturnBadArgument;
	case ENOMEM:
		return kIOReturnNoMemory;
	case ENOSPC:
	case EBUSY:
		return kIOReturnNoResources;
	case ENOENT:
		return kIOReturnNotFound;
	case ENXIO:
		return kIOReturnNotReady;
	default:
		return kIOReturnError;
	}
}

static int
panthor_copyin_stride(uint64_t base_addr, uint32_t stride, uint32_t index,
    void *dst, size_t kern_size)
{
	memset(dst, 0, kern_size);
	size_t take = stride < kern_size ? (size_t)stride : kern_size;
	uint64_t elem_addr = base_addr + (uint64_t)index * (uint64_t)stride;
	if (take > 0 && copyin((user_addr_t)elem_addr, dst, take) != 0) {
		return EFAULT;
	}
	if ((size_t)stride > kern_size) {
		uint8_t zero_chk[64];
		size_t rem = (size_t)stride - kern_size;
		size_t off = kern_size;
		if (rem > 4096u) {
			return EINVAL;
		}
		while (rem > 0) {
			size_t chunk = rem > sizeof(zero_chk) ? sizeof(zero_chk) : rem;
			if (copyin((user_addr_t)(elem_addr + off), zero_chk, chunk) != 0) {
				return EFAULT;
			}
			for (size_t b = 0; b < chunk; b++) {
				if (zero_chk[b] != 0u) {
					return EINVAL;
				}
			}
			off += chunk;
			rem -= chunk;
		}
	}
	return 0;
}

/* ------------------------------------------------------------------ PearlMali610 IOService */

class MaliService : public IOService
{
	OSDeclareDefaultStructors(MaliService);

public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(MaliService, IOService);

static const char kMtkMaliSandboxGrant[] =
    "gpu-test,backboardd,iconservicesagen,Preferences,SpringBoard,PosterBoard,PaperBoard,"
    "LegacyPoster,mediaserverd,WidgetRenderer_D,AegirPoster,KaleidoscopePost,CollectionsPoste,"
    "PhotosPosterProv,MercuryPosterExt,GradientPosterEx,EmojiPosterExten,ExtragalacticPos,"
    "HelloPosterExten,PridePosterExten,UnityPosterExten,com.apple.WebKit,WebSheet,"
    "MobileSafari,SafariViewServic,MobileSlideShow,MTLCompilerServi";

class MtkMaliAccelClient : public IOUserClient {
	OSDeclareDefaultStructors(MtkMaliAccelClient)
public:
	IOReturn clientClose() override { terminate(); return kIOReturnSuccess; }
};
OSDefineMetaClassAndStructors(MtkMaliAccelClient, IOUserClient)

static const OSMetaClass *gMtkAccelMeta = nullptr;
static IOService *gMtkAccelerator = nullptr;
extern "C" int mtk_mali_accel_started;
int mtk_mali_accel_started = 0;

class MtkMaliAccelerator : public IOService {
public:
	MtkMaliAccelerator();
	~MtkMaliAccelerator() override;
	const OSMetaClass *getMetaClass() const override { return gMtkAccelMeta; }
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) override;
};

class MtkAccelMeta : public OSMetaClass {
public:
	static void *operator new(size_t, void *where) { return where; }
	MtkAccelMeta(const char *name, const OSMetaClass *super) : OSMetaClass(name, super, sizeof(IOService)) {}
	virtual OSObject *alloc() const override { return new MtkMaliAccelerator; }
	void constructed() const { instanceConstructed(); }
	void destructed() const { instanceDestructed(); }
};

MtkMaliAccelerator::MtkMaliAccelerator() : IOService(gMtkAccelMeta) {
	static_cast<const MtkAccelMeta *>(gMtkAccelMeta)->constructed();
}
MtkMaliAccelerator::~MtkMaliAccelerator() {
	static_cast<const MtkAccelMeta *>(gMtkAccelMeta)->destructed();
}
IOReturn MtkMaliAccelerator::newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) {
	static uint32_t sAccelOpens = 0;
	uint32_t n = __atomic_add_fetch(&sAccelOpens, 1u, __ATOMIC_RELAXED);
	if (n <= 24u) {
		char pname[17] = {};
		proc_selfname(pname, sizeof(pname));
		printf("MtkMali: AGXAccelerator open #%u pid=%d proc=%s type=%u\n",
		    n, proc_selfpid(), pname, (unsigned)type);
	}
	if (!handler) return kIOReturnBadArgument;
	MtkMaliAccelClient *client = OSTypeAlloc(MtkMaliAccelClient);
	if (!client) return kIOReturnNoMemory;
	if (!client->initWithTask(owningTask, securityID, type) || !client->start(this)) {
		client->release();
		return kIOReturnError;
	}
	*handler = client;
	return kIOReturnSuccess;
}

extern "C" void
pearl_publish_metal_accelerator(void)
{
	if (gMtkAccelerator != nullptr) {
		return;
	}
	char plugin[32] = "PearlMetal";
	char klass[32] = "PearlMetalDevice";
	char grant[512];
	strlcpy(grant, kMtkMaliSandboxGrant, sizeof(grant));
	PE_parse_boot_argn("mali-plugin", plugin, sizeof(plugin));
	PE_parse_boot_argn("mali-plugin-grant", grant, sizeof(grant));

	const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");
	const OSSymbol *esName = OSSymbol::withCString("IOAcceleratorES");
	const OSMetaClass *parent = esName ? OSMetaClass::getMetaClassWithName(esName) : nullptr;
	OSSafeReleaseNULL(esName);
	if (parent != nullptr && parent->getClassSize() != sizeof(IOService)) {
		IOLog("MtkMali: IOAcceleratorES classSize=%u != sizeof(IOService)=%lu\n",
		    parent->getClassSize(), static_cast<unsigned long>(sizeof(IOService)));
		return;
	}
	if (parent == nullptr) {
		IOLog("MtkMali: IOGPUFamily load=%#x, publishing private IOAcceleratorES base\n", loaded);
	}
	void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
	if (!handle) {
		IOLog("MtkMali: AGXAccelerator preModLoad failed\n");
		return;
	}
	alignas(16) static unsigned char esStorage[sizeof(MtkAccelMeta)];
	if (!parent) {
		parent = new (static_cast<void *>(esStorage)) MtkAccelMeta("IOAcceleratorES", IOService::metaClass);
	}
	alignas(16) static unsigned char metaStorage[sizeof(MtkAccelMeta)];
	gMtkAccelMeta = new (static_cast<void *>(metaStorage)) MtkAccelMeta("AGXAccelerator", parent);
	const OSReturn reg = OSMetaClass::postModLoad(handle);
	if (reg != kOSReturnSuccess) {
		IOLog("MtkMali: AGXAccelerator postModLoad failed (%#x)\n", reg);
		return;
	}
	gMtkAccelerator = static_cast<IOService *>(gMtkAccelMeta->alloc());
	if (!gMtkAccelerator || !gMtkAccelerator->init()) {
		IOLog("MtkMali: AGXAccelerator alloc/init failed\n");
		return;
	}
	gMtkAccelerator->setProperty("MetalPluginName", plugin);
	gMtkAccelerator->setProperty("MetalPluginClassName", klass);
	gMtkAccelerator->setProperty("NativeSandboxGrantProcess", grant);
	if (!gMtkAccelerator->attach(IOService::getPlatform())) {
		IOLog("MtkMali: AGXAccelerator attach failed\n");
		return;
	}
	gMtkAccelerator->registerService();
	mtk_mali_accel_started = 1;
	IOLog("MtkMali: AGXAccelerator (IOAcceleratorES) registered plugin=%s class=%s\n", plugin, klass);
}

bool
MaliService::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	char grant[512];
	strlcpy(grant, kMtkMaliSandboxGrant, sizeof(grant));
	PE_parse_boot_argn("mali-grant", grant, sizeof(grant));
	setProperty(kIOUserClientClassKey, "PearlMali610UserClient");
	setProperty("NativeSandboxGrantProcess", grant);
	setName("MaliService");
	registerService();
	return true;
}

extern "C" int pearl_mali610_service_started;
int pearl_mali610_service_started;

void
PearlMali610Start(void)
{
	IOService *provider = IOService::getPlatform();
	MaliService *gpu;

	pearl_mali610_service_started = 0;

	if (gPanthorLock == NULL) {
		gPanthorLock = IOLockAlloc();
	}
	if (gFlushIdMem == NULL) {
		/* Cached mapping on both kernel and user side; initial value MUST be >= 1. */
		gFlushIdMem = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
		    kIODirectionInOut | kIOMemoryKernelUserShared, PAGE_SIZE, PAGE_SIZE);
		if (gFlushIdMem != NULL) {
			gFlushIdPtr = (volatile uint32_t *)gFlushIdMem->getBytesNoCopy();
			memset((void *)gFlushIdPtr, 0, PAGE_SIZE);
			__atomic_store_n(&gFlushIdPtr[0], 1u, __ATOMIC_RELEASE);
		}
	}
	gpu = OSTypeAlloc(MaliService);
	if (gpu == NULL || gPanthorLock == NULL || gFlushIdMem == NULL || provider == NULL ||
	    !gpu->init() || !gpu->attach(provider)) {
		OSSafeReleaseNULL(gpu);
		IOLog("PearlGPU: cannot create Mali-G610 service\n");
		return;
	}
	if (!gpu->start(provider)) {
		gpu->detach(provider);
		gpu->release();
		IOLog("PearlGPU: Mali-G610 service did not start\n");
		return;
	}
	gpu->release();
	pearl_mali610_service_started = 1;
	IOLog("PearlGPU: Mali-G610 panthor service started\n");
	unsigned metal = 0;
	/* G5a boot argument is mali-metal=1; keep the historical metal=1 alias. */
	if (!PE_parse_boot_argn("mali-metal", &metal, sizeof(metal))) {
		(void)PE_parse_boot_argn("metal", &metal, sizeof(metal));
	}
	if (metal != 0) {
		pearl_publish_metal_accelerator();
	}
}

/* ------------------------------------------------------------------ PearlMali610UserClient */

struct panthor_host_import_probe {
	IOReturn surface_status, writable_status, readonly_status;
	bool writable_descriptor, readonly_descriptor;
};

class PearlMali610UserClient : public IOUserClient
{
	OSDeclareDefaultStructors(PearlMali610UserClient);

	struct panthor_bo *             fBos;
	uint32_t                        fNextBo;
	struct panthor_client_vm        fVms[PANTHOR_MAX_CLIENT_VMS];
	uint32_t                        fGroups[PANTHOR_MAX_CLIENT_GROUPS];
	uint32_t                        fGroupVms[PANTHOR_MAX_CLIENT_GROUPS];
	struct panthor_tiler_heap *     fHeaps;
	struct panthor_syncobj *        fSyncobjs;
	uint32_t                        fNextSyncobj;
	struct panthor_bo_map_entry *   fBoMaps;
	uint32_t                        fNextBoMap;
	struct panthor_sync_file *      fSyncFiles;
	uint32_t                        fSurfaceBoHandles[PANTHOR_MAX_SURFACE_TRACK];
	uint32_t                        fSurfaceBoCount;
	bool                            fSurfaceBoOverflow;
	uint32_t                        fHostBoHandles[64];
	uint32_t                        fHostBoCount;
	uint64_t                        fUserMmioOffset;

	struct panthor_bo *bo(uint32_t handle);
	void freeBoLocked(struct panthor_bo *b);
	bool boMapAddLocked(uint32_t bo_handle, uint32_t vm_id, uint64_t va, uint64_t size);
	void boMapForgetRangeLocked(uint32_t vm_id, uint64_t va, uint64_t size);
	void boMapForgetVmLocked(uint32_t vm_id);
	void boMapUnmapBoLocked(uint32_t bo_handle);
	void flushImportedSurfacesPreSubmitLocked(void);
	void tagImportedSurfacesPostSubmitLocked(uint32_t hw_group, uint32_t queue_idx,
	    uint64_t gpu_seq);
	void completeSurfacesForFenceLocked(struct panthor_sync_fence fence);
	static void onFenceDone(void *ctx, struct panthor_sync_fence fence) {
		static_cast<PearlMali610UserClient *>(ctx)->completeSurfacesForFenceLocked(fence);
	}
	struct panthor_client_vm *findClientVmLocked(uint32_t vm_id);
	struct panthor_syncobj *syncobjLocked(uint32_t handle);
	void recordTimelineFenceLocked(struct panthor_syncobj *so, uint64_t point,
	    struct panthor_sync_fence fence);
	IOReturn waitSyncTargetsUnlocked(const uint32_t *handles, const uint64_t *points,
	    uint32_t count, uint32_t flags, int64_t timeout_nsec, uint32_t *out_first);
	void diagSampleBigBos(void);

	IOReturn devQuery(struct drm_panthor_dev_query *q);
	IOReturn vmCreate(struct drm_panthor_vm_create *req);
	IOReturn vmDestroy(struct drm_panthor_vm_destroy *req);
	IOReturn vmBind(struct drm_panthor_vm_bind *req);
	IOReturn vmGetState(struct drm_panthor_vm_get_state *req);
	IOReturn boCreate(struct drm_panthor_bo_create *req);
	IOReturn boCreateHost(struct drm_panthor_bo_create_host *req,
	    struct panthor_host_import_probe *probe);
	IOReturn boCreateHostUnlocked(struct drm_panthor_bo_create_host *req,
	    struct panthor_host_import_probe *probe);
	IOReturn boMmapOffset(struct drm_panthor_bo_mmap_offset *req);
	IOReturn boSync(struct drm_panthor_bo_sync *req);
	IOReturn boQueryInfo(struct drm_panthor_bo_query_info *req);
	IOReturn groupCreate(struct drm_panthor_group_create *req);
	IOReturn groupDestroy(struct drm_panthor_group_destroy *req);
	IOReturn groupSubmit(struct drm_panthor_group_submit *req);
	IOReturn groupGetState(struct drm_panthor_group_get_state *req);
	IOReturn tilerHeapCreate(struct drm_panthor_tiler_heap_create *req);
	IOReturn tilerHeapDestroy(struct drm_panthor_tiler_heap_destroy *req);
	void freeHeapLocked(struct panthor_tiler_heap *h);
	IOReturn surfaceBuffer(struct pearl_surface *req);

	IOReturn syncobjCreate(struct drm_syncobj_create *req);
	IOReturn syncobjDestroy(struct drm_syncobj_destroy *req);
	IOReturn syncobjHandleToFd(struct drm_syncobj_handle *req);
	IOReturn syncobjFdToHandle(struct drm_syncobj_handle *req);
	IOReturn syncobjResetOrSignal(struct drm_syncobj_array *req, bool signal);
	IOReturn syncobjQueryOrTimelineSignal(struct drm_syncobj_timeline_array *req, bool signal);
	IOReturn syncobjTransfer(struct drm_syncobj_transfer *req);

public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
	    IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
	    APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(PearlMali610UserClient, IOUserClient);

bool
PearlMali610UserClient::start(IOService *provider)
{
	if (!pearl_mali610_ready() || !IOUserClient::start(provider)) {
		return false;
	}
	{
		static uint32_t sSvcOpens = 0;
		uint32_t n = __atomic_add_fetch(&sSvcOpens, 1u, __ATOMIC_RELAXED);
		if (n <= 24u) {
			char pname[17] = {};
			proc_selfname(pname, sizeof(pname));
			printf("PearlGPU: MaliService open #%u pid=%d proc=%s\n",
			    n, proc_selfpid(), pname);
		}
	}
	fUserMmioOffset = DRM_PANTHOR_USER_MMIO_OFFSET_64BIT;
	fBos = IONewZero(struct panthor_bo, PANTHOR_MAX_BOS);
	fHeaps = IONewZero(struct panthor_tiler_heap, PANTHOR_MAX_HEAPS);
	fSyncobjs = IONewZero(struct panthor_syncobj, PANTHOR_MAX_SYNCOBJS);
	fBoMaps = IONewZero(struct panthor_bo_map_entry, PANTHOR_MAX_BO_MAPS);
	fSyncFiles = IONewZero(struct panthor_sync_file, PANTHOR_MAX_SYNC_FILES);
	fNextBoMap = 0u;
	if (fBos == NULL || fHeaps == NULL || fSyncobjs == NULL || fBoMaps == NULL ||
	    fSyncFiles == NULL) {
		return false;
	}
	return true;
}

void
PearlMali610UserClient::free(void)
{
	if (fBos != NULL) {
		IODelete(fBos, struct panthor_bo, PANTHOR_MAX_BOS);
		fBos = NULL;
	}
	if (fHeaps != NULL) {
		IODelete(fHeaps, struct panthor_tiler_heap, PANTHOR_MAX_HEAPS);
		fHeaps = NULL;
	}
	if (fSyncobjs != NULL) {
		IODelete(fSyncobjs, struct panthor_syncobj, PANTHOR_MAX_SYNCOBJS);
		fSyncobjs = NULL;
	}
	if (fBoMaps != NULL) {
		IODelete(fBoMaps, struct panthor_bo_map_entry, PANTHOR_MAX_BO_MAPS);
		fBoMaps = NULL;
	}
	if (fSyncFiles != NULL) {
		IODelete(fSyncFiles, struct panthor_sync_file, PANTHOR_MAX_SYNC_FILES);
		fSyncFiles = NULL;
	}
	IOUserClient::free();
}

struct panthor_bo *
PearlMali610UserClient::bo(uint32_t handle)
{
	if (fBos == NULL || handle == 0u || handle > PANTHOR_MAX_BOS ||
	    fBos[handle - 1u].memory == NULL) {
		return NULL;
	}
	return &fBos[handle - 1u];
}

bool
PearlMali610UserClient::boMapAddLocked(uint32_t bo_handle, uint32_t vm_id,
    uint64_t va, uint64_t size)
{
	if (fBoMaps == NULL || bo_handle == 0u || vm_id == 0u || size == 0ull ||
	    va > ~0ull - size) {
		return false;
	}
	uint32_t slot = 0xffffffffu;
	for (uint32_t n = 0; n < PANTHOR_MAX_BO_MAPS; n++) {
		uint32_t i = (fNextBoMap + n) % PANTHOR_MAX_BO_MAPS;
		if (fBoMaps[i].bo_handle == 0u) {
			slot = i;
			break;
		}
	}
	if (slot == 0xffffffffu) {
		static unsigned full_logs;
		if (full_logs++ < 4u) {
			printf("mali: uapi: BO mapping table full; untracked map bo=%u vm=%u va=%#llx size=%#llx\n",
			    bo_handle, vm_id, (unsigned long long)va, (unsigned long long)size);
		}
		return false;
	}
	fBoMaps[slot].bo_handle = bo_handle;
	fBoMaps[slot].vm_id = vm_id;
	fBoMaps[slot].va = va;
	fBoMaps[slot].size = size;
	fNextBoMap = (slot + 1u) % PANTHOR_MAX_BO_MAPS;
	return true;
}

void
PearlMali610UserClient::boMapForgetRangeLocked(uint32_t vm_id, uint64_t va,
    uint64_t size)
{
	if (fBoMaps == NULL || size == 0ull || va > ~0ull - size) {
		return;
	}
	uint64_t uend = va + size;
	for (uint32_t i = 0; i < PANTHOR_MAX_BO_MAPS; i++) {
		struct panthor_bo_map_entry *e = &fBoMaps[i];
		if (e->bo_handle == 0u || e->vm_id != vm_id || e->size == 0ull) {
			continue;
		}
		uint64_t estart = e->va;
		uint64_t eend = estart + e->size;
		if (eend <= estart || estart >= uend || eend <= va) {
			continue;
		}
		if (estart >= va && eend <= uend) {
			memset(e, 0, sizeof(*e));
		} else if (estart < va && eend > uend) {
			uint32_t bo = e->bo_handle;
			uint64_t right_va = uend;
			uint64_t right_size = eend - uend;
			e->size = va - estart;
			(void)boMapAddLocked(bo, vm_id, right_va, right_size);
		} else if (estart < va) {
			e->size = va - estart;
		} else {
			e->va = uend;
			e->size = eend - uend;
		}
	}
}

void
PearlMali610UserClient::boMapForgetVmLocked(uint32_t vm_id)
{
	if (fBoMaps == NULL || vm_id == 0u) {
		return;
	}
	for (uint32_t i = 0; i < PANTHOR_MAX_BO_MAPS; i++) {
		if (fBoMaps[i].bo_handle != 0u && fBoMaps[i].vm_id == vm_id) {
			memset(&fBoMaps[i], 0, sizeof(fBoMaps[i]));
		}
	}
}

void
PearlMali610UserClient::boMapUnmapBoLocked(uint32_t bo_handle)
{
	if (fBoMaps == NULL || bo_handle == 0u) {
		return;
	}
	uint32_t unmapped = 0u, failed = 0u;
	for (uint32_t i = 0; i < PANTHOR_MAX_BO_MAPS; i++) {
		struct panthor_bo_map_entry *e = &fBoMaps[i];
		if (e->bo_handle != bo_handle) {
			continue;
		}
		uint32_t vm_id = e->vm_id;
		uint64_t va = e->va;
		uint64_t size = e->size;
		memset(e, 0, sizeof(*e));
		if (findClientVmLocked(vm_id) == NULL) {
			continue;
		}
		if (pearl_mali610_vm_unmap(vm_id, va, size) == 0) {
			bindRecordInvalidateRangeLocked(vm_id, va, size);
			unmapped++;
		} else {
			failed++;
		}
	}
	if (unmapped != 0u || failed != 0u) {
		static unsigned stale_logs;
		if (stale_logs++ < 8u) {
			printf("mali: uapi: gem close unmapped residual BO ranges bo=%u unmap=%u failed=%u\n",
			    bo_handle, unmapped, failed);
		}
	}
}

static void
panthor_flush_md_poc(IOMemoryDescriptor *md, uint64_t size)
{
	if (md == NULL || size == 0ull) {
		return;
	}
	uint64_t off = 0ull;
	while (off < size) {
		IOByteCount seg_len = 0;
		addr64_t pa = md->getPhysicalSegment((IOByteCount)off, &seg_len,
		    kIOMemoryMapperNone);
		if (pa == 0ull || seg_len == 0) {
			break;
		}
		uint64_t chunk = (uint64_t)seg_len;
		if (chunk > size - off) {
			chunk = size - off;
		}
		vm_offset_t kva = phystokv((uint64_t)pa);
		if (kva != 0) {
			pearl_mali610_flush_dcache((void *)kva, (size_t)chunk);
		}
		off += chunk;
	}
}

void
PearlMali610UserClient::freeBoLocked(struct panthor_bo *b)
{
	if (fBos != NULL) {
		uint32_t handle = (uint32_t)(b - fBos) + 1u;
		boMapUnmapBoLocked(handle);
		if (b->imported) {
			for (uint32_t i = 0; i < fSurfaceBoCount; i++) {
				if (fSurfaceBoHandles[i] == handle) {
					fSurfaceBoHandles[i] = fSurfaceBoHandles[--fSurfaceBoCount];
					break;
				}
			}
		}
		if (b->host && !b->host_readonly) {
			for (uint32_t i = 0; i < fHostBoCount; i++) {
				if (fHostBoHandles[i] == handle) {
					fHostBoHandles[i] = fHostBoHandles[--fHostBoCount];
					break;
				}
			}
		}
	}
	if (b->memory != NULL) {
		if (b->host) {
			/* Unwire the caller's pages: this is what releases them, not the release below. */
			b->memory->complete(b->host_readonly ? kIODirectionOut : kIODirectionInOut);
		}
		OSAddAtomic64(-(SInt64)b->size, (volatile SInt64 *)&gPearlBoBytes);
		bindRecordInvalidateBoLocked(b);
		b->memory->release();
	}
	if (b->surface != NULL) {
		MiniIOSurfaceDrop(b->surface);
	}
	memset(b, 0, sizeof(*b));
}

void
PearlMali610UserClient::flushImportedSurfacesPreSubmitLocked(void)
{
	/* Writable host no-copy buffers (e.g. non-A8Unorm UIKeyboard keycap/layer
	 * bitmaps written by CPU into caller WB memory) must reach DRAM before the
	 * non-coherent Mali reads them. */
	for (uint32_t i = 0; i < fHostBoCount; i++) {
		struct panthor_bo *b = bo(fHostBoHandles[i]);
		if (b != NULL && b->host && !b->host_readonly && b->memory != NULL) {
			panthor_flush_md_poc(b->memory, b->size);
		}
	}
	if (!fSurfaceBoOverflow) {
		for (uint32_t i = 0; i < fSurfaceBoCount; i++) {
			struct panthor_bo *b = bo(fSurfaceBoHandles[i]);
			if (b != NULL && b->imported && b->surface != NULL && b->kva != NULL) {
				if (b->seed_valid && b->surface->kbase != NULL &&
				    b->surface->shared()->seed == b->last_clean_seed) {
					continue;
				}
				pearl_mali610_flush_dcache(b->kva, (size_t)b->size);
				if (b->surface->kbase != NULL) {
					b->last_clean_seed = b->surface->shared()->seed;
					b->seed_valid = true;
				}
			}
		}
		return;
	}
	for (uint32_t i = 0; fBos != NULL && i < PANTHOR_MAX_BOS; i++) {
		struct panthor_bo *b = &fBos[i];
		if (b->memory != NULL && b->imported && b->surface != NULL && b->kva != NULL) {
			if (b->seed_valid && b->surface->kbase != NULL &&
			    b->surface->shared()->seed == b->last_clean_seed) {
				continue;
			}
			pearl_mali610_flush_dcache(b->kva, (size_t)b->size);
			if (b->surface->kbase != NULL) {
				b->last_clean_seed = b->surface->shared()->seed;
				b->seed_valid = true;
			}
		}
	}
}

void
PearlMali610UserClient::tagImportedSurfacesPostSubmitLocked(uint32_t hw_group,
    uint32_t queue_idx, uint64_t gpu_seq)
{
	uint64_t packed = panthor_pack_surface_seq(hw_group, queue_idx, gpu_seq);
	if (packed == 0ull) {
		return;
	}
	if (!fSurfaceBoOverflow) {
		for (uint32_t i = 0; i < fSurfaceBoCount; i++) {
			struct panthor_bo *b = bo(fSurfaceBoHandles[i]);
			if (b != NULL && b->imported && b->surface != NULL) {
				__atomic_store_n(b->surface->gpuSequence(), packed, __ATOMIC_RELEASE);
			}
		}
		return;
	}
	for (uint32_t i = 0; fBos != NULL && i < PANTHOR_MAX_BOS; i++) {
		struct panthor_bo *b = &fBos[i];
		if (b->memory != NULL && b->imported && b->surface != NULL) {
			__atomic_store_n(b->surface->gpuSequence(), packed, __ATOMIC_RELEASE);
		}
	}
}

void
PearlMali610UserClient::completeSurfacesForFenceLocked(struct panthor_sync_fence fence)
{
	if (fence.hw_group == 0u || fence.target_seq == 0ull) {
		return;
	}
	uint32_t limit = fSurfaceBoOverflow ? PANTHOR_MAX_BOS : fSurfaceBoCount;
	for (uint32_t i = 0; i < limit; i++) {
		struct panthor_bo *b = fSurfaceBoOverflow
		    ? (fBos != NULL && fBos[i].memory != NULL ? &fBos[i] : NULL)
		    : bo(fSurfaceBoHandles[i]);
		if (b == NULL || !b->imported || b->surface == NULL) {
			continue;
		}
		uint64_t cur = __atomic_load_n(b->surface->gpuSequence(), __ATOMIC_ACQUIRE);
		if (cur == 0ull) {
			continue;
		}
		uint32_t s_grp = (uint32_t)(cur >> 56);
		uint32_t s_q = (uint32_t)((cur >> 48) & 0xffu);
		uint64_t s_seq = cur & 0x0000ffffffffffffull;
		if (s_grp == fence.hw_group && s_q == fence.queue_idx &&
		    s_seq <= fence.target_seq) {
			if (b->kva != NULL) {
				pearl_mali610_flush_dcache(b->kva, (size_t)b->size);
			}
			(void)__atomic_compare_exchange_n(b->surface->gpuSequence(), &cur, 0ull,
			    false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
		}
	}
}

struct panthor_client_vm *
PearlMali610UserClient::findClientVmLocked(uint32_t vm_id)
{
	if (vm_id == 0u) {
		return NULL;
	}
	for (uint32_t i = 0; i < PANTHOR_MAX_CLIENT_VMS; i++) {
		if (fVms[i].active && fVms[i].vm_id == vm_id) {
			return &fVms[i];
		}
	}
	return NULL;
}

struct panthor_syncobj *
PearlMali610UserClient::syncobjLocked(uint32_t handle)
{
	if (fSyncobjs == NULL || handle == 0u || handle > PANTHOR_MAX_SYNCOBJS ||
	    !fSyncobjs[handle - 1u].in_use) {
		return NULL;
	}
	return &fSyncobjs[handle - 1u];
}

void
PearlMali610UserClient::recordTimelineFenceLocked(struct panthor_syncobj *so, uint64_t point,
    struct panthor_sync_fence fence)
{
	if (so == NULL) {
		return;
	}
	if (point == 0ull) {
		syncobjReplaceBinarySingleLocked(so, &fence);
		return;
	}
	bool immediate = panthor_fence_is_immediate(&fence);
	syncobjAddTimelinePointLocked(so, point, immediate, immediate ? NULL : &fence,
	    immediate ? 0u : 1u);
}

/*
 * Diagnostic: after a fence completes, look at the large imported BOs (the
 * shared display surfaces, 10498048 B) through a kernel mapping and count
 * non-black sample points. Tells a GPU that never wrote from a display path
 * reading stale memory.
 */
void
PearlMali610UserClient::diagSampleBigBos(void)
{
	static uint32_t sRounds = 0u;
	if (sRounds >= 40u || gPanthorLock == NULL) {
		return;
	}
	sRounds++;
	IOLockLock(gPanthorLock);
	for (uint32_t i = 0; i < PANTHOR_MAX_BOS; i++) {
		struct panthor_bo *b = &fBos[i];
		if (b->memory == NULL || b->size < 65536ull) {
			continue;
		}
		IOMemoryMap *m = b->memory->map(kIOMapAnywhere | kIOMapReadOnly);
		if (m == NULL) {
			continue;
		}
		const uint8_t *base = (const uint8_t *)m->getVirtualAddress();
		const uint64_t len = m->getLength();
		pearl_mali610_flush_dcache((void *)base, (size_t)len);
		if (b->size < (1ull << 20)) {
			if (sRounds <= 2u || b->size == 188416ull) {
				uint64_t nzb = 0ull;
				uint32_t firstv = 0u;
				for (uint64_t o = 0; o + 4ull <= len; o += 4ull) {
					uint32_t v = 0u;
					memcpy(&v, base + o, 4);
					if (v != 0u) {
						if (nzb == 0ull) firstv = v;
						nzb++;
					}
				}
				printf("PearlGPU: BOSM r=%u h=%u size=%llu fl=%#x/%u/%u/%u nz4=%llu/%llu first=%08x\n",
				    sRounds, i + 1u, (unsigned long long)b->size,
				    (unsigned)b->create_flags, b->imported ? 1u : 0u,
				    b->host ? 1u : 0u, b->host_readonly ? 1u : 0u,
				    (unsigned long long)nzb, (unsigned long long)(len / 4ull), firstv);
			}
			m->release();
			continue;
		}
		uint64_t stride = 4352ull, w = 1080ull, h = 2412ull;
		uint32_t nz = 0u, cnt = 0u, first = 0u;
		uint32_t minr = 24u, maxr = 0u, minc = 24u, maxc = 0u, firstnz = 0u;
		for (uint32_t r = 0; r < 24; r++) {
			uint32_t y = (r * (uint32_t)(h - 1)) / 23u;
			for (uint32_t c = 0; c < 24; c++) {
				uint32_t x = (c * (uint32_t)(w - 1)) / 23u;
				uint64_t off = (uint64_t)y * stride + (uint64_t)x * 4ull;
				uint32_t v = 0;
				if (off + 4ull <= len) {
					memcpy(&v, base + off, 4);
				}
				if (cnt == 0u) first = v;
				if (v != 0u && v != 0xff000000u) {
					if (nz == 0u) firstnz = v;
					if (r < minr) minr = r;
					if (r > maxr) maxr = r;
					if (c < minc) minc = c;
					if (c > maxc) maxc = c;
					nz++;
				}
				cnt++;
			}
		}
		printf("PearlGPU: BOCHK r=%u h=%u size=%llu fl=%#x/%u/%u nz=%u/%u first=0x%08x nzfirst=%08x box=%u,%u..%u,%u\n",
		    sRounds, i + 1u, (unsigned long long)b->size,
		    (unsigned)b->create_flags, b->imported ? 1u : 0u, b->host ? 1u : 0u,
		    nz, cnt, first, firstnz, minc, minr, maxc, maxr);
		if (false && nz > 0u && b->size >= (2ull << 20) && (sRounds == 17u || sRounds == 20u)) {
			const uint64_t step = len / 576ull;
			for (uint32_t r = 0; r < 24; r++) {
				char line[25];
				for (uint32_t c = 0; c < 24; c++) {
					uint64_t off = ((uint64_t)r * 24ull + c) * step;
					uint32_t v = 0;
					if (off + 4ull <= len) {
						memcpy(&v, base + off, 4);
					}
					uint32_t sum = (v & 0xffu) + ((v >> 8) & 0xffu) +
					    ((v >> 16) & 0xffu) + ((v >> 24) & 0xffu);
					line[c] = sum == 0u ? '.' :
					    (sum < 128u ? ':' : (sum < 512u ? '+' : (sum < 2048u ? '*' : '#')));
				}
				line[24] = '\0';
				printf("PearlGPU: BOMAP h=%u %s\n", i + 1u, line);
			}
		}
		m->release();
	}
	IOLockUnlock(gPanthorLock);
}

/* Called WITHOUT gPanthorLock held so sleep polls never block other UAPI requests. */
IOReturn
PearlMali610UserClient::waitSyncTargetsUnlocked(const uint32_t *handles, const uint64_t *points,
    uint32_t count, uint32_t flags, int64_t timeout_nsec, uint32_t *out_first)
{
	if (count == 0u || count > PANTHOR_MAX_WAIT_HANDLES) {
		return kIOReturnBadArgument;
	}
	bool wait_all = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) != 0u;
	bool wait_for_submit = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) != 0u;
	bool wait_avail = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE) != 0u;

	uint64_t start_ns = panthor_now_ns();
	uint64_t budget_ns = 0ull;
	if (timeout_nsec <= 0) {
		budget_ns = 0ull;
	} else if ((uint64_t)timeout_nsec >= 0x7fffffffffffffffull) {
		budget_ns = PANTHOR_WAIT_CAP_NS;
	} else if ((uint64_t)timeout_nsec > start_ns) {
		budget_ns = (uint64_t)timeout_nsec - start_ns;
		if (budget_ns > PANTHOR_WAIT_CAP_NS) {
			budget_ns = PANTHOR_WAIT_CAP_NS;
		}
	}
	uint64_t deadline_ns = start_ns + budget_ns;
	uint32_t last_hw_group = 0u;
	unsigned spins = 0u;

	for (;;) {
		bool all_ready = true;
		uint32_t first_ready = 0xffffffffu;
		int poll_err = 0;

		IOLockLock(gPanthorLock);
		for (uint32_t i = 0; i < count; i++) {
			uint64_t pt = points ? points[i] : 0ull;
			struct panthor_syncobj *so = syncobjLocked(handles[i]);
			if (so == NULL) {
				IOLockUnlock(gPanthorLock);
				return kIOReturnBadArgument;
			}
			if (!wait_avail) {
				int perr = syncobjUpdateLocked(so, onFenceDone, this);
				if (perr != 0 && poll_err == 0) {
					poll_err = perr;
				}
			}
			bool is_ready = false;
			bool unsubmitted = false;
			if (pt == 0ull) {
				if (wait_avail) {
					if (so->max_point > 0ull || so->binary_signaled ||
					    so->binary_count > 0u) {
						is_ready = true;
					} else {
						unsubmitted = true;
					}
				} else {
					struct panthor_sync_condition cond;
					if (!syncobjGetConditionLocked(so, 0ull, &cond)) {
						unsubmitted = true;
					} else {
						is_ready = cond.signaled;
						if (!is_ready && cond.hw_group != 0u) {
							last_hw_group = cond.hw_group;
						}
					}
				}
			} else if (pt > so->max_point) {
				unsubmitted = true;
			} else if (wait_avail) {
				is_ready = true;
			} else {
				struct panthor_sync_condition cond;
				if (!syncobjGetConditionLocked(so, pt, &cond)) {
					unsubmitted = true;
				} else {
					is_ready = cond.signaled;
					if (!is_ready && cond.hw_group != 0u) {
						last_hw_group = cond.hw_group;
					}
				}
			}
			if (unsubmitted && !wait_for_submit) {
				IOLockUnlock(gPanthorLock);
				return kIOReturnNotFound;
			}
			if (is_ready) {
				if (first_ready == 0xffffffffu) {
					first_ready = i;
				}
			} else {
				all_ready = false;
			}
		}
		IOLockUnlock(gPanthorLock);

		if (poll_err != 0) {
			pearl_mali610_report_fault("syncobj wait poll error");
			return panthor_errno_to_ior(poll_err);
		}
		if ((wait_all && all_ready) || (!wait_all && first_ready != 0xffffffffu)) {
			if (out_first != NULL && !wait_all) {
				*out_first = first_ready;
			}
			return kIOReturnSuccess;
		}

		if (!pearl_mali610_ready()) {
			return kIOReturnNotReady;
		}
		uint64_t now_ns = panthor_now_ns();
		if (now_ns >= deadline_ns) {
			if (budget_ns >= NSEC_PER_SEC && last_hw_group != 0u) {
				pearl_mali610_group_mark_timedout(last_hw_group);
				pearl_mali610_report_fault("syncobj wait timeout");
			}
			{
				static uint32_t sWaitTo = 0;
				uint32_t wn = __atomic_add_fetch(&sWaitTo, 1u, __ATOMIC_RELAXED);
				if (wn <= 120u) {
					printf("PearlGPU: WAIT timeout #%u n=%u flags=%#x start=%llu budget=%llu grp=%u pid=%d\n",
					    wn, count, flags,
					    (unsigned long long)start_ns,
					    (unsigned long long)budget_ns, last_hw_group, proc_selfpid());
				}
			}
			return kIOReturnTimeout;
		}
		if (spins < 4u) {
			delay(25);
		} else {
			uint64_t rem_us = (deadline_ns - now_ns) / 1000ull;
			if (rem_us < 25u) {
				delay(25);
			} else {
				uint64_t sleep_us = rem_us < 250u ? rem_us : 250u;
				uint64_t wake_dl = 0ull;
				clock_interval_to_deadline((uint32_t)sleep_us, NSEC_PER_USEC, &wake_dl);
				(void)assert_wait_deadline((event_t)this, THREAD_UNINT, wake_dl);
				thread_block(THREAD_CONTINUE_NULL);
			}
		}
		spins++;
	}
}

IOReturn
PearlMali610UserClient::devQuery(struct drm_panthor_dev_query *q)
{
	union {
		struct mali610_gpu_info gpu;
		struct mali610_csif_info csif;
		struct mali610_timestamp_info ts;
		struct drm_panthor_group_priorities_info prio;
		struct drm_panthor_mmu_info mmu;
	} info;
	size_t kern_size = 0;

	memset(&info, 0, sizeof(info));
	switch (q->type) {
	case DRM_PANTHOR_DEV_QUERY_GPU_INFO:
		kern_size = sizeof(info.gpu);
		if (q->pointer != 0ull && !pearl_mali610_query_gpu_info(&info.gpu)) {
			return kIOReturnNotReady;
		}
		break;
	case DRM_PANTHOR_DEV_QUERY_CSIF_INFO:
		kern_size = sizeof(info.csif);
		if (q->pointer != 0ull && !pearl_mali610_query_csif_info(&info.csif)) {
			return kIOReturnNotReady;
		}
		break;
	case DRM_PANTHOR_DEV_QUERY_TIMESTAMP_INFO:
		kern_size = sizeof(info.ts);
		if (q->pointer != 0ull) {
			size_t in_sz = q->size < kern_size ? (size_t)q->size : kern_size;
			if (in_sz > 0 && copyin((user_addr_t)q->pointer, &info.ts, in_sz) != 0) {
				return kIOReturnVMError;
			}
			if (!pearl_mali610_query_timestamp_info(&info.ts)) {
				return kIOReturnNotReady;
			}
		}
		break;
	case DRM_PANTHOR_DEV_QUERY_GROUP_PRIORITIES_INFO:
		kern_size = sizeof(info.prio);
		info.prio.allowed_mask = 0x7u;          /* LOW | MEDIUM | HIGH */
		break;
	case DRM_PANTHOR_DEV_QUERY_MMU_INFO:
		kern_size = sizeof(info.mmu);
		info.mmu.page_size_bitmap = 0x1000ull;  /* 4 KiB GPU MMU leaf granule */
		break;
	default:
		return kIOReturnBadArgument;
	}

	if (q->pointer == 0ull) {
		q->size = (uint32_t)kern_size;
		return kIOReturnSuccess;
	}
	if (q->size > 4096u) {
		return kIOReturnBadArgument;
	}
	size_t copy_sz = (size_t)q->size < kern_size ? (size_t)q->size : kern_size;
	if (copy_sz > 0 && copyout(&info, (user_addr_t)q->pointer, copy_sz) != 0) {
		return kIOReturnVMError;
	}
	if ((size_t)q->size > kern_size) {
		uint8_t zeroes[64];
		memset(zeroes, 0, sizeof(zeroes));
		size_t rem = (size_t)q->size - kern_size;
		size_t off = kern_size;
		while (rem > 0) {
			size_t chunk = rem > sizeof(zeroes) ? sizeof(zeroes) : rem;
			if (copyout(zeroes, (user_addr_t)(q->pointer + off), chunk) != 0) {
				return kIOReturnVMError;
			}
			off += chunk;
			rem -= chunk;
		}
	}
	q->size = (uint32_t)copy_sz;
	return kIOReturnSuccess;
}

IOReturn
PearlMali610UserClient::vmCreate(struct drm_panthor_vm_create *req)
{
	if (req->flags != 0u) {
		return kIOReturnBadArgument;
	}
	struct panthor_client_vm *slot = NULL;
	for (uint32_t i = 0; i < PANTHOR_MAX_CLIENT_VMS; i++) {
		if (!fVms[i].active) {
			slot = &fVms[i];
			break;
		}
	}
	if (slot == NULL) {
		return kIOReturnNoResources;
	}
	uint64_t uva = req->user_va_range;
	uint32_t vm_id = 0u;
	int err = pearl_mali610_vm_create(&uva, &vm_id);
	if (err != 0) {
		return panthor_errno_to_ior(err);
	}
	slot->active = true;
	slot->vm_id = vm_id;
	slot->user_va_range = uva;
	req->id = vm_id;
	req->user_va_range = uva;
	return kIOReturnSuccess;
}

void
PearlMali610UserClient::freeHeapLocked(struct panthor_tiler_heap *h)
{
	if (h == NULL || !h->active) {
		return;
	}
	struct panthor_tiler_heap **pp = &gActiveHeapList;
	while (*pp != NULL) {
		if (*pp == h) {
			*pp = h->global_next;
			break;
		}
		pp = &(*pp)->global_next;
	}
	h->global_next = NULL;

	struct panthor_heap_chunk *c = h->chunk_head;
	while (c != NULL) {
		struct panthor_heap_chunk *next = c->next;
		if (c->gpu_va != 0ull) {
			(void)pearl_mali610_vm_unmap(h->vm_id, c->gpu_va, h->chunk_size);
			pearl_mali610_vm_free_kernel_va(h->vm_id, c->gpu_va, h->chunk_size);
		}
		OSSafeReleaseNULL(c->mem);
		IODelete(c, struct panthor_heap_chunk, 1);
		c = next;
	}
	h->chunk_head = NULL;
	h->chunk_tail = NULL;

	if (h->ctx_gpu_va != 0ull) {
		(void)pearl_mali610_vm_unmap(h->vm_id, h->ctx_gpu_va, 0x1000ull);
		pearl_mali610_vm_free_kernel_va(h->vm_id, h->ctx_gpu_va, 0x1000ull);
	}
	OSSafeReleaseNULL(h->ctx_mem);
	memset(h, 0, sizeof(*h));
}

IOReturn
PearlMali610UserClient::vmDestroy(struct drm_panthor_vm_destroy *req)
{
	if (req->pad != 0u) {
		return kIOReturnBadArgument;
	}
	struct panthor_client_vm *cvm = findClientVmLocked(req->id);
	if (cvm == NULL) {
		return kIOReturnBadArgument;
	}
	for (uint32_t g = 0; g < PANTHOR_MAX_CLIENT_GROUPS; g++) {
		if (fGroups[g] != 0u && fGroupVms[g] == req->id) {
			uint32_t hw_grp = fGroups[g];
			fGroups[g] = 0u;
			fGroupVms[g] = 0u;
			(void)pearl_mali610_group_destroy(hw_grp);
		}
	}
	for (uint32_t i = 0; fHeaps != NULL && i < PANTHOR_MAX_HEAPS; i++) {
		if (fHeaps[i].active && fHeaps[i].vm_id == req->id) {
			freeHeapLocked(&fHeaps[i]);
		}
	}
	boMapForgetVmLocked(req->id);
	bindRecordInvalidateVmLocked(req->id);
	int err = pearl_mali610_vm_destroy(req->id);
	memset(cvm, 0, sizeof(*cvm));
	panthor_publish_flush_id();
	return panthor_errno_to_ior(err);
}

IOReturn
PearlMali610UserClient::vmGetState(struct drm_panthor_vm_get_state *req)
{
	if (findClientVmLocked(req->vm_id) == NULL) {
		return kIOReturnBadArgument;
	}
	uint32_t st = 0u;
	int err = pearl_mali610_vm_get_state(req->vm_id, &st);
	if (err == 0) {
		req->state = st;
	}
	return panthor_errno_to_ior(err);
}

/* Called WITHOUT gPanthorLock so async wait sync_ops can poll safely. */
IOReturn
PearlMali610UserClient::vmBind(struct drm_panthor_vm_bind *req)
{
	if ((req->flags & ~DRM_PANTHOR_VM_BIND_ASYNC) != 0u) {
		return kIOReturnBadArgument;
	}
	if (req->ops.count == 0u) {
		return kIOReturnSuccess;
	}
	if (req->ops.array == 0ull || req->ops.stride < 40u ||
	    req->ops.count > PANTHOR_MAX_BIND_OPS) {
		return kIOReturnBadArgument;
	}
	bool is_async = (req->flags & DRM_PANTHOR_VM_BIND_ASYNC) != 0u;

	for (uint32_t idx = 0; idx < req->ops.count; idx++) {
		struct drm_panthor_vm_bind_op op;
		int cerr = panthor_copyin_stride(req->ops.array, req->ops.stride, idx,
		    &op, sizeof(op));
		if (cerr != 0) {
			return cerr == EFAULT ? kIOReturnVMError : kIOReturnBadArgument;
		}
		if (!is_async && op.syncs.count != 0u) {
			return kIOReturnBadArgument;
		}
		if (op.syncs.count > PANTHOR_MAX_SYNC_OPS ||
		    (op.syncs.count != 0u &&
		    (op.syncs.array == 0ull || op.syncs.stride < sizeof(struct drm_panthor_sync_op)))) {
			return kIOReturnBadArgument;
		}

		/* Process WAIT sync_ops before performing the bind op. */
		for (uint32_t s = 0; s < op.syncs.count; s++) {
			struct drm_panthor_sync_op sop;
			cerr = panthor_copyin_stride(op.syncs.array, op.syncs.stride, s,
			    &sop, sizeof(sop));
			if (cerr != 0) {
				return cerr == EFAULT ? kIOReturnVMError : kIOReturnBadArgument;
			}
			uint32_t htype = sop.flags & DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK;
			if ((sop.flags & ~(DRM_PANTHOR_SYNC_OP_SIGNAL |
			    DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK)) != 0u ||
			    htype > DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ ||
			    (htype == DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_SYNCOBJ &&
			    sop.timeline_value != 0ull)) {
				return kIOReturnBadArgument;
			}
			if ((sop.flags & DRM_PANTHOR_SYNC_OP_SIGNAL) == 0u) {
				uint64_t pt = (htype == DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ)
				    ? sop.timeline_value : 0ull;
				IOReturn wret = waitSyncTargetsUnlocked(&sop.handle,
				    htype == DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ ? &pt : NULL,
				    1u, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, 0x7fffffffffffffffll, NULL);
				if (wret != kIOReturnSuccess) {
					return wret;
				}
			}
		}

		uint32_t op_type = op.flags & DRM_PANTHOR_VM_BIND_OP_TYPE_MASK;
		uint32_t low_flags = op.flags & ~DRM_PANTHOR_VM_BIND_OP_TYPE_MASK;

		IOLockLock(gPanthorLock);
		struct panthor_client_vm *cvm = findClientVmLocked(req->vm_id);
		if (cvm == NULL) {
			IOLockUnlock(gPanthorLock);
			return kIOReturnBadArgument;
		}
		IOReturn op_ret = kIOReturnSuccess;

		if (op_type == DRM_PANTHOR_VM_BIND_OP_TYPE_MAP) {
			if ((low_flags & ~DRM_PANTHOR_VM_BIND_OP_FLAGS_VALID) != 0u ||
			    op.size == 0ull || (op.va & 0xfffull) != 0ull ||
			    (op.size & 0xfffull) != 0ull || (op.bo_offset & 0xfffull) != 0ull ||
			    op.va >= cvm->user_va_range || op.size > cvm->user_va_range - op.va) {
				IOLockUnlock(gPanthorLock);
				return kIOReturnBadArgument;
			}
			struct panthor_bo *b = bo(op.bo_handle);
			if (b == NULL || op.bo_offset >= b->size ||
			    op.size > b->size - op.bo_offset ||
			    (b->exclusive_vm_id != 0u && b->exclusive_vm_id != req->vm_id)) {
				IOLockUnlock(gPanthorLock);
				return kIOReturnBadArgument;
			}
			/* Match mainline panthor_mmu.c:1092: respect PanVK's own UNCACHED flag
			 * and leave GPU-private, WC, imported, and host BOs Mali L2/LSC cached
			 * (IDX_CACHE = 0x88, SH_MIDGARD_INNER). pearl_mali610_queue_submit()
			 * brackets every CALL with FLUSH_CACHE2(L2=CI, LSC=CI, OTHER=INV)
			 * before SYNC_ADD64 so all GPU writes reach DRAM cleanly.
			 * Boot-arg mali_l2=0 restores legacy forced-UNCACHED for A/B debug. */
			static int gMaliL2Cache = -1;
			if (gMaliL2Cache < 0) {
				int v = 1;
				PE_parse_boot_argn("mali_l2", &v, sizeof(v));
				gMaliL2Cache = (v != 0) ? 1 : 0;
				printf("PearlGPU: Mali L2 user-VM caching=%d\n", gMaliL2Cache);
			}
			uint32_t mflags = low_flags;
			if (!gMaliL2Cache && (b->host || b->imported ||
			    (b->create_flags & DRM_PANTHOR_BO_WB_MMAP) == 0u)) {
				mflags |= DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED;
			}
			if (b->host_readonly) {
				mflags |= DRM_PANTHOR_VM_BIND_OP_MAP_READONLY;
			}
			uint64_t pas_stack[64];
			uint64_t *pas = pas_stack;
			uint32_t chunk_cap = 64u;
			uint64_t total_4k = op.size >> 12;
			uint64_t done_4k = 0ull;
			uint64_t *heap_pas = NULL;
			const size_t heap_pas_bytes = 4096u * sizeof(uint64_t);
			if (total_4k > 64ull) {
				heap_pas = (uint64_t *)kalloc_data(heap_pas_bytes, Z_WAITOK);
				if (heap_pas != NULL) {
					pas = heap_pas;
					chunk_cap = 4096u;
				}
			}
			while (done_4k < total_4k) {
				uint32_t batch = (total_4k - done_4k) > chunk_cap
				    ? chunk_cap : (uint32_t)(total_4k - done_4k);
				for (uint32_t p = 0; p < batch; p++) {
					IOByteCount seg_len = 0;
					uint64_t bo_off = op.bo_offset + ((done_4k + p) << 12);
					addr64_t phys = b->memory->getPhysicalSegment(
					    (IOByteCount)bo_off, &seg_len, kIOMemoryMapperNone);
					if (phys == 0ull) {
						op_ret = kIOReturnVMError;
						break;
					}
					pas[p] = (uint64_t)phys;
				}
				if (op_ret != kIOReturnSuccess) {
					break;
				}
				int merr = pearl_mali610_vm_map_pas(req->vm_id,
				    op.va + (done_4k << 12), pas, batch, mflags);
				if (merr != 0) {
					op_ret = panthor_errno_to_ior(merr);
					break;
				}
				if (done_4k == 0ull) {
					/* The first 64 bindings are enough to read the address map PanVK builds. */
					static unsigned bind_logs;
					static unsigned bind_big_logs;
					static unsigned bind_ro_logs;
					if (bind_logs < 64u) {
						bind_logs++;
						printf("mali: uapi bind %u: vm=%u va=%#llx size=%#llx "
						    "bo=%u off=%#llx pa0=%#llx flags=%#x\n",
						    bind_logs, req->vm_id,
						    (unsigned long long)op.va, (unsigned long long)op.size,
						    op.bo_handle, (unsigned long long)op.bo_offset,
						    (unsigned long long)pas[0], mflags);
					} else if (b->size >= (4ull << 20) && bind_big_logs < 48u) {
						bind_big_logs++;
						printf("mali: uapi bind BIG %u: vm=%u va=%#llx size=%#llx "
						    "bo=%u bo_size=%#llx pa0=%#llx flags=%#x\n",
						    bind_big_logs, req->vm_id,
						    (unsigned long long)op.va, (unsigned long long)op.size,
						    op.bo_handle, (unsigned long long)b->size,
						    (unsigned long long)pas[0], mflags);
					} else if (b->host_readonly && bind_ro_logs < 48u) {
						bind_ro_logs++;
						printf("mali: uapi bind RO %u: vm=%u va=%#llx size=%#llx "
						    "bo=%u bo_size=%#llx pa0=%#llx flags=%#x\n",
						    bind_ro_logs, req->vm_id,
						    (unsigned long long)op.va, (unsigned long long)op.size,
						    op.bo_handle, (unsigned long long)b->size,
						    (unsigned long long)pas[0], mflags);
					}
				}
				done_4k += batch;
			}
			if (heap_pas != NULL) {
				kfree_data(heap_pas, heap_pas_bytes);
			}
			if (op_ret == kIOReturnSuccess) {
				boMapForgetRangeLocked(req->vm_id, op.va, op.size);
				(void)boMapAddLocked(op.bo_handle, req->vm_id, op.va, op.size);
			} else {
				/* Roll back any partial page-table install from this failing map. */
				(void)pearl_mali610_vm_unmap(req->vm_id, op.va, op.size);
			}
			/*
			 * Remember where this range lives on the CPU side: the fault report reads the command
			 * stream of a stuck queue through it, and must not map memory there (that path runs
			 * with the API lock held).
			 */
			bindRecordInvalidateRangeLocked(req->vm_id, op.va, op.size);
			if (b->kva != NULL) {
				struct pearl_bind_record *rec = NULL;
				for (unsigned i = 0; i < kBindRecordCount; i++) {
					if (gBindRecords[i].size == 0ull) {
						rec = &gBindRecords[i];
						break;
					}
				}
				if (rec == NULL) {
					rec = &gBindRecords[gBindRecordNext % kBindRecordCount];
					gBindRecordNext++;
				}
				rec->vm_id = req->vm_id;
				rec->va = op.va;
				rec->size = op.size;
				rec->kva = (uint64_t)(uintptr_t)b->kva + op.bo_offset;
				rec->bo = b;
			}
			panthor_publish_flush_id();
		} else if (op_type == DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP) {
			if (low_flags != 0u || op.bo_handle != 0u || op.bo_offset != 0ull ||
			    op.size == 0ull || (op.va & 0xfffull) != 0ull ||
			    (op.size & 0xfffull) != 0ull ||
			    op.va >= cvm->user_va_range || op.size > cvm->user_va_range - op.va) {
				IOLockUnlock(gPanthorLock);
				return kIOReturnBadArgument;
			}
			bindRecordInvalidateRangeLocked(req->vm_id, op.va, op.size);
			int uerr = pearl_mali610_vm_unmap(req->vm_id, op.va, op.size);
			if (uerr == 0) {
				boMapForgetRangeLocked(req->vm_id, op.va, op.size);
			}
			op_ret = panthor_errno_to_ior(uerr);
			panthor_publish_flush_id();
		} else if (op_type == DRM_PANTHOR_VM_BIND_OP_TYPE_SYNC_ONLY) {
			if (!is_async || op.syncs.count == 0u || low_flags != 0u ||
			    op.bo_handle != 0u || op.bo_offset != 0ull ||
			    op.va != 0ull || op.size != 0ull) {
				IOLockUnlock(gPanthorLock);
				return kIOReturnBadArgument;
			}
		} else {
			IOLockUnlock(gPanthorLock);
			return kIOReturnBadArgument;
		}

		if (op_ret != kIOReturnSuccess) {
			IOLockUnlock(gPanthorLock);
			return op_ret;
		}

		/* Signal out-syncobjs immediately since VM_BIND completed synchronously. */
		for (uint32_t s = 0; s < op.syncs.count; s++) {
			struct drm_panthor_sync_op sop;
			if (panthor_copyin_stride(op.syncs.array, op.syncs.stride, s,
			    &sop, sizeof(sop)) != 0) {
				IOLockUnlock(gPanthorLock);
				return kIOReturnVMError;
			}
			if ((sop.flags & DRM_PANTHOR_SYNC_OP_SIGNAL) != 0u) {
				struct panthor_syncobj *so = syncobjLocked(sop.handle);
				if (so == NULL) {
					IOLockUnlock(gPanthorLock);
					return kIOReturnBadArgument;
				}
				uint32_t htype = sop.flags & DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK;
				if (htype == DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ) {
					struct panthor_sync_fence imm = { 0u, 0u, 0ull };
					recordTimelineFenceLocked(so, sop.timeline_value, imm);
				} else {
					syncobjReplaceBinaryLocked(so, true, NULL, 0u);
				}
			}
		}
		IOLockUnlock(gPanthorLock);
	}
	return kIOReturnSuccess;
}

IOReturn
PearlMali610UserClient::boCreate(struct drm_panthor_bo_create *req)
{
	if (req->pad != 0u ||
	    (req->flags & ~(DRM_PANTHOR_BO_NO_MMAP | DRM_PANTHOR_BO_WB_MMAP)) != 0u ||
	    ((req->flags & DRM_PANTHOR_BO_NO_MMAP) != 0u &&
	    (req->flags & DRM_PANTHOR_BO_WB_MMAP) != 0u)) {
		return kIOReturnBadArgument;
	}
	if (req->exclusive_vm_id != 0u && findClientVmLocked(req->exclusive_vm_id) == NULL) {
		return kIOReturnBadArgument;
	}
	if (req->size == 0ull || req->size > PANTHOR_MAX_BO_SIZE) {
		return kIOReturnBadArgument;
	}
	uint64_t alloc_size = round_page_64(req->size);
	if (alloc_size == 0ull || alloc_size > PANTHOR_MAX_BO_SIZE) {
		return kIOReturnBadArgument;
	}

	struct panthor_bo *slot = NULL;
	uint32_t handle = 0u;
	for (uint32_t n = 0; n < PANTHOR_MAX_BOS; n++) {
		uint32_t i = (fNextBo + n) % PANTHOR_MAX_BOS;
		if (fBos[i].memory == NULL) {
			slot = &fBos[i];
			handle = i + 1u;
			fNextBo = i + 1u;
			break;
		}
	}
	if (slot == NULL) {
		return kIOReturnNoResources;
	}

	IOOptionBits opts = kIODirectionInOut | kIOMemoryKernelUserShared;
	if ((req->flags & DRM_PANTHOR_BO_WB_MMAP) == 0u) {
		opts |= kIOMapWriteCombineCache;
	}
	IOBufferMemoryDescriptor *mem = IOBufferMemoryDescriptor::inTaskWithOptions(
	    kernel_task, opts, (vm_size_t)alloc_size, PAGE_SIZE);
	if (mem == NULL) {
		return kIOReturnNoMemory;
	}
	void *kva = mem->getBytesNoCopy();
	if (kva != NULL) {
		memset(kva, 0, (size_t)alloc_size);
		/* getBytesNoCopy() is the allocator's kernel view. Drain its zeroes
		 * before a WC user mapping or the GPU owns the pages; selecting WC
		 * for the descriptor does not make dirty allocator aliases harmless. */
		pearl_mali610_flush_dcache(kva, (size_t)alloc_size);
	}

	memset(slot, 0, sizeof(*slot));
	slot->memory = mem;
	slot->kva = kva;
	slot->size = alloc_size;
	slot->create_flags = req->flags;
	OSAddAtomic64((SInt64)alloc_size, (volatile SInt64 *)&gPearlBoBytes);
	slot->exclusive_vm_id = req->exclusive_vm_id;
	slot->imported = false;

	req->size = alloc_size;
	req->handle = handle;
	return kIOReturnSuccess;
}

/*
 * A BO over an IOSurface the caller has mapped.
 *
 * The Metal runtime imports a drawable through its user mapping, but that mapping is created with
 * a cache mode (write-back or write-through) and the generic address-range wire below cannot pin
 * it: both the writable and the read-only prepare fail, so every drawable import returned
 * VK_ERROR_INVALID_EXTERNAL_HANDLE.  The surface's own IOMemoryDescriptor names exactly the same
 * physical pages and is already wired, so bind a subrange of it instead.  The MiniIOSurface
 * adapter keeps the existing surface tracking (cache flush before submit, sequence tag after it)
 * working unchanged.
 */
static IOReturn
boCreateHostSurface(struct panthor_bo *slot, task_t task, uint64_t ptr, uint64_t size)
{
	mach_vm_address_t base = 0;
	YukinoSurface *y = yukino_surface_for_address(task, (mach_vm_address_t)ptr,
	    (mach_vm_size_t)size, &base);
	if (y == NULL) {
		return kIOReturnNotFound;
	}
	MiniIOSurface *s = MiniIOSurfaceCopy(y->id);
	/* The two surface tables number independently: never wrap another table's sid. */
	if (s == NULL || s->yukino != y || s->yukino->memory == NULL) {
		MiniIOSurfaceDrop(s);
		y->release();
		return kIOReturnNoMemory;
	}
	y->release();
	const uint64_t offset = ptr - (uint64_t)base;
	const uint64_t surface_size = round_page_64(s->yukino->allocSize);
	if (offset > surface_size || size > surface_size - offset) {
		MiniIOSurfaceDrop(s);
		return kIOReturnBadArgument;
	}
	IOMemoryDescriptor *sub = IOSubMemoryDescriptor::withSubRange(
	    s->yukino->memory, (IOByteCount)offset, (IOByteCount)size, kIODirectionInOut);
	if (sub == NULL) {
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	memset(slot, 0, sizeof(*slot));
	slot->memory = sub;
	slot->kva = s->kpixels != NULL ? s->kpixels + offset : NULL;
	slot->surface = s;
	slot->size = size;
	slot->create_flags = DRM_PANTHOR_BO_WB_MMAP;
	slot->imported = true;
	if (slot->kva != NULL) {
		pearl_mali610_flush_dcache(slot->kva, (size_t)size);
	}
	if (s->kbase != NULL) {
		slot->last_clean_seed = s->shared()->seed;
		slot->seed_valid = true;
	}
	return kIOReturnSuccess;
}

/*
 * A BO over the caller's own pages. This is Panthor's missing half of VK_EXT_external_memory_host:
 * everything downstream (VM_BIND, the MMU, submit) works on physical addresses obtained from
 * memory->getPhysicalSegment(), so a descriptor over the calling task's range is all that is needed.
 *
 * The call runs on the caller's thread -- IOConnectCallStructMethod is synchronous -- so
 * current_task() is the right task to resolve the range against.
 */
static bool
panthor_range_needs_copy(task_t task, uint64_t ptr, uint64_t size,
    uint32_t *out_ext, uint32_t *out_prot)
{
	vm_map_t map = get_task_map(task);
	if (map == VM_MAP_NULL) {
		return false;
	}
	uint64_t cur = ptr;
	const uint64_t end = ptr + size;
	while (cur < end) {
		vm_address_t address = (vm_address_t)cur;
		vm_size_t length = 0;
		natural_t depth = 16;
		vm_region_submap_info_data_64_t info = {};
		mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
		kern_return_t kr = vm_region_recurse_64(map, &address, &length, &depth,
		    (vm_region_recurse_info_t)&info, &count);
		if (kr != KERN_SUCCESS || length == 0 || cur < address) {
			break;
		}
		if (info.external_pager != 0 || (info.protection & VM_PROT_WRITE) == 0) {
			if (out_ext) *out_ext = info.external_pager;
			if (out_prot) *out_prot = info.protection;
			return true;
		}
		uint64_t next = (uint64_t)address + (uint64_t)length;
		if (next <= cur) {
			break;
		}
		cur = next;
	}
	return false;
}

/*
 * Unlocked entry point for kPanthorBoCreateHost: file-backed or read-only
 * mappings (e.g. .car asset bundles shared between SpringBoard and backboardd)
 * MUST be copied via copyin() into a normal BO rather than pinned with
 * IOMemoryDescriptor::prepare(kIODirectionOut), because pinning a vnode pager
 * holds vm_object activity count and deadlocks vm_object_destroy when the same
 * render thread unmaps the file before retiring Metal textures.
 */
IOReturn
PearlMali610UserClient::boCreateHostUnlocked(struct drm_panthor_bo_create_host *req,
    struct panthor_host_import_probe *probe)
{
	probe->surface_status = probe->writable_status = probe->readonly_status =
	    kIOReturnNotReady;
	probe->writable_descriptor = probe->readonly_descriptor = false;
	if (req->pad != 0u || req->ptr == 0ull || req->size == 0ull ||
	    ((req->ptr | req->size) & 0xfffull) != 0ull ||
	    req->size > PANTHOR_MAX_BO_SIZE || req->ptr > ~0ull - req->size) {
		return kIOReturnBadArgument;
	}

	uint32_t ext = 0, prot = 0;
	bool copy_mode = panthor_range_needs_copy(current_task(), req->ptr, req->size,
	    &ext, &prot);

	if (!copy_mode) {
		IOLockLock(gPanthorLock);
		IOReturn ret = boCreateHost(req, probe);
		IOLockUnlock(gPanthorLock);
		if (ret == kIOReturnSuccess || probe->writable_status == kIOReturnSuccess) {
			return ret;
		}
		/* Writable prepare failed (e.g. read-only / vnode): fall back to copyin. */
		copy_mode = true;
	}

	IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::inTaskWithOptions(
	    kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared,
	    (mach_vm_size_t)req->size, PAGE_SIZE);
	if (buf == NULL) {
		return kIOReturnNoMemory;
	}
	void *kva = buf->getBytesNoCopy();
	if (kva == NULL || copyin((user_addr_t)req->ptr, kva, (size_t)req->size) != 0) {
		buf->release();
		return kIOReturnVMError;
	}
	pearl_mali610_flush_dcache(kva, (size_t)req->size);

	IOLockLock(gPanthorLock);
	struct panthor_bo *slot = NULL;
	uint32_t handle = 0u;
	for (uint32_t n = 0; n < PANTHOR_MAX_BOS; n++) {
		uint32_t i = (fNextBo + n) % PANTHOR_MAX_BOS;
		if (fBos[i].memory == NULL) {
			slot = &fBos[i];
			handle = i + 1u;
			fNextBo = i + 1u;
			break;
		}
	}
	if (slot == NULL) {
		IOLockUnlock(gPanthorLock);
		buf->release();
		return kIOReturnNoResources;
	}
	memset(slot, 0, sizeof(*slot));
	slot->memory = buf;
	slot->kva = kva;
	slot->size = req->size;
	slot->create_flags = DRM_PANTHOR_BO_WB_MMAP;
	slot->host = false;
	slot->host_readonly = true;
	OSAddAtomic64((SInt64)req->size, (volatile SInt64 *)&gPearlBoBytes);
	OSAddAtomic(1, (volatile SInt32 *)&gHostBoReadonly);
	req->handle = handle;
	IOLockUnlock(gPanthorLock);

	static uint32_t sHostCopies = 0;
	uint32_t idx = __atomic_add_fetch(&sHostCopies, 1u, __ATOMIC_RELAXED);
	if (idx <= 16u || (req->size >= (1ull << 20) && idx <= 40u)) {
		char pname[17] = {};
		IOByteCount sl = 0;
		addr64_t pa = buf->getPhysicalSegment(0, &sl, kIOMemoryMapperNone);
		proc_selfname(pname, sizeof(pname));
		uint64_t head0 = 0, head1 = 0;
		if (kva != NULL && req->size >= 16ull) {
			memcpy(&head0, kva, 8);
			memcpy(&head1, (const uint8_t *)kva + 8, 8);
		}
		printf("PearlGPU: HOSTCOPY id=%u pid=%d proc=%s ptr=%#llx bytes=%llu pa=%#llx head=%#llx/%#llx ext=%u prot=%#x\n",
		    idx, proc_selfpid(), pname, (unsigned long long)req->ptr,
		    (unsigned long long)req->size, (unsigned long long)pa,
		    (unsigned long long)head0, (unsigned long long)head1, ext, prot);
	}
	return kIOReturnSuccess;
}

IOReturn
PearlMali610UserClient::boCreateHost(struct drm_panthor_bo_create_host *req,
    struct panthor_host_import_probe *probe)
{
	/* Keep per-call results on the dispatcher's stack; no console under the lock. */
	probe->surface_status = probe->writable_status = probe->readonly_status =
	    kIOReturnNotReady;
	probe->writable_descriptor = probe->readonly_descriptor = false;
	if (req->pad != 0u || req->ptr == 0ull || req->size == 0ull ||
	    ((req->ptr | req->size) & 0xfffull) != 0ull ||
	    req->size > PANTHOR_MAX_BO_SIZE || req->ptr > ~0ull - req->size) {
		return kIOReturnBadArgument;
	}

	struct panthor_bo *slot = NULL;
	uint32_t handle = 0u;
	for (uint32_t n = 0; n < PANTHOR_MAX_BOS; n++) {
		uint32_t i = (fNextBo + n) % PANTHOR_MAX_BOS;
		if (fBos[i].memory == NULL) {
			slot = &fBos[i];
			handle = i + 1u;
			fNextBo = i + 1u;
			break;
		}
	}
	if (slot == NULL) {
		return kIOReturnNoResources;
	}

	IOReturn surface_ret = boCreateHostSurface(slot, current_task(), req->ptr, req->size);
	probe->surface_status = surface_ret;
	if (surface_ret == kIOReturnSuccess) {
		OSAddAtomic64((SInt64)req->size, (volatile SInt64 *)&gPearlBoBytes);
		OSAddAtomic(1, (volatile SInt32 *)&gHostBoSurface);
		OSAddAtomic(1, (volatile SInt32 *)&gHostBoWritable);
		OSAddAtomic64((SInt64)req->size, (volatile SInt64 *)&gHostBoWritableBytes);
		req->handle = handle;
		return kIOReturnSuccess;
	}
	if (surface_ret != kIOReturnNotFound) {
		return surface_ret;
	}

	IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(
	    (mach_vm_address_t)req->ptr, (IOByteCount)req->size, kIODirectionInOut,
	    current_task());
	probe->writable_descriptor = md != NULL;
	if (md == NULL) {
		probe->writable_status = kIOReturnNoMemory;
		return kIOReturnNoMemory;
	}
	probe->writable_status = md->prepare(kIODirectionInOut);
	if (probe->writable_status != kIOReturnSuccess) {
		/* Never pin read-only pages; boCreateHostUnlocked will copy via copyin(). */
		OSSafeReleaseNULL(md);
		return kIOReturnNotPermitted;
	}

	memset(slot, 0, sizeof(*slot));
	slot->memory = md;
	/* The CPU side stays the caller's mapping; the GPU reads the same physical pages. */
	slot->kva = NULL;
	slot->size = req->size;
	/* Ordinary cached memory: the owner keeps it coherent, so VM_BIND must not force UNCACHED. */
	slot->create_flags = DRM_PANTHOR_BO_WB_MMAP;
	slot->host = true;
	slot->host_readonly = false;
	OSAddAtomic64((SInt64)req->size, (volatile SInt64 *)&gPearlBoBytes);

	/* Push caller's freshly-written CPU cache lines to DRAM for non-coherent Mali. */
	panthor_flush_md_poc(md, req->size);
	if (req->size <= (2ull << 20) && fHostBoCount < 64u) {
		fHostBoHandles[fHostBoCount++] = handle;
	}

	OSAddAtomic(1, (volatile SInt32 *)&gHostBoWritable);
	OSAddAtomic64((SInt64)req->size, (volatile SInt64 *)&gHostBoWritableBytes);
	if (req->size >= (1ull << 20)) {
		static uint32_t sBigBo = 0u;
		if (sBigBo++ < 24u) {
			IOByteCount sl = 0;
			addr64_t pa = md->getPhysicalSegment(0, &sl, kIOMemoryMapperNone);
			printf("PearlGPU: BIGBO handle=%u size=%llu pa=%#llx ptr=%#llx\n",
			    handle, (unsigned long long)req->size,
			    (unsigned long long)pa, (unsigned long long)req->ptr);
		}
	}

	req->handle = handle;
	return kIOReturnSuccess;
}

/* Endpoint observations taken after a failed import, not a proof that every
 * page in the range was mapped at prepare time. No user memory is touched. */
static void
panthor_host_import_vm_report(uint32_t report, const char *point, uint64_t query)
{
	vm_address_t address = (vm_address_t)query;
	vm_size_t length = 0;
	natural_t depth = 16;
	vm_region_submap_info_data_64_t info = {};
	mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
	kern_return_t status = vm_region_recurse_64(get_task_map(current_task()),
	    &address, &length, &depth, (vm_region_recurse_info_t)&info, &count);
	const bool covered = status == KERN_SUCCESS && query >= address &&
	    query - address < length;
	printf("PearlGPU: HOSTVM id=%u point=%s ret=%#x query=%#llx base=%#llx len=%#llx covered=%u "
	    "prot=%#x max=%#x tag=%u ext=%u share=%u sub=%u depth=%u wired=%u resident=%u\n",
	    report, point, status, (unsigned long long)query, (unsigned long long)address,
	    (unsigned long long)length, covered, info.protection, info.max_protection,
	    info.user_tag, info.external_pager, info.share_mode, info.is_submap, depth,
	    info.user_wired_count, info.pages_resident);
}

static uint64_t gHostImportFailureReports;
static uint64_t gHostImportReadonlyReports;

/* Called only after gPanthorLock is released. The shared budget also bounds
 * registry snapshots and VM queries when a client repeatedly retries import. */
static void
panthor_host_import_report(const struct drm_panthor_bo_create_host *req,
    const struct panthor_host_import_probe *probe, IOReturn result)
{
	if (result == kIOReturnSuccess) {
		if (!probe->readonly_descriptor || probe->readonly_status != kIOReturnSuccess) return;
		uint64_t index = __atomic_fetch_add(&gHostImportReadonlyReports, 1, __ATOMIC_RELAXED);
		if (index < 16)
			printf("PearlGPU: HOSTREADONLY id=%u pid=%d ptr=%#llx bytes=%llu rw=%#x ro=%#x "
			    "direction=out host-readonly=1\n", (uint32_t)index + 1, proc_selfpid(),
			    (unsigned long long)req->ptr, (unsigned long long)req->size,
			    probe->writable_status, probe->readonly_status);
		return;
	}
	uint64_t index = __atomic_fetch_add(&gHostImportFailureReports, 1, __ATOMIC_RELAXED);
	if (index >= 16) return;
	const uint32_t report = (uint32_t)index + 1;
	printf("PearlGPU: HOSTIMPORT id=%u pid=%d ptr=%#llx bytes=%llu result=%#x surface=%#x "
	    "rw-new=%u rw=%#x ro-new=%u ro=%#x\n", report, proc_selfpid(),
	    (unsigned long long)req->ptr, (unsigned long long)req->size, result,
	    probe->surface_status, probe->writable_descriptor, probe->writable_status,
	    probe->readonly_descriptor, probe->readonly_status);
	struct yukino_surface_address_probe surface = {};
	yukino_surface_probe_address(current_task(), req->ptr, req->size, &surface);
	printf("PearlGPU: HOSTMAP id=%u used=%u task=%u cover=%u overlap=%u sid=%u base=%#llx "
	    "len=%#llx alloc=%u fmt=%#x cache=%u snapshot=after\n", report,
	    surface.occupied, surface.task_entries, surface.covering, surface.overlapping,
	    surface.surface_id, (unsigned long long)surface.base, (unsigned long long)surface.length,
	    surface.alloc_size, surface.pixel_format, surface.cache_mode);
	if (req->ptr != 0 && req->size != 0 && req->size <= PANTHOR_MAX_BO_SIZE &&
	    req->ptr <= ~0ull - req->size) {
		panthor_host_import_vm_report(report, "first", req->ptr);
		panthor_host_import_vm_report(report, "last", req->ptr + req->size - 1);
	}
}

IOReturn
PearlMali610UserClient::boMmapOffset(struct drm_panthor_bo_mmap_offset *req)
{
	if (req->pad != 0u) {
		return kIOReturnBadArgument;
	}
	struct panthor_bo *b = bo(req->handle);
	if (b == NULL) {
		return kIOReturnNotFound;
	}
	if ((b->create_flags & DRM_PANTHOR_BO_NO_MMAP) != 0u) {
		return kIOReturnBadArgument;
	}
	req->offset = kPearlMmapBaseOffset + ((uint64_t)req->handle << 14);
	return kIOReturnSuccess;
}

IOReturn
PearlMali610UserClient::boSync(struct drm_panthor_bo_sync *req)
{
	if (req->ops.count == 0u) {
		return kIOReturnSuccess;
	}
	if (req->ops.array == 0ull || req->ops.stride < sizeof(struct drm_panthor_bo_sync_op) ||
	    req->ops.count > PANTHOR_MAX_BIND_OPS) {
		return kIOReturnBadArgument;
	}
	for (uint32_t i = 0; i < req->ops.count; i++) {
		struct drm_panthor_bo_sync_op op;
		int cerr = panthor_copyin_stride(req->ops.array, req->ops.stride, i,
		    &op, sizeof(op));
		if (cerr != 0) {
			return cerr == EFAULT ? kIOReturnVMError : kIOReturnBadArgument;
		}
		if (op.type > 1u) {
			return kIOReturnBadArgument;
		}
		struct panthor_bo *b = bo(op.handle);
		if (b == NULL || op.offset > b->size || op.size > b->size - op.offset) {
			return kIOReturnBadArgument;
		}
		if (b->kva != NULL && op.size != 0ull) {
			pearl_mali610_flush_dcache((uint8_t *)b->kva + op.offset,
			    (size_t)op.size);
		}
	}
	return kIOReturnSuccess;
}

IOReturn
PearlMali610UserClient::boQueryInfo(struct drm_panthor_bo_query_info *req)
{
	struct panthor_bo *b = bo(req->handle);
	if (b == NULL) {
		return kIOReturnNotFound;
	}
	req->extra_flags = b->imported ? DRM_PANTHOR_BO_IS_IMPORTED : 0u;
	req->create_flags = b->imported ? 0u : b->create_flags;
	req->pad = 0u;
	return kIOReturnSuccess;
}

IOReturn
PearlMali610UserClient::groupCreate(struct drm_panthor_group_create *req)
{
	if (req->pad != 0u || req->queues.count == 0u || req->queues.count > 4u ||
	    req->queues.array == 0ull ||
	    req->queues.stride < sizeof(struct mali610_queue_spec)) {
		return kIOReturnBadArgument;
	}
	if (findClientVmLocked(req->vm_id) == NULL) {
		return kIOReturnBadArgument;
	}
	uint32_t gslot = 0xffffffffu;
	for (uint32_t i = 0; i < PANTHOR_MAX_CLIENT_GROUPS; i++) {
		if (fGroups[i] == 0u) {
			gslot = i;
			break;
		}
	}
	if (gslot == 0xffffffffu) {
		return kIOReturnNoResources;
	}

	struct mali610_queue_spec qspecs[4];
	for (uint32_t q = 0; q < req->queues.count; q++) {
		int cerr = panthor_copyin_stride(req->queues.array, req->queues.stride, q,
		    &qspecs[q], sizeof(qspecs[q]));
		if (cerr != 0) {
			return cerr == EFAULT ? kIOReturnVMError : kIOReturnBadArgument;
		}
	}

	struct mali610_group_create_args cargs;
	memset(&cargs, 0, sizeof(cargs));
	cargs.vm_id = req->vm_id;
	cargs.max_compute = req->max_compute_cores;
	cargs.max_fragment = req->max_fragment_cores;
	cargs.max_tiler = req->max_tiler_cores;
	cargs.priority = req->priority;
	cargs.compute_mask = req->compute_core_mask;
	cargs.fragment_mask = req->fragment_core_mask;
	cargs.tiler_mask = req->tiler_core_mask;
	cargs.queue_count = req->queues.count;
	cargs.queues = qspecs;

	uint32_t hw_group = 0u;
	int err = pearl_mali610_group_create(&cargs, &hw_group);
	if (err != 0) {
		return panthor_errno_to_ior(err);
	}
	panthor_publish_flush_id();
	fGroups[gslot] = hw_group;
	fGroupVms[gslot] = req->vm_id;
	req->group_handle = gslot + 1u;
	return kIOReturnSuccess;
}

IOReturn
PearlMali610UserClient::groupDestroy(struct drm_panthor_group_destroy *req)
{
	if (req->pad != 0u || req->group_handle == 0u ||
	    req->group_handle > PANTHOR_MAX_CLIENT_GROUPS) {
		return kIOReturnBadArgument;
	}
	uint32_t hw_group = fGroups[req->group_handle - 1u];
	if (hw_group == 0u) {
		return kIOReturnNotFound;
	}
	fGroups[req->group_handle - 1u] = 0u;
	fGroupVms[req->group_handle - 1u] = 0u;
	int err = pearl_mali610_group_destroy(hw_group);
	panthor_publish_flush_id();
	return panthor_errno_to_ior(err);
}

IOReturn
PearlMali610UserClient::groupGetState(struct drm_panthor_group_get_state *req)
{
	if (req->pad != 0u || req->group_handle == 0u ||
	    req->group_handle > PANTHOR_MAX_CLIENT_GROUPS) {
		return kIOReturnBadArgument;
	}
	uint32_t hw_group = fGroups[req->group_handle - 1u];
	if (hw_group == 0u) {
		return kIOReturnNotFound;
	}
	uint32_t st = 0u, fq = 0u;
	int err = pearl_mali610_group_get_state(hw_group, &st, &fq);
	if (err == 0) {
		req->state = st;
		req->fatal_queues = fq;
	}
	return panthor_errno_to_ior(err);
}

/* Called WITHOUT gPanthorLock so pre-submit WAIT sync_ops can poll safely. */
IOReturn
PearlMali610UserClient::groupSubmit(struct drm_panthor_group_submit *req)
{
	if (req->pad != 0u || req->group_handle == 0u ||
	    req->group_handle > PANTHOR_MAX_CLIENT_GROUPS) {
		return kIOReturnBadArgument;
	}
	if (req->queue_submits.count == 0u) {
		return kIOReturnSuccess;
	}
	/*
	 * The count is a sanity bound, not a hardware limit. Linux's panthor walks the array
	 * with drm_array_iterator and never caps it; Mesa's panvk packs one entry per queue per
	 * job, so a busy frame reaches the high eighties here.
	 * 16 was too tight and rejected those with EINVAL, which PanVK reports as DeviceLost --
	 * a misleading error for what is really "the driver's array bound was smaller than the
	 * caller's batch". 64 was too tight as well: a frame of eighty-odd jobs was refused
	 * the same way, and the device was lost for it every time.
	 * 1024 leaves room for any batch the caller can build (each entry is copied in one at a
	 * time, so the cost is the caller's, not the driver's).
	 */
	if (req->queue_submits.array == 0ull ||
	    req->queue_submits.stride < sizeof(struct drm_panthor_queue_submit) ||
	    req->queue_submits.count > 1024u) {
		return kIOReturnBadArgument;
	}

	IOLockLock(gPanthorLock);
	uint32_t hw_group = fGroups[req->group_handle - 1u];
	IOLockUnlock(gPanthorLock);
	if (hw_group == 0u) {
		return kIOReturnNotFound;
	}

	bool flushed_once = false;
	for (uint32_t i = 0; i < req->queue_submits.count; i++) {
		struct drm_panthor_queue_submit qs;
		int cerr = panthor_copyin_stride(req->queue_submits.array,
		    req->queue_submits.stride, i, &qs, sizeof(qs));
		if (cerr != 0) {
			return cerr == EFAULT ? kIOReturnVMError : kIOReturnBadArgument;
		}
		if (qs.pad != 0u || qs.syncs.count > PANTHOR_MAX_SYNC_OPS ||
		    (qs.syncs.count != 0u &&
		    (qs.syncs.array == 0ull || qs.syncs.stride < sizeof(struct drm_panthor_sync_op)))) {
			return kIOReturnBadArgument;
		}

		/* 1. Wait on all input sync_ops. */
		for (uint32_t s = 0; s < qs.syncs.count; s++) {
			struct drm_panthor_sync_op sop;
			cerr = panthor_copyin_stride(qs.syncs.array, qs.syncs.stride, s,
			    &sop, sizeof(sop));
			if (cerr != 0) {
				return cerr == EFAULT ? kIOReturnVMError : kIOReturnBadArgument;
			}
			uint32_t htype = sop.flags & DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK;
			if ((sop.flags & ~(DRM_PANTHOR_SYNC_OP_SIGNAL |
			    DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK)) != 0u ||
			    htype > DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ ||
			    (htype == DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_SYNCOBJ &&
			    sop.timeline_value != 0ull)) {
				return kIOReturnBadArgument;
			}
			if ((sop.flags & DRM_PANTHOR_SYNC_OP_SIGNAL) == 0u) {
				uint64_t pt = (htype == DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ)
				    ? sop.timeline_value : 0ull;
				bool skip_wait = false;
				IOLockLock(gPanthorLock);
				struct panthor_syncobj *wait_so = syncobjLocked(sop.handle);
				if (wait_so != NULL && syncobjUpdateLocked(wait_so, onFenceDone, this) == 0 &&
				    syncobjWaitMaySkipLocked(wait_so, pt, hw_group, qs.queue_index)) {
					/* Same CSF FIFO queue, or already complete. */
					skip_wait = true;
				}
				IOLockUnlock(gPanthorLock);
				if (!skip_wait) {
					IOReturn wret = waitSyncTargetsUnlocked(&sop.handle,
					    htype == DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ ? &pt : NULL,
					    1u, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, 0x7fffffffffffffffll, NULL);
					if (wret != kIOReturnSuccess) {
						return wret;
					}
				}
			}
		}

		/* 2. Validate signal sync_ops before enqueuing hardware job. */
		IOLockLock(gPanthorLock);
		if (fGroups[req->group_handle - 1u] != hw_group) {
			IOLockUnlock(gPanthorLock);
			return kIOReturnNotFound;
		}
		for (uint32_t s = 0; s < qs.syncs.count; s++) {
			struct drm_panthor_sync_op sop;
			if (panthor_copyin_stride(qs.syncs.array, qs.syncs.stride, s,
			    &sop, sizeof(sop)) != 0) {
				IOLockUnlock(gPanthorLock);
				return kIOReturnVMError;
			}
			if ((sop.flags & DRM_PANTHOR_SYNC_OP_SIGNAL) != 0u &&
			    syncobjLocked(sop.handle) == NULL) {
				IOLockUnlock(gPanthorLock);
				return kIOReturnBadArgument;
			}
		}

		/* 3. Flush CPU-cached MiniIOSurface pixels ONCE per groupSubmit ioctl
		 * (not on every queue entry or EAGAIN retry). */
		if (!flushed_once) {
			flushImportedSurfacesPreSubmitLocked();
			flushed_once = true;
		}
		uint64_t gpu_seq = 0ull;
		int serr = 0;
		for (unsigned slot_retry = 0u; slot_retry < 500u; slot_retry++) {
			serr = pearl_mali610_queue_submit(hw_group, qs.queue_index,
			    qs.stream_addr, qs.stream_size, qs.latest_flush, &gpu_seq);
			if (serr != EAGAIN) {
				break;
			}
			IOLockUnlock(gPanthorLock);
			IOSleep(1);
			IOLockLock(gPanthorLock);
			if (fGroups[req->group_handle - 1u] != hw_group) {
				IOLockUnlock(gPanthorLock);
				return kIOReturnNotFound;
			}
		}
		if (serr != 0) {
			IOLockUnlock(gPanthorLock);
			return panthor_errno_to_ior(serr);
		}
		if (gpu_seq != 0ull) {
			tagImportedSurfacesPostSubmitLocked(hw_group, qs.queue_index, gpu_seq);
		}
		if (gFlushIdPtr != NULL) {
			uint32_t fid = pearl_mali610_bump_flush_id();
			__atomic_store_n(&gFlushIdPtr[0], fid ? fid : 1u, __ATOMIC_RELEASE);
		}

		/* 4. Attach (hw_group, queue_index, gpu_seq) fence to all output sync_ops. */
		struct panthor_sync_fence fence = {
			.hw_group = gpu_seq == 0ull ? 0u : hw_group,
			.queue_idx = qs.queue_index,
			.target_seq = gpu_seq,
		};
		for (uint32_t s = 0; s < qs.syncs.count; s++) {
			struct drm_panthor_sync_op sop;
			(void)panthor_copyin_stride(qs.syncs.array, qs.syncs.stride, s,
			    &sop, sizeof(sop));
			if ((sop.flags & DRM_PANTHOR_SYNC_OP_SIGNAL) == 0u) {
				continue;
			}
			struct panthor_syncobj *so = syncobjLocked(sop.handle);
			if (so == NULL) {
				continue;
			}
			uint32_t htype = sop.flags & DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK;
			if (htype == DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ) {
				recordTimelineFenceLocked(so, sop.timeline_value, fence);
			} else {
				syncobjReplaceBinarySingleLocked(so, &fence);
			}
		}
		IOLockUnlock(gPanthorLock);
	}
	return kIOReturnSuccess;
}

IOReturn
PearlMali610UserClient::tilerHeapCreate(struct drm_panthor_tiler_heap_create *req)
{
	if (req->initial_chunk_count == 0u || req->initial_chunk_count > req->max_chunks ||
	    (req->chunk_size & 0xfffu) != 0u ||
	    req->chunk_size < (128u << 10) || req->chunk_size > (8u << 20)) {
		return kIOReturnBadArgument;
	}
	if (findClientVmLocked(req->vm_id) == NULL) {
		return kIOReturnBadArgument;
	}
	struct panthor_tiler_heap *h = NULL;
	uint32_t handle = 0u;
	for (uint32_t i = 0; i < PANTHOR_MAX_HEAPS; i++) {
		if (!fHeaps[i].active) {
			h = &fHeaps[i];
			handle = i + 1u;
			break;
		}
	}
	if (h == NULL) {
		return kIOReturnNoResources;
	}

	uint32_t nchunks = req->initial_chunk_count;
	if (nchunks > PANTHOR_MAX_HEAP_CHUNKS ||
	    (uint64_t)nchunks * req->chunk_size > PANTHOR_MAX_HEAP_BYTES) {
		return kIOReturnNoMemory;
	}

	memset(h, 0, sizeof(*h));
	h->active = true;
	h->vm_id = req->vm_id;
	h->chunk_size = req->chunk_size;
	h->global_next = gActiveHeapList;
	gActiveHeapList = h;

	/* 1. Allocate 64B-aligned zeroed GPU heap context in VM kernel auto-VA. */
	h->ctx_mem = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
	    kIODirectionInOut, PAGE_SIZE, PAGE_SIZE);
	if (h->ctx_mem == NULL) {
		freeHeapLocked(h);
		return kIOReturnNoMemory;
	}
	void *ctx_kva = h->ctx_mem->getBytesNoCopy();
	memset(ctx_kva, 0, PAGE_SIZE);
	pearl_mali610_flush_dcache(ctx_kva, 0x1000u);

	IOByteCount seg_len = 0;
	uint64_t ctx_pa = (uint64_t)h->ctx_mem->getPhysicalSegment(0, &seg_len, kIOMemoryMapperNone);
	if (ctx_pa == 0ull ||
	    pearl_mali610_vm_alloc_kernel_va(req->vm_id, 0x1000ull, 0x1000ull, &h->ctx_gpu_va) != 0 ||
	    pearl_mali610_vm_map_pas(req->vm_id, h->ctx_gpu_va, &ctx_pa, 1u,
	    DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC) != 0) {
		freeHeapLocked(h);
		return kIOReturnNoMemory;
	}

	/* 2. Allocate and singly-link initial tiler heap chunks in VM kernel auto-VA. */
	for (uint32_t c = 0; c < nchunks; c++) {
		struct panthor_heap_chunk *chunk = NULL;
		if (!panthor_alloc_heap_chunk_locked(req->vm_id, req->chunk_size, &chunk)) {
			freeHeapLocked(h);
			return kIOReturnNoMemory;
		}
		if (h->chunk_tail != NULL) {
			uint64_t *prev_hdr = (uint64_t *)h->chunk_tail->mem->getBytesNoCopy();
			prev_hdr[0] = (chunk->gpu_va & ~0xfffull) |
			    ((uint64_t)req->chunk_size >> 12);
			pearl_mali610_flush_dcache(prev_hdr, 64u);
			h->chunk_tail->next = chunk;
		} else {
			h->chunk_head = chunk;
		}
		h->chunk_tail = chunk;
		h->chunk_count++;
	}

	panthor_publish_flush_id();
	req->handle = handle;
	req->tiler_heap_ctx_gpu_va = h->ctx_gpu_va;
	req->first_heap_chunk_gpu_va = h->chunk_head->gpu_va;
	return kIOReturnSuccess;
}

IOReturn
PearlMali610UserClient::tilerHeapDestroy(struct drm_panthor_tiler_heap_destroy *req)
{
	if (req->pad != 0u || req->handle == 0u || req->handle > PANTHOR_MAX_HEAPS ||
	    fHeaps == NULL || !fHeaps[req->handle - 1u].active) {
		return kIOReturnBadArgument;
	}
	freeHeapLocked(&fHeaps[req->handle - 1u]);
	panthor_publish_flush_id();
	return kIOReturnSuccess;
}

IOReturn
PearlMali610UserClient::surfaceBuffer(struct pearl_surface *req)
{
	MiniIOSurface *s = MiniIOSurfaceCopy(req->surface);
	if (s == NULL) {
		static unsigned misses;
		if (misses++ < 4u) {
			printf("PearlGPU: surfaceBuffer id=%u is not in the MiniIOSurface table\n",
			    req->surface);
		}
		return kIOReturnNotFound;
	}
	if (s->client != NULL) {
		MiniIOSurfaceDrop(s);
		return kIOReturnUnsupported;
	}
	uint64_t size = round_page_64(s->info.allocSize);
	IOMemoryDescriptor *base = s->memory;
	IOByteCount start = 0;
	IOMemoryDescriptor *sub = IOSubMemoryDescriptor::withSubRange(
	    base, start, (IOByteCount)size, kIODirectionInOut);
	if (sub == NULL || size == 0ull || size > PANTHOR_MAX_BO_SIZE) {
		OSSafeReleaseNULL(sub);
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	req->size = size;
	req->offset = s->info.offset;
	req->rowBytes = s->info.bytesPerRow;
	req->width = s->info.width;
	req->height = s->info.height;
	req->pixelFormat = s->info.pixelFormat;
	req->planes = s->info.planeCount;

	if (req->handle == kPearlDescribe) {
		req->handle = 0u;
		sub->release();
		MiniIOSurfaceDrop(s);
		return kIOReturnSuccess;
	}
	for (uint32_t i = 0; i < PANTHOR_MAX_BOS; i++) {
		if (fBos[i].memory != NULL && fBos[i].surface != NULL && fBos[i].surface->appleSurface == s->appleSurface) {
			req->handle = i + 1u;
			sub->release();
			MiniIOSurfaceDrop(s);
			return kIOReturnSuccess;
		}
	}
	struct panthor_bo *slot = NULL;
	uint32_t handle = 0u;
	for (uint32_t n = 0; n < PANTHOR_MAX_BOS; n++) {
		uint32_t i = (fNextBo + n) % PANTHOR_MAX_BOS;
		if (fBos[i].memory == NULL) {
			slot = &fBos[i];
			handle = i + 1u;
			fNextBo = i + 1u;
			break;
		}
	}
	if (slot == NULL) {
		sub->release();
		MiniIOSurfaceDrop(s);
		return kIOReturnNoResources;
	}
	memset(slot, 0, sizeof(*slot));
	slot->memory = sub;
	slot->kva = s->kpixels;
	slot->surface = s;
	slot->size = size;
	slot->create_flags = DRM_PANTHOR_BO_WB_MMAP;
	slot->imported = true;
	if (slot->kva != NULL) {
		pearl_mali610_flush_dcache(slot->kva, (size_t)slot->size);
	}
	if (s->kbase != NULL) {
		slot->last_clean_seed = s->shared()->seed;
		slot->seed_valid = true;
	}
	if (fSurfaceBoCount < PANTHOR_MAX_SURFACE_TRACK) {
		fSurfaceBoHandles[fSurfaceBoCount++] = handle;
	} else {
		fSurfaceBoOverflow = true;
	}
	{
		static uint32_t sSurfLogs = 0u;
		if (sSurfLogs++ < 24u) {
			IOByteCount sl = 0;
			addr64_t pa = slot->memory != NULL
			    ? slot->memory->getPhysicalSegment(0, &sl, kIOMemoryMapperNone)
			    : 0ull;
			printf("PearlGPU: SURFBO id=%u handle=%u size=%llu pa=%#llx stride=%llu w=%llu h=%llu fmt=%#x\n",
			    req->surface, handle, (unsigned long long)size,
			    (unsigned long long)pa, (unsigned long long)req->rowBytes,
			    (unsigned long long)req->width, (unsigned long long)req->height,
			    (unsigned)req->pixelFormat);
		}
	}
	req->handle = handle;
	return kIOReturnSuccess;
}

IOReturn
PearlMali610UserClient::syncobjCreate(struct drm_syncobj_create *req)
{
	if ((req->flags & ~DRM_SYNCOBJ_CREATE_SIGNALED) != 0u) {
		return kIOReturnBadArgument;
	}
	struct panthor_syncobj *so = NULL;
	uint32_t handle = 0u;
	for (uint32_t n = 0; n < PANTHOR_MAX_SYNCOBJS; n++) {
		uint32_t i = (fNextSyncobj + n) % PANTHOR_MAX_SYNCOBJS;
		if (!fSyncobjs[i].in_use) {
			so = &fSyncobjs[i];
			handle = i + 1u;
			fNextSyncobj = i + 1u;
			break;
		}
	}
	if (so == NULL) {
		return kIOReturnNoResources;
	}
	memset(so, 0, sizeof(*so));
	so->in_use = true;
	so->binary_signaled = (req->flags & DRM_SYNCOBJ_CREATE_SIGNALED) != 0u;
	req->handle = handle;
	return kIOReturnSuccess;
}

IOReturn
PearlMali610UserClient::syncobjDestroy(struct drm_syncobj_destroy *req)
{
	if (req->pad != 0u) {
		return kIOReturnBadArgument;
	}
	struct panthor_syncobj *so = syncobjLocked(req->handle);
	if (so == NULL) {
		return kIOReturnNotFound;
	}
	memset(so, 0, sizeof(*so));
	return kIOReturnSuccess;
}

IOReturn
PearlMali610UserClient::syncobjHandleToFd(struct drm_syncobj_handle *req)
{
	if (req->pad != 0u ||
	    (req->flags & ~DRM_SYNCOBJ_HANDLE_TO_FD_EXPORT_SYNC) != 0u) {
		return kIOReturnBadArgument;
	}
	struct panthor_syncobj *so = syncobjLocked(req->handle);
	if (so == NULL) {
		return kIOReturnNotFound;
	}
	uint32_t slot = 0xffffffffu;
	for (uint32_t i = 0; i < PANTHOR_MAX_SYNC_FILES; i++) {
		if (!fSyncFiles[i].in_use) {
			slot = i;
			break;
		}
	}
	if (slot == 0xffffffffu) {
		return kIOReturnNoResources;
	}
	(void)syncobjUpdateLocked(so, onFenceDone, this);
	struct panthor_sync_condition cond;
	bool avail = syncobjGetConditionLocked(so, 0ull, &cond);
	memset(&fSyncFiles[slot], 0, sizeof(fSyncFiles[slot]));
	fSyncFiles[slot].in_use = true;
	fSyncFiles[slot].signaled = !avail || cond.signaled;
	if (avail && !cond.signaled) {
		uint32_t n = cond.count > PANTHOR_SYNCOBJ_POINTS
		    ? PANTHOR_SYNCOBJ_POINTS : cond.count;
		fSyncFiles[slot].count = n;
		for (uint32_t i = 0; i < n; i++) {
			fSyncFiles[slot].fences[i] = cond.fences[i];
		}
	}
	req->fd = (int32_t)(0x4000u + slot);
	return kIOReturnSuccess;
}

IOReturn
PearlMali610UserClient::syncobjFdToHandle(struct drm_syncobj_handle *req)
{
	if (req->pad != 0u ||
	    (req->flags & ~DRM_SYNCOBJ_FD_TO_HANDLE_IMPORT_SYNC) != 0u ||
	    req->fd < 0x4000 || (uint32_t)(req->fd - 0x4000) >= PANTHOR_MAX_SYNC_FILES) {
		return kIOReturnBadArgument;
	}
	uint32_t slot = (uint32_t)(req->fd - 0x4000);
	if (!fSyncFiles[slot].in_use) {
		return kIOReturnNotFound;
	}
	struct panthor_syncobj *so = NULL;
	if ((req->flags & DRM_SYNCOBJ_FD_TO_HANDLE_IMPORT_SYNC) != 0u) {
		so = syncobjLocked(req->handle);
		if (so == NULL) {
			return kIOReturnNotFound;
		}
	} else {
		struct drm_syncobj_create cr = { 0u, 0u };
		IOReturn cret = syncobjCreate(&cr);
		if (cret != kIOReturnSuccess) {
			return cret;
		}
		req->handle = cr.handle;
		so = syncobjLocked(cr.handle);
	}
	syncobjReplaceBinaryLocked(so, fSyncFiles[slot].signaled,
	    fSyncFiles[slot].fences, fSyncFiles[slot].count);
	memset(&fSyncFiles[slot], 0, sizeof(fSyncFiles[slot]));
	return kIOReturnSuccess;
}

IOReturn
PearlMali610UserClient::syncobjResetOrSignal(struct drm_syncobj_array *req, bool signal)
{
	if (req->pad != 0u || req->count_handles > PANTHOR_MAX_SYNCOBJS) {
		return kIOReturnBadArgument;
	}
	if (req->count_handles == 0u) {
		return kIOReturnSuccess;
	}
	if (req->handles == 0ull) {
		return kIOReturnBadArgument;
	}
	for (uint32_t off = 0; off < req->count_handles; off += 64u) {
		uint32_t handles[64];
		uint32_t batch = (req->count_handles - off) > 64u ? 64u : (req->count_handles - off);
		if (copyin((user_addr_t)(req->handles + (uint64_t)off * sizeof(uint32_t)),
		    handles, batch * sizeof(uint32_t)) != 0) {
			return kIOReturnVMError;
		}
		for (uint32_t k = 0; k < batch; k++) {
			struct panthor_syncobj *so = syncobjLocked(handles[k]);
			if (so == NULL) {
				return kIOReturnNotFound;
			}
			if (signal) {
				syncobjReplaceBinaryLocked(so, true, NULL, 0u);
			} else {
				syncobjResetStateLocked(so);
				so->in_use = true;
			}
		}
	}
	return kIOReturnSuccess;
}

IOReturn
PearlMali610UserClient::syncobjQueryOrTimelineSignal(struct drm_syncobj_timeline_array *req,
    bool signal)
{
	if (req->count_handles > PANTHOR_MAX_SYNCOBJS) {
		return kIOReturnBadArgument;
	}
	if (signal && req->flags != 0u) {
		return kIOReturnBadArgument;
	}
	if (!signal && (req->flags & ~DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) != 0u) {
		return kIOReturnBadArgument;
	}
	if (req->count_handles == 0u) {
		return kIOReturnSuccess;
	}
	if (req->handles == 0ull || req->points == 0ull) {
		return kIOReturnBadArgument;
	}
	bool last_sub = (req->flags & DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) != 0u;

	for (uint32_t off = 0; off < req->count_handles; off += 32u) {
		uint32_t handles[32];
		uint64_t points[32];
		uint32_t batch = (req->count_handles - off) > 32u ? 32u : (req->count_handles - off);

		if (copyin((user_addr_t)(req->handles + (uint64_t)off * sizeof(uint32_t)),
		    handles, batch * sizeof(uint32_t)) != 0) {
			return kIOReturnVMError;
		}
		if (signal) {
			if (copyin((user_addr_t)(req->points + (uint64_t)off * sizeof(uint64_t)),
			    points, batch * sizeof(uint64_t)) != 0) {
				return kIOReturnVMError;
			}
			for (uint32_t k = 0; k < batch; k++) {
				struct panthor_syncobj *so = syncobjLocked(handles[k]);
				if (so == NULL) {
					return kIOReturnNotFound;
				}
				struct panthor_sync_fence imm = { 0u, 0u, 0ull };
				recordTimelineFenceLocked(so, points[k], imm);
			}
		} else {
			for (uint32_t k = 0; k < batch; k++) {
				struct panthor_syncobj *so = syncobjLocked(handles[k]);
				if (so == NULL) {
					return kIOReturnNotFound;
				}
				if (!last_sub) {
					(void)syncobjUpdateLocked(so, onFenceDone, this);
				}
				points[k] = last_sub ? so->max_point : so->signaled_point;
			}
			if (copyout(points,
			    (user_addr_t)(req->points + (uint64_t)off * sizeof(uint64_t)),
			    batch * sizeof(uint64_t)) != 0) {
				return kIOReturnVMError;
			}
		}
	}
	return kIOReturnSuccess;
}

IOReturn
PearlMali610UserClient::syncobjTransfer(struct drm_syncobj_transfer *req)
{
	if (req->pad != 0u ||
	    (req->flags & ~(DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT |
	    DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE)) != 0u) {
		return kIOReturnBadArgument;
	}
	struct panthor_syncobj *src = syncobjLocked(req->src_handle);
	struct panthor_syncobj *dst = syncobjLocked(req->dst_handle);
	if (src == NULL || dst == NULL) {
		return kIOReturnNotFound;
	}

	(void)syncobjUpdateLocked(src, onFenceDone, this);
	struct panthor_sync_condition cond;
	if (!syncobjGetConditionLocked(src, req->src_point, &cond)) {
		return kIOReturnNotFound;
	}
	if (req->dst_point == 0ull) {
		syncobjReplaceBinaryLocked(dst, cond.signaled, cond.fences, cond.count);
	} else {
		syncobjAddTimelinePointLocked(dst, req->dst_point, cond.signaled,
		    cond.fences, cond.count);
	}
	return kIOReturnSuccess;
}

IOReturn
PearlMali610UserClient::clientClose(void)
{
	if (gPanthorLock != NULL) {
		IOLockLock(gPanthorLock);
		for (uint32_t g = 0; g < PANTHOR_MAX_CLIENT_GROUPS; g++) {
			if (fGroups[g] != 0u) {
				uint32_t hw_grp = fGroups[g];
				fGroups[g] = 0u;
				fGroupVms[g] = 0u;
				(void)pearl_mali610_group_destroy(hw_grp);
			}
		}
		for (uint32_t h = 0; fHeaps != NULL && h < PANTHOR_MAX_HEAPS; h++) {
			if (fHeaps[h].active) {
				freeHeapLocked(&fHeaps[h]);
			}
		}
		for (uint32_t v = 0; v < PANTHOR_MAX_CLIENT_VMS; v++) {
			if (fVms[v].active) {
				uint32_t vm_id = fVms[v].vm_id;
				memset(&fVms[v], 0, sizeof(fVms[v]));
				boMapForgetVmLocked(vm_id);
				bindRecordInvalidateVmLocked(vm_id);
				(void)pearl_mali610_vm_destroy(vm_id);
			}
		}
		for (uint32_t i = 0; fBos != NULL && i < PANTHOR_MAX_BOS; i++) {
			if (fBos[i].memory != NULL) {
				freeBoLocked(&fBos[i]);
			}
		}
		if (fSyncobjs != NULL) {
			memset(fSyncobjs, 0, sizeof(struct panthor_syncobj) * PANTHOR_MAX_SYNCOBJS);
		}
		memset(fSyncFiles, 0, sizeof(struct panthor_sync_file) * PANTHOR_MAX_SYNC_FILES);
		fSurfaceBoCount = 0u;
		fSurfaceBoOverflow = false;
		IOLockUnlock(gPanthorLock);
	}
	terminate();
	return kIOReturnSuccess;
}

IOReturn
PearlMali610UserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
    IOMemoryDescriptor **memory)
{
	if (!pearl_mali610_ready()) {
		return kIOReturnNotReady;
	}
	if (type == kPearlFlushIdMemoryType) {
		if (gFlushIdMem == NULL) {
			return kIOReturnNoMemory;
		}
		gFlushIdMem->retain();
		*memory = gFlushIdMem;
		*options = kIOMapReadOnly;
		return kIOReturnSuccess;
	}

	uint32_t handle = type;
	if (type >= (uint32_t)kPearlMmapBaseOffset + (1u << 14) &&
	    ((type - (uint32_t)kPearlMmapBaseOffset) & 0x3fffu) == 0u) {
		handle = (type - (uint32_t)kPearlMmapBaseOffset) >> 14;
	}

	IOReturn ret = kIOReturnBadArgument;
	IOLockLock(gPanthorLock);
	struct panthor_bo *b = bo(handle);
	if (b != NULL && (b->create_flags & DRM_PANTHOR_BO_NO_MMAP) == 0u) {
		b->memory->retain();
		*memory = b->memory;
		*options = 0;
		ret = kIOReturnSuccess;
	}
	IOLockUnlock(gPanthorLock);
	return ret;
}



IOReturn
PearlMali610UserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target,
    __unused void *reference)
{
	MtkMaliUapiTrace uapi_trace(selector);
	union {
		struct drm_gem_close gem_close;
		struct drm_panthor_dev_query dev_query;
		struct drm_panthor_vm_create vm_create;
		struct drm_panthor_vm_destroy vm_destroy;
		struct drm_panthor_vm_bind vm_bind;
		struct drm_panthor_vm_get_state vm_state;
		struct drm_panthor_bo_create bo_create;
		struct drm_panthor_bo_create_host bo_create_host;
		struct drm_panthor_bo_mmap_offset bo_mmap;
		struct drm_panthor_group_create group_create;
		struct drm_panthor_group_destroy group_destroy;
		struct drm_panthor_group_submit group_submit;
		struct drm_panthor_group_get_state group_state;
		struct drm_panthor_tiler_heap_create heap_create;
		struct drm_panthor_tiler_heap_destroy heap_destroy;
		struct drm_panthor_bo_set_label bo_label;
		struct drm_panthor_set_user_mmio_offset mmio_off;
		struct drm_panthor_bo_sync bo_sync;
		struct drm_panthor_bo_query_info bo_info;
		struct drm_syncobj_create sync_create;
		struct drm_syncobj_destroy sync_destroy;
		struct drm_syncobj_handle sync_fd;
		struct drm_syncobj_transfer sync_xfer;
		struct drm_syncobj_wait sync_wait;
		struct drm_syncobj_timeline_wait sync_twait;
		struct drm_syncobj_array sync_arr;
		struct drm_syncobj_timeline_array sync_tarr;
		struct pearl_surface surface;
		struct pearl_show show;
		struct pearl_mmio mmio;
		uint8_t raw[256];
	} r;
	size_t size = args->structureInputSize;

	if (args->structureInput == NULL || size == 0u || size > sizeof(r) ||
	    fBos == NULL || fHeaps == NULL || fSyncobjs == NULL || gPanthorLock == NULL) {
		return kIOReturnBadArgument;
	}
	if (!pearl_mali610_ready()) {
		return kIOReturnNotReady;
	}
	memset(&r, 0, sizeof(r));
	memcpy(&r, args->structureInput, size);

	IOReturn ret = kIOReturnSuccess;
	struct panthor_host_import_probe host_probe = {};

	/* Dispatch sleeping/copyin operations without holding gPanthorLock across waits. */
	switch (selector) {
	case kPanthorDevQuery:
		ret = devQuery(&r.dev_query);
		goto out;
	case kPanthorVmBind:
		ret = vmBind(&r.vm_bind);
		goto out;
	case kPanthorGroupSubmit:
		ret = groupSubmit(&r.group_submit);
		goto out;
	case kPanthorBoCreateHost:
		ret = boCreateHostUnlocked(&r.bo_create_host, &host_probe);
		goto out;
	case kDrmSyncobjWait: {
		if (r.sync_wait.pad != 0u ||
		    r.sync_wait.count_handles > PANTHOR_MAX_WAIT_HANDLES ||
		    (r.sync_wait.flags & ~(DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL |
		    DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT |
		    DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE |
		    DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE)) != 0u) {
			return kIOReturnBadArgument;
		}
		if (r.sync_wait.count_handles == 0u) {
			goto out;
		}
		uint32_t handles[PANTHOR_MAX_WAIT_HANDLES];
		if (r.sync_wait.handles == 0ull ||
		    copyin((user_addr_t)r.sync_wait.handles, handles,
		    r.sync_wait.count_handles * sizeof(uint32_t)) != 0) {
			return kIOReturnVMError;
		}
		ret = waitSyncTargetsUnlocked(handles, NULL, r.sync_wait.count_handles,
		    r.sync_wait.flags, r.sync_wait.timeout_nsec, &r.sync_wait.first_signaled);
		goto out;
	}
	case kDrmSyncobjTimelineWait: {
		if (r.sync_twait.pad != 0u ||
		    r.sync_twait.count_handles > PANTHOR_MAX_WAIT_HANDLES ||
		    (r.sync_twait.flags & ~(DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL |
		    DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT |
		    DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE |
		    DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE)) != 0u) {
			return kIOReturnBadArgument;
		}
		if (r.sync_twait.count_handles == 0u) {
			goto out;
		}
		uint32_t handles[PANTHOR_MAX_WAIT_HANDLES];
		uint64_t points[PANTHOR_MAX_WAIT_HANDLES];
		if (r.sync_twait.handles == 0ull || r.sync_twait.points == 0ull ||
		    copyin((user_addr_t)r.sync_twait.handles, handles,
		    r.sync_twait.count_handles * sizeof(uint32_t)) != 0 ||
		    copyin((user_addr_t)r.sync_twait.points, points,
		    r.sync_twait.count_handles * sizeof(uint64_t)) != 0) {
			return kIOReturnVMError;
		}
		ret = waitSyncTargetsUnlocked(handles, points, r.sync_twait.count_handles,
		    r.sync_twait.flags, r.sync_twait.timeout_nsec, &r.sync_twait.first_signaled);
		goto out;
	}
	case kPearlMmio: {
		/*
		 * One 32-bit access to an absolute physical address, for reading the
		 * display engine's own registers while working out where it scans from.
		 *
		 * Only blocks this driver can prove are powered are reachable. Reading a
		 * register in a block whose clock is off does not return an error on this
		 * SoC: the bus never answers, the read never retires, and the calling
		 * thread waits there for good. LARB (0x14020000) did exactly that on the
		 * first attempt -- 0x140213a4, the port 9 NONSEC_CON that would have said
		 * whether the display path goes through an IOMMU. Until something can
		 * show that block is up, it is not on this list.
		 *
		 * MMSYS, OVL4/6 and DSI0 are: the panel is scanning out of them right
		 * now, and dispDump() reads OVL4/6 on every fb_disp line.
		 */
		static const struct {
			uint64_t lo, hi;
			const char *name;
		} kPowered[] = {
			{ 0x14000000ull, 0x14001000ull, "mmsys" },
			{ 0x14004000ull, 0x14005000ull, "ovl4" },
			{ 0x14017000ull, 0x14018000ull, "dsi0" },
			{ 0x14404000ull, 0x14405000ull, "ovl6" },
		};
		bool powered = false;

		if (r.mmio.addr == 0ull || (r.mmio.addr & 3ull) != 0ull ||
		    r.mmio.addr > 0xffffffffull || r.mmio.write > 1u) {
			return kIOReturnBadArgument;
		}
		for (size_t i = 0; i < sizeof(kPowered) / sizeof(kPowered[0]); i++) {
			if (r.mmio.addr >= kPowered[i].lo && r.mmio.addr < kPowered[i].hi) {
				powered = true;
				break;
			}
		}
		if (!powered) {
			return kIOReturnUnsupported;
		}
		/*
		 * ml_io_map takes a page-aligned physical address and maps one page, and
		 * the caller reaches into it with the offset inside that page. Passing a
		 * register address straight in -- 0x14004f40 for OVL4's layer zero --
		 * maps from 0x14004000 but then adds 0xf40 to a window that already
		 * starts there, so the read lands at 0x14005e80, past the mapping. That
		 * faulted, which is why the first attempt read nothing and stopped.
		 */
		const uint64_t page = r.mmio.addr & ~(uint64_t)(PAGE_SIZE - 1);
		const uint64_t within = r.mmio.addr - page;
		vm_offset_t window = ml_io_map((vm_offset_t)page, PAGE_SIZE);

		if (window == 0) {
			return kIOReturnNoMemory;
		}
		volatile uint32_t *reg = (volatile uint32_t *)(window + within);

		if (r.mmio.write != 0u) {
			*reg = r.mmio.value;
			__builtin_arm_dsb(0xf);
		}
		r.mmio.value = *reg;
		ml_io_unmap(window, PAGE_SIZE);
		goto out;
	}
	case 13: {	/* Pearl's MALI_LOG: the Metal plug-in's console */
		char text[257];
		size_t n = size < sizeof(r.raw) ? size : sizeof(r.raw);
		memcpy(text, r.raw, n);
		text[n] = 0;
		static uint32_t sLogLines = 0;
		uint32_t ln = __atomic_add_fetch(&sLogLines, 1u, __ATOMIC_RELAXED);
		if (ln <= 16u ||
		    strnstr(text, "error", n) != NULL ||
		    strnstr(text, "fail", n) != NULL ||
		    strnstr(text, "fault", n) != NULL) {
			printf("mali: user: %s\n", text);
		}
		ret = kIOReturnSuccess;
		goto out;
	}
	case kPearlShow: {
		uint64_t bytes = (uint64_t)r.show.rowBytes * r.show.height;
		uint8_t *pixels = NULL;
		if (r.show.width == 0u || r.show.width > 4096u ||
		    r.show.height == 0u || r.show.height > 4096u ||
		    r.show.rowBytes < 4u * r.show.width ||
		    bytes > (64ull << 20) ||
		    (pixels = (uint8_t *)IOMallocData(bytes)) == NULL) {
			return kIOReturnBadArgument;
		}
		if (copyin((user_addr_t)r.show.pixels, pixels, bytes) != 0) {
			ret = kIOReturnVMError;
		} else {
			MiniIOMobileFramebufferShow(pixels, r.show.width, r.show.height,
			    r.show.rowBytes);
		}
		IOFreeData(pixels, bytes);
		goto out;
	}
	default:
		break;
	}

	IOLockLock(gPanthorLock);
	switch (selector) {
	case kDrmGemClose: {
		if (r.gem_close.pad != 0u) {
			ret = kIOReturnBadArgument;
			break;
		}
		struct panthor_bo *b = bo(r.gem_close.handle);
		if (b == NULL) {
			ret = kIOReturnNotFound;
		} else {
			freeBoLocked(b);
		}
		break;
	}
	case kPanthorVmCreate:
		ret = vmCreate(&r.vm_create);
		break;
	case kPanthorVmDestroy:
		ret = vmDestroy(&r.vm_destroy);
		break;
	case kPanthorVmGetState:
		ret = vmGetState(&r.vm_state);
		break;
	case kPanthorBoCreate:
		ret = boCreate(&r.bo_create);
		break;
	case kPanthorBoMmapOffset:
		ret = boMmapOffset(&r.bo_mmap);
		break;
	case kPanthorGroupCreate:
		ret = groupCreate(&r.group_create);
		break;
	case kPanthorGroupDestroy:
		ret = groupDestroy(&r.group_destroy);
		break;
	case kPanthorGroupGetState:
		ret = groupGetState(&r.group_state);
		break;
	case kPanthorTilerHeapCreate:
		ret = tilerHeapCreate(&r.heap_create);
		break;
	case kPanthorTilerHeapDestroy:
		ret = tilerHeapDestroy(&r.heap_destroy);
		break;
	case kPanthorBoSetLabel:
		if (r.bo_label.pad != 0u) {
			ret = kIOReturnBadArgument;
		} else if (bo(r.bo_label.handle) == NULL) {
			ret = kIOReturnNotFound;
		}
		break;
	case kPanthorSetUserMmioOffset:
		if (r.mmio_off.offset != DRM_PANTHOR_USER_MMIO_OFFSET_32BIT &&
		    r.mmio_off.offset != DRM_PANTHOR_USER_MMIO_OFFSET_64BIT) {
			ret = kIOReturnBadArgument;
		} else {
			fUserMmioOffset = r.mmio_off.offset;
		}
		break;
	case kPanthorBoSync:
		ret = boSync(&r.bo_sync);
		break;
	case kPanthorBoQueryInfo:
		ret = boQueryInfo(&r.bo_info);
		break;
	case kPearlSurface:
		ret = surfaceBuffer(&r.surface);
		break;
	case kDrmSyncobjCreate:
		ret = syncobjCreate(&r.sync_create);
		break;
	case kDrmSyncobjDestroy:
		ret = syncobjDestroy(&r.sync_destroy);
		break;
	case kDrmSyncobjHandleToFd:
		ret = syncobjHandleToFd(&r.sync_fd);
		break;
	case kDrmSyncobjFdToHandle:
		ret = syncobjFdToHandle(&r.sync_fd);
		break;
	case kDrmSyncobjReset:
		ret = syncobjResetOrSignal(&r.sync_arr, false);
		break;
	case kDrmSyncobjSignal:
		ret = syncobjResetOrSignal(&r.sync_arr, true);
		break;
	case kDrmSyncobjQuery:
		ret = syncobjQueryOrTimelineSignal(&r.sync_tarr, false);
		break;
	case kDrmSyncobjTimelineSignal:
		ret = syncobjQueryOrTimelineSignal(&r.sync_tarr, true);
		break;
	case kDrmSyncobjTransfer:
		ret = syncobjTransfer(&r.sync_xfer);
		break;
	default:
		IOLog("PearlGPU: unsupported selector %#x (%zu bytes)\n", selector, size);
		ret = kIOReturnUnsupported;
		break;
	}
	IOLockUnlock(gPanthorLock);

out:
	if (selector == kPanthorBoCreateHost) {
		panthor_host_import_report(&r.bo_create_host, &host_probe, ret);
	} else if (ret != kIOReturnSuccess &&
	    !((selector == kDrmSyncobjWait || selector == kDrmSyncobjTimelineWait) &&
	      ret == kIOReturnTimeout)) {
		printf("PearlGPU: selector %#x failed %#x size=%zu\n",
		    selector, ret, size);
	}
	if (args->structureOutput != NULL && args->structureOutputSize >= size) {
		memcpy(args->structureOutput, &r, size);
		args->structureOutputSize = (uint32_t)size;
	}
	return ret;
}
