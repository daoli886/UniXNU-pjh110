// SPDX-License-Identifier: BSD-2-Clause-Patent
// MediaTek MT6896 (Dimensity 8200 / OPPO Reno11 5G PJH110) native UFS 3.1 driver.
//
// Adopts the live HS-G3 x2 FastMode UFSHCI 3.1 controller handed off by UEFI
// MtkUfsDxe at 0x112B0000, installs XNU-owned UTP transfer/task descriptor
// lists with explicit ARM64 non-coherent cache maintenance, probes LUN 2
// (HPB bLUEnable=0x02, 4096-byte logical blocks), logs the GPT header and
// key partitions, and publishes a read-only IOBlockStorageDevice so Apple's
// IOBlockStorageDriver + IOGUIDPartitionScheme discover all GPT partitions.

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOBSD.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#if defined(MTK_UFS_PUBLISH_BLOCK) && MTK_UFS_PUBLISH_BLOCK
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#endif
#include <kern/clock.h>
#include <kern/cpu_data.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <stdint.h>
#include <string.h>

namespace {

constexpr uint64_t kMtkUfsHcPhys   = 0x112B0000ULL;
constexpr uint32_t kMtkUfsHcSize   = 0x3000U;
constexpr uint8_t  kMtkUfsMainLun  = 2U; // PJH110 main GPT disk is LUN 2 (HPB)
constexpr uint32_t kBlockBytes     = 4096U;
constexpr uint32_t kMaxXferBytes   = 256U * 1024U; // 1 PRDT entry (64 x 4 KiB)
constexpr uint32_t kDescBufBytes   = 16384U;

// SystemOS window placed in the unused tail of the 40 GiB iOS-OS GPT partition
// (LBA 51990528..62476279 on LUN 2). The root APFS container occupies the first
// 6,077,546,496 bytes (1,483,776 x 4 KiB blocks); the SystemOS APFS image is
// wrapped in its own 4096-byte-sector GPT at window block 0..806663:
//   0..255       MBR + primary GPT (1 MiB)
//   256..806655  Apple_APFS "SystemOS" partition (3,303,014,400 B)
//   806656..806663 backup GPT entries/header
constexpr uint64_t kIosOsPartStartLba    = 51990528ULL;
constexpr uint64_t kRootApfsBlocks       = 1483776ULL;
constexpr uint64_t kSystemOsWindowStart  = kIosOsPartStartLba + kRootApfsBlocks; // 53474304
constexpr uint64_t kSystemOsWindowBlocks = 806664ULL;
constexpr const char *kSystemOsVolumeUuid = "8846FE78-2910-4297-AF97-D59BB6F8FC16";

// UFSHCI MMIO offsets
constexpr uint32_t kRegCap       = 0x00U;
constexpr uint32_t kRegVer       = 0x08U;
constexpr uint32_t kRegIs        = 0x20U;
constexpr uint32_t kRegIe        = 0x24U;
constexpr uint32_t kRegHcs       = 0x30U;
constexpr uint32_t kRegHce       = 0x34U;
constexpr uint32_t kRegUtrlba    = 0x50U;
constexpr uint32_t kRegUtrlbau   = 0x54U;
constexpr uint32_t kRegUtrldbr   = 0x58U;
constexpr uint32_t kRegUtrlrsr   = 0x60U;
constexpr uint32_t kRegUtmrlba   = 0x70U;
constexpr uint32_t kRegUtmrlbau  = 0x74U;
constexpr uint32_t kRegUtmrldbr  = 0x78U;
constexpr uint32_t kRegUtmrlrsr  = 0x80U;

// Offsets inside the 16 KiB physically contiguous descriptor buffer
constexpr uint32_t kUtrlOff      = 0x0000U; // 1024 B aligned (32 x 32 B)
constexpr uint32_t kUtmrlOff     = 0x0400U; // 1024 B aligned (8 x 32 B)
constexpr uint32_t kUcdOff       = 0x1000U; // 4096 B aligned
constexpr uint32_t kUcdRespOff   = 0x0080U; // Response UPIU offset in UCD (32 dwords)
constexpr uint32_t kUcdRespLen   = 0x0080U; // Response UPIU length (32 dwords)
constexpr uint32_t kUcdPrdtOff   = 0x0100U; // PRDT offset in UCD (64 dwords)

inline void dcacheCleanInv(const void *ptr, size_t len)
{
	uintptr_t addr = reinterpret_cast<uintptr_t>(ptr) & ~static_cast<uintptr_t>(63U);
	uintptr_t end  = (reinterpret_cast<uintptr_t>(ptr) + len + 63U) & ~static_cast<uintptr_t>(63U);
	for (; addr < end; addr += 64U) {
		__asm__ volatile ("dc civac, %0" :: "r"(addr) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

inline void putBe16(uint8_t *dst, uint16_t v)
{
	dst[0] = static_cast<uint8_t>(v >> 8);
	dst[1] = static_cast<uint8_t>(v);
}

inline void putBe32(uint8_t *dst, uint32_t v)
{
	dst[0] = static_cast<uint8_t>(v >> 24);
	dst[1] = static_cast<uint8_t>(v >> 16);
	dst[2] = static_cast<uint8_t>(v >> 8);
	dst[3] = static_cast<uint8_t>(v);
}

inline uint32_t getBe32(const uint8_t *src)
{
	return (static_cast<uint32_t>(src[0]) << 24) |
	       (static_cast<uint32_t>(src[1]) << 16) |
	       (static_cast<uint32_t>(src[2]) << 8) |
	       static_cast<uint32_t>(src[3]);
}

inline uint64_t getBe64(const uint8_t *src)
{
	return (static_cast<uint64_t>(getBe32(src)) << 32) | getBe32(src + 4);
}

inline uint32_t getLe32(const uint8_t *src)
{
	return static_cast<uint32_t>(src[0]) |
	       (static_cast<uint32_t>(src[1]) << 8) |
	       (static_cast<uint32_t>(src[2]) << 16) |
	       (static_cast<uint32_t>(src[3]) << 24);
}

inline uint64_t getLe64(const uint8_t *src)
{
	return static_cast<uint64_t>(getLe32(src)) |
	       (static_cast<uint64_t>(getLe32(src + 4)) << 32);
}

} // namespace

extern "C" {
volatile uint32_t native_ufs_root_step    = 0;
volatile uint32_t native_ufs_cap          = 0;
volatile uint32_t native_ufs_version      = 0;
volatile uint32_t native_ufs_hcs          = 0;
volatile uint32_t native_ufs_hce          = 0;
volatile uint64_t native_ufs_total_blocks = 0;
volatile uint64_t native_ufs_read_ops     = 0;
volatile uint64_t native_ufs_read_errors  = 0;
volatile uint32_t mtk_ufs_stage           = 0;
}

class NativeUfs;

#if defined(MTK_UFS_PUBLISH_BLOCK) && MTK_UFS_PUBLISH_BLOCK
class MtkUfsBlock : public IOBlockStorageDevice {
	OSDeclareDefaultStructors(MtkUfsBlock)

	NativeUfs *fController = nullptr;
	uint64_t   fBlockOffset = 0;
	uint64_t   fBlockCount = 0;
	uint32_t   fBlockSize  = kBlockBytes;
	bool       fOnline     = false;

public:
	bool configure(NativeUfs *controller, uint64_t blockOffset, uint64_t blockCount, uint32_t blockSize);
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;

	IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
	IOReturn doFormatMedia(UInt64) override { return kIOReturnNotWritable; }
	UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
	char *getVendorString() override { return const_cast<char *>("MediaTek"); }
	char *getProductString() override { return const_cast<char *>("MT6896 UFS 3.1"); }
	char *getRevisionString() override { return const_cast<char *>("1.0"); }
	char *getAdditionalDeviceInfoString() override { return const_cast<char *>("LUN2 read-only bring-up"); }
	IOReturn reportBlockSize(UInt64 *value) override { *value = fBlockSize; return kIOReturnSuccess; }
	IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
	IOReturn reportMaxValidBlock(UInt64 *value) override { *value = fBlockCount ? (fBlockCount - 1ULL) : 0ULL; return kIOReturnSuccess; }
	IOReturn reportMediaState(bool *present, bool *changed) override {
		*present = fOnline;
		if (changed) { *changed = false; }
		return kIOReturnSuccess;
	}
	IOReturn reportRemovability(bool *value) override { *value = false; return kIOReturnSuccess; }
	IOReturn reportWriteProtection(bool *value) override { *value = true; return kIOReturnSuccess; }
	IOReturn doSynchronizeCache() override { return fOnline ? kIOReturnSuccess : kIOReturnNotReady; }
	IOReturn doSynchronize(UInt64, UInt64, IOStorageSynchronizeOptions) override { return doSynchronizeCache(); }
	IOReturn getWriteCacheState(bool *value) override { *value = false; return kIOReturnSuccess; }
	IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
	IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
	                          IOStorageAttributes *attributes, IOStorageCompletion *completion) override;
};

OSDefineMetaClassAndStructors(MtkUfsBlock, IOBlockStorageDevice)
#endif

class NativeUfs : public IOService {
	OSDeclareDefaultStructors(NativeUfs)

	IOMemoryDescriptor       *fMmioDesc    = nullptr;
	IOMemoryMap              *fMmioMap     = nullptr;
	uintptr_t                 fMmio        = 0;
	IOBufferMemoryDescriptor *fDescBuf     = nullptr;
	IOBufferMemoryDescriptor *fDataBuf     = nullptr;
	IOBufferMemoryDescriptor *fVerifyBuf   = nullptr;
	uint8_t                  *fDescVa      = nullptr;
	uint8_t                  *fDataVa      = nullptr;
	uint8_t                  *fVerifyVa    = nullptr;
	uint64_t                  fDescPa      = 0;
	uint64_t                  fDataPa      = 0;
	uint64_t                  fVerifyPa    = 0;
	IOLock                   *fGate        = nullptr;
#if defined(MTK_UFS_PUBLISH_BLOCK) && MTK_UFS_PUBLISH_BLOCK
	MtkUfsBlock              *fBlockDev      = nullptr;
	MtkUfsBlock              *fSystemOsBlock = nullptr;
#endif
	uint64_t                  fTotalBlocks = 0;
	uint32_t                  fBlockSize   = kBlockBytes;
	bool                      fReady       = false;

	struct PendingRead {
		uint64_t           lba;
		uint64_t           count;
		IOMemoryDescriptor *buffer;
		IOStorageCompletion completion;
	};
	static constexpr uint32_t kQueueSize = 64U;
	PendingRead  fQueue[kQueueSize];
	uint32_t     fQueueHead    = 0;
	uint32_t     fQueueTail    = 0;
	uint32_t     fQueueCount   = 0;
	IOLock      *fQueueLock    = nullptr;
	bool         fWorkerStarted = false;

	static void workerEntry(void *param, wait_result_t waitResult) {
		(void)waitResult;
		static_cast<NativeUfs *>(param)->workerLoop();
	}
	void workerLoop();

	uint32_t read32(uint32_t off) const {
		return *reinterpret_cast<volatile uint32_t *>(fMmio + off);
	}
	void write32(uint32_t off, uint32_t val) {
		*reinterpret_cast<volatile uint32_t *>(fMmio + off) = val;
		__asm__ volatile ("dsb sy" ::: "memory");
	}

	bool adoptController();
	IOReturn execScsiLocked(uint8_t lun, const uint8_t *cdb, uint32_t cdbLen,
	                        uint32_t dataLen, bool isRead, uint8_t *outScsiStatus,
	                        uint8_t *dataVa = nullptr, uint64_t dataPa = 0);
	bool probeLun2();
	void inspectGptLocked();

public:
	IOService *probe(IOService *provider, SInt32 *score) override;
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	void free() override;

	IOReturn readBlocks(uint64_t lba, uint64_t count, IOMemoryDescriptor *dst, uint64_t *actualBytes);
	bool queueRead(uint64_t lba, uint64_t count, IOMemoryDescriptor *buffer,
	               const IOStorageCompletion *completion);
};

void NativeUfs::workerLoop()
{
	for (;;) {
		IOLockLock(fQueueLock);
		while (fQueueCount == 0U) {
			IOLockSleep(fQueueLock, &fQueueCount, THREAD_UNINT);
		}
		PendingRead req = fQueue[fQueueHead];
		fQueueHead = (fQueueHead + 1U) % kQueueSize;
		fQueueCount--;
		IOLockUnlock(fQueueLock);

		uint64_t actual = 0;
		mtk_ufs_stage = 20;
		IOReturn status = readBlocks(req.lba, req.count, req.buffer, &actual);
		mtk_ufs_stage = 21;
		if (req.completion.action != nullptr) {
			mtk_ufs_stage = 22;
			req.completion.action(req.completion.target, req.completion.parameter,
			                      status, actual);
			mtk_ufs_stage = 23;
		}
		if (req.buffer != nullptr) {
			req.buffer->release();
		}
	}
}

bool NativeUfs::queueRead(uint64_t lba, uint64_t count, IOMemoryDescriptor *buffer,
                          const IOStorageCompletion *completion)
{
	if (!fWorkerStarted || fQueueLock == nullptr || buffer == nullptr ||
	    completion == nullptr || completion->action == nullptr) {
		return false;
	}
	IOLockLock(fQueueLock);
	if (fQueueCount >= kQueueSize) {
		IOLockUnlock(fQueueLock);
		return false;
	}
	PendingRead &slot = fQueue[fQueueTail];
	slot.lba = lba;
	slot.count = count;
	slot.buffer = buffer;
	slot.completion = *completion;
	buffer->retain();
	fQueueTail = (fQueueTail + 1U) % kQueueSize;
	fQueueCount++;
	IOLockWakeup(fQueueLock, &fQueueCount, true);
	IOLockUnlock(fQueueLock);
	return true;
}

OSDefineMetaClassAndStructors(NativeUfs, IOService)

#if defined(MTK_UFS_PUBLISH_BLOCK) && MTK_UFS_PUBLISH_BLOCK
bool MtkUfsBlock::configure(NativeUfs *controller, uint64_t blockOffset, uint64_t blockCount, uint32_t blockSize)
{
	fController = controller;
	fBlockOffset = blockOffset;
	fBlockCount = blockCount;
	fBlockSize  = blockSize;
	fOnline     = (controller != nullptr && blockCount > 0 && blockSize == kBlockBytes);

	OSDictionary *chars = OSDictionary::withCapacity(2);
	if (chars != nullptr) {
		OSString *med = OSString::withCString(kIOPropertyMediumTypeSolidStateKey);
		if (med != nullptr) {
			chars->setObject(kIOPropertyMediumTypeKey, med);
			med->release();
		}
		setProperty(kIOPropertyDeviceCharacteristicsKey, chars);
		chars->release();
	}
	return fOnline;
}

bool MtkUfsBlock::start(IOService *provider)
{
	if (!IOBlockStorageDevice::start(provider)) {
		return false;
	}
	IOLog("MtkUfs: MtkUfsBlock::start registering IOBlockStorageDevice service\n");
	registerService();
	return true;
}

void MtkUfsBlock::stop(IOService *provider)
{
	fOnline = false;
	IOBlockStorageDevice::stop(provider);
}

IOReturn MtkUfsBlock::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
                                       IOStorageAttributes *, IOStorageCompletion *completion)
{
	if (!buffer || !completion || !completion->action || !nblks ||
	    block >= fBlockCount || nblks > (fBlockCount - block) ||
	    nblks > (UINT64_MAX / fBlockSize) ||
	    buffer->getLength() < (nblks * fBlockSize)) {
		return kIOReturnBadArgument;
	}
	if (buffer->getDirection() != kIODirectionIn) {
		return kIOReturnNotWritable;
	}
	if (!fOnline || !fController) {
		completion->action(completion->target, completion->parameter, kIOReturnNotReady, 0);
		return kIOReturnSuccess;
	}

	/* Complete asynchronously from the controller worker thread.  Calling
	 * the upper-layer completion on the caller's stack re-enters APFS/cluster
	 * code while its read path is still active (observed as sporadic .19/.29
	 * hangs and IOMemoryDescriptor/vm_kern panics during dyld cache hashing). */
	mtk_ufs_stage = 10;
	if (!fController->queueRead(block + fBlockOffset, nblks, buffer, completion)) {
		mtk_ufs_stage = 12;
		return kIOReturnNoMemory;
	}
	mtk_ufs_stage = 11;
	return kIOReturnSuccess;
}
#endif

IOService *NativeUfs::probe(IOService *provider, SInt32 *score)
{
	if (OSDynamicCast(IOPlatformExpertDevice, provider) != nullptr) {
		if (score != nullptr) {
			*score = 500;
		}
		return this;
	}
	return nullptr;
}

bool NativeUfs::adoptController()
{
	fMmioDesc = IOMemoryDescriptor::withPhysicalAddress(kMtkUfsHcPhys, kMtkUfsHcSize, kIODirectionInOut);
	if (!fMmioDesc) {
		IOLog("MtkUfs: failed to create MMIO descriptor for 0x%llx\n", kMtkUfsHcPhys);
		return false;
	}
	fMmioMap = fMmioDesc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
	if (!fMmioMap) {
		IOLog("MtkUfs: failed to map UFSHCI MMIO\n");
		return false;
	}
	fMmio = static_cast<uintptr_t>(fMmioMap->getVirtualAddress());

	uint32_t cap     = read32(kRegCap);
	uint32_t ver     = read32(kRegVer);
	uint32_t hcs     = read32(kRegHcs);
	uint32_t hce     = read32(kRegHce);
	uint32_t oldBa   = read32(kRegUtrlba);
	uint32_t oldBau  = read32(kRegUtrlbau);
	uint32_t cap64   = (cap >> 24) & 1U;
	uint32_t nutrs   = (cap & 0x1FU) + 1U;

	native_ufs_cap     = cap;
	native_ufs_version = ver;
	native_ufs_hcs     = hcs;
	native_ufs_hce     = hce;

	IOLog("MtkUfs: CAP=0x%08x (64AS=%u slots=%u) VER=0x%08x HCS=0x%08x HCE=0x%08x oldUTRL=0x%08x_%08x\n",
	      cap, cap64, nutrs, ver, hcs, hce, oldBau, oldBa);

	if (cap == 0xFFFFFFFFU || (hce & 1U) == 0U || (hcs & 0x0FU) != 0x0FU) {
		IOLog("MtkUfs: controller not live from firmware (HCE=0x%x HCS=0x%x)\n", hce, hcs);
		return false;
	}

	const IOOptionBits bufOpts = static_cast<IOOptionBits>(kIODirectionInOut) |
	                             static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous);
	fDescBuf = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, bufOpts, kDescBufBytes, 4096U);
	fDataBuf = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, bufOpts, kMaxXferBytes, 4096U);
	fVerifyBuf = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, bufOpts, kMaxXferBytes, 4096U);
	if (!fDescBuf || !fDataBuf || !fVerifyBuf) {
		IOLog("MtkUfs: DMA buffer allocation failed\n");
		return false;
	}

	IOByteCount descLen = 0, dataLen = 0, verifyLen = 0;
	fDescPa = fDescBuf->getPhysicalSegment(0, &descLen);
	fDataPa = fDataBuf->getPhysicalSegment(0, &dataLen);
	fVerifyPa = fVerifyBuf->getPhysicalSegment(0, &verifyLen);
	fDescVa = static_cast<uint8_t *>(fDescBuf->getBytesNoCopy());
	fDataVa = static_cast<uint8_t *>(fDataBuf->getBytesNoCopy());
	fVerifyVa = static_cast<uint8_t *>(fVerifyBuf->getBytesNoCopy());

	IOLog("MtkUfs: DMA descPa=0x%llx (%lu B) dataPa=0x%llx (%lu B) verifyPa=0x%llx (%lu B)\n",
	      static_cast<unsigned long long>(fDescPa), static_cast<unsigned long>(descLen),
	      static_cast<unsigned long long>(fDataPa), static_cast<unsigned long>(dataLen),
	      static_cast<unsigned long long>(fVerifyPa), static_cast<unsigned long>(verifyLen));

	if (!fDescPa || !fDataPa || !fVerifyPa || descLen < kDescBufBytes ||
	    dataLen < kMaxXferBytes || verifyLen < kMaxXferBytes) {
		IOLog("MtkUfs: DMA buffers not contiguous\n");
		return false;
	}
	if (!cap64 && ((fDescPa >> 32) != 0 || (fDataPa >> 32) != 0 || (fVerifyPa >> 32) != 0)) {
		IOLog("MtkUfs: ERROR controller 64AS=0 but DMA PA > 4 GiB\n");
		return false;
	}

	bzero(fDescVa, kDescBufBytes);
	dcacheCleanInv(fDescVa, kDescBufBytes);
	bzero(fDataVa, kMaxXferBytes);
	bzero(fVerifyVa, kMaxXferBytes);
	dcacheCleanInv(fDataVa, kMaxXferBytes);
	dcacheCleanInv(fVerifyVa, kMaxXferBytes);

	// Quiesce interrupts and replace UEFI UTRL/UTMRL cleanly without resetting the HS-G3 link.
	write32(kRegIe, 0U);
	write32(kRegIs, 0xFFFFFFFFU);
	write32(kRegUtrlrsr, 0U);
	write32(kRegUtmrlrsr, 0U);

	uint64_t deadline = 0;
	clock_interval_to_deadline(100, kMillisecondScale, &deadline);
	while ((read32(kRegUtrldbr) != 0U || read32(kRegUtmrldbr) != 0U) &&
	       mach_absolute_time() < deadline) {
		IODelay(10);
	}
	if (read32(kRegUtrldbr) != 0U || read32(kRegUtmrldbr) != 0U) {
		IOLog("MtkUfs: busy doorbells during takeover (UTRLDBR=0x%x)\n", read32(kRegUtrldbr));
		return false;
	}

	uint64_t utrlPa  = fDescPa + kUtrlOff;
	uint64_t utmrlPa = fDescPa + kUtmrlOff;
	write32(kRegUtrlba,  static_cast<uint32_t>(utrlPa));
	write32(kRegUtrlbau, static_cast<uint32_t>(utrlPa >> 32));
	write32(kRegUtmrlba,  static_cast<uint32_t>(utmrlPa));
	write32(kRegUtmrlbau, static_cast<uint32_t>(utmrlPa >> 32));
	write32(kRegUtrlrsr, 1U);
	write32(kRegUtmrlrsr, 1U);

	native_ufs_root_step = 1;
	return true;
}

