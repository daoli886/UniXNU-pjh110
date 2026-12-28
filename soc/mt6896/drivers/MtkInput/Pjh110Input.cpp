// SPDX-License-Identifier: BSD-2-Clause-Patent
// PJH110 (MT6896) physical input glue:
//   - MT6363 SPMI / KPD / GPIO127 physical buttons (Power, Vol+, Vol-)
//   - FocalTech FT3683G touchscreen frame publisher (Pjh110Touch.cpp)
//   - publishes the owned ShengHidInput NativeHidInput IOHIDDevice service
//     (keyboard + Consumer Control report 2 + Touch Screen digitizer), and
//     the zero-copy digitizer usage-pair guard proven on the 21H461 profile.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IORegistryEntry.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSObject.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <stdint.h>
#include <string.h>
#include "Pjh110Input.h"

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
extern kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);

void native_hid_static_init(void) __asm__("__GLOBAL__sub_I_NativeHidInput.cpp");
IOService *native_hid_input_allocate(void);
IOService *native_hid_touch_allocate(void);
IOService *native_hid_power_key_allocate(void);

extern volatile uint32_t native_legacy_transfer_calls;
extern volatile uint32_t native_touch_edge_stats[4];

// NativeHidInput.cpp extern globals (seqlock-protected touch snapshot).
volatile uint32_t native_touch_seq = 0;
volatile uint32_t native_touch_count = 0;
volatile uint32_t native_touch_hid_reports = 0;
volatile int native_touch_xs[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
volatile int native_touch_ys[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
volatile int native_touch_ids[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
volatile uint32_t pjh110_input_stats[16] = { 0 };

static void (*volatile g_buttons_sink)(void *, uint32_t) = nullptr;
static void *volatile g_buttons_ctx = nullptr;
static void (*volatile g_touch_sink)(void *) = nullptr;
static void *volatile g_touch_ctx = nullptr;
static volatile int g_probe_started = 0;
static volatile uint32_t g_obs_count[8] = { 0 };
static volatile uint32_t g_home_request = 0;
static volatile int g_last_px = -1;
static volatile int g_last_py = -1;
static volatile uint32_t g_drv_pp = 0;
static volatile uint32_t g_drv_pu = 0;
static volatile uint32_t g_drv_bi = 0;
static volatile uint32_t g_keepawake_calls = 0;
static char g_drv_class[32] = "none";
}

namespace {

// ---------------------------------------------------------------------------
// MT6363 / KPD / GPIO127 physical buttons (verified YukinoXNU register map)
// ---------------------------------------------------------------------------
constexpr vm_offset_t kPioBase    = 0x10005000UL;
constexpr vm_offset_t kIocfgRt    = 0x11C30000UL;
constexpr vm_offset_t kKpdBase    = 0x1C00E000UL;
constexpr vm_offset_t kPmifBase   = 0x1C804000UL;

constexpr uint32_t kPin127ModeOfs = 0x03F0U;
constexpr uint32_t kPin127ModeBit = 28U;
constexpr uint32_t kPin127DirOfs  = 0x0030U;
constexpr uint32_t kPin127DirBit  = 31U;
constexpr uint32_t kPin127DinOfs  = 0x0230U;
constexpr uint32_t kPin127DinBit  = 31U;
constexpr uint32_t kPin127IesOfs  = 0x0060U;
constexpr uint32_t kPin127IesBit  = 21U;
constexpr uint32_t kPin127PuOfs   = 0x00A0U;
constexpr uint32_t kPin127PuBit   = 21U;
constexpr uint32_t kPin127PdOfs   = 0x0080U;
constexpr uint32_t kPin127PdBit   = 21U;
constexpr uint32_t kPin127SmtOfs  = 0x0100U;
constexpr uint32_t kPin127SmtBit  = 19U;

constexpr uint32_t kKpMem1        = 0x04U;
constexpr uint32_t kKpDebounce    = 0x18U;
constexpr uint32_t kKpSel         = 0x20U;
constexpr uint32_t kKpEn          = 0x24U;

constexpr uint32_t kPmifInitDone  = 0x0000U;
constexpr uint32_t kPmifIssue     = 0x03B8U;
constexpr uint32_t kPmifSwAcc     = 0x0880U;
constexpr uint32_t kPmifSwRdata   = 0x0894U;
constexpr uint32_t kPmifSwVldClr  = 0x08A4U;
constexpr uint32_t kPmifSwSta     = 0x08A8U;

constexpr uint32_t kPmicSid       = 0x04U;
constexpr uint32_t kMt6363ChipId  = 0x0BU;
constexpr uint32_t kMt6363Id      = 0x63U;
constexpr uint32_t kMt6363Top     = 0x1EU;
constexpr uint32_t kPmicPowerBit  = 0x02U;
constexpr uint32_t kPmicVolUpBit  = 0x08U;

// NativeHidInput report 2 (Consumer Control) bits:
// bit0 Menu, bit1 Power, bit2 Volume Increment, bit3 Volume Decrement.
constexpr uint32_t kBtnPower      = 1U << 1;
constexpr uint32_t kBtnVolUp      = 1U << 2;
constexpr uint32_t kBtnVolDown    = 1U << 3;

struct ButtonHw {
    vm_offset_t pio, iocfg, kpd, pmif;
    int ready;
    int kpd_ok;
    int pmic_ok;
};
ButtonHw gBt = {};

inline uint32_t brd32(vm_offset_t b, uint32_t o) { return *(volatile uint32_t *)(b + o); }
inline void brw32(vm_offset_t b, uint32_t o, uint32_t v) { *(volatile uint32_t *)(b + o) = v; __asm__ volatile("dsb sy" ::: "memory"); }
inline uint16_t brd16(vm_offset_t b, uint32_t o) { return *(volatile uint16_t *)(b + o); }
inline void brw16(vm_offset_t b, uint32_t o, uint16_t v) { *(volatile uint16_t *)(b + o) = v; __asm__ volatile("dsb sy" ::: "memory"); }

void bpin_set(vm_offset_t base, uint32_t off, uint32_t bit) { brw32(base, off + 0x4U, bit); }
void bpin_clr(vm_offset_t base, uint32_t off, uint32_t bit) { brw32(base, off + 0x8U, bit); }

int bpmif_wait_state(uint32_t expected)
{
    for (uint32_t i = 0; i < 200000U; ++i) {
        uint32_t status = brd32(gBt.pmif, kPmifSwSta);
        if (((status >> 1) & 0x7U) == expected) return 0;
        __asm__ volatile("yield" ::: "memory");
    }
    return -1;
}

int bpmic_read(uint32_t addr, uint8_t *value)
{
    if (!value) return -1;
    if (bpmif_wait_state(0U)) return -1;
    brw32(gBt.pmif, kPmifSwAcc, (3U << 30) | (kPmicSid << 24) | addr);
    if (bpmif_wait_state(6U)) return -1;
    uint32_t data = brd32(gBt.pmif, kPmifSwRdata);
    brw32(gBt.pmif, kPmifSwVldClr, 1U);
    if (bpmif_wait_state(0U)) return -1;
    *value = (uint8_t)(data & 0xFFU);
    return 0;
}

int bgpio_level(void)
{
    return (int)((brd32(gBt.pio, kPin127DinOfs) >> kPin127DinBit) & 1U);
}

void bgpio_input(void)
{
    brw32(gBt.pio, kPin127ModeOfs + 0x0CU, 0x8U << kPin127ModeBit);
    bpin_clr(gBt.pio, kPin127DirOfs, 1U << kPin127DirBit);
    bpin_set(gBt.iocfg, kPin127IesOfs, 1U << kPin127IesBit);
    bpin_set(gBt.iocfg, kPin127PuOfs, 1U << kPin127PuBit);
    bpin_clr(gBt.iocfg, kPin127PdOfs, 1U << kPin127PdBit);
    bpin_set(gBt.iocfg, kPin127SmtOfs, 1U << kPin127SmtBit);
}

int pjh110_buttons_sample_internal(uint32_t *pressed)
{
    if (!gBt.ready || !pressed) return -1;
    uint32_t mask = 0;
    bool vol_down = bgpio_level() == 0;
    if (gBt.kpd_ok) {
        uint16_t mem1 = brd16(gBt.kpd, kKpMem1);
        if (mem1 && !(mem1 & 1U)) vol_down = true;
    }
    if (vol_down) mask |= kBtnVolDown;
    if (gBt.pmic_ok) {
        uint8_t top = 0;
        if (bpmic_read(kMt6363Top, &top)) {
            return -1; // do not turn a failed sample into a false release
        }
        if (!(top & kPmicPowerBit)) mask |= kBtnPower;
        if (!(top & kPmicVolUpBit)) mask |= kBtnVolUp;
    }
    *pressed = mask;
    return 0;
}

static void pjh110_keep_awake(const char *reason)
{
    static volatile uint64_t s_last_ms = 0;
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    uint64_t now_ms = ns / 1000000ULL;
    uint64_t stamped = now_ms ? now_ms : 1ULL;
    uint64_t prev = __atomic_load_n(&s_last_ms, __ATOMIC_ACQUIRE);
    if (prev && stamped >= prev && (stamped - prev) < 3000ULL) {
        return;
    }
    if (!__atomic_compare_exchange_n(&s_last_ms, &prev, stamped, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        return;
    }
    if (IOPMrootDomain *root = IOService::getPMRootDomain()) {
        root->setProperty("SleepDisabled", kOSBooleanTrue);
        root->requestUserActive(root, reason ? reason : "pjh110 keepawake");
        __atomic_add_fetch(&g_keepawake_calls, 1U, __ATOMIC_RELAXED);
    }
}

void buttonsThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "pjh110-buttons");
    uint32_t raw_prev = 0, stable = 0, changes = 0;
    uint32_t last_sent = 0xFFFFFFFFU;
    bool home_combo_latched = false;
    void (*seen_sink)(void *, uint32_t) = nullptr;
    void *seen_ctx = nullptr;
    for (;;) {
        uint32_t raw = 0;
        if (pjh110_buttons_sample_internal(&raw) == 0) {
            __atomic_add_fetch(&pjh110_input_stats[4], 1U, __ATOMIC_RELAXED);
            if (raw == raw_prev) {
                if (changes < 1000U) changes++;
                if (changes >= 3U && stable != raw) {
                    stable = raw;
                    __atomic_store_n(&pjh110_input_stats[2], stable, __ATOMIC_RELAXED);
                    if (stable != 0U) {
                        pjh110_keep_awake("pjh110 button");
                    }
                }
            } else {
                raw_prev = raw;
                changes = 0;
            }
        }
        // Pressing Vol+ and Vol- together requests a Home button press (Report 2 bit 0)
        // to unlock iPad7,1 Lock Screen or return to the Home Screen.
        uint32_t emit = stable;
        if ((stable & (kBtnVolUp | kBtnVolDown)) == (kBtnVolUp | kBtnVolDown)) {
            if (!home_combo_latched) {
                home_combo_latched = true;
                __atomic_store_n(&g_home_request, 1U, __ATOMIC_RELEASE);
            }
            emit &= ~(kBtnVolUp | kBtnVolDown);
        } else if ((stable & (kBtnVolUp | kBtnVolDown)) == 0U) {
            home_combo_latched = false;
        }
        void (*sink)(void *, uint32_t) = g_buttons_sink;
        void *ctx = g_buttons_ctx;
        __asm__ volatile("dmb ish" ::: "memory");
        if (sink != seen_sink || ctx != seen_ctx) {
            seen_sink = sink;
            seen_ctx = ctx;
            last_sent = 0xFFFFFFFFU;
        }
        if (seen_sink != nullptr && emit != last_sent) {
            seen_sink(seen_ctx, emit);
            last_sent = emit;
            uint32_t rep = __atomic_add_fetch(&pjh110_input_stats[3], 1U, __ATOMIC_RELAXED);
            if (rep <= 24U) {
                IOLog("MtkInput: buttons mask=0x%x rep=%u\n",
                      (unsigned)emit, (unsigned)rep);
            }
        }
        IOSleep(10);
    }
}

// ---------------------------------------------------------------------------
// Touch snapshot publisher (NativeHidInput touchSend expects 0..30479/20319)
// ---------------------------------------------------------------------------
void publishTouch(const struct pjh110_touch_frame *frame)
{
    uint32_t seq = native_touch_seq;
    native_touch_seq = seq + 1U;
    __asm__ volatile("dmb ish" ::: "memory");
    unsigned count = 0;
    for (unsigned id = 0; id < 10U && count < 12U; ++id) {
        if (!(frame->mask & (1U << id))) continue;
        int px = frame->x[id];
        int py = frame->y[id];
        if (px < 0) px = 0;
        if (px > 1079) px = 1079;
        if (py < 0) py = 0;
        if (py > 2411) py = 2411;
        native_touch_ids[count] = (int)id;
        native_touch_xs[count] = (px * 30479) / 1079;
        native_touch_ys[count] = (py * 20319) / 2411;
        if (count == 0U) {
            __atomic_store_n(&g_last_px, px, __ATOMIC_RELAXED);
            __atomic_store_n(&g_last_py, py, __ATOMIC_RELAXED);
        }
        count++;
    }
    native_touch_count = count;
    __asm__ volatile("dmb ish" ::: "memory");
    native_touch_seq = seq + 2U;
    if (count > 0U) {
        pjh110_keep_awake("pjh110 touch");
    }

    uint32_t frames = __atomic_add_fetch(&pjh110_input_stats[6], 1U, __ATOMIC_RELAXED);
    if (frames <= 12U || (frames % 200U) == 0U) {
        IOLog("MtkInput: touch frame=%u n=%u%s\n", (unsigned)frames, (unsigned)count,
              count ? "" : " (lift)");
    }
    void (*sink)(void *) = g_touch_sink;
    void *ctx = g_touch_ctx;
    __asm__ volatile("dmb ish" ::: "memory");
    if (sink != nullptr && native_touch_count == count) {
        // Re-check count unchanged since snapshot (single producer thread).
        sink(ctx);
    }
}

void touchThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "pjh110-touch");
    struct pjh110_touch_frame frame;
    struct pjh110_touch_frame last;
    memset(&frame, 0, sizeof(frame));
    memset(&last, 0, sizeof(last));
    for (;;) {
        if (pjh110_touch_poll(&frame) == 1) {
            bool changed = frame.mask != last.mask ||
                memcmp(frame.x, last.x, sizeof(frame.x)) != 0 ||
                memcmp(frame.y, last.y, sizeof(frame.y)) != 0;
            if (changed) {
                publishTouch(&frame);
                last = frame;
            }
        }
        IOSleep(pjh110_touch_down() ? 2 : 4);
    }
}

void statsThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "pjh110-input-stats");
    unsigned tick = 0;
    for (;;) {
        pjh110_keep_awake("pjh110 keepawake");
        IOSleep(10000);
        if ((++tick % 3U) == 0U) {
            IOLog("MtkInput: stats stage=%u btn_ready=%u btn_mask=0x%x btn_rep=%u touch_frames=%u hid_touch_rep=%u t_open=%u t_ok=%u t_crc=%u t_spi=%u t_down=%u obs=%u/%u/%u\n",
                  (unsigned)__atomic_load_n(&pjh110_input_stats[0], __ATOMIC_RELAXED),
                  (unsigned)__atomic_load_n(&pjh110_input_stats[1], __ATOMIC_RELAXED),
                  (unsigned)__atomic_load_n(&pjh110_input_stats[2], __ATOMIC_RELAXED),
                  (unsigned)__atomic_load_n(&pjh110_input_stats[3], __ATOMIC_RELAXED),
                  (unsigned)__atomic_load_n(&pjh110_input_stats[6], __ATOMIC_RELAXED),
                  (unsigned)__atomic_load_n(&native_touch_hid_reports, __ATOMIC_RELAXED),
                  (unsigned)__atomic_load_n(&pjh110_touch_stats[0], __ATOMIC_RELAXED),
                  (unsigned)__atomic_load_n(&pjh110_touch_stats[4], __ATOMIC_RELAXED),
                  (unsigned)__atomic_load_n(&pjh110_touch_stats[5], __ATOMIC_RELAXED),
                  (unsigned)__atomic_load_n(&pjh110_touch_stats[6], __ATOMIC_RELAXED),
                  (unsigned)__atomic_load_n(&pjh110_touch_stats[8], __ATOMIC_RELAXED),
                  (unsigned)__atomic_load_n(&g_obs_count[3], __ATOMIC_RELAXED),
                  (unsigned)__atomic_load_n(&g_obs_count[4], __ATOMIC_RELAXED),
                  (unsigned)__atomic_load_n(&g_obs_count[6], __ATOMIC_RELAXED));
        }
    }
}

