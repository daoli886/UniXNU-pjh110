// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Reno11 5G (PJH110 / MT6896) board glue for GopFramebuffer
// (NativeLegacyDisplay + NativeGOPPresenter), AppleKeyStoreState
// (NativeKeyStoreEvents), and RamBlock optional weak_import hooks.
//
// Bridges NativeLegacyDisplay's scanout handoff to the verified MT6896
// dual-pipe command-mode DSI 0x2C refresh in video_console.c so every
// backboardd/SpringBoard swap to 0xFE1A0000 updates the physical OLED panel.

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <sys/proc.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
extern kern_return_t OSKextLoadKextWithIdentifier(const char *);

// MT6896 video_console.c hooks (mt6896-console-dsi-pstore.patch)
extern void mt6896_console_pause(void);
extern void mt6896_dsi_present_external(bool force);
extern void native_hid_input_probe_async(void);
extern void pjh110_usb_serial_probe_async(void);

// Late-staged C++ static initializers (globalized via llvm-objcopy)
extern void native_legacy_display_static_init(void) __asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");
extern IOService *native_legacy_display_allocate(void);
extern void native_gop_presenter_static_init(void) __asm__("__GLOBAL__sub_I_NativeGOPPresenter.cpp");
extern IOService *native_gop_presenter_create(void);
extern void native_keyevents_static_init(void) __asm__("__GLOBAL__sub_I_NativeKeyStoreEvents.cpp");
extern IOService *native_keyevents_allocate(void);
}

namespace {
IOService *gPendingLegacyDisplay = nullptr;
IOService *gActiveLegacyDisplay = nullptr;
IOService *gActiveGopNub = nullptr;
IORegistryEntry *gChosenEntry = nullptr;
bool gScaleAdded = false;
bool gRotationAdded = false;

bool publishOrMatchWord(IORegistryEntry *entry, const char *key, uint32_t value, bool &added)
{
	OSObject *previous = entry->getProperty(key);
	if (previous != nullptr) {
		OSData *data = OSDynamicCast(OSData, previous);
		uint32_t word = 0;
		if (!data || data->getLength() != sizeof(word)) {
			return false;
		}
		memcpy(&word, data->getBytesNoCopy(), sizeof(word));
		return word == value;
	}
	OSData *data = OSData::withBytes(&value, sizeof(value));
	bool ok = data != nullptr && entry->setProperty(key, data);
	OSSafeReleaseNULL(data);
	added = ok;
	return ok;
}

void finishUnitScalePolicy(bool keep)
{
	if (gChosenEntry != nullptr && !keep) {
		if (gScaleAdded) {
			gChosenEntry->removeProperty("display-scale");
		}
		if (gRotationAdded) {
			gChosenEntry->removeProperty("display-rotation");
		}
	}
	OSSafeReleaseNULL(gChosenEntry);
	gScaleAdded = false;
	gRotationAdded = false;
}
} // namespace

// User-client proxy for the iOS 16 IOMobileFramebuffer.framework on the
// 21H461 IOMobileFramebufferUserClient ABI. Every selector is forwarded to the
// real IOMobileFramebufferUserClient created by NativeLegacyDisplay::newUserClient.
// Selector 5 (SwapEnd CLCDTransaction) needs a layout translation because
// 20H392 sends 1132 bytes while the 21H461 dispatcher requires 1288 bytes and
// rejects smaller input before reaching IOMobileFramebufferLegacy.
class Pjh110DisplayProxyClient : public IOUserClient {
	OSDeclareDefaultStructors(Pjh110DisplayProxyClient)
public:
	IOUserClient *realClient = nullptr;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
		IOExternalMethodDispatch *dispatch = nullptr, OSObject *target = nullptr,
		void *reference = nullptr) override;
	IOReturn registerNotificationPort(mach_port_t port, UInt32 type,
		io_user_reference_t refCon) override;
	IOReturn getNotificationSemaphore(UInt32 notification_type, semaphore_t *semaphore) override;
	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
		IOMemoryDescriptor **memory) override;
};
OSDefineMetaClassAndStructors(Pjh110DisplayProxyClient, IOUserClient)

IOReturn Pjh110DisplayProxyClient::externalMethod(uint32_t selector,
	IOExternalMethodArguments *arguments, IOExternalMethodDispatch *dispatch,
	OSObject *target, void *reference)
{
	if (!realClient) {
		return kIOReturnNotReady;
	}
	if (selector == 5U && arguments && arguments->structureInput &&
	    !arguments->structureInputDescriptor && arguments->structureInputSize == 1132U) {
		uint8_t *converted = static_cast<uint8_t *>(IOMalloc(1288U));
		if (!converted) {
			return kIOReturnNoMemory;
		}
		bzero(converted, 1288U);
		const uint8_t *source = static_cast<const uint8_t *>(arguments->structureInput);
		// 0x000..0x03f pointers/flags stay at the same offsets.
		memcpy(converted, source, 0x40U);
		// 0x040..0x25f moved by +0x48 (72 bytes inserted at 0x40).
		memcpy(converted + 0x88U, source + 0x40U, 0x220U);
		// 0x260..0x2e5 moved by +0x6c (another 36 bytes inserted before 0x260).
		memcpy(converted + 0x2ccU, source + 0x260U, 0x86U);
		// Entitlement flag checked by the 21H461 selector-5 dispatcher.
		converted[0x3e7U] = source[0x36fU];
		// Per-layer tail bytes 0x467..0x46b moved by +0x9c.
		memcpy(converted + 0x503U, source + 0x467U, 5U);
		IOExternalMethodArguments adjusted = *arguments;
		adjusted.structureInput = converted;
		adjusted.structureInputSize = 1288U;
		IOReturn status = realClient->externalMethod(selector, &adjusted, dispatch, target, reference);
		IOFree(converted, 1288U);
		return status;
	}
	return realClient->externalMethod(selector, arguments, dispatch, target, reference);
}