IOReturn NativeUfs::execScsiLocked(uint8_t lun, const uint8_t *cdb, uint32_t cdbLen,
                                   uint32_t dataLen, bool isRead, uint8_t *outScsiStatus,
                                   uint8_t *dataVa, uint64_t dataPa)
{
	uint8_t *xferVa = (dataVa != nullptr) ? dataVa : fDataVa;
	uint64_t xferPa = (dataVa != nullptr) ? dataPa : fDataPa;

	if (outScsiStatus) {
		*outScsiStatus = 0xFFU;
	}
	if (cdbLen > 16U || dataLen > kMaxXferBytes) {
		return kIOReturnBadArgument;
	}

	/* The DMA buffers are cacheable and the controller does not snoop the
	 * CPU caches.  Keep descriptor construction, cache maintenance, the
	 * transfer and the following data copy on one CPU; otherwise lines
	 * dirtied on one core can miss another core's clean/invalidate and the
	 * device reads stale descriptors or the CPU reads stale data. */
	disable_preemption();

	uint8_t  *ucd  = fDescVa + kUcdOff;
	uint32_t *trd  = reinterpret_cast<uint32_t *>(fDescVa + kUtrlOff);
	uint8_t  *resp = ucd + kUcdRespOff;
	uint32_t *prdt = reinterpret_cast<uint32_t *>(ucd + kUcdPrdtOff);

	bzero(ucd, 0x200U);
	bzero(trd, 32U);

	// Build UTP Command UPIU (32 bytes at ucd + 0); task tag = 0 matches slot 0
	ucd[0] = 0x01U; // Transaction Type = Command UPIU
	ucd[1] = (dataLen > 0U) ? (isRead ? 0x40U : 0x20U) : 0x00U;
	ucd[2] = lun;
	ucd[3] = 0U;
	putBe32(ucd + 12, dataLen);
	memcpy(ucd + 16, cdb, cdbLen);

	// Build single PRDT entry (16 bytes at ucd + 0x100) when dataLen > 0
	uint32_t prdtCount = 0U;
	if (dataLen > 0U) {
		prdt[0] = static_cast<uint32_t>(xferPa);
		prdt[1] = static_cast<uint32_t>(xferPa >> 32);
		prdt[2] = 0U;
		prdt[3] = dataLen - 1U;
		prdtCount = 1U;
	}

	// Build UTP Transfer Request Descriptor (slot 0, 32 bytes)
	uint32_t dd    = (dataLen == 0U) ? 0U : (isRead ? 2U : 1U);
	uint64_t ucdPa = fDescPa + kUcdOff;
	trd[0] = (1U << 28) | (dd << 25) | (1U << 24); // CT=1 (UFS Storage), DD, I=1
	trd[1] = 0U;
	trd[2] = 0x0FU; // OCS = invalid initial sentinel
	trd[3] = 0U;
	trd[4] = static_cast<uint32_t>(ucdPa);
	trd[5] = static_cast<uint32_t>(ucdPa >> 32);
	trd[6] = ((kUcdRespOff / 4U) << 16) | (kUcdRespLen / 4U); // RuO (high16), RuL (low16)
	trd[7] = ((kUcdPrdtOff / 4U) << 16) | prdtCount;          // PrdtO (high16), PrdtL (low16)

	// Flush descriptors and invalidate/clean data buffer before doorbell (non-coherent DMA)
	if (dataLen > 0U) {
		dcacheCleanInv(xferVa, dataLen);
	}
	dcacheCleanInv(ucd, 0x200U);
	dcacheCleanInv(trd, 64U);

	// Clear stale UTRCS/error bits and ring slot 0 doorbell
	write32(kRegIs, 0xFFFFFFFFU);
	write32(kRegUtrldbr, 1U);

	// Poll doorbell clear (tight spin first for sub-100us HS-G3 reads, then 5us delay)
	uint64_t deadline = 0;
	clock_interval_to_deadline(3000, kMillisecondScale, &deadline);
	uint32_t spins = 0;
	while ((read32(kRegUtrldbr) & 1U) != 0U) {
		uint32_t isVal = read32(kRegIs);
		if ((isVal & 0x70884U) != 0U) {
			IOLog("MtkUfs: SCSI op=0x%02x fatal IS=0x%08x HCS=0x%08x\n",
			      cdb[0], isVal, read32(kRegHcs));
			enable_preemption();
			return kIOReturnIOError;
		}
		if (mach_absolute_time() >= deadline) {
			IOLog("MtkUfs: SCSI op=0x%02x timeout (IS=0x%08x HCS=0x%08x)\n",
			      cdb[0], isVal, read32(kRegHcs));
			enable_preemption();
			return kIOReturnTimeout;
		}
		if (spins < 128U) {
			++spins;
		} else {
			IODelay(5);
		}
	}

	dcacheCleanInv(trd, 64U);
	dcacheCleanInv(resp, kUcdRespLen);
	if (dataLen > 0U && isRead) {
		dcacheCleanInv(xferVa, dataLen);
	}

	uint32_t ocs        = trd[2] & 0xFFU;
	uint8_t  upiuResp   = resp[6];
	uint8_t  scsiStatus = resp[7];
	if (outScsiStatus) {
		*outScsiStatus = scsiStatus;
	}
	if (ocs != 0U || upiuResp != 0U || scsiStatus != 0U) {
		IOLog("MtkUfs: SCSI op=0x%02x err ocs=0x%02x resp=0x%02x scsi=0x%02x IS=0x%08x\n",
		      cdb[0], ocs, upiuResp, scsiStatus, read32(kRegIs));
		enable_preemption();
		return kIOReturnIOError;
	}
	enable_preemption();
	return kIOReturnSuccess;
}