// ---------------------------------------------------------------------------
// IOHIDEventDriver digitizer usage-pair guard (from sheng HidInputProbe)
// ---------------------------------------------------------------------------
IORegistryEntry *findEventDriver(IORegistryEntry *parent, unsigned depth)
{
    if (!depth) return nullptr;
    OSIterator *it = parent->getChildIterator(gIOServicePlane);
    if (!it) return nullptr;
    IORegistryEntry *found = nullptr;
    while (OSObject *child = it->getNextObject()) {
        IORegistryEntry *entry = OSDynamicCast(IORegistryEntry, child);
        if (!entry) continue;
        found = entry->metaCast("IOHIDEventDriver") ? entry : findEventDriver(entry, depth - 1U);
        if (found) break;
    }
    it->release();
    return found;
}

bool hasDigitizerPair(IORegistryEntry *driver)
{
    OSObject *page_value = driver->copyProperty("PrimaryUsagePage");
    OSObject *usage_value = driver->copyProperty("PrimaryUsage");
    OSNumber *page = OSDynamicCast(OSNumber, page_value);
    OSNumber *usage = OSDynamicCast(OSNumber, usage_value);
    bool paired = page && usage && page->unsigned32BitValue() == 0x0dU &&
                  usage->unsigned32BitValue() == 4U;
    OSSafeReleaseNULL(usage_value);
    OSSafeReleaseNULL(page_value);
    return paired;
}

