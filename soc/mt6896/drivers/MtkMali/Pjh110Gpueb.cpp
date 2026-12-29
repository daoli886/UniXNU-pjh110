// SPDX-License-Identifier: BSD-2-Clause-Patent
// MediaTek MT6896 (OPPO Reno11 5G PJH110) GPUEB power-on and OPP boost backend.
//
// Brings up MT6368 VBUCK2 + MT6363 VBUCK4 via PMIF SPMI, powers on SPM MFG0,
// loads the GPUEB tinysys firmware from NGPUADD2 (fw/gpueb.bin) using safe
// < 4 GiB conventional DDR scratch windows (0x90000000 PMA / 0x90400000 FW
// mapped WIMG_WCOMB since UniXNU XNU RAM starts at 0x100000000), exchanges
// GPUEB mailbox INIT(0) + POWER_CONTROL(6, on=1) + SET_LIMIT(5) + COMMIT(8)
// to clock Mali-G610 MC6 up to 950 MHz.

#include <IOKit/IOLib.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, uint32_t flags);
extern const uint8_t *mtk_gpueb_firmware_get(unsigned *size);

int yukino_pjh110_gpu_power_on(void);
void yukino_pjh110_gpu_power_off(void);
unsigned yukino_pjh110_gpu_power_stage(void);
int yukino_pjh110_gpu_power_error(void);
uint32_t mtk_gpueb_gpu_khz(void);
uint32_t mtk_gpueb_stack_khz(void);
}