void NativeUfs::inspectGptLocked()
{
	// Step 1: Read LBA 1 (GPT Header, 1 x 4 KiB)
	uint8_t cdb[10];
	bzero(cdb, sizeof(cdb));
	cdb[0] = 0x28U; // READ(10)
	putBe32(cdb + 2, 1U);
	putBe16(cdb + 7, 1U);

	IOLog("MtkUfs: GPT step1 READ10 LBA=1 (4 KiB)\n");
	uint8_t scsi = 0;
	if (execScsiLocked(kMtkUfsMainLun, cdb, 10U, kBlockBytes, true, &scsi) != kIOReturnSuccess) {
		IOLog("MtkUfs: GPT LBA1 read failed\n");
		return;
	}

	if (memcmp(fDataVa, "EFI PART", 8) != 0) {
		IOLog("MtkUfs: LBA1 missing EFI PART signature (%02x %02x %02x %02x)\n",
		      fDataVa[0], fDataVa[1], fDataVa[2], fDataVa[3]);
		return;
	}

	uint64_t firstUsable = getLe64(fDataVa + 40);
	uint64_t lastUsable  = getLe64(fDataVa + 48);
	uint32_t numEntries  = getLe32(fDataVa + 80);
	uint32_t entrySize   = getLe32(fDataVa + 84);
	IOLog("MtkUfs: GPT OK entries=%u entrySize=%u usable=[%llu..%llu]\n",
	      numEntries, entrySize,
	      static_cast<unsigned long long>(firstUsable),
	      static_cast<unsigned long long>(lastUsable));

	if (entrySize != 128U) {
		return;
	}

	// Step 2: Read LBA 2..5 (first 128 GPT entries = 16 KiB)
	bzero(cdb, sizeof(cdb));
	cdb[0] = 0x28U; // READ(10)
	putBe32(cdb + 2, 2U);
	putBe16(cdb + 7, 4U);
	if (execScsiLocked(kMtkUfsMainLun, cdb, 10U, 4U * kBlockBytes, true, &scsi) != kIOReturnSuccess) {
		IOLog("MtkUfs: GPT LBA2..5 read failed\n");
		return;
	}

	uint32_t maxCheck = (4U * kBlockBytes) / 128U;
	if (numEntries < maxCheck) { maxCheck = numEntries; }

	uint32_t populated = 0;
	for (uint32_t i = 0; i < maxCheck; ++i) {
		const uint8_t *e = fDataVa + i * 128U;
		uint64_t startLba = getLe64(e + 32);
		uint64_t endLba   = getLe64(e + 40);
		if (startLba == 0 && endLba == 0) { continue; }
		++populated;

		char name[37];
		uint32_t k = 0;
		for (; k < 36U; ++k) {
			uint16_t ch = static_cast<uint16_t>(e[56 + k * 2]) |
			              (static_cast<uint16_t>(e[57 + k * 2]) << 8);
			if (ch == 0) { break; }
			name[k] = (ch < 128U) ? static_cast<char>(ch) : '?';
		}
		name[k] = '\0';

		if (strcmp(name, "boot_a") == 0 || strcmp(name, "boot_b") == 0 ||
		    strcmp(name, "userdata") == 0 || strcmp(name, "iOS16.5") == 0 ||
		    strcmp(name, "super") == 0) {
			IOLog("MtkUfs: GPT[%u] %-10s LBA %llu..%llu (%llu MiB)\n",
			      i + 1U, name,
			      static_cast<unsigned long long>(startLba),
			      static_cast<unsigned long long>(endLba),
			      static_cast<unsigned long long>(((endLba - startLba + 1ULL) * kBlockBytes) >> 20));
		}
	}
	IOLog("MtkUfs: GPT scan found %u active partitions\n", populated);
}