void publishDigitizer(IORegistryEntry *driver)
{
    driver->setProperty("Built-In", kOSBooleanTrue);
    driver->setProperty("DisplayIntegrated", kOSBooleanTrue);
    driver->setProperty("PrimaryUsagePage", (unsigned long long)0x0d, 32);
    driver->setProperty("PrimaryUsage", (unsigned long long)4, 32);
    if (IORegistryEntry *interface = driver->getParentEntry(gIOServicePlane)) {
        interface->setProperty("Built-In", kOSBooleanTrue);
        interface->setProperty("DisplayIntegrated", kOSBooleanTrue);
        interface->setProperty("PrimaryUsagePage", (unsigned long long)0x0d, 32);
        interface->setProperty("PrimaryUsage", (unsigned long long)4, 32);
    }
}

void digitizerGuardThread(void *context, wait_result_t)
{
    thread_set_thread_name(current_thread(), "pjh110-digitizer");
    IORegistryEntry *device = static_cast<IORegistryEntry *>(context);
    unsigned stop_at = 180000U;
    pjh110_input_stats[10] = 1U;
    for (unsigned ms = 0; ms < stop_at; ms += 2U) {
        if (IORegistryEntry *driver = findEventDriver(device, 4U)) {
            if (device->getProperty("Built-In") && !hasDigitizerPair(driver)) {
                publishDigitizer(driver);
                IOLog("MtkInput: digitizer usage pair published at +%u ms\n", ms);
            }
            IOService *service = OSDynamicCast(IOService, driver);
            if (stop_at == 180000U && service &&
                (service->getState() & kIOServiceRegisteredState) &&
                ms + 10000U < stop_at) {
                stop_at = ms + 10000U;
            }
        }
        IOSleep(2);
    }
    pjh110_input_stats[10] = 2U;
}

