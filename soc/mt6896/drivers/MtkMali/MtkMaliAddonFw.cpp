// SPDX-License-Identifier: BSD-2-Clause-Patent
// Runtime loader for MT6896 GPU firmwares (fw/gpueb.bin and fw/mali_csffw.bin)
// carried inside the boot payload's NGPUADD2 archive (/chosen/memory-map/GpuAddon).
// Keeps vendor firmware binaries out of git and kernel.macho.

#include <IOKit/IOLib.h>
#include <libkern/libkern.h>
#include <libkern/zlib.h>
#include <stdint.h>
#include <string.h>

extern "C" {
extern int native_ram_block_gpu_addon(const uint8_t **data, uint64_t *bytes) __attribute__((weak_import));
extern int mtk_ufs_gpu_addon(const uint8_t **data, uint64_t *bytes) __attribute__((weak_import));

void mtk_mali_addon_fw_init(void);
const uint8_t *mtk_gpueb_firmware_get(unsigned *size);
const unsigned char *yukino_csf_firmware_get(unsigned *size);
}

namespace {

uint8_t *gGpuebFw = nullptr;
unsigned gGpuebFwSize = 0;
uint8_t *gCsfFw = nullptr;
unsigned gCsfFwSize = 0;
bool gAddonFwLoaded = false;

voidpf addonZalloc(voidpf /*opaque*/, uInt items, uInt size)
{
	size_t payload = static_cast<size_t>(items) * static_cast<size_t>(size);
	size_t total = payload + 16U;
	uint8_t *blk = static_cast<uint8_t *>(IOMalloc(total));
	if (!blk) {
		return Z_NULL;
	}
	memset(blk, 0, total);
	memcpy(blk, &total, sizeof(total));
	return blk + 16U;
}

void addonZfree(voidpf /*opaque*/, voidpf address)
{
	if (!address) {
		return;
	}
	uint8_t *blk = static_cast<uint8_t *>(address) - 16U;
	size_t total = 0;
	memcpy(&total, blk, sizeof(total));
	IOFree(blk, total);
}

bool inflateEntry(const uint8_t *packed, uint64_t packedSize, uint8_t *out, uint64_t outSize)
{
	z_stream strm;
	memset(&strm, 0, sizeof(strm));
	strm.zalloc = addonZalloc;
	strm.zfree = addonZfree;
	strm.next_in = reinterpret_cast<Bytef *>(const_cast<uint8_t *>(packed));
	strm.avail_in = static_cast<uInt>(packedSize);
	strm.next_out = out;
	strm.avail_out = static_cast<uInt>(outSize);
	if (inflateInit(&strm) != Z_OK) {
		return false;
	}
	int zrc = inflate(&strm, Z_FINISH);
	uint64_t produced = strm.total_out;
	inflateEnd(&strm);
	return zrc == Z_STREAM_END && produced == outSize;
}

} // namespace

extern "C" void mtk_mali_addon_fw_init(void)
{
	if (gAddonFwLoaded) {
		return;
	}

	const uint8_t *blob = nullptr;
	uint64_t total = 0;
	bool found = false;
	if (native_ram_block_gpu_addon && native_ram_block_gpu_addon(&blob, &total) && blob && total >= 24U) {
		found = true;
	} else if (mtk_ufs_gpu_addon && mtk_ufs_gpu_addon(&blob, &total) && blob && total >= 24U) {
		found = true;
	}
	if (!found) {
		IOLog("MtkMali: no GpuAddon present yet (will retry when UFS is ready)\n");
		return;
	}
	gAddonFwLoaded = true;
	if (memcmp(blob, "NGPUADD2", 8) != 0) {
		IOLog("MtkMali: GpuAddon magic mismatch\n");
		return;
	}

	uint32_t count = 0;
	uint32_t reserved = 0;
	uint64_t declaredTotal = 0;
	memcpy(&count, blob + 8, 4);
	memcpy(&reserved, blob + 12, 4);
	memcpy(&declaredTotal, blob + 16, 8);
	if (reserved != 0 || declaredTotal > total || count > 256U) {
		IOLog("MtkMali: malformed NGPUADD2 header count=%u declared=%llu total=%llu\n",
		      count, static_cast<unsigned long long>(declaredTotal),
		      static_cast<unsigned long long>(total));
		return;
	}

	uint64_t at = 24U;
	for (uint32_t i = 0; i < count; ++i) {
		if (at + 24U > declaredTotal) {
			break;
		}
		uint32_t pathLen = 0;
		uint32_t mode = 0;
		uint64_t rawSize = 0;
		uint64_t packedSize = 0;
		memcpy(&pathLen, blob + at, 4);
		memcpy(&mode, blob + at + 4, 4);
		memcpy(&rawSize, blob + at + 8, 8);
		memcpy(&packedSize, blob + at + 16, 8);
		(void)mode;
		at += 24U;

		uint64_t pathAligned = (static_cast<uint64_t>(pathLen) + 7ULL) & ~7ULL;
		uint64_t packAligned = (packedSize + 7ULL) & ~7ULL;
		if (pathLen == 0 || pathLen > 160U || at + pathAligned + packAligned > declaredTotal) {
			break;
		}
		const char *name = reinterpret_cast<const char *>(blob + at);
		const uint8_t *packed = blob + at + pathAligned;
		at += pathAligned + packAligned;

		if (name[pathLen - 1U] != '\0') {
			continue;
		}
		bool isGpueb = strcmp(name, "fw/gpueb.bin") == 0;
		bool isCsf = strcmp(name, "fw/mali_csffw.bin") == 0;
		if (!isGpueb && !isCsf) {
			continue;
		}
		if (rawSize == 0 || rawSize > (4ULL << 20)) {
			IOLog("MtkMali: unexpected firmware size %llu for %s\n",
			      static_cast<unsigned long long>(rawSize), name);
			continue;
		}
		uint8_t *buf = static_cast<uint8_t *>(IOMalloc(static_cast<vm_size_t>(rawSize)));
		if (!buf) {
			IOLog("MtkMali: IOMalloc(%llu) failed for %s\n",
			      static_cast<unsigned long long>(rawSize), name);
			continue;
		}
		if (!inflateEntry(packed, packedSize, buf, rawSize)) {
			IOLog("MtkMali: inflate failed for %s (%llu -> %llu)\n",
			      name, static_cast<unsigned long long>(packedSize),
			      static_cast<unsigned long long>(rawSize));
			IOFree(buf, static_cast<vm_size_t>(rawSize));
			continue;
		}
		if (isGpueb) {
			gGpuebFw = buf;
			gGpuebFwSize = static_cast<unsigned>(rawSize);
		} else {
			gCsfFw = buf;
			gCsfFwSize = static_cast<unsigned>(rawSize);
		}
		IOLog("MtkMali: loaded %s from GpuAddon (%u bytes)\n", name, static_cast<unsigned>(rawSize));
	}
}

extern "C" const uint8_t *mtk_gpueb_firmware_get(unsigned *size)
{
	if (!gAddonFwLoaded) {
		mtk_mali_addon_fw_init();
	}
	if (size) {
		*size = gGpuebFwSize;
	}
	return gGpuebFw;
}

extern "C" const unsigned char *yukino_csf_firmware_get(unsigned *size)
{
	if (!gAddonFwLoaded) {
		mtk_mali_addon_fw_init();
	}
	if (size) {
		*size = gCsfFwSize;
	}
	return gCsfFw;
}