bool NativeUfs::probeLun2()
{
	// Clear any initial UNIT ATTENTION via TEST UNIT READY
	uint8_t tur[6];
	bzero(tur, sizeof(tur));
	uint8_t scsi = 0;
	bool ready = false;
	for (unsigned attempt = 0; attempt < 5U; ++attempt) {
		IOReturn st = execScsiLocked(kMtkUfsMainLun, tur, 6U, 0U, false, &scsi);
		if (st == kIOReturnSuccess) {
			ready = true;
			break;
		}
		IODelay(1000);
	}
	if (!ready) {
		IOLog("MtkUfs: LUN %u TEST UNIT READY failed (last scsi=0x%02x)\n", kMtkUfsMainLun, scsi);
		return false;
	}

	// READ CAPACITY (16)
	uint8_t rcap[16];
	bzero(rcap, sizeof(rcap));
	rcap[0] = 0x9EU; // SERVICE ACTION IN (16)
	rcap[1] = 0x10U; // READ CAPACITY (16)
	putBe32(rcap + 10, 32U);
	if (execScsiLocked(kMtkUfsMainLun, rcap, 16U, 32U, true, &scsi) != kIOReturnSuccess) {
		IOLog("MtkUfs: LUN %u READ CAPACITY(16) failed\n", kMtkUfsMainLun);
		return false;
	}

	uint64_t lastLba   = getBe64(fDataVa + 0);
	uint32_t blkSize   = getBe32(fDataVa + 8);
	fTotalBlocks       = lastLba + 1ULL;
	fBlockSize         = blkSize;
	native_ufs_total_blocks = fTotalBlocks;

	IOLog("MtkUfs: LUN %u READY blocks=%llu blockSize=%u (%llu GiB)\n",
	      kMtkUfsMainLun,
	      static_cast<unsigned long long>(fTotalBlocks),
	      fBlockSize,
	      static_cast<unsigned long long>((fTotalBlocks * fBlockSize) >> 30));

	if (fBlockSize != kBlockBytes || fTotalBlocks < 16ULL) {
		IOLog("MtkUfs: unexpected geometry blockSize=%u\n", fBlockSize);
		return false;
	}

	inspectGptLocked();
	native_ufs_root_step = 2;
	return true;
}