IOReturn Pjh110DisplayProxyClient::registerNotificationPort(mach_port_t port,
	UInt32 type, io_user_reference_t refCon)
{
	if (!realClient) {
		return kIOReturnNotReady;
	}
	return realClient->registerNotificationPort(port, type, refCon);
}

IOReturn Pjh110DisplayProxyClient::getNotificationSemaphore(UInt32 notification_type,
	semaphore_t *semaphore)
{
	if (!realClient) {
		return kIOReturnNotReady;
	}
	return realClient->getNotificationSemaphore(notification_type, semaphore);
}

IOReturn Pjh110DisplayProxyClient::clientMemoryForType(UInt32 type,
	IOOptionBits *options, IOMemoryDescriptor **memory)
{
	if (!realClient) {
		return kIOReturnNotReady;
	}
	return realClient->clientMemoryForType(type, options, memory);
}

extern "C" IOReturn pjh110_display_wrap_user_client(task_t task, void *security,
	UInt32 type, IOUserClient *real, IOUserClient **out)
{
	if (!out || !real) {
		return kIOReturnBadArgument;
	}
	if (!gActiveLegacyDisplay) {
		return kIOReturnNotReady;
	}
	Pjh110DisplayProxyClient *proxy = OSTypeAlloc(Pjh110DisplayProxyClient);
	if (!proxy) {
		return kIOReturnNoMemory;
	}
	proxy->realClient = real;
	if (!proxy->initWithTask(task, security, type, nullptr)) {
		proxy->release();
		return kIOReturnBadArgument;
	}
	if (!proxy->attach(gActiveLegacyDisplay)) {
		proxy->release();
		return kIOReturnUnsupported;
	}
	if (!proxy->start(gActiveLegacyDisplay)) {
		proxy->detach(gActiveLegacyDisplay);
		proxy->release();
		return kIOReturnUnsupported;
	}
	*out = proxy;
	return kIOReturnSuccess;
}

// iOS 16 backboardd looks up the display controller by the class name
// AppleH1CLCD/AppleM2CLCD before calling IOMobileFramebufferOpen().  Publish a
// shim with that class name whose user client forwards to the real
// NativeLegacyDisplay service so backboardd's display setup path succeeds.
class AppleH1CLCD : public IOService {
	OSDeclareDefaultStructors(AppleH1CLCD)
public:
	bool start(IOService *provider) override;
	IOReturn newUserClient(task_t task, void *security, UInt32 type, IOUserClient **handler) override;
};
OSDefineMetaClassAndStructors(AppleH1CLCD, IOService)

bool AppleH1CLCD::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	registerService();
	IOLog("MtkDisplay: AppleH1CLCD compatibility shim registered\n");
	return true;
}

IOReturn AppleH1CLCD::newUserClient(task_t task, void *security, UInt32 type, IOUserClient **handler)
{
	if (!gActiveLegacyDisplay) {
		return kIOReturnNotReady;
	}
	return gActiveLegacyDisplay->newUserClient(task, security, type, handler);
}