namespace {

constexpr uint32_t kWimgWcomb      = 0x6U;

constexpr uint64_t kEbBase         = 0x13C40000ULL;
constexpr uint32_t kEbSize         = 0x22000U;
constexpr uint64_t kCtrlBase       = 0x13C62000ULL;
constexpr uint64_t kSpmBase        = 0x1C001000ULL;
constexpr uint64_t kRpc0Base       = 0x13F90000ULL;
constexpr uint64_t kRpcBase        = 0x13F91000ULL;
constexpr uint64_t kGpuBase        = 0x13000000ULL;
constexpr uint64_t kPmifBase       = 0x1C804000ULL;
constexpr uint64_t kMfgPllBase     = 0x13FA0000ULL;

constexpr uint32_t kTxOffset       = 0x1FD80U + 16U;
constexpr uint32_t kRxOffset       = 0x1FD80U + 188U;
constexpr uint32_t kChannel        = (1U << 1);
constexpr uint32_t kAck            = 0xC0000000U;

constexpr uint32_t kPmifAcc        = 0x0880U;
constexpr uint32_t kPmifWdata      = 0x0884U;
constexpr uint32_t kPmifRdata      = 0x0894U;
constexpr uint32_t kPmifVldClr     = 0x08A4U;
constexpr uint32_t kPmifSta        = 0x08A8U;
constexpr uint32_t kPmifInit       = 0x0000U;
constexpr uint32_t kPmifIssue      = 0x03B8U;

constexpr uint32_t kFwBytes        = 129848U;
constexpr uint32_t kFwCopy         = 0x1FCB8U;
constexpr uint32_t kFwHeader       = 0x18U;
constexpr uint32_t kFwStage        = 0x40000U; // 256 KiB (> kFwHeader + kFwBytes)
constexpr uint32_t kSramBytes      = 0x20000U;
constexpr uint32_t kGprOff         = 0x1FD1CU;
constexpr uint32_t kSwRstnOff      = 0x20600U;
constexpr uint32_t kDbgPcOff       = 0x2071CU;
constexpr uint32_t kDbgLrOff       = 0x20720U;
constexpr uint32_t kDbgSpOff       = 0x20724U;
constexpr uint32_t kSwRstnMagic    = 0x001F000BU;
constexpr uint32_t kBootMagic      = 0x55667788U;
constexpr uint32_t kMux26M         = (1U << 6);
constexpr uint32_t kPmaBytes       = 0x400000U;

// Unused < 4 GiB conventional DDR on PJH110 (UniXNU XNU RAM starts at 0x100000000;
// pstore is at 0x480AF000, GPUEB shared is at 0x7F580000, GOP FB is at 0xFE1A0000).
constexpr uint64_t kLowPmaPa       = 0x90000000ULL;
constexpr uint64_t kLowFwPa        = 0x90400000ULL;
constexpr uint64_t kSharedPa       = 0x7F580000ULL;
constexpr uint32_t kSharedMapSize  = 0x4000U;

struct GpuebMsg {
	uint32_t seq;
	uint32_t command;
	union {
		int32_t result;
		struct {
			uint32_t reserved0, reserved1;
			uint32_t power;
			uint32_t reserved2, reserved3, reserved4;
		} pwr;
		struct {
			uint64_t reserved0;
			uint64_t shared_base;
			uint32_t shared_size;
			uint32_t reserved1;
		} init;
		struct {
			uint32_t target;
			uint32_t reserved0;
			int32_t w4;
			int32_t w5;
			int32_t w6;
			int32_t w7;
		} opp;
	} u;
};
static_assert(sizeof(GpuebMsg) == 32, "GPUEB mailbox message must be 8 words");

volatile unsigned gPowerStage = 0;
volatile int gPowerError = 0;
volatile int gPoweredOn = 0;
volatile uint32_t gGpuKhz = 0;
volatile uint32_t gStackKhz = 0;

uint32_t gLastPower = 0;
uint32_t gLastWords[8] = { 0 };
vm_offset_t gPmaVa = 0;
vm_offset_t gFwVa = 0;
vm_offset_t gSharedVa = 0;

inline uint32_t rd32(vm_offset_t base, unsigned off)
{
	return base ? *reinterpret_cast<volatile uint32_t *>(base + off) : 0xDEADBEEFU;
}

inline void wr32(vm_offset_t base, unsigned off, uint32_t val)
{
	if (base) {
		*reinterpret_cast<volatile uint32_t *>(base + off) = val;
		__asm__ volatile("dsb sy" ::: "memory");
	}
}

int pmifWait(vm_offset_t pmif, uint32_t expected)
{
	for (unsigned i = 0; i < 20000U; ++i) {
		uint32_t st = rd32(pmif, kPmifSta);
		if (st != 0xDEADBEEFU && ((st >> 1) & 7U) == expected) {
			return 0;
		}
		IODelay(5);
	}
	return -1;
}

int spmiRead(vm_offset_t pmif, unsigned sid, unsigned addr, uint32_t *val)
{
	if (!val || pmifWait(pmif, 0U)) {
		return -1;
	}
	wr32(pmif, kPmifAcc, (3U << 30) | (sid << 24) | addr);
	if (pmifWait(pmif, 6U)) {
		return -2;
	}
	uint32_t data = rd32(pmif, kPmifRdata);
	wr32(pmif, kPmifVldClr, 1U);
	if (pmifWait(pmif, 0U)) {
		return -3;
	}
	*val = data & 0xFFU;
	return 0;
}

int spmiWrite(vm_offset_t pmif, unsigned sid, unsigned addr, uint32_t val)
{
	if (val > 0xFFU || pmifWait(pmif, 0U)) {
		return -1;
	}
	wr32(pmif, kPmifWdata, val);
	wr32(pmif, kPmifAcc, (3U << 30) | (1U << 29) | (sid << 24) | addr);
	for (unsigned i = 0; i < 20000U; ++i) {
		uint32_t st = rd32(pmif, kPmifSta);
		unsigned state = (st >> 1) & 7U;
		if (state == 6U) {
			wr32(pmif, kPmifVldClr, 1U);
			return pmifWait(pmif, 0U);
		}
		if (state == 0U) {
			return 0;
		}
		IODelay(5);
	}
	return -2;
}

int enableRail(vm_offset_t pmif, unsigned sid, unsigned enReg, unsigned enMask,
               unsigned vselReg, uint32_t *status, uint32_t *vsel)
{
	if (spmiRead(pmif, sid, enReg, status)) {
		return -1;
	}
	if (spmiRead(pmif, sid, vselReg, vsel)) {
		return -2;
	}
	if (!*vsel) {
		return -3;
	}
	if (!(*status & enMask)) {
		if (spmiWrite(pmif, sid, enReg + 1U, enMask)) {
			return -4;
		}
		IOSleep(1);
		if (spmiRead(pmif, sid, enReg, status)) {
			return -5;
		}
		if (!(*status & enMask)) {
			return -6;
		}
	}
	return 0;
}

int waitSet(vm_offset_t base, unsigned off, uint32_t mask, unsigned tries)
{
	for (unsigned i = 0; i < tries; ++i) {
		if ((rd32(base, off) & mask) == mask) {
			return 0;
		}
		IODelay(3);
	}
	return -1;
}

int waitClear(vm_offset_t base, unsigned off, uint32_t mask, unsigned tries)
{
	for (unsigned i = 0; i < tries; ++i) {
		if (!(rd32(base, off) & mask)) {
			return 0;
		}
		IODelay(3);
	}
	return -1;
}

int mfg0PowerOn(vm_offset_t spm, vm_offset_t rpc0, vm_offset_t vcore)
{
	uint32_t v = rd32(spm, 0xEB8U);
	if ((v & kAck) == kAck && !(v & 0x1000U) && (v & 0x00800000U)) {
		return 0;
	}

	wr32(spm, 0xEB8U, v | 0x10000000U | 0x4U);
	if (waitSet(spm, 0xEB8U, 0x40000000U, 50U)) {
		return -1;
	}
	IODelay(50);

	v = rd32(spm, 0xEB8U);
	wr32(spm, 0xEB8U, v | 0x8U);
	if (waitSet(spm, 0xEB8U, kAck, 1000U)) {
		return -2;
	}

	v = rd32(spm, 0xEB8U);
	v &= ~0x12U;
	v |= 0x1U;
	v &= ~0x100U;
	wr32(spm, 0xEB8U, v);
	if (waitClear(spm, 0xEB8U, 0x1000U, 1000U)) {
		return -3;
	}

	v = rd32(spm, 0xEB8U);
	v |= 0x00200000U;
	v &= ~0x00400000U;
	wr32(spm, 0xEB8U, v);

	v = rd32(spm, 0xEB8U);
	wr32(spm, 0xEB8U, v | 0x200U);
	if (waitSet(spm, 0xEB8U, 0x2000U, 1000U)) {
		return -8;
	}
	IODelay(3000);
	v = rd32(spm, 0xEB8U);
	wr32(spm, 0xEB8U, v | 0x40U);
	IODelay(1000);
	v = rd32(spm, 0xEB8U);
	wr32(spm, 0xEB8U, v & ~0x30U);
	IODelay(100);

	wr32(vcore, 0x84U, 0xFE0F000FU);
	(void)waitClear(vcore, 0x88U, 0xFC00008FU, 1000U);
	wr32(rpc0, 0x74U, 1U);
	(void)waitClear(rpc0, 0x78U, 1U, 1000U);
	wr32(rpc0, 0x74U, 2U);
	(void)waitClear(rpc0, 0x78U, 2U, 1000U);
	wr32(rpc0, 0x60U, 1U);
	(void)waitSet(rpc0, 0x68U, 1U, 1000U);

	v = rd32(spm, 0xEB8U);
	return ((v & kAck) == kAck) ? 0 : -9;
}

bool mailboxIdle(vm_offset_t ctrl)
{
	uint32_t tx = rd32(ctrl, 0x00U);
	uint32_t rx = rd32(ctrl, 0x78U);
	return tx != 0xDEADBEEFU && rx != 0xDEADBEEFU && !((tx | rx) & kChannel);
}

int mailboxExchange(vm_offset_t eb, vm_offset_t ctrl, const GpuebMsg *msg, int32_t *result)
{
	uint32_t words[8];
	memcpy(words, msg, sizeof(words));
	if (!mailboxIdle(ctrl)) {
		return -1;
	}
	for (unsigned i = 0; i < 8U; ++i) {
		wr32(eb, kTxOffset + i * 4U, words[i]);
	}
	wr32(ctrl, 4U, kChannel);
	unsigned mismatch = 0;
	for (unsigned i = 0; i < 10000U; ++i) {
		uint32_t rx = rd32(ctrl, 0x78U);
		if (rx != 0xDEADBEEFU && (rx & kChannel)) {
			wr32(ctrl, 0x74U, kChannel);
			for (unsigned j = 0; j < 8U; ++j) {
				words[j] = rd32(eb, kRxOffset + j * 4U);
			}
			GpuebMsg reply;
			memcpy(&reply, words, sizeof(reply));
			memcpy(gLastWords, words, sizeof(words));
			gLastPower = reply.u.pwr.power;
			if (reply.command != msg->command) {
				if (++mismatch > 8U) {
					return -3;
				}
				continue;
			}
			for (unsigned j = 0; j < 10000U; ++j) {
				if (!(rd32(ctrl, 0x00U) & kChannel)) {
					break;
				}
				IOSleep(1);
			}
			if (!mailboxIdle(ctrl)) {
				return -4;
			}
			*result = reply.u.result;
			return 0;
		}
		IOSleep(1);
	}
	return -2;
}

uint32_t pllKhz(uint32_t con1)
{
	uint32_t pcw = con1 & 0x3FFFFFU;
	uint32_t shift = (con1 >> 24) & 7U;
	if (!pcw || con1 == 0xFFFFFFFFU) {
		return 0U;
	}
	uint64_t khz = (((static_cast<uint64_t>(pcw) * 26000ULL) >> 14) >> shift);
	return (khz >= 50000ULL && khz <= 2000000ULL) ? static_cast<uint32_t>(khz) : 0U;
}

void zeroWords(vm_offset_t va, uint32_t bytes)
{
	volatile uint32_t *p = reinterpret_cast<volatile uint32_t *>(va);
	for (uint32_t i = 0; i < bytes / 4U; ++i) {
		p[i] = 0U;
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

} // namespace

extern "C" unsigned yukino_pjh110_gpu_power_stage(void) { return gPowerStage; }
extern "C" int yukino_pjh110_gpu_power_error(void) { return gPowerError; }
extern "C" uint32_t mtk_gpueb_gpu_khz(void) { return gGpuKhz; }
extern "C" uint32_t mtk_gpueb_stack_khz(void) { return gStackKhz; }

extern "C" int yukino_pjh110_gpu_power_on(void)
{
	gPowerError = 0;
	if (gPoweredOn) {
		gPowerStage = 10U;
		return 0;
	}

	gPowerStage = 1U;
	vm_offset_t spm  = ml_io_map(kSpmBase, 0x1000U);
	vm_offset_t rpc  = ml_io_map(kRpcBase, 0x1000U);
	vm_offset_t rpc0 = ml_io_map(kRpc0Base, 0x1000U);
	vm_offset_t pmif = ml_io_map(kPmifBase, 0x1000U);
	vm_offset_t eb   = ml_io_map(kEbBase, kEbSize);
	vm_offset_t ctrl = ml_io_map(kCtrlBase, 0x1000U);
	if (!spm || !rpc || !rpc0 || !pmif || !eb || !ctrl) {
		IOLog("MtkGpueb: MMIO map failed\n");
		gPowerError = -101;
		return -101;
	}

	gPowerStage = 2U;
	bool pmifOk = (rd32(pmif, kPmifInit) & 1U) && (rd32(pmif, kPmifIssue) & 1U);
	uint32_t vb2St = 0, vb2Vs = 0, vb4St = 0, vb4Vs = 0;
	int vr2 = pmifOk ? enableRail(pmif, 5U, 0x240U, 0x04U, 0x24EU, &vb2St, &vb2Vs) : -100;
	int vr4 = pmifOk ? enableRail(pmif, 4U, 0x240U, 0x10U, 0x250U, &vb4St, &vb4Vs) : -100;
	if (!pmifOk || vr2 != 0 || vr4 != 0) {
		IOLog("MtkGpueb: rails warn pmif=%d vb2=%d/%02x/%02x vb4=%d/%02x/%02x\n",
		      pmifOk ? 1 : 0, vr2, vb2St, vb2Vs, vr4, vb4St, vb4Vs);
	}

	gPowerStage = 3U;
	int mfgRc = mfg0PowerOn(spm, rpc0, rpc);
	uint32_t mfg0 = rd32(spm, 0xEB8U);
	if (mfgRc != 0 || (mfg0 & kAck) != kAck) {
		IOLog("MtkGpueb: MFG0 power failed rc=%d MFG0=0x%08x\n", mfgRc, mfg0);
		gPowerError = -103;
		return -103;
	}

	gPowerStage = 4U;
	uint32_t mux = rd32(rpc, 0x34U);
	if (!(mux & kMux26M)) {
		wr32(rpc, 0x34U, mux | kMux26M);
		IODelay(10);
	}

	gPowerStage = 5U;
	unsigned fwSize = 0;
	const uint8_t *fwData = mtk_gpueb_firmware_get(&fwSize);
	if (!fwData || fwSize != kFwBytes) {
		IOLog("MtkGpueb: fw/gpueb.bin missing or bad size (%u, expected %u)\n", fwSize, kFwBytes);
		gPowerError = -104;
		return -104;
	}

	// Map < 4 GiB conventional DDR scratch windows as WIMG_WCOMB so GPUEB's 32-bit
	// DMA sees all writes after dsb sy without allocating above 4 GiB.
	if (!gPmaVa) {
		gPmaVa = ml_io_map_unmappable(kLowPmaPa, kPmaBytes, kWimgWcomb);
		if (!gPmaVa) {
			gPmaVa = ml_io_map(kLowPmaPa, kPmaBytes);
		}
	}
	if (!gFwVa) {
		gFwVa = ml_io_map_unmappable(kLowFwPa, kFwStage, kWimgWcomb);
		if (!gFwVa) {
			gFwVa = ml_io_map(kLowFwPa, kFwStage);
		}
	}
	if (!gPmaVa || !gFwVa) {
		IOLog("MtkGpueb: low-DDR scratch map failed pma=%p fw=%p\n",
		      reinterpret_cast<void *>(gPmaVa), reinterpret_cast<void *>(gFwVa));
		gPowerError = -105;
		return -105;
	}

	gPowerStage = 6U;
	zeroWords(gPmaVa, kPmaBytes);
	zeroWords(gFwVa, kFwStage);
	volatile uint8_t *fwDst = reinterpret_cast<volatile uint8_t *>(gFwVa + kFwHeader);
	for (unsigned i = 0; i < fwSize; ++i) {
		fwDst[i] = fwData[i];
	}
	__asm__ volatile("dsb sy" ::: "memory");

	wr32(eb, kSwRstnOff, 0U);
	zeroWords(eb, kSramBytes);
	const uint32_t *fwWords = reinterpret_cast<const uint32_t *>(fwData);
	volatile uint32_t *ebSram = reinterpret_cast<volatile uint32_t *>(eb);
	for (unsigned i = 0; i < kFwCopy / 4U; ++i) {
		ebSram[i] = fwWords[i];
	}
	__asm__ volatile("dsb sy" ::: "memory");

	wr32(eb, kGprOff + 0U,  static_cast<uint32_t>(kLowFwPa));
	wr32(eb, kGprOff + 4U,  0U);
	wr32(eb, kGprOff + 24U, static_cast<uint32_t>(kLowPmaPa >> 12));
	wr32(eb, kGprOff + 72U, 0U);
	wr32(eb, kGprOff + 92U, 0U);
	wr32(eb, kSwRstnOff, kSwRstnMagic);

	gPowerStage = 7U;
	uint32_t initFp = 0;
	for (unsigned i = 0; i < 1000000U; ++i) {
		initFp = rd32(eb, kGprOff + 8U);
		if (initFp == kBootMagic) {
			break;
		}
		IODelay(5);
	}
	if (initFp != kBootMagic) {
		IOLog("MtkGpueb: boot timeout INIT=0x%08x PC=0x%08x LR=0x%08x SP=0x%08x\n",
		      initFp, rd32(eb, kDbgPcOff), rd32(eb, kDbgLrOff), rd32(eb, kDbgSpOff));
		gPowerError = -106;
		return -106;
	}

	gPowerStage = 8U;
	if (!gSharedVa) {
		gSharedVa = ml_io_map(kSharedPa, kSharedMapSize);
	}
	if (!gSharedVa) {
		IOLog("MtkGpueb: shared page map failed PA=0x%llx\n",
		      static_cast<unsigned long long>(kSharedPa));
		gPowerError = -107;
		return -107;
	}

	gPowerStage = 9U;
	uint32_t gpr13 = rd32(eb, kGprOff + 13U * 4U);
	GpuebMsg initMsg;
	memset(&initMsg, 0, sizeof(initMsg));
	initMsg.seq = gpr13;
	initMsg.command = 0U;
	initMsg.u.init.shared_base = kSharedPa;
	initMsg.u.init.shared_size = kSharedMapSize;
	int32_t result = -1;
	int initRc = mailboxExchange(eb, ctrl, &initMsg, &result);
	if (initRc == 0 && result != 0) {
		initRc = -10;
	}

	gPowerStage = 10U;
	int pwrRc = -100;
	if (initRc == 0) {
		GpuebMsg pwrMsg;
		memset(&pwrMsg, 0, sizeof(pwrMsg));
		pwrMsg.seq = gpr13;
		pwrMsg.command = 6U;
		pwrMsg.u.pwr.power = 1U;
		pwrRc = mailboxExchange(eb, ctrl, &pwrMsg, &result);
		if (pwrRc == 0 && static_cast<int32_t>(gLastPower) < 0) {
			IODelay(10000);
			memset(&pwrMsg, 0, sizeof(pwrMsg));
			pwrMsg.seq = gpr13;
			pwrMsg.command = 6U;
			pwrMsg.u.pwr.power = 1U;
			pwrRc = mailboxExchange(eb, ctrl, &pwrMsg, &result);
			if (pwrRc == 0 && static_cast<int32_t>(gLastPower) < 0) {
				pwrRc = -10;
			}
		}
	}

	if (initRc != 0 || pwrRc != 0) {
		IOLog("MtkGpueb: INIT/PWR failed init=%d pwr=%d rx=%08x/%08x/%08x/%08x\n",
		      initRc, pwrRc, gLastWords[0], gLastWords[1], gLastWords[2], gLastWords[3]);
		gPowerError = -108;
		return -108;
	}

	gPoweredOn = 1;
	gPowerError = 0;

	vm_offset_t gpuBase = ml_io_map(kGpuBase, 0x1000U);
	vm_offset_t mfgPll = ml_io_map(kMfgPllBase, 0x1000U);
	uint32_t gpuId = rd32(gpuBase, 0U);
	IOLog("MtkGpueb: READY INIT=0 PWR=0 MFG0=0x%08x GPU_ID=0x%08x\n",
	      rd32(spm, 0xEB8U), gpuId);

	int reqOpp = 0;
	(void)PE_parse_boot_argn("mali_opp", &reqOpp, sizeof(reqOpp));
	if (reqOpp >= 0 && reqOpp <= 41) {
		int32_t qres = 0;
		int32_t khzStk = 0;
		int qrc = -1;
		for (uint32_t tgt = 1U; tgt <= 2U; ++tgt) {
			GpuebMsg q;
			memset(&q, 0, sizeof(q));
			q.seq = gpr13;
			q.command = 1U; // CMD_GET_FREQ_BY_IDX
			q.u.opp.target = tgt;
			q.u.opp.w4 = reqOpp;
			int rc = mailboxExchange(eb, ctrl, &q, &qres);
			if (tgt == 2U) {
				khzStk = static_cast<int32_t>(gLastWords[4]);
				qrc = rc;
			}
		}
		if (qrc == 0 && khzStk >= 200000 && khzStk <= 1200000) {
			for (uint32_t tgt = 1U; tgt <= 2U; ++tgt) {
				GpuebMsg lim;
				memset(&lim, 0, sizeof(lim));
				lim.seq = gpr13;
				lim.command = 5U; // CMD_SET_LIMIT
				lim.u.opp.target = tgt;
				lim.u.opp.w4 = 9;  // LIMIT_APIBOOST
				lim.u.opp.w5 = -3; // OPP_KEEP ceiling
				lim.u.opp.w6 = reqOpp;
				(void)mailboxExchange(eb, ctrl, &lim, &qres);
			}
			for (uint32_t tgt = 1U; tgt <= 2U; ++tgt) {
				GpuebMsg com;
				memset(&com, 0, sizeof(com));
				com.seq = gpr13;
				com.command = 8U; // CMD_COMMIT
				com.u.opp.target = tgt;
				com.u.opp.w4 = reqOpp;
				(void)mailboxExchange(eb, ctrl, &com, &qres);
			}
			IODelay(5000);
			uint32_t stk = mfgPll ? pllKhz(rd32(mfgPll, 0xC0CU)) : 0U;
			if (stk < 800000U) {
				GpuebMsg dcom;
				memset(&dcom, 0, sizeof(dcom));
				dcom.seq = gpr13;
				dcom.command = 9U; // CMD_DUAL_COMMIT
				dcom.u.opp.target = 0U;
				dcom.u.opp.w4 = reqOpp;
				dcom.u.opp.w5 = reqOpp;
				(void)mailboxExchange(eb, ctrl, &dcom, &qres);
				IODelay(5000);
			}
		}
	}

	if (mfgPll) {
		gGpuKhz = pllKhz(rd32(mfgPll, 0x00CU));
		gStackKhz = pllKhz(rd32(mfgPll, 0xC0CU));
		IOLog("MtkGpueb: PLL gpu=%u kHz stack=%u kHz\n", gGpuKhz, gStackKhz);
	}
	return 0;
}

extern "C" void yukino_pjh110_gpu_power_off(void)
{
	if (!gPoweredOn) {
		return;
	}
	vm_offset_t eb = ml_io_map(kEbBase, kEbSize);
	vm_offset_t ctrl = ml_io_map(kCtrlBase, 0x1000U);
	if (eb && ctrl) {
		GpuebMsg pwrMsg;
		int32_t result = -1;
		memset(&pwrMsg, 0, sizeof(pwrMsg));
		pwrMsg.seq = rd32(eb, kGprOff + 13U * 4U);
		pwrMsg.command = 6U;
		pwrMsg.u.pwr.power = 0U;
		(void)mailboxExchange(eb, ctrl, &pwrMsg, &result);
	}
	gPoweredOn = 0;
}