IOReturn NativeUfs::readBlocks(uint64_t lba, uint64_t count, IOMemoryDescriptor *dst, uint64_t *actualBytes)
{
	if (actualBytes) { *actualBytes = 0; }
	if (!fReady || !fGate) { return kIOReturnNotReady; }

	uint64_t doneBytes = 0;
	uint64_t curLba    = lba;
	uint64_t remain    = count;
	IOReturn status    = kIOReturnSuccess;

	IOLockLock(fGate);
	/* Keep DMA cache maintenance and the CPU copy of fDataVa on the same
	 * CPU, so no core can retain a stale clean line of the data buffer. */
	disable_preemption();
	while (remain > 0ULL) {
		uint32_t maxBlks = kMaxXferBytes / fBlockSize; // 64 blocks = 256 KiB
		uint32_t chunk   = (remain > maxBlks) ? maxBlks : static_cast<uint32_t>(remain);
		uint32_t bytes   = chunk * fBlockSize;

		uint8_t cdb[10];
		bzero(cdb, sizeof(cdb));
		cdb[0] = 0x28U; // READ(10)
		putBe32(cdb + 2, static_cast<uint32_t>(curLba));
		putBe16(cdb + 7, static_cast<uint16_t>(chunk));

		uint8_t scsi = 0;
		mtk_ufs_stage = 30;
		status = execScsiLocked(kMtkUfsMainLun, cdb, 10U, bytes, true, &scsi);
		mtk_ufs_stage = 31;
		if (status != kIOReturnSuccess) {
			__atomic_fetch_add(&native_ufs_read_errors, 1ULL, __ATOMIC_RELAXED);
			break;
		}
		uint8_t scsi_verify = 0;
		IOReturn vst = execScsiLocked(kMtkUfsMainLun, cdb, 10U, bytes, true,
		                             &scsi_verify, fVerifyVa, fVerifyPa);
		mtk_ufs_stage = 32;
		if (vst != kIOReturnSuccess || memcmp(fDataVa, fVerifyVa, bytes) != 0) {
			uint32_t diff = 0;
			while (diff < bytes && fDataVa[diff] == fVerifyVa[diff]) {
				++diff;
			}
			if (diff >= bytes) {
				diff = 0;
			}
			IOLog("MtkUfs: DMA MISMATCH lba=%llu count=%u vst=0x%x diff=%u a=%02x%02x%02x%02x b=%02x%02x%02x%02x\n",
			      static_cast<unsigned long long>(curLba), chunk,
			      static_cast<unsigned int>(vst), diff,
			      static_cast<unsigned int>(fDataVa[diff]),
			      static_cast<unsigned int>(fDataVa[diff + 1]),
			      static_cast<unsigned int>(fDataVa[diff + 2]),
			      static_cast<unsigned int>(fDataVa[diff + 3]),
			      static_cast<unsigned int>(fVerifyVa[diff]),
			      static_cast<unsigned int>(fVerifyVa[diff + 1]),
			      static_cast<unsigned int>(fVerifyVa[diff + 2]),
			      static_cast<unsigned int>(fVerifyVa[diff + 3]));
		}
		mtk_ufs_stage = 33;
		if (dst->writeBytes(doneBytes, fDataVa, bytes) != bytes) {
			status = kIOReturnIOError;
			__atomic_fetch_add(&native_ufs_read_errors, 1ULL, __ATOMIC_RELAXED);
			break;
		}
		mtk_ufs_stage = 34;
		IOByteCount rb = dst->readBytes(doneBytes, fVerifyVa, bytes);
		dcacheCleanInv(fVerifyVa, bytes);
		mtk_ufs_stage = 35;
		if (rb != bytes || memcmp(fDataVa, fVerifyVa, bytes) != 0) {
			uint32_t diff = 0;
			while (diff < bytes && fDataVa[diff] == fVerifyVa[diff]) {
				++diff;
			}
			if (diff >= bytes) {
				diff = 0;
			}
			IOLog("MtkUfs: DST MISMATCH lba=%llu count=%u rb=%llu diff=%u a=%02x%02x%02x%02x b=%02x%02x%02x%02x\n",
			      static_cast<unsigned long long>(curLba), chunk,
			      static_cast<unsigned long long>(rb), diff,
			      static_cast<unsigned int>(fDataVa[diff]),
			      static_cast<unsigned int>(fDataVa[diff + 1]),
			      static_cast<unsigned int>(fDataVa[diff + 2]),
			      static_cast<unsigned int>(fDataVa[diff + 3]),
			      static_cast<unsigned int>(fVerifyVa[diff]),
			      static_cast<unsigned int>(fVerifyVa[diff + 1]),
			      static_cast<unsigned int>(fVerifyVa[diff + 2]),
			      static_cast<unsigned int>(fVerifyVa[diff + 3]));
		}
		__atomic_fetch_add(&native_ufs_read_ops, 1ULL, __ATOMIC_RELAXED);
		doneBytes += bytes;
		curLba    += chunk;
		remain    -= chunk;
	}
	enable_preemption();
	IOLockUnlock(fGate);

	if (actualBytes) { *actualBytes = doneBytes; }
	uint64_t ops = __atomic_load_n(&native_ufs_read_ops, __ATOMIC_RELAXED);
	if (ops <= 8ULL || status != kIOReturnSuccess) {
		IOLog("MtkUfs: readBlocks #%llu lba=%llu count=%llu -> st=0x%x (%llu B)\n",
		      static_cast<unsigned long long>(ops),
		      static_cast<unsigned long long>(lba),
		      static_cast<unsigned long long>(count),
		      static_cast<unsigned int>(status),
		      static_cast<unsigned long long>(doneBytes));
	}
	return status;
}