// ---------------------------------------------------------------------------
// HID probe thread
// ---------------------------------------------------------------------------
void inputProbeThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "pjh110-hidprobe");
    __atomic_store_n(&pjh110_input_stats[0], 1U, __ATOMIC_RELAXED);
    pjh110_keep_awake("pjh110 boot");

    kern_return_t load_status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    IOLog("MtkInput: IOHIDFamily load=%d\n", (int)load_status);
    if (load_status == 0) {
        (void)OSKext::loadKextWithIdentifier(
            "com.apple.iokit.IOHIDEventDriver",
            true, false, kOSKextExcludeNone, kOSKextExcludeNone, nullptr);
    }

    const OSSymbol *cls_name = OSSymbol::withCString("IOHIDDevice");
    const OSMetaClass *meta = cls_name ? OSMetaClass::getMetaClassWithName(cls_name) : nullptr;
    size_t class_size = meta ? meta->getClassSize() : 0;
    OSSafeReleaseNULL(cls_name);
    IOLog("MtkInput: IOHIDDevice class_size=%zu\n", class_size);
    if (class_size != 208U) {
        __atomic_store_n(&pjh110_input_stats[0], 0xE2U, __ATOMIC_RELAXED);
        return;
    }

    IOService *resource = nullptr;
    OSDictionary *match = nullptr;
    for (int tries = 0; tries < 30 && resource == nullptr; ++tries) {
        OSSafeReleaseNULL(match);
        match = IOService::serviceMatching("IOHIDResource");
        resource = match ? IOService::waitForMatchingService(match, 1000000000ULL) : nullptr;
        if (resource == nullptr) {
            IOSleep(500);
        }
    }
    OSSafeReleaseNULL(match);
    if (resource == nullptr) {
        IOLog("MtkInput: no IOHIDResource service\n");
        __atomic_store_n(&pjh110_input_stats[0], 0xE3U, __ATOMIC_RELAXED);
        return;
    }

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (handle == nullptr) {
        IOLog("MtkInput: preModLoad failed\n");
        OSSafeReleaseNULL(resource);
        __atomic_store_n(&pjh110_input_stats[0], 0xE4U, __ATOMIC_RELAXED);
        return;
    }
    native_hid_static_init();
    int meta_status = OSMetaClass::postModLoad(handle);
    IOLog("MtkInput: NativeHidInput postModLoad=%d\n", meta_status);
    if (meta_status != 0) {
        OSSafeReleaseNULL(resource);
        __atomic_store_n(&pjh110_input_stats[0], 0xE5U, __ATOMIC_RELAXED);
        return;
    }

    IOService *device = native_hid_input_allocate();
    bool valid = device != nullptr && device->metaCast("IOHIDDevice") &&
                 device->init();
    bool attached = valid && device->attach(resource);
    bool started = attached && device->start(resource);
    pjh110_input_stats[8] = started ? 1U : 0U;
    IOLog("MtkInput: HID main valid=%d attach=%d start=%d\n",
          valid ? 1 : 0, attached ? 1 : 0, started ? 1 : 0);
    if (!started) {
        if (attached) device->detach(resource);
        OSSafeReleaseNULL(device);
    }

    unsigned buttons_enabled = 0, power_key_split = 0;
    bool want_buttons = PE_parse_boot_argn("buttons", &buttons_enabled, sizeof(buttons_enabled)) &&
                        buttons_enabled == 1U;
    PE_parse_boot_argn("power-key-split", &power_key_split, sizeof(power_key_split));
    if (started && want_buttons && power_key_split == 1U) {
        IOService *power_key = native_hid_power_key_allocate();
        bool pk_valid = power_key != nullptr && power_key->metaCast("IOHIDDevice") &&
                        power_key->init();
        bool pk_attached = pk_valid && power_key->attach(resource);
        bool pk_started = pk_attached && power_key->start(resource);
        pjh110_input_stats[9] = pk_started ? 1U : 0U;
        IOLog("MtkInput: HID powerKey valid=%d attach=%d start=%d\n",
              pk_valid ? 1 : 0, pk_attached ? 1 : 0, pk_started ? 1 : 0);
        if (!pk_started) {
            if (pk_attached) power_key->detach(resource);
            OSSafeReleaseNULL(power_key);
        }
    }

    unsigned touch_enabled = 0, touch_split = 0;
    bool want_touch = PE_parse_boot_argn("touch-hid", &touch_enabled, sizeof(touch_enabled)) &&
                      touch_enabled == 1U;
    PE_parse_boot_argn("touch-split", &touch_split, sizeof(touch_split));
    pjh110_input_stats[11] = want_touch ? 1U : 0U;
    pjh110_input_stats[12] = want_buttons ? 1U : 0U;
    if (started && want_touch && touch_split != 1U) {
        thread_t guard = THREAD_NULL;
        if (kernel_thread_start(digitizerGuardThread, device, &guard) == KERN_SUCCESS) {
            thread_deallocate(guard);
        }
    }

    // Serialize the one-time PMIC/PMIF setup before starting concurrent threads.
    if (want_buttons) {
        int br = pjh110_buttons_init();
        pjh110_input_stats[1] = (br == 0) ? 1U : 0U;
        IOLog("MtkInput: buttons init=%d\n", br);
    }
    if (want_touch) {
        int tr = pjh110_touch_open();
        IOLog("MtkInput: touch init=%d\n", tr);
        if (tr != 1) want_touch = false;
    }
    if (want_buttons) {
        int br = pjh110_buttons_start();
        IOLog("MtkInput: buttons start=%d\n", br);
    }
    if (want_touch) {
        pjh110_touch_start();
    }
    {
        thread_t st = THREAD_NULL;
        if (kernel_thread_start(statsThread, nullptr, &st) == KERN_SUCCESS) {
            thread_deallocate(st);
        }
    }
    OSSafeReleaseNULL(resource);
    __atomic_store_n(&pjh110_input_stats[0], 10U, __ATOMIC_RELAXED);
    IOLog("MtkInput: HID probe complete buttons=%d touch=%d\n",
          want_buttons ? 1 : 0, want_touch ? 1 : 0);
}

} // namespace