extern "C" {

// Telemetry exported for mtk_autoreset_thread / panic diagnostics
volatile uint32_t native_legacy_stage = 0;
volatile int native_legacy_meta_status = -1;
volatile uint32_t native_legacy_init_result = 0;
volatile uint32_t native_legacy_start_result = 0;
volatile uint32_t native_legacy_probe_match = 0;
volatile uint32_t native_legacy_dt_attached = 0;
volatile int native_legacy_surface_status = -1;
volatile uint32_t native_legacy_surface_found = 0;
volatile uint32_t native_legacy_swap_accepted_count = 0;
volatile uint32_t native_legacy_swap_rejected_count = 0;
volatile uint32_t native_legacy_transfer_calls = 0;
volatile int native_legacy_transfer_status = -1;
volatile uint64_t native_legacy_transfer_bytes = 0;
volatile uint32_t native_legacy_frame_count = 0;
volatile uint32_t native_legacy_client_calls = 0;
volatile uint32_t native_legacy_client_ok_count = 0;
volatile uint32_t native_legacy_client_fail_count = 0;
volatile int32_t native_legacy_client_last_pid = -1;
volatile uint32_t native_legacy_client_last_type = 0;
volatile uint32_t native_legacy_client_last_status = 0xdeadbeefU;
volatile uint32_t native_legacy_retirement_calls = 0;
volatile uint32_t native_legacy_vsync_sent = 0;
volatile uint32_t native_legacy_vsync_hz = 0;
volatile uint32_t native_legacy_vsync_events[6] = { 0, 0, 0, 0, 0, 0 };
volatile uint64_t native_legacy_object = 0;
volatile uint32_t native_keyevents_stage = 0;
volatile int native_keyevents_status = -1;
volatile uint32_t native_keyevents_refused_opens = 0;
volatile uint32_t native_aks_opens = 0;
volatile uint32_t native_aks_calls = 0;
volatile uint32_t mt6896_cpufreq_est_mhz[4] = { 0, 0, 0, 0 };
volatile uint32_t mt6896_cpufreq_req_khz[3] = { 0, 0, 0 };

// ---------------------------------------------------------------------------
// MT6896 3-Cluster CPUFreq Max-OPP Unlock (verified on PJH110 hardware)
// ---------------------------------------------------------------------------
// CSRAM performance domains (0x00118000 + 0x3c00):
//   0x0011bc10: domain0 (4x Cortex-A55, max 2000 MHz)
//   0x0011bd30: domain1 (3x Cortex-A78, max 3000 MHz)
//   0x0011be50: domain2 (1x Cortex-A78 Prime, max 3100 MHz)
//   0x0011c0cc: is_khz_mode (1 -> write target kHz directly to +0x88)

static void
mt6896_sample_armpll(const char *tag)
{
	IODeviceMemory *pllMem = IODeviceMemory::withRange(0x1000C000ULL, 0x4000U);
	IODeviceMemory *divMem = IODeviceMemory::withRange(0x0C538000ULL, 0x4000U);
	IOMemoryMap *pllMap = pllMem ? pllMem->map() : nullptr;
	IOMemoryMap *divMap = divMem ? divMem->map() : nullptr;
	if (pllMap && divMap) {
		const volatile uint8_t *pllBase = reinterpret_cast<const volatile uint8_t *>(pllMap->getVirtualAddress());
		const volatile uint8_t *divBase = reinterpret_cast<const volatile uint8_t *>(divMap->getVirtualAddress());
		static const uint32_t kPllOff[4] = { 0x20CU, 0x21CU, 0x22CU, 0x23CU };
		static const uint32_t kDivOff[4] = { 0x22A0U, 0x22A4U, 0x22A8U, 0x22E0U };
		uint32_t mhz[4] = { 0, 0, 0, 0 };
		for (unsigned i = 0; i < 4U; ++i) {
			uint32_t pv = *reinterpret_cast<const volatile uint32_t *>(pllBase + kPllOff[i]);
			uint32_t dv = *reinterpret_cast<const volatile uint32_t *>(divBase + kDivOff[i]);
			uint64_t pcw = pv & 0x3FFFFFULL;
			uint32_t posdiv = 1U << ((pv >> 24) & 7U);
			uint32_t f = static_cast<uint32_t>((26ULL * pcw) / (16384ULL * posdiv));
			uint32_t ck = (dv >> 17) & 0x1FU;
			if (ck == 10U) {
				f /= 2U;
			} else if (ck == 11U) {
				f /= 4U;
			}
			mhz[i] = f;
			__atomic_store_n(&mt6896_cpufreq_est_mhz[i], f, __ATOMIC_RELAXED);
		}
		IOLog("MtkCpuFreq: %s armpll_mhz=[%u/%u/%u/%u]\n", tag, mhz[0], mhz[1], mhz[2], mhz[3]);
	}
	OSSafeReleaseNULL(divMap);
	OSSafeReleaseNULL(pllMap);
	OSSafeReleaseNULL(divMem);
	OSSafeReleaseNULL(pllMem);
}

static void
mt6896_cpufreq_boost(void)
{
	static volatile uint32_t sBoosted = 0;
	if (__atomic_exchange_n(&sBoosted, 1U, __ATOMIC_ACQ_REL) != 0U) {
		return;
	}
	unsigned enabled = 1U;
	if (PE_parse_boot_argn("mtk-cpufreq", &enabled, sizeof(enabled)) && enabled == 0U) {
		IOLog("MtkCpuFreq: disabled by boot-arg mtk-cpufreq=0\n");
		return;
	}

	mt6896_sample_armpll("before");

	IODeviceMemory *mem = IODeviceMemory::withRange(0x00118000ULL, 0x8000U);
	IOMemoryMap *map = mem ? mem->map() : nullptr;
	if (!map) {
		IOLog("MtkCpuFreq: CSRAM map failed\n");
		OSSafeReleaseNULL(mem);
		return;
	}
	volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
	uint32_t khzMode = *reinterpret_cast<const volatile uint32_t *>(base + 0x40CCU);
	static const uint32_t kDomOff[3] = { 0x3C10U, 0x3D30U, 0x3E50U };

	for (unsigned dom = 0; dom < 3U; ++dom) {
		volatile uint32_t *r = reinterpret_cast<volatile uint32_t *>(base + kDomOff[dom]);
		uint32_t en0 = r[0x84U / 4U];
		uint32_t st0 = r[0x8CU / 4U];
		uint32_t table[32];
		unsigned count = 0;
		for (; count < 32U; ++count) {
			uint32_t row = r[count];
			uint32_t mhz = row & 0xFFFU;
			if (row == UINT32_MAX || mhz == 0U) {
				break;
			}
			if (count > 0U && mhz == table[count - 1U]) {
				break;
			}
			table[count] = mhz;
		}
		if (count == 0U) {
			IOLog("MtkCpuFreq: dom=%u LUT empty en=%08x st=%08x\n", dom, en0, st0);
			continue;
		}
		uint32_t st = st0;
		if ((en0 & 1U) == 0U || (st & 3U) != 3U) {
			r[0x84U / 4U] = 1U;
			__asm__ volatile ("dsb sy" ::: "memory");
			for (unsigned t = 0; t < 100U; ++t) {
				st = r[0x8CU / 4U];
				if ((st & 3U) == 3U) {
					break;
				}
				IODelay(500);
			}
		}
		if ((st & 1U) == 0U) {
			IOLog("MtkCpuFreq: dom=%u disabled st=%08x max=%uMHz\n", dom, st, table[0]);
			continue;
		}
		uint32_t want = khzMode ? (table[0] * 1000U) : 0U;
		r[0x88U / 4U] = want;
		__asm__ volatile ("dsb sy" ::: "memory");
		uint32_t rb = r[0x88U / 4U];
		__atomic_store_n(&mt6896_cpufreq_req_khz[dom], khzMode ? rb : table[0] * 1000U, __ATOMIC_RELAXED);
		IOLog("MtkCpuFreq: dom=%u khz=%u req=%u rb=%u range=%u..%uMHz\n",
		      dom, khzMode, want, rb, table[count - 1U], table[0]);
	}

	IODelay(2000);
	OSSafeReleaseNULL(map);
	OSSafeReleaseNULL(mem);
	mt6896_sample_armpll("after");
}

// ---------------------------------------------------------------------------
// AppleKeyStoreState callbacks
// ---------------------------------------------------------------------------

void native_keyevents_open_refused(void)
{
	__atomic_fetch_add(&native_keyevents_refused_opens, 1U, __ATOMIC_RELAXED);
}

bool native_aks_state_enabled(void)
{
	static int cached = -1;
	if (cached < 0) {
		unsigned value = 0;
		cached = (PE_parse_boot_argn("aks", &value, sizeof(value)) && value == 1U) ? 1 : 0;
	}
	return cached == 1;
}

uint32_t native_aks_lock_state(void)
{
	static int cached = -1;
	if (cached < 0) {
		unsigned value = 0;
		if (!PE_parse_boot_argn("aks-sls", &value, sizeof(value)) || value > 7U) {
			value = 0U;
		}
		cached = static_cast<int>(value);
	}
	return static_cast<uint32_t>(cached);
}

size_t native_aks_device_id(uint8_t *out, size_t capacity)
{
	if (out == nullptr || capacity < 8U) {
		return 0;
	}
	IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
	OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
	size_t n = 0;
	if (id != nullptr && id->getLength() >= 8U && id->getLength() <= capacity) {
		const uint8_t *bytes = static_cast<const uint8_t *>(id->getBytesNoCopy());
		bool nonzero = false;
		for (unsigned i = 0; i < id->getLength(); ++i) {
			out[i] = bytes[i];
			nonzero = nonzero || (bytes[i] != 0U);
		}
		if (nonzero) {
			n = id->getLength();
		}
	}
	OSSafeReleaseNULL(chosen);
	if (n == 0) {
		static const uint8_t kFallbackId[8] = { 'P', 'J', 'H', '1', '1', '0', '0', '1' };
		memcpy(out, kFallbackId, sizeof(kFallbackId));
		n = sizeof(kFallbackId);
	}
	return n;
}

void native_aks_opened(void)
{
	uint32_t n = __atomic_add_fetch(&native_aks_opens, 1U, __ATOMIC_RELAXED);
	if (n <= 4U) {
		IOLog("MtkDisplay: AppleKeyStore opened (#%u)\n", n);
	}
}

void native_aks_call(uint32_t selector, int32_t result)
{
	uint32_t n = __atomic_add_fetch(&native_aks_calls, 1U, __ATOMIC_RELAXED);
	if (n <= 8U) {
		IOLog("MtkDisplay: AppleKeyStore call #%u sel=%u rc=0x%x\n",
		      n, selector, static_cast<unsigned int>(result));
	}
}

void native_keystore_probe(void)
{
	unsigned enabled = 0;
	if (!PE_parse_boot_argn("offline-key-events", &enabled, sizeof(enabled)) || enabled != 1U ||
	    native_keyevents_stage != 0U) {
		return;
	}
	native_keyevents_stage = 1U;
	native_keyevents_status = kIOReturnNotPermitted;

	IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
	uint32_t ephemeral = 0;
	if (chosen != nullptr) {
		OSData *data = OSDynamicCast(OSData, chosen->getProperty("ephemeral-storage"));
		if (data != nullptr && data->getLength() == sizeof(ephemeral)) {
			memcpy(&ephemeral, data->getBytesNoCopy(), sizeof(ephemeral));
		}
		chosen->release();
	}
	if (ephemeral != 1U && !native_aks_state_enabled()) {
		IOLog("MtkDisplay: AppleKeyStore skipped (ephemeral=%u aks=%u)\n",
		      ephemeral, native_aks_state_enabled() ? 1U : 0U);
		return;
	}

	const OSSymbol *name = OSSymbol::withCString("AppleKeyStore");
	bool absent = (name != nullptr && OSMetaClass::getMetaClassWithName(name) == nullptr);
	OSSafeReleaseNULL(name);
	if (!absent) {
		IOLog("MtkDisplay: AppleKeyStore metaclass already present\n");
		return;
	}

	IOService *provider = IOService::getResourceService();
	if (provider == nullptr) {
		return;
	}
	void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
	if (handle == nullptr) {
		return;
	}
	native_keyevents_static_init();
	native_keyevents_status = OSMetaClass::postModLoad(handle);
	if (native_keyevents_status != 0) {
		IOLog("MtkDisplay: AppleKeyStore postModLoad failed (%d)\n", native_keyevents_status);
		return;
	}

	native_keyevents_stage = 2U;
	IOService *service = native_keyevents_allocate();
	bool initialized = (service != nullptr) && service->init();
	bool attached = initialized && service->attach(provider);
	bool started = attached && service->start(provider);
	if (!started) {
		if (attached) {
			service->detach(provider);
		}
		OSSafeReleaseNULL(service);
		native_keyevents_status = kIOReturnError;
		IOLog("MtkDisplay: AppleKeyStore start failed\n");
		return;
	}

	native_keyevents_status = kIOReturnSuccess;
	native_keyevents_stage = 3U;
	IOLog("MtkDisplay: AppleKeyStore published (aks=%u ephemeral=%u)\n",
	      native_aks_state_enabled() ? 1U : 0U, ephemeral);
}

// ---------------------------------------------------------------------------
// GopFramebuffer (NativeLegacyDisplay) callbacks
// ---------------------------------------------------------------------------

__attribute__((noreturn, noinline))
void native_legacy_backend_guard(unsigned slot, void *object, void *caller)
{
	panic("NativeLegacyDisplay: guarded leaf=%u obj=%p caller=%p stage=%u swaps=%u xfers=%u",
	      slot, object, caller, native_legacy_stage,
	      native_legacy_swap_accepted_count, native_legacy_transfer_calls);
}

bool native_legacy_gop_mapping_observed(IOService *object, IOMemoryMap *mapping,
                                        uint32_t width, uint32_t height)
{
	if (reinterpret_cast<uintptr_t>(object) != native_legacy_object) {
		panic("NativeLegacyDisplay: wrong mapping owner");
	}
	IOLog("MtkDisplay: GOP mapped %ux%u pa=0x%llx va=0x%llx len=0x%llx\n",
	      width, height,
	      static_cast<unsigned long long>(mapping->getPhysicalAddress()),
	      static_cast<unsigned long long>(mapping->getVirtualAddress()),
	      static_cast<unsigned long long>(mapping->getLength()));

	unsigned scaleArg = 0;
	PE_parse_boot_argn("offline-legacy-unit-scale", &scaleArg, sizeof(scaleArg));
	if (scaleArg == 0U) {
		return true;
	}
	unsigned phase = 0;
	PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));
	PE_Video video = {};
	if (scaleArg < 1U || scaleArg > 3U || phase != 4U || gChosenEntry != nullptr ||
	    PE_current_console(&video) != 0 || video.v_width != width || video.v_height != height ||
	    video.v_rotate != 0 || mapping->getPhysicalAddress() != video.v_baseAddr) {
		return false;
	}
	gChosenEntry = IORegistryEntry::fromPath("/chosen", gIODTPlane);
	if (gChosenEntry == nullptr ||
	    !publishOrMatchWord(gChosenEntry, "display-scale", scaleArg, gScaleAdded) ||
	    !publishOrMatchWord(gChosenEntry, "display-rotation", static_cast<uint32_t>(video.v_rotate), gRotationAdded)) {
		finishUnitScalePolicy(false);
		return false;
	}
	IOLog("MtkDisplay: published /chosen display-scale=%u display-rotation=%u\n",
	      scaleArg, static_cast<unsigned int>(video.v_rotate));
	return true;
}