bool NativeUfs::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}

	fGate = IOLockAlloc();
	if (!fGate) {
		return false;
	}

	if (!adoptController()) {
		return false;
	}

	IOLockLock(fGate);
	disable_preemption();
	bool probed = probeLun2();
	enable_preemption();
	IOLockUnlock(fGate);
	if (!probed) {
		return false;
	}

	fReady = true;

	fQueueLock = IOLockAlloc();
	if (!fQueueLock) {
		return false;
	}
	{
		thread_t worker = THREAD_NULL;
		if (kernel_thread_start(&NativeUfs::workerEntry, this, &worker) != KERN_SUCCESS) {
			IOLog("MtkUfs: async worker start failed\n");
			return false;
		}
		fWorkerStarted = true;
		thread_deallocate(worker);
	}

#if defined(MTK_UFS_PUBLISH_BLOCK) && MTK_UFS_PUBLISH_BLOCK
	IOLog("MtkUfs: probeLun2 done, creating block device\n");
	fBlockDev = OSTypeAlloc(MtkUfsBlock);
	if (!fBlockDev) {
		IOLog("MtkUfs: OSTypeAlloc(MtkUfsBlock) failed\n");
		return false;
	}
	IOLog("MtkUfs: MtkUfsBlock allocated\n");
	if (!fBlockDev->init(static_cast<OSDictionary *>(nullptr)) ||
	    !fBlockDev->configure(this, 0, fTotalBlocks, fBlockSize)) {
		IOLog("MtkUfs: MtkUfsBlock init/configure failed\n");
		fBlockDev->release();
		fBlockDev = nullptr;
		return false;
	}
	IOLog("MtkUfs: MtkUfsBlock init/configure done\n");
	if (!fBlockDev->attach(this)) {
		IOLog("MtkUfs: MtkUfsBlock attach failed\n");
		fBlockDev->release();
		fBlockDev = nullptr;
		return false;
	}
	IOLog("MtkUfs: MtkUfsBlock attached\n");
	if (!fBlockDev->start(this)) {
		IOLog("MtkUfs: MtkUfsBlock::start failed\n");
		fBlockDev->detach(this);
		fBlockDev->release();
		fBlockDev = nullptr;
		return false;
	}

	native_ufs_root_step = 3;
	IOLog("MtkUfs: published IOBlockStorageDevice (%llu x %u B, read-only)\n",
	      static_cast<unsigned long long>(fTotalBlocks), fBlockSize);

	/* Publish the SystemOS cryptex window from the unused iOS-OS partition tail. */
	fSystemOsBlock = OSTypeAlloc(MtkUfsBlock);
	if (!fSystemOsBlock) {
		IOLog("MtkUfs: SystemOS block allocation failed\n");
	} else if (!fSystemOsBlock->init(static_cast<OSDictionary *>(nullptr)) ||
	           !fSystemOsBlock->configure(this, kSystemOsWindowStart, kSystemOsWindowBlocks, fBlockSize)) {
		IOLog("MtkUfs: SystemOS block init/configure failed\n");
		fSystemOsBlock->release();
		fSystemOsBlock = nullptr;
	} else if (!fSystemOsBlock->attach(this)) {
		IOLog("MtkUfs: SystemOS block attach failed\n");
		fSystemOsBlock->release();
		fSystemOsBlock = nullptr;
	} else if (!fSystemOsBlock->start(this)) {
		IOLog("MtkUfs: SystemOS block start failed\n");
		fSystemOsBlock->detach(this);
		fSystemOsBlock->release();
		fSystemOsBlock = nullptr;
	} else {
		IOLog("MtkUfs: published SystemOS window LUN block %llu (%llu x %u B, read-only)\n",
		      static_cast<unsigned long long>(kSystemOsWindowStart),
		      static_cast<unsigned long long>(kSystemOsWindowBlocks), fBlockSize);
	}