// ---------------------------------------------------------------------------
// Exported interface
// ---------------------------------------------------------------------------
int pjh110_buttons_init(void)
{
    if (gBt.ready) return 0;
    gBt.pio = ml_io_map(kPioBase, 0x1000);
    gBt.iocfg = ml_io_map(kIocfgRt, 0x1000);
    gBt.kpd = ml_io_map(kKpdBase, 0x1000);
    gBt.pmif = ml_io_map(kPmifBase, 0x1000);
    if (!gBt.pio || !gBt.iocfg || !gBt.kpd || !gBt.pmif) {
        IOLog("MtkInput: buttons map failed\n");
        return -1;
    }

    bgpio_input();

    brw16(gBt.kpd, kKpSel, (uint16_t)(brd16(gBt.kpd, kKpSel) & ~1U));
    brw16(gBt.kpd, kKpDebounce, 0x0400U);
    brw16(gBt.kpd, kKpEn, 1U);
    if (brd16(gBt.kpd, kKpEn) != 1U) brw16(gBt.kpd, kKpEn, 1U);
    uint16_t mem1 = brd16(gBt.kpd, kKpMem1);
    gBt.kpd_ok = ((brd16(gBt.kpd, kKpEn) & 1U) != 0U);

    uint32_t init = brd32(gBt.pmif, kPmifInitDone);
    uint32_t issue = brd32(gBt.pmif, kPmifIssue);
    uint8_t chip = 0, top = 0;
    gBt.pmic_ok = 0;
    if ((init & 1U) && (issue & 1U) &&
        bpmic_read(kMt6363ChipId, &chip) == 0 && chip == kMt6363Id &&
        bpmic_read(kMt6363Top, &top) == 0) {
        gBt.pmic_ok = 1;
    }
    gBt.ready = 1;
    IOLog("MtkInput: buttons ready gpio=%d kpd=%d mem1=0x%x pmic=%d id=0x%02x top=0x%02x\n",
          bgpio_level(), gBt.kpd_ok ? 1 : 0, (unsigned)mem1, gBt.pmic_ok ? 1 : 0,
          (unsigned)chip, (unsigned)top);
    return 0;
}