void native_legacy_registration_observed(IOService *)
{
	IOLog("MtkDisplay: IOMobileFramebufferLegacy service registered\n");
}

void native_legacy_swap_stage(unsigned)
{
}

void native_legacy_client_enter(task_t task, uint32_t type)
{
	uint32_t n = __atomic_add_fetch(&native_legacy_client_calls, 1U, __ATOMIC_RELAXED);
	int pid = (task != TASK_NULL && get_bsdtask_info(task) != nullptr)
	          ? proc_pid(static_cast<proc_t>(get_bsdtask_info(task)))
	          : 0;
	__atomic_store_n(&native_legacy_client_last_pid, pid, __ATOMIC_RELAXED);
	__atomic_store_n(&native_legacy_client_last_type, type, __ATOMIC_RELAXED);
	__atomic_store_n(&native_legacy_client_last_status, 0xdeadbeefU, __ATOMIC_RELAXED);
	if (n <= 8U) {
		IOLog("MtkDisplay: client open #%u pid=%d type=%u\n", n, pid, type);
	}
}

void native_legacy_client_observed(IOReturn status, IOUserClient *client)
{
	__atomic_store_n(&native_legacy_client_last_status, (uint32_t)status, __ATOMIC_RELAXED);
	if (status == kIOReturnSuccess) {
		__atomic_add_fetch(&native_legacy_client_ok_count, 1U, __ATOMIC_RELAXED);
	} else {
		__atomic_add_fetch(&native_legacy_client_fail_count, 1U, __ATOMIC_RELAXED);
	}
	if (native_legacy_client_calls <= 8U || status != kIOReturnSuccess) {
		const char *cls = (client && client->getMetaClass()) ? client->getMetaClass()->getClassName() : "(null)";
		IOLog("MtkDisplay: client result status=0x%x class=%s\n",
		      static_cast<unsigned int>(status), cls);
	}
}