#else
	native_ufs_root_step = 3;
	IOLog("MtkUfs: hardware probe & GPT verification complete (%llu x %u B)\n",
	      static_cast<unsigned long long>(fTotalBlocks), fBlockSize);
#endif
	return true;
}

void NativeUfs::stop(IOService *provider)
{
	fReady = false;
#if defined(MTK_UFS_PUBLISH_BLOCK) && MTK_UFS_PUBLISH_BLOCK
	if (fBlockDev) {
		fBlockDev->stop(this);
		fBlockDev->detach(this);
		fBlockDev->release();
		fBlockDev = nullptr;
	}
	if (fSystemOsBlock) {
		fSystemOsBlock->stop(this);
		fSystemOsBlock->detach(this);
		fSystemOsBlock->release();
		fSystemOsBlock = nullptr;
	}
#endif
	IOService::stop(provider);
}

void NativeUfs::free()
{
	if (fDescBuf) { fDescBuf->release(); fDescBuf = nullptr; }
	if (fDataBuf) { fDataBuf->release(); fDataBuf = nullptr; }
	if (fVerifyBuf) { fVerifyBuf->release(); fVerifyBuf = nullptr; }
	if (fMmioMap) { fMmioMap->release(); fMmioMap = nullptr; }
	if (fMmioDesc) { fMmioDesc->release(); fMmioDesc = nullptr; }
	if (fGate) { IOLockFree(fGate); fGate = nullptr; }
	IOService::free();
}