int pjh110_buttons_start(void)
{
    if (!gBt.ready) return -1;
    thread_t t = THREAD_NULL;
    if (kernel_thread_start(buttonsThread, nullptr, &t) != KERN_SUCCESS) {
        return -1;
    }
    thread_deallocate(t);
    return 0;
}

void pjh110_touch_start(void)
{
    thread_t t = THREAD_NULL;
    if (kernel_thread_start(touchThread, nullptr, &t) == KERN_SUCCESS) {
        thread_deallocate(t);
    }
}

extern "C" void native_hid_input_probe_async(void)
{
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("offline-hid-input", &enabled, sizeof(enabled)) || enabled != 1U) {
        return;
    }
    if (__atomic_exchange_n(&g_probe_started, 1, __ATOMIC_ACQ_REL) != 0) {
        return;
    }
    thread_t t = THREAD_NULL;
    if (kernel_thread_start(inputProbeThread, nullptr, &t) != KERN_SUCCESS) {
        __atomic_store_n(&g_probe_started, 0, __ATOMIC_RELEASE);
        IOLog("MtkInput: probe thread start failed\n");
        return;
    }
    thread_deallocate(t);
}

extern "C" void native_buttons_set_sink(void (*sink)(void *, uint32_t), void *ctx)
{
    g_buttons_ctx = ctx;
    __asm__ volatile("dmb ish" ::: "memory");
    g_buttons_sink = sink;
    IOLog("MtkInput: button sink %s\n", sink ? "registered" : "cleared");
}

extern "C" void native_touch_set_sink(void (*sink)(void *), void *ctx)
{
    g_touch_ctx = ctx;
    __asm__ volatile("dmb ish" ::: "memory");
    g_touch_sink = sink;
    pjh110_input_stats[5] = sink ? 1U : 0U;
    IOLog("MtkInput: touch sink %s\n", sink ? "registered" : "cleared");
}

extern "C" void native_hid_input_observed(unsigned event, int result)
{
    if (event < 8U) {
        uint32_t n = __atomic_add_fetch(&g_obs_count[event], 1U, __ATOMIC_RELAXED);
        if (event != 6U && n <= 6U) {
            IOLog("MtkInput: hid event=%u result=0x%x n=%u\n",
                  event, (unsigned)result, (unsigned)n);
        }
    }
}