void native_legacy_pm_observed(unsigned, IOReturn, unsigned long)
{
}

void native_legacy_frame_observed(unsigned kind, uint64_t count,
                                  uint64_t minx, uint64_t miny,
                                  uint64_t maxx, uint64_t maxy)
{
	uint32_t n = __atomic_fetch_add(&native_legacy_frame_count, 1U, __ATOMIC_RELAXED);
	if (n < 16U) {
		IOLog("MtkDisplay: frame #%u kind=%u lit=%llu (%llu,%llu)-(%llu,%llu)\n",
		      n, kind,
		      static_cast<unsigned long long>(count),
		      static_cast<unsigned long long>(minx),
		      static_cast<unsigned long long>(miny),
		      static_cast<unsigned long long>(maxx),
		      static_cast<unsigned long long>(maxy));
	}
}

void native_legacy_frame_colors_observed(const uint32_t *, const uint64_t *, uint64_t)
{
}

void native_legacy_swap_validation_observed(bool accepted, unsigned reason, const void *, const void *)
{
	if (accepted) {
		__atomic_fetch_add(&native_legacy_swap_accepted_count, 1U, __ATOMIC_RELAXED);
	} else {
		uint32_t rej = __atomic_add_fetch(&native_legacy_swap_rejected_count, 1U, __ATOMIC_RELAXED);
		if (rej <= 8U) {
			IOLog("MtkDisplay: swap rejected #%u reason=%u\n", rej, reason);
		}
	}
}