extern "C" int mtk_systemos_device_path(char *out, size_t size)
{
	if (out == nullptr || size < 8) {
		return -1;
	}

	OSDictionary *matching = IOService::serviceMatching("IOMedia");
	OSDictionary *properties = OSDictionary::withCapacity(1);
	OSString *wanted = OSString::withCString(kSystemOsVolumeUuid);
	bool ready = matching != nullptr && properties != nullptr && wanted != nullptr &&
	             properties->setObject("UUID", wanted) &&
	             matching->setObject("IOPropertyMatch", properties);
	int rc = -1;
	if (ready) {
		IOLog("MtkUfs: waiting for SystemOS volume %s\n", kSystemOsVolumeUuid);
		IOService *service = IOService::waitForMatchingService(matching, 15ULL * kSecondScale);
		if (service != nullptr) {
			OSString *bsd = OSDynamicCast(OSString, service->getProperty(kIOBSDNameKey));
			if (bsd != nullptr && bsd->getCStringNoCopy() != nullptr && bsd->getLength() > 0) {
				snprintf(out, size, "/dev/%s", bsd->getCStringNoCopy());
				IOLog("MtkUfs: SystemOS volume ready at %s\n", out);
				rc = 0;
			} else {
				IOLog("MtkUfs: SystemOS volume has no BSD name\n");
			}
			service->release();
		} else {
			IOLog("MtkUfs: SystemOS volume did not appear within 15s\n");
		}
	} else {
		IOLog("MtkUfs: SystemOS volume matching setup failed\n");
	}
	if (wanted != nullptr) { wanted->release(); }
	if (properties != nullptr) { properties->release(); }
	if (matching != nullptr) { matching->release(); }
	return rc;
}