extern "C" void native_hid_live_checkpoint(IOService *device)
{
    __atomic_add_fetch(&pjh110_input_stats[7], 1U, __ATOMIC_RELAXED);
    if (!device) return;
    if (IORegistryEntry *driver = findEventDriver(device, 4U)) {
        static IORegistryEntry *published_for = nullptr;
        if (device->getProperty("Built-In") && (published_for != driver || !hasDigitizerPair(driver))) {
            published_for = driver;
            publishDigitizer(driver);
            __atomic_store_n(&pjh110_input_stats[13], 1U, __ATOMIC_RELAXED);
        }
        const OSMetaClass *mc = driver->getMetaClass();
        const char *cls = mc ? mc->getClassName() : "unknown";
        strlcpy(g_drv_class, cls, sizeof(g_drv_class));
        OSObject *pp = driver->copyProperty("PrimaryUsagePage");
        OSObject *pu = driver->copyProperty("PrimaryUsage");
        OSObject *bi = driver->copyProperty("Built-In");
        OSNumber *ppn = OSDynamicCast(OSNumber, pp);
        OSNumber *pun = OSDynamicCast(OSNumber, pu);
        __atomic_store_n(&g_drv_pp, ppn ? ppn->unsigned32BitValue() : 0U, __ATOMIC_RELAXED);
        __atomic_store_n(&g_drv_pu, pun ? pun->unsigned32BitValue() : 0U, __ATOMIC_RELAXED);
        __atomic_store_n(&g_drv_bi, (bi == kOSBooleanTrue) ? 1U : 0U, __ATOMIC_RELAXED);
        OSSafeReleaseNULL(bi);
        OSSafeReleaseNULL(pu);
        OSSafeReleaseNULL(pp);
    }
}

extern "C" bool native_hid_input_requested(void)
{
    if (__atomic_exchange_n(&g_home_request, 0U, __ATOMIC_ACQ_REL) != 0U) {
        return true;
    }
    if (__atomic_load_n(&native_legacy_transfer_calls, __ATOMIC_RELAXED) < 2U) {
        return false;
    }
    static unsigned auto_cfg = 0, auto_first = 0, auto_count = 1, auto_interval = 20, auto_sent = 0;
    static uint64_t auto_next = 0, auto_freq = 0;
    if (!auto_cfg) {
        auto_cfg = 1U;
        PE_parse_boot_argn("offline-hid-auto-home", &auto_first, sizeof(auto_first));
        PE_parse_boot_argn("offline-hid-auto-home-count", &auto_count, sizeof(auto_count));
        PE_parse_boot_argn("offline-hid-auto-home-interval", &auto_interval, sizeof(auto_interval));
        if (auto_count > 8U) auto_count = 8U;
        if (auto_interval < 5U) auto_interval = 5U;
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(auto_freq));
        if (auto_first && auto_freq) {
            uint64_t now = 0;
            __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(now));
            auto_next = now + static_cast<uint64_t>(auto_first) * auto_freq;
        }
    }
    if (auto_first && auto_freq && auto_sent < auto_count) {
        uint64_t now = 0;
        __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(now));
        if (now >= auto_next) {
            ++auto_sent;
            auto_next += static_cast<uint64_t>(auto_interval) * auto_freq;
            return true;
        }
    }
    return false;
}

extern "C" void pjh110_input_pstore_summary(char *buf, size_t cap)
{
    if (!buf || cap < 32U) return;
    snprintf(buf, cap,
             "*** MT6896 INPUT: stage=%u drv=%s pp=0x%x pu=%u bi=%u edge=%u/%u/%u btn=%u tf=%u hr=%u xy=(%d,%d) ka=%u\n",
             (unsigned)__atomic_load_n(&pjh110_input_stats[0], __ATOMIC_RELAXED),
             g_drv_class,
             (unsigned)__atomic_load_n(&g_drv_pp, __ATOMIC_RELAXED),
             (unsigned)__atomic_load_n(&g_drv_pu, __ATOMIC_RELAXED),
             (unsigned)__atomic_load_n(&g_drv_bi, __ATOMIC_RELAXED),
             (unsigned)__atomic_load_n(&native_touch_edge_stats[0], __ATOMIC_RELAXED),
             (unsigned)__atomic_load_n(&native_touch_edge_stats[1], __ATOMIC_RELAXED),
             (unsigned)__atomic_load_n(&native_touch_edge_stats[2], __ATOMIC_RELAXED),
             (unsigned)__atomic_load_n(&pjh110_input_stats[3], __ATOMIC_RELAXED),
             (unsigned)__atomic_load_n(&pjh110_input_stats[6], __ATOMIC_RELAXED),
             (unsigned)__atomic_load_n(&native_touch_hid_reports, __ATOMIC_RELAXED),
             __atomic_load_n(&g_last_px, __ATOMIC_RELAXED),
             __atomic_load_n(&g_last_py, __ATOMIC_RELAXED),
             (unsigned)__atomic_load_n(&g_keepawake_calls, __ATOMIC_RELAXED));
}