void native_legacy_surface_rejected(uint64_t width, uint64_t height, uint32_t format,
                                    uint32_t planes, uint64_t stride,
                                    uint64_t allocation, uint64_t bytes)
{
	static volatile uint32_t sLogged = 0;
	uint32_t n = __atomic_add_fetch(&sLogged, 1U, __ATOMIC_RELAXED);
	if (n <= 8U) {
		IOLog("MtkDisplay: surface rejected #%u %llux%llu fmt=0x%08x planes=%u stride=%llu alloc=%llu bytes=%llu\n",
		      n,
		      static_cast<unsigned long long>(width),
		      static_cast<unsigned long long>(height),
		      format, planes,
		      static_cast<unsigned long long>(stride),
		      static_cast<unsigned long long>(allocation),
		      static_cast<unsigned long long>(bytes));
	}
}

bool native_legacy_prepare_scanout(void)
{
	// Stop kernel video_console text drawing to 0xFE1A0000 while keeping
	// pstore serial mirroring active for every log line.
	mt6896_console_pause();
	return true;
}

void native_legacy_transfer_observed(IOReturn status, const void *, uint64_t bytes)
{
	uint32_t n = __atomic_add_fetch(&native_legacy_transfer_calls, 1U, __ATOMIC_RELAXED);
	native_legacy_transfer_status = status;
	native_legacy_transfer_bytes = bytes;
	if (status == kIOReturnSuccess) {
		// Push the updated 0xFE1A0000 framebuffer out to the MT6896
		// command-mode AMOLED panel via dual-pipe DSI 0x2C!
		mt6896_dsi_present_external(true);
		if (n <= 8U || (n % 60U) == 0U) {
			IOLog("MtkDisplay: DSI present #%u (%llu B)\n",
			      n, static_cast<unsigned long long>(bytes));
		}
	} else if (n <= 16U) {
		IOLog("MtkDisplay: transfer #%u FAILED status=0x%x\n",
		      n, static_cast<unsigned int>(status));
	}
}

void native_legacy_copy_timing_observed(uint64_t, uint64_t)
{
}

void native_legacy_retirement_observed(IOService *)
{
	__atomic_fetch_add(&native_legacy_retirement_calls, 1U, __ATOMIC_RELAXED);
}

bool native_legacy_gpu_offer(void *, IOMemoryDescriptor *, uint64_t, uint32_t, uint32_t, uint32_t)
{
	return false;
}

void native_legacy_gpu_fallback_observed(int)
{
}

void native_legacy_vsync_observed(unsigned event, unsigned hz)
{
	if (event < 6U) {
		__atomic_fetch_add(&native_legacy_vsync_events[event], 1U, __ATOMIC_RELAXED);
	}
	__atomic_store_n(&native_legacy_vsync_hz, hz, __ATOMIC_RELAXED);
	if (event == 1U) {
		__atomic_fetch_add(&native_legacy_vsync_sent, 1U, __ATOMIC_RELAXED);
	}
}

// ---------------------------------------------------------------------------
// Early & Late Display Probes (called from bsd_init.c)
// ---------------------------------------------------------------------------

void native_legacy_display_probe(void)
{
	mt6896_cpufreq_boost();
	if (native_legacy_stage != 0U) {
		return;
	}
	native_legacy_stage = 1U;
	void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
	if (handle == nullptr) {
		IOLog("MtkDisplay: preModLoad failed\n");
		return;
	}
	native_legacy_display_static_init();
	native_gop_presenter_static_init();
	native_legacy_meta_status = OSMetaClass::postModLoad(handle);
	if (native_legacy_meta_status != 0) {
		IOLog("MtkDisplay: postModLoad failed (%d)\n", native_legacy_meta_status);
		return;
	}

	PE_Video video = {};
	native_legacy_stage = 2U;
	if (PE_current_console(&video) != 0 || video.v_baseAddr == 0 ||
	    video.v_width == 0 || video.v_height == 0 || video.v_depth != 32 ||
	    video.v_rotate != 0 || video.v_width > 16384 || video.v_height > 16384 ||
	    video.v_rowBytes < video.v_width * 4 || video.v_rowBytes > UINT64_MAX / video.v_height) {
		IOLog("MtkDisplay: invalid PE_Video base=0x%lx %lux%lu depth=%lu row=%lu\n",
		      video.v_baseAddr, video.v_width, video.v_height, video.v_depth, video.v_rowBytes);
		return;
	}

	IOService *display = native_legacy_display_allocate();
	native_legacy_object = reinterpret_cast<uintptr_t>(display);
	if (display == nullptr) {
		IOLog("MtkDisplay: allocate failed\n");
		return;
	}

	native_legacy_stage = 3U;
	native_legacy_init_result = display->init() ? 1U : 0U;
	unsigned phase = 1U;
	PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));
	if (native_legacy_init_result != 0U && (phase == 2U || phase == 3U || phase == 4U)) {
		gPendingLegacyDisplay = display;
		IOLog("MtkDisplay: early probe OK (phase=%u %lux%lu @ 0x%lx)\n",
		      phase, video.v_width, video.v_height, video.v_baseAddr);
		return;
	}

	native_legacy_stage = 7U;
	display->release();
	native_legacy_stage = 8U;
}

void native_legacy_display_late_probe(void)
{
	native_keystore_probe();
	native_hid_input_probe_async();
	pjh110_usb_serial_probe_async();

	IOService *display = gPendingLegacyDisplay;
	if (display == nullptr) {
		return;
	}
	gPendingLegacyDisplay = nullptr;

	native_legacy_surface_status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface");
	OSDictionary *matching = OSDictionary::withCapacity(1);
	{
		const OSObject *names[] = {
			OSString::withCString("IOCoreSurfaceRoot"),
			OSString::withCString("IOSurfaceRoot"),
		};
		OSArray *list = (names[0] && names[1]) ? OSArray::withObjects(names, 2) : nullptr;
		if (!matching || !list || !matching->setObject(gIONameMatchKey, list)) {
			OSSafeReleaseNULL(matching);
		}
		OSSafeReleaseNULL(list);
		for (const OSObject *nm : names) {
			if (nm) {
				nm->release();
			}
		}
	}
	IOService *surface = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
	native_legacy_surface_found = (surface != nullptr) ? 1U : 0U;
	OSSafeReleaseNULL(surface);
	OSSafeReleaseNULL(matching);

	PE_Video video = {};
	if (native_legacy_surface_status == 0 && native_legacy_surface_found != 0U &&
	    PE_current_console(&video) == 0 && video.v_baseAddr != 0 &&
	    video.v_width != 0 && video.v_height != 0 && video.v_depth == 32 &&
	    video.v_rotate == 0 && video.v_width <= 16384 && video.v_height <= 16384 &&
	    video.v_rowBytes >= video.v_width * 4 && video.v_rowBytes <= UINT64_MAX / video.v_height) {
		native_legacy_stage = 4U;
		IOService *nub = new IOService;
		IOService *parent = IOService::getResourceService();
		IODeviceMemory *memory = IODeviceMemory::withRange(video.v_baseAddr, video.v_rowBytes * video.v_height);
		OSArray *ranges = OSArray::withCapacity(1);
		IORegistryEntry *dtParent = nullptr;
		bool nubAttached = false, nubStarted = false, dtAttached = false;
		bool attached = false, started = false;

		if (nub && memory && ranges && parent && nub->init()) {
			ranges->setObject(memory);
			nub->setDeviceMemory(ranges);
			nub->setName("NativeGOPFramebuffer");
			nubAttached = nub->attach(parent);
			if (nubAttached) {
				nubStarted = nub->start(parent);
			}
			if (nubStarted) {
				unsigned phase = 0;
				PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));
				if (phase == 4U) {
					dtParent = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
					static const char kDevType[] = "display-subsystem";
					OSData *data = OSData::withBytes(kDevType, sizeof(kDevType));
					if (dtParent && data && nub->setProperty("device_type", data)) {
						nub->setName("gop-display", gIODTPlane);
						dtAttached = nub->attachToParent(dtParent, gIODTPlane);
					}
					OSSafeReleaseNULL(data);
					native_legacy_dt_attached = dtAttached ? 1U : 0U;
				}
				SInt32 score = 0;
				native_legacy_probe_match = ((phase != 4U || dtAttached) && display->probe(nub, &score) == display) ? 1U : 0U;
				if (native_legacy_probe_match != 0U) {
					attached = display->attach(nub);
				}
				if (attached) {
					native_legacy_stage = 5U;
					started = display->start(nub);
					native_legacy_start_result = started ? 1U : 0U;
				}
				if (started && phase == 4U) {
					gActiveLegacyDisplay = display;
					gActiveGopNub = nub;
					static AppleH1CLCD *sAppleH1CLCD = nullptr;
					if (sAppleH1CLCD == nullptr) {
						AppleH1CLCD *shim = new AppleH1CLCD;
						if (shim != nullptr && shim->init()) {
							if (shim->attach(nub) && shim->start(nub)) {
								sAppleH1CLCD = shim;
							} else {
								shim->detach(nub);
								shim->release();
							}
						}
					}
					native_legacy_stage = 10U;
					finishUnitScalePolicy(true);
					OSSafeReleaseNULL(dtParent);
					OSSafeReleaseNULL(ranges);
					OSSafeReleaseNULL(memory);
					IOLog("MtkDisplay: published NativeLegacyDisplay stage=10 (%lux%lu @ 0x%lx)\n",
					      video.v_width, video.v_height, video.v_baseAddr);
					return;
				}
			}
		}

		native_legacy_stage = 6U;
		finishUnitScalePolicy(false);
		if (started) { display->stop(nub); }
		if (attached) { display->detach(nub); }
		if (dtAttached) { nub->detachFromParent(dtParent, gIODTPlane); }
		if (nubStarted) { nub->stop(parent); }
		if (nubAttached) { nub->detach(parent); }
		OSSafeReleaseNULL(ranges);
		OSSafeReleaseNULL(memory);
		OSSafeReleaseNULL(nub);
		OSSafeReleaseNULL(dtParent);
	}

	IOLog("MtkDisplay: late probe FAILED stage=%u surf=%d/%u dt=%u probe=%u start=%u\n",
	      native_legacy_stage, native_legacy_surface_status, native_legacy_surface_found,
	      native_legacy_dt_attached, native_legacy_probe_match, native_legacy_start_result);
	native_legacy_stage = 7U;
	display->release();
	native_legacy_stage = 8U;
}

// ---------------------------------------------------------------------------
// Safe weak default stubs for optional Qualcomm/Adreno/SM8550/UFS-persist
// weak_import references (Mach-O static kernel ld requires all symbols defined).
// ---------------------------------------------------------------------------

// NativeRamBlock optional weak_import hooks
__attribute__((weak)) bool ml_static_mfree_prepare(vm_offset_t, vm_size_t) { return false; }
__attribute__((weak)) unsigned native_ufs_store_mode(void) { return 0; }
__attribute__((weak)) int native_ufs_store_open(uint64_t, uint64_t *, const char **) { return 0; }
__attribute__((weak)) int native_ufs_store_read(uint64_t, uint32_t, void *) { return 0; }
__attribute__((weak)) int native_ufs_store_readv(const void *, uint32_t) { return 0; }
__attribute__((weak)) int native_ufs_store_write(uint64_t, uint32_t, const void *) { return 0; }
__attribute__((weak)) int native_ufs_store_write_cached(uint64_t, uint32_t, const void *) { return 0; }
__attribute__((weak)) int native_ufs_store_sync(void) { return 0; }
__attribute__((weak)) unsigned native_ufs_store_gpt_check(void) { return 0; }

// NativeKeyStoreEvents optional weak_import hooks
__attribute__((weak)) int native_aks_per_user_not_found(void) { return 0; }
__attribute__((weak)) int native_aks_soft_screen_lock(void) { return 0; }
__attribute__((weak)) void native_aks_call_detail(uint32_t, uint32_t, uint64_t, int32_t) {}

// NativeGpuTrace optional weak_import hooks
__attribute__((weak)) int native_gpu_trace_enabled(void) { return 0; }
__attribute__((weak)) void native_gpu_trace_record(uint32_t, uint32_t, const uint64_t *, uint32_t) {}

// NativeLegacyDisplay optional Qualcomm/Adreno/DPU weak_import hooks
__attribute__((weak)) void sheng_gpu_note_display_wait(void) {}
__attribute__((weak)) int sheng_dpu_vblank_register(void (*)(void *), void *) { return -1; }
__attribute__((weak)) void sheng_dpu_vblank_arm(bool) {}
__attribute__((weak)) uint64_t sheng_dpu_vblank_last_abs(void) { return 0; }
__attribute__((weak)) bool native_adreno_both_rings_fences(uint32_t *, uint32_t *, uint32_t *, uint32_t *) { return false; }
__attribute__((weak)) bool native_adreno_fences(uint32_t *, uint32_t *) { return false; }
__attribute__((weak)) bool native_adreno_fences_detail(uint32_t *, uint32_t *, uint32_t *) { return false; }
__attribute__((weak)) bool native_adreno_surface_fence(uint64_t, uint64_t, uint64_t, void *) { return false; }
__attribute__((weak)) void native_adreno_register_display_wake(void (*)(void *), void *) {}
__attribute__((weak)) void native_adreno_arm_display_watch(uint32_t, uint32_t, uint32_t, bool) {}
__attribute__((weak)) void native_adreno_disarm_display_watch(void) {}
__attribute__((weak)) bool native_adreno_ring_done_lockfree(uint32_t[2], uint32_t *) { return false; }
__attribute__((weak)) void native_adreno_scanout_released(void) {}
__attribute__((weak)) bool native_dpu_ubwc_ready(void) { return false; }
__attribute__((weak)) void native_dpu_set_scanout_slot(unsigned, uint64_t) {}
__attribute__((weak)) bool native_dpu_retain_ubwc_companion(uint64_t, IOMemoryDescriptor **, uint32_t *, uint32_t *, uint32_t *, uint32_t *) { return false; }
__attribute__((weak)) bool native_dpu_query_ubwc_surface(uint64_t, uint32_t *, uint32_t *, uint32_t *, uint32_t *) { return false; }
__attribute__((weak)) bool native_dpu_ubwc_companion_matches(uint64_t, const IOMemoryDescriptor *, bool) { return false; }
__attribute__((weak)) uint64_t native_legacy_surface_plane_offset(OSObject *, uint32_t) { return 0; }
__attribute__((weak)) uint64_t native_legacy_surface_plane_stride(OSObject *, uint32_t) { return 0; }
__attribute__((weak)) uint64_t native_legacy_surface_plane_width(OSObject *, uint32_t) { return 0; }
__attribute__((weak)) uint64_t native_legacy_surface_plane_height(OSObject *, uint32_t) { return 0; }
__attribute__((weak)) uint64_t native_legacy_surface_plane_element(OSObject *, uint32_t) { return 0; }
__attribute__((weak)) uint64_t native_legacy_surface_plane_size(OSObject *, uint32_t) { return 0; }
__attribute__((weak)) OSObject *native_legacy_surface_copy_value(OSObject *, const char *, uint32_t *) { return nullptr; }
__attribute__((weak)) IOReturn qcom_dsi_backlight_set_level(int32_t) { return kIOReturnUnsupported; }
__attribute__((weak)) IOReturn sheng_backlight_set_level(int32_t) { return kIOReturnUnsupported; }
__attribute__((weak)) IOReturn qcom_dsi_backlight_set_nits(int32_t) { return kIOReturnUnsupported; }
__attribute__((weak)) void sheng_display_standby_notify(bool) {}
__attribute__((weak)) bool sheng_display_standby_mmio_ready(void) { return true; }
__attribute__((weak)) bool sheng_display_standby_wait_awake(void) { return true; }
__attribute__((weak)) uint32_t native_ufs_dpu_map(unsigned, const uint64_t *, unsigned) { return 0; }
__attribute__((weak)) volatile uint32_t native_ufs_dpu_state = 0;

} // extern "C"
