// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Reno11 5G (PJH110 / MT6896) MTU3 USB CDC-ACM Virtual COM Serial Driver.
//
// Brings MT6896 USB0 (MTU3 @ 0x11201000, IPPC @ 0x11203E00) and USB2 T-PHY v2
// (@ 0x11E40000) into peripheral mode, enumerates as a standard USB CDC-ACM
// virtual COM port (Windows usbser.sys / macOS / Linux cdc_acm out of the box),
// streams the kernel console/pstore ring buffer live to the host PC, and offers
// an interactive serial console (status, ps, log, stay, timer, reboot).

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSObject.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
extern void proc_name(int pid, char *buf, int size);
extern void mt6896_pstore_putc(char c);
extern void pjh110_input_pstore_summary(char *buf, size_t cap);

extern volatile uint32_t mt6896_tlbi_online_mask;
extern volatile uint64_t mt6896_tlbi_flushes_0toN;
extern volatile uint64_t mt6896_tlbi_flushes_Nto0;
extern volatile uint64_t mt6896_tlbi_lazy_skips;
extern volatile uint64_t mt6896_tlbi_timeouts;
extern volatile uint32_t native_legacy_stage;
extern volatile uint32_t native_legacy_swap_accepted_count;
extern volatile uint32_t native_legacy_swap_rejected_count;
extern volatile uint32_t native_legacy_transfer_calls;
extern volatile uint32_t native_legacy_frame_count;
extern volatile uint32_t native_legacy_client_calls;
extern volatile uint32_t native_legacy_vsync_hz;
extern volatile uint32_t native_aks_opens;
extern volatile uint32_t native_aks_calls;
extern volatile uint32_t mt6896_cpufreq_est_mhz[4];
extern volatile uint32_t mt6896_cpufreq_req_khz[3];
extern volatile uint32_t mtk_autoreset_cancel;
extern volatile uint32_t mtk_autoreset_remaining;
extern volatile uint32_t mtk_autoreset_elapsed;
}

namespace {

// ---------------------------------------------------------------------------
// MT6896 MTU3 / IPPC / T-PHY v2 / GICv3 Register Map
// ---------------------------------------------------------------------------
constexpr uint64_t kUsbMmioPagePa  = 0x11200000ULL;
constexpr uint32_t kUsbMmioPageSz  = 0x4000U;
constexpr uint32_t kUsbMacOff      = 0x1000U; // 0x11201000
constexpr uint32_t kUsbIppcOff     = 0x3E00U; // 0x11203E00
constexpr uint64_t kUsbPhyPa       = 0x11E40000ULL;
constexpr uint32_t kUsbPhySz       = 0x1000U;
constexpr uint64_t kGicdPa         = 0x0C000000ULL;
constexpr uint32_t kGicdSz         = 0x1000U;
constexpr uint32_t kUsbGicIntId    = 160U; // GIC_SPI 128 + 32

constexpr uint32_t kPollLv1Mask    = (1U << 5) | (1U << 4) | (1U << 1) | (1U << 0);

// MTU3 MAC registers
constexpr uint32_t U3D_LV1ISR                 = 0x0000U;
constexpr uint32_t U3D_LV1IESR                = 0x0008U;
constexpr uint32_t U3D_LV1IECR                = 0x000CU;
constexpr uint32_t U3D_EPISR                  = 0x0080U;
constexpr uint32_t U3D_EPIER                  = 0x0084U;
constexpr uint32_t U3D_EPIESR                 = 0x0088U;
constexpr uint32_t U3D_EPIECR                 = 0x008CU;
constexpr uint32_t U3D_EP0CSR                 = 0x0100U;
constexpr uint32_t U3D_RXCOUNT0               = 0x0108U;
constexpr uint32_t U3D_TX1CSR0                = 0x0110U;
constexpr uint32_t U3D_TX1CSR1                = 0x0114U;
constexpr uint32_t U3D_TX1CSR2                = 0x0118U;
constexpr uint32_t U3D_RX1CSR0                = 0x0210U;
constexpr uint32_t U3D_RX1CSR1                = 0x0214U;
constexpr uint32_t U3D_RX1CSR2                = 0x0218U;
constexpr uint32_t U3D_FIFO0                  = 0x0300U;
constexpr uint32_t U3D_QCR1                   = 0x0404U;
constexpr uint32_t U3D_QFCR                   = 0x0428U;
constexpr uint32_t U3D_TXQHIAR1               = 0x0484U;
constexpr uint32_t U3D_RXQHIAR1               = 0x04C4U;
constexpr uint32_t U3D_TXQCSR1                = 0x0510U;
constexpr uint32_t U3D_TXQSAR1                = 0x0514U;
constexpr uint32_t U3D_TXQCPR1                = 0x0518U;
constexpr uint32_t U3D_RXQCSR1                = 0x0610U;
constexpr uint32_t U3D_RXQSAR1                = 0x0614U;
constexpr uint32_t U3D_QISAR0                 = 0x0700U;
constexpr uint32_t U3D_QIESR0                 = 0x0708U;
constexpr uint32_t U3D_TQERRIR0               = 0x0780U;
constexpr uint32_t U3D_TQERRIESR0             = 0x0788U;
constexpr uint32_t U3D_RQERRIR0               = 0x07C0U;
constexpr uint32_t U3D_DEVICE_CONF            = 0x0800U;
constexpr uint32_t U3D_DEV_LINK_INTR_ENABLE   = 0x0850U;
constexpr uint32_t U3D_DEV_LINK_INTR          = 0x0854U;
constexpr uint32_t U3D_CAP_EPNTXFFSZ          = 0x0C08U;
constexpr uint32_t U3D_CAP_EPNRXFFSZ          = 0x0C0CU;
constexpr uint32_t U3D_CAP_EPINFO             = 0x0C10U;
constexpr uint32_t U3D_MISC_CTRL              = 0x0C84U;
constexpr uint32_t U3D_USB3_CONFIG            = 0x141CU;
constexpr uint32_t U3D_POWER_MANAGEMENT       = 0x2404U;
constexpr uint32_t U3D_USB2_TEST_MODE         = 0x2414U;
constexpr uint32_t U3D_COMMON_USB_INTR_ENABLE = 0x2418U;
constexpr uint32_t U3D_COMMON_USB_INTR        = 0x241CU;
constexpr uint32_t U3D_LINK_RESET_INFO        = 0x2424U;

constexpr uint32_t U3D_TXQHIAR(unsigned n) { return U3D_TXQHIAR1 + (n - 1U) * 4U; }
constexpr uint32_t U3D_TXQCSR(unsigned n)  { return U3D_TXQCSR1 + (n - 1U) * 0x10U; }
constexpr uint32_t U3D_TXQSAR(unsigned n)  { return U3D_TXQSAR1 + (n - 1U) * 0x10U; }
constexpr uint32_t U3D_TXQCPR(unsigned n)  { return U3D_TXQCPR1 + (n - 1U) * 0x10U; }
constexpr uint32_t U3D_RXQHIAR(unsigned n) { return U3D_RXQHIAR1 + (n - 1U) * 4U; }
constexpr uint32_t U3D_RXQCSR(unsigned n)  { return U3D_RXQCSR1 + (n - 1U) * 0x10U; }
constexpr uint32_t U3D_RXQSAR(unsigned n)  { return U3D_RXQSAR1 + (n - 1U) * 0x10U; }

// IPPC registers
constexpr uint32_t IPPC_PW_CTRL2        = 0x08U;
constexpr uint32_t IPPC_PW_STS1         = 0x10U;
constexpr uint32_t IPPC_PW_STS2         = 0x14U;
constexpr uint32_t IPPC_DEV_CAP         = 0x28U;
constexpr uint32_t IPPC_U2_CTRL0        = 0x50U;
constexpr uint32_t IPPC_DEV_RST_CTRL    = 0x98U;
constexpr uint32_t IPPC_HW_SUB_ID       = 0xA4U;

constexpr uint32_t IPPC_DEV_PDN         = 1U << 0;
constexpr uint32_t IPPC_U2_DIS          = 1U << 0;
constexpr uint32_t IPPC_U2_PDN          = 1U << 1;
constexpr uint32_t IPPC_U2_HOST         = 1U << 2;
constexpr uint32_t IPPC_U2_OTG_SEL      = 1U << 7;
constexpr uint32_t IPPC_U2_FORCE_IDDIG  = 1U << 11;
constexpr uint32_t IPPC_U2_RG_IDDIG     = 1U << 12;
constexpr uint32_t IPPC_DEV_SW_RST      = 1U << 0;
constexpr uint32_t IPPC_STS1_USB_CLOCKS = (1U << 10) | (1U << 8) | 1U;
constexpr uint32_t IPPC_STS2_USB2_MAC   = 1U;

constexpr uint32_t MISC_VBUS_ON         = 1U << 1;
constexpr uint32_t MISC_VBUS_FRC_EN     = 1U << 0;

// EP0 / TX / RX CSR bits
constexpr uint32_t EP0_SENDSTALL        = 1U << 25;
constexpr uint32_t EP0_FIFOFULL         = 1U << 23;
constexpr uint32_t EP0_SENTSTALL        = 1U << 22;
constexpr uint32_t EP0_DPHTX            = 1U << 20;
constexpr uint32_t EP0_DATAEND          = 1U << 19;
constexpr uint32_t EP0_TXPKTRDY         = 1U << 18;
constexpr uint32_t EP0_SETUPPKTRDY      = 1U << 17;
constexpr uint32_t EP0_RXPKTRDY         = 1U << 16;
constexpr uint32_t EP0ISR               = 1U << 0;
constexpr uint32_t SETUPENDISR          = 1U << 16;
constexpr uint32_t EP0_MAXPKTSZ_MSK     = 0x3FFU;
constexpr uint32_t EP0_W1C_BITS         = ~(EP0_RXPKTRDY | EP0_SETUPPKTRDY | EP0_SENTSTALL);

constexpr uint32_t TX_DMAREQEN          = 1U << 29;
constexpr uint32_t TX_FLUSHFIFO         = 1U << 20;
constexpr uint32_t RX_DMAREQEN          = 1U << 29;

constexpr uint32_t TYPE_BULK            = 0U;
constexpr uint32_t TYPE_INT             = 1U;

// QMU bits
constexpr uint32_t QMU_Q_ACTIVE         = 1U << 15;
constexpr uint32_t QMU_Q_RESUME         = 1U << 1;
constexpr uint32_t QMU_Q_START          = 1U << 0;
constexpr uint32_t QMU_Q_STOP           = 1U << 2;
constexpr uint32_t QMU_TX_DONE_INT(unsigned x) { return 1U << x; }
constexpr uint32_t QMU_RX_DONE_INT(unsigned x) { return 1U << (16U + x); }
constexpr uint32_t QMU_TX_ZLP(unsigned x)      { return 1U << x; }
constexpr uint32_t QMU_TX_LEN_ERR(unsigned x)  { return 1U << (16U + x); }
constexpr uint32_t QMU_TX_CS_ERR(unsigned x)   { return 1U << x; }

constexpr uint32_t GPD_HWO              = 1U << 0;
constexpr uint32_t GPD_ZLP              = 1U << 6;
constexpr uint32_t GPD_IOC              = 1U << 7;
constexpr uint32_t GPD_OLD_ZLP          = 1U << 29;

// USB2 T-PHY v2 registers
constexpr uint32_t PHY_V2_COM           = 0x300U;
constexpr uint32_t PHY_USBPHYACR0       = PHY_V2_COM + 0x000U;
constexpr uint32_t PHY_USBPHYACR1       = PHY_V2_COM + 0x004U;
constexpr uint32_t PHY_USBPHYACR5       = PHY_V2_COM + 0x014U;
constexpr uint32_t PHY_USBPHYACR6       = PHY_V2_COM + 0x018U;
constexpr uint32_t PHY_U2PHYACR4        = PHY_V2_COM + 0x020U;
constexpr uint32_t PHY_U2PHYDTM0        = PHY_V2_COM + 0x068U;
constexpr uint32_t PHY_U2PHYDTM1        = PHY_V2_COM + 0x06CU;
constexpr uint32_t PHY_V2_U2FREQ        = 0x100U;
constexpr uint32_t PHY_U2FREQ_FMCR0     = PHY_V2_U2FREQ + 0x00U;
constexpr uint32_t PHY_U2FREQ_VALUE     = PHY_V2_U2FREQ + 0x0CU;
constexpr uint32_t PHY_U2FREQ_FMMONR1   = PHY_V2_U2FREQ + 0x10U;

constexpr uint32_t PHY_PA5_HSTX_SRCAL_EN = 1U << 15;
constexpr uint32_t PHY_PA5_HSTX_SRCTRL   = 0x7U << 12;
constexpr uint32_t PHY_FM_FRCK_EN        = 1U << 8;
constexpr uint32_t PHY_FM_FREQDET_EN     = 1U << 24;
constexpr uint32_t PHY_FM_VALID          = 1U << 0;

constexpr uint32_t PHY_DTM0_CLEAR_MASK =
    (1U << 26) | (1U << 23) | (1U << 21) | (1U << 20) |
    (1U << 19) | (1U << 18) | (1U << 17) | (0xFU << 10) |
    (1U << 7) | (1U << 6) | (3U << 4) | (1U << 2);
constexpr uint32_t PHY_DTM1_FORCE_IDDIG = 1U << 9;
constexpr uint32_t PHY_DTM1_RG_IDDIG    = 1U << 1;
constexpr uint32_t PHY_DTM1_VBUSVALID   = 1U << 5;
constexpr uint32_t PHY_DTM1_AVALID      = 1U << 2;
constexpr uint32_t PHY_DTM1_SESSEND     = 1U << 4;

// Endpoints & Geometry
constexpr unsigned kEpIntIn         = 1U;
constexpr unsigned kEpBulkOut       = 2U;
constexpr unsigned kEpBulkIn        = 3U;
constexpr unsigned kEp0MaxPkt       = 64U;
constexpr unsigned kFsBulkMaxPkt    = 64U;
constexpr unsigned kHsBulkMaxPkt    = 512U;
constexpr unsigned kNotifyMaxPkt    = 16U;
constexpr unsigned kFsNotifyIntv    = 10U;
constexpr unsigned kHsNotifyIntv    = 7U;
constexpr uint32_t kLinkSpeedMask   = 7U;
constexpr uint32_t kLinkHighSpeed   = 3U;
constexpr uint32_t kFifoUnit        = 512U;

constexpr uint32_t kDmaSize         = 0x40000U; // 256 KiB
constexpr unsigned kTxGpdCount      = 8U;
constexpr unsigned kRxGpdCount      = 16U;
constexpr unsigned kGpdStride       = 64U;
constexpr unsigned kTxBufSize       = 4096U;
constexpr unsigned kRxBufSize       = 4096U;

constexpr uint32_t kConsoleRingSize = 256U * 1024U;
constexpr uint32_t kRxRingSize      = 16U * 1024U;
constexpr uint32_t kShellTxSize     = 32U * 1024U;

constexpr uint8_t USB_DT_DEVICE             = 1;
constexpr uint8_t USB_DT_CONFIG             = 2;
constexpr uint8_t USB_DT_STRING             = 3;
constexpr uint8_t USB_DT_INTERFACE          = 4;
constexpr uint8_t USB_DT_ENDPOINT           = 5;
constexpr uint8_t USB_DT_DEVICE_QUALIFIER   = 6;
constexpr uint8_t USB_DT_OTHER_SPEED_CONFIG = 7;

constexpr uint8_t USB_REQ_GET_STATUS        = 0;
constexpr uint8_t USB_REQ_CLEAR_FEATURE     = 1;
constexpr uint8_t USB_REQ_SET_FEATURE       = 3;
constexpr uint8_t USB_REQ_SET_ADDRESS       = 5;
constexpr uint8_t USB_REQ_GET_DESCRIPTOR    = 6;
constexpr uint8_t USB_REQ_GET_CONFIGURATION = 8;
constexpr uint8_t USB_REQ_SET_CONFIGURATION = 9;
constexpr uint8_t USB_REQ_GET_INTERFACE     = 10;
constexpr uint8_t USB_REQ_SET_INTERFACE     = 11;

constexpr uint32_t EP0_SETUP  = 0;
constexpr uint32_t EP0_TX     = 1;
constexpr uint32_t EP0_RX     = 2;
constexpr uint32_t EP0_TX_END = 3;
constexpr uint32_t EP0_STATUS = 4;

struct QmuGpd {
	uint32_t dw0_info;
	uint32_t next_gpd;
	uint32_t buffer;
	uint32_t dw3_info;
} __attribute__((packed));

// ---------------------------------------------------------------------------
// Lock-free Console Ring (fed from pe_serial.c / mt6896_pstore_write_byte)
// ---------------------------------------------------------------------------
char gConsoleRing[kConsoleRingSize];
volatile uint64_t gConsoleTotal = 0;
volatile uint64_t gConsoleCommitted = 0;

// Shell RX / TX rings
uint8_t gRxRing[kRxRingSize];
volatile uint32_t gRxHead = 0;
volatile uint32_t gRxTail = 0;

char gShellTxRing[kShellTxSize];
volatile uint32_t gShellTxHead = 0;
volatile uint32_t gShellTxTail = 0;

char gShellLine[256];
unsigned gShellLineLen = 0;
bool gShellBannerSent = false;
bool gShellQuiet = false;

// ---------------------------------------------------------------------------
// USB Controller State
// ---------------------------------------------------------------------------
struct MtkUsbState {
	IODeviceMemory *mmioMem = nullptr;
	IOMemoryMap *mmioMap = nullptr;
	IODeviceMemory *phyMem = nullptr;
	IOMemoryMap *phyMap = nullptr;
	IOBufferMemoryDescriptor *dmaDesc = nullptr;

	volatile uint32_t *mac = nullptr;
	volatile uint32_t *ippc = nullptr;
	volatile uint32_t *phy = nullptr;

	uint8_t *dmaVa = nullptr;
	uint64_t dmaPa = 0;
	QmuGpd *txGpd = nullptr;
	uint64_t txGpdPa = 0;
	uint8_t *txBuf = nullptr;
	uint64_t txBufPa = 0;
	QmuGpd *rxGpd = nullptr;
	uint64_t rxGpdPa = 0;
	uint8_t *rxBuf = nullptr;
	uint64_t rxBufPa = 0;

	IOLock *lock = nullptr;

	uint32_t stage = 0;
	uint32_t hwVersion = 0;
	uint32_t epinfo = 0;
	bool gen2cp = false;
	bool u3Ip = false;
	bool highSpeedPolicy = false;

	volatile uint32_t configured = 0;
	volatile uint32_t dtr = 0;
	uint32_t pendingDtr = 0;
	bool dtrPending = false;
	bool connected = false;

	uint32_t ep0State = EP0_SETUP;
	const uint8_t *ep0Ptr = nullptr;
	uint32_t ep0Len = 0;
	uint32_t ep0Sent = 0;
	uint32_t ep0Wait = 0;
	bool ep0Zlp = false;
	bool ep0TxArmed = false;
	uint8_t ep0Buf[64] = {};
	uint8_t lineCoding[7] = { 0x00, 0xC2, 0x01, 0x00, 0x00, 0x00, 0x08 }; // 115200 8N1
	bool lineCodingValid = false;
	volatile uint32_t rebootReq = 0;

	bool txReady = false;
	bool txBusy = false;
	unsigned txEnq = 0;
	unsigned txIdx = 0;
	unsigned txWait = 0;
	volatile uint32_t txPackets = 0;
	volatile uint32_t txErrors = 0;

	bool rxReady = false;
	unsigned rxIdx = 0;
	volatile uint32_t rxBytes = 0;
	volatile uint32_t rxErrors = 0;

	volatile uint32_t setupCount = 0;
	volatile uint32_t resetCount = 0;
	volatile uint32_t speed = 0;
	uint64_t logPos = 0;
	uint8_t stringBuf[128] = {};
	uint8_t stringLen = 0;
};

MtkUsbState gUsb;
volatile uint32_t gUsbStarted = 0;

// ---------------------------------------------------------------------------
// MMIO & Cache Helpers
// ---------------------------------------------------------------------------
inline uint32_t rd32(volatile uint32_t *base, uint32_t off)
{
	uint32_t v = base[off >> 2];
	__asm__ volatile ("dmb oshld" ::: "memory");
	return v;
}

inline void wr32(volatile uint32_t *base, uint32_t off, uint32_t val)
{
	__asm__ volatile ("dmb oshst" ::: "memory");
	base[off >> 2] = val;
}

inline void wr16(volatile uint32_t *base, uint32_t off, uint16_t val)
{
	__asm__ volatile ("dmb oshst" ::: "memory");
	*reinterpret_cast<volatile uint16_t *>(reinterpret_cast<volatile uint8_t *>(base) + off) = val;
}

inline void wr8(volatile uint32_t *base, uint32_t off, uint8_t val)
{
	__asm__ volatile ("dmb oshst" ::: "memory");
	*(reinterpret_cast<volatile uint8_t *>(base) + off) = val;
}

inline void setBits(volatile uint32_t *base, uint32_t off, uint32_t bits)
{
	wr32(base, off, rd32(base, off) | bits);
}

inline void clrBits(volatile uint32_t *base, uint32_t off, uint32_t bits)
{
	wr32(base, off, rd32(base, off) & ~bits);
}

inline void cacheClean(const void *ptr, uint32_t len)
{
	uintptr_t p = reinterpret_cast<uintptr_t>(ptr) & ~static_cast<uintptr_t>(63U);
	uintptr_t end = (reinterpret_cast<uintptr_t>(ptr) + len + 63U) & ~static_cast<uintptr_t>(63U);
	for (; p < end; p += 64U) {
		__asm__ volatile ("dc cvac, %0" :: "r"(p) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

inline void cacheInvalidate(const void *ptr, uint32_t len)
{
	uintptr_t p = reinterpret_cast<uintptr_t>(ptr) & ~static_cast<uintptr_t>(63U);
	uintptr_t end = (reinterpret_cast<uintptr_t>(ptr) + len + 63U) & ~static_cast<uintptr_t>(63U);
	for (; p < end; p += 64U) {
		__asm__ volatile ("dc ivac, %0" :: "r"(p) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

// ---------------------------------------------------------------------------
// USB CDC-ACM Descriptors (Windows usbser.sys verified IAD composite layout)
// ---------------------------------------------------------------------------
const uint8_t kDeviceDesc[18] = {
	18, USB_DT_DEVICE,
	0x00, 0x02,       // USB 2.0
	0xEF, 0x02, 0x01, // Misc / Common / IAD (required by Windows usbser.sys)
	kEp0MaxPkt,
	0x6B, 0x1D,       // VID 0x1D6B
	0x04, 0x01,       // PID 0x0104
	0x00, 0x01,       // bcdDevice 1.00
	1, 2, 3,          // iManufacturer, iProduct, iSerialNumber
	1,                // bNumConfigurations
};

constexpr unsigned kConfigDescLen = 75U;
const uint8_t kConfigDesc[kConfigDescLen] = {
	// Configuration
	9, USB_DT_CONFIG, kConfigDescLen & 0xFF, kConfigDescLen >> 8,
	2,          // bNumInterfaces
	1,          // bConfigurationValue
	0,          // iConfiguration
	0x80, 0x32, // Bus powered, 100 mA

	// IAD: Interfaces 0 + 1 -> single CDC-ACM function
	8, 0x0B, 0, 2, 0x02, 0x02, 0x01, 0,

	// Interface 0: CDC Control
	9, USB_DT_INTERFACE, 0, 0, 1, 0x02, 0x02, 0x01, 0,
	5, 0x24, 0x00, 0x10, 0x01, // Header
	5, 0x24, 0x01, 0x00, 0x01, // Call Management
	4, 0x24, 0x02, 0x02,       // ACM
	5, 0x24, 0x06, 0x00, 0x01, // Union
	7, USB_DT_ENDPOINT, 0x81, 0x03, 0x10, 0x00, 0x0A, // EP1 IN Interrupt 16B

	// Interface 1: CDC Data
	9, USB_DT_INTERFACE, 1, 0, 2, 0x0A, 0x00, 0x00, 0,
	7, USB_DT_ENDPOINT, 0x02, 0x02, 0x40, 0x00, 0x00, // EP2 OUT Bulk
	7, USB_DT_ENDPOINT, 0x83, 0x02, 0x40, 0x00, 0x00, // EP3 IN Bulk
};

const uint8_t kQualifierDesc[10] = {
	10, USB_DT_DEVICE_QUALIFIER, 0x00, 0x02, 0xEF, 0x02, 0x01, kEp0MaxPkt, 1, 0,
};

const uint8_t kLangDesc[4] = { 4, USB_DT_STRING, 0x09, 0x04 };

const uint8_t *makeStringDesc(const char *s, unsigned *outLen)
{
	unsigned n = 0;
	while (s[n] != '\0' && n < (sizeof(gUsb.stringBuf) - 2U) / 2U) {
		n++;
	}
	gUsb.stringBuf[0] = static_cast<uint8_t>(2U + n * 2U);
	gUsb.stringBuf[1] = USB_DT_STRING;
	for (unsigned i = 0; i < n; ++i) {
		gUsb.stringBuf[2U + i * 2U] = static_cast<uint8_t>(s[i]);
		gUsb.stringBuf[3U + i * 2U] = 0;
	}
	gUsb.stringLen = gUsb.stringBuf[0];
	*outLen = gUsb.stringLen;
	return gUsb.stringBuf;
}

bool linkIsHighSpeed()
{
	uint32_t spd = rd32(gUsb.mac, U3D_DEVICE_CONF) & kLinkSpeedMask;
	__atomic_store_n(&gUsb.speed, spd, __ATOMIC_RELAXED);
	return spd == kLinkHighSpeed;
}

unsigned bulkMaxPkt(bool hs)
{
	return hs ? kHsBulkMaxPkt : kFsBulkMaxPkt;
}

// ---------------------------------------------------------------------------
// Console & Shell Ring Helpers
// ---------------------------------------------------------------------------
uint32_t consoleRingCopy(uint64_t *pos, char *out, uint32_t maxBytes)
{
	uint64_t total = __atomic_load_n(&gConsoleCommitted, __ATOMIC_ACQUIRE);
	if (*pos > total) {
		*pos = total;
	}
	if (total - *pos > kConsoleRingSize) {
		*pos = total - kConsoleRingSize;
	}
	uint64_t avail = total - *pos;
	if (avail > maxBytes) {
		avail = maxBytes;
	}
	for (uint64_t i = 0; i < avail; ++i) {
		out[i] = gConsoleRing[(*pos + i) % kConsoleRingSize];
	}
	*pos += avail;
	return static_cast<uint32_t>(avail);
}

bool rxRingPut(const uint8_t *data, uint32_t len)
{
	uint32_t head = __atomic_load_n(&gRxHead, __ATOMIC_RELAXED);
	uint32_t tail = __atomic_load_n(&gRxTail, __ATOMIC_ACQUIRE);
	uint32_t used = head - tail;
	if (used > kRxRingSize || len > kRxRingSize - used) {
		return false;
	}
	for (uint32_t i = 0; i < len; ++i) {
		gRxRing[(head + i) % kRxRingSize] = data[i];
	}
	__atomic_store_n(&gRxHead, head + len, __ATOMIC_RELEASE);
	return true;
}

bool rxRingGet(uint8_t *ch)
{
	uint32_t tail = __atomic_load_n(&gRxTail, __ATOMIC_RELAXED);
	uint32_t head = __atomic_load_n(&gRxHead, __ATOMIC_ACQUIRE);
	if (tail == head) {
		return false;
	}
	*ch = gRxRing[tail % kRxRingSize];
	__atomic_store_n(&gRxTail, tail + 1U, __ATOMIC_RELEASE);
	return true;
}

void shellTxPutBytes(const char *data, uint32_t len)
{
	uint32_t head = __atomic_load_n(&gShellTxHead, __ATOMIC_RELAXED);
	uint32_t tail = __atomic_load_n(&gShellTxTail, __ATOMIC_ACQUIRE);
	uint32_t used = head - tail;
	if (used >= kShellTxSize) {
		return;
	}
	uint32_t space = kShellTxSize - used;
	if (len > space) {
		len = space;
	}
	for (uint32_t i = 0; i < len; ++i) {
		gShellTxRing[(head + i) % kShellTxSize] = data[i];
	}
	__atomic_store_n(&gShellTxHead, head + len, __ATOMIC_RELEASE);
}

void shellPuts(const char *s)
{
	if (!s) {
		return;
	}
	// Translate \n to \r\n for clean terminal display on Windows/macOS.
	char tmp[256];
	unsigned n = 0;
	for (const char *p = s; *p != '\0'; ++p) {
		if (*p == '\n') {
			if (n + 2U >= sizeof(tmp)) {
				shellTxPutBytes(tmp, n);
				n = 0;
			}
			tmp[n++] = '\r';
			tmp[n++] = '\n';
		} else {
			if (n + 1U >= sizeof(tmp)) {
				shellTxPutBytes(tmp, n);
				n = 0;
			}
			tmp[n++] = *p;
		}
	}
	if (n > 0U) {
		shellTxPutBytes(tmp, n);
	}
}

uint32_t shellTxPeek(char *out, uint32_t maxBytes)
{
	uint32_t tail = __atomic_load_n(&gShellTxTail, __ATOMIC_RELAXED);
	uint32_t head = __atomic_load_n(&gShellTxHead, __ATOMIC_ACQUIRE);
	uint32_t avail = head - tail;
	if (avail == 0U) {
		return 0U;
	}
	if (avail > maxBytes) {
		avail = maxBytes;
	}
	for (uint32_t i = 0; i < avail; ++i) {
		out[i] = gShellTxRing[(tail + i) % kShellTxSize];
	}
	return avail;
}

void shellTxConsume(uint32_t count)
{
	uint32_t tail = __atomic_load_n(&gShellTxTail, __ATOMIC_RELAXED);
	__atomic_store_n(&gShellTxTail, tail + count, __ATOMIC_RELEASE);
}

// ---------------------------------------------------------------------------
// QMU TX (EP3 Bulk IN) & RX (EP2 Bulk OUT)
// ---------------------------------------------------------------------------
uint32_t gpdTxExt(uint64_t bufPa, uint64_t nextPa)
{
	uint32_t bufHi = static_cast<uint32_t>((bufPa >> 32) & 0xFU);
	uint32_t nextHi = static_cast<uint32_t>((nextPa >> 32) & 0xFU);
	return gUsb.gen2cp ? ((bufHi << 24) | (nextHi << 28)) : ((bufHi << 16) | (nextHi << 20));
}

QmuGpd *txGpdAt(unsigned idx)
{
	return reinterpret_cast<QmuGpd *>(reinterpret_cast<uint8_t *>(gUsb.txGpd) + idx * kGpdStride);
}

QmuGpd *rxGpdAt(unsigned idx)
{
	return reinterpret_cast<QmuGpd *>(reinterpret_cast<uint8_t *>(gUsb.rxGpd) + idx * kGpdStride);
}

uint64_t txCurrentGpdPa()
{
	uint32_t lo = rd32(gUsb.mac, U3D_TXQCPR(kEpBulkIn));
	uint32_t hi = rd32(gUsb.mac, U3D_TXQHIAR(kEpBulkIn));
	return static_cast<uint64_t>(lo) | (static_cast<uint64_t>((hi >> 8) & 0xFU) << 32);
}

void txResume()
{
	wr32(gUsb.mac, U3D_TXQCSR(kEpBulkIn), QMU_Q_RESUME);
	if ((rd32(gUsb.mac, U3D_TXQCSR(kEpBulkIn)) & QMU_Q_ACTIVE) == 0U) {
		wr32(gUsb.mac, U3D_TXQCSR(kEpBulkIn), QMU_Q_RESUME);
	}
}

int txStop()
{
	__atomic_store_n(&gUsb.configured, 0U, __ATOMIC_RELEASE);
	__atomic_store_n(&gUsb.dtr, 0U, __ATOMIC_RELEASE);
	gUsb.txReady = false;
	if (rd32(gUsb.mac, U3D_TXQCSR(kEpBulkIn)) & QMU_Q_ACTIVE) {
		wr32(gUsb.mac, U3D_TXQCSR(kEpBulkIn), QMU_Q_STOP);
		setBits(gUsb.mac, U3D_TX1CSR0 + (kEpBulkIn - 1U) * 0x10U, TX_FLUSHFIFO);
		unsigned spin = 0;
		for (; spin < 1000U; ++spin) {
			if ((rd32(gUsb.mac, U3D_TXQCSR(kEpBulkIn)) & QMU_Q_ACTIVE) == 0U) {
				break;
			}
			IODelay(1);
		}
		if (spin == 1000U) {
			return -1;
		}
	}
	setBits(gUsb.mac, U3D_TX1CSR0 + (kEpBulkIn - 1U) * 0x10U, TX_FLUSHFIFO);
	wr32(gUsb.mac, U3D_QISAR0, QMU_TX_DONE_INT(kEpBulkIn));
	gUsb.txBusy = false;
	gUsb.txEnq = 0;
	gUsb.txIdx = 0;
	gUsb.txWait = 0;
	return 0;
}

int txStart()
{
	if (rd32(gUsb.mac, U3D_TXQCSR(kEpBulkIn)) & QMU_Q_ACTIVE) {
		return -1;
	}
	bzero(gUsb.txGpd, kTxGpdCount * kGpdStride);
	for (unsigned i = 0; i < kTxGpdCount; ++i) {
		uint64_t next = gUsb.txGpdPa + static_cast<uint64_t>((i + 1U) % kTxGpdCount) * kGpdStride;
		QmuGpd *g = txGpdAt(i);
		g->dw0_info = gpdTxExt(gUsb.txBufPa, next);
		g->next_gpd = static_cast<uint32_t>(next);
		g->buffer = static_cast<uint32_t>(gUsb.txBufPa);
	}
	cacheClean(gUsb.txGpd, kTxGpdCount * kGpdStride);

	wr32(gUsb.mac, U3D_TXQSAR(kEpBulkIn), static_cast<uint32_t>(gUsb.txGpdPa));
	uint32_t hi = rd32(gUsb.mac, U3D_TXQHIAR(kEpBulkIn));
	hi = (hi & ~0xFU) | static_cast<uint32_t>((gUsb.txGpdPa >> 32) & 0xFU);
	wr32(gUsb.mac, U3D_TXQHIAR(kEpBulkIn), hi);
	setBits(gUsb.mac, U3D_QCR1, QMU_TX_ZLP(kEpBulkIn));
	wr32(gUsb.mac, U3D_QISAR0, QMU_TX_DONE_INT(kEpBulkIn));
	wr32(gUsb.mac, U3D_QIESR0, QMU_TX_DONE_INT(kEpBulkIn));
	wr32(gUsb.mac, U3D_TQERRIESR0, QMU_TX_LEN_ERR(kEpBulkIn) | QMU_TX_CS_ERR(kEpBulkIn));
	wr32(gUsb.mac, U3D_TXQCSR(kEpBulkIn), QMU_Q_START);

	gUsb.txEnq = 0;
	gUsb.txIdx = 0;
	gUsb.txBusy = false;
	gUsb.txWait = 0;
	gUsb.txReady = true;
	return 0;
}

void txPoll()
{
	if (!gUsb.txReady) {
		return;
	}
	uint32_t status = rd32(gUsb.mac, U3D_QISAR0) & QMU_TX_DONE_INT(kEpBulkIn);
	if (status) {
		wr32(gUsb.mac, U3D_QISAR0, status);
	}
	uint32_t err = rd32(gUsb.mac, U3D_TQERRIR0) & (QMU_TX_LEN_ERR(kEpBulkIn) | QMU_TX_CS_ERR(kEpBulkIn));
	if (err) {
		wr32(gUsb.mac, U3D_TQERRIR0, err);
		__atomic_fetch_add(&gUsb.txErrors, 1U, __ATOMIC_RELAXED);
	}
	if (!gUsb.txBusy) {
		return;
	}
	uint64_t cur = txCurrentGpdPa();
	uint64_t next = gUsb.txGpdPa + static_cast<uint64_t>((gUsb.txIdx + 1U) % kTxGpdCount) * kGpdStride;
	QmuGpd *g = txGpdAt(gUsb.txIdx);
	cacheInvalidate(g, kGpdStride);
	uint32_t info = reinterpret_cast<volatile QmuGpd *>(g)->dw0_info;
	if ((info & GPD_HWO) == 0U && cur == next) {
		gUsb.txBusy = false;
		gUsb.txWait = 0;
		__atomic_fetch_add(&gUsb.txPackets, 1U, __ATOMIC_RELAXED);
		return;
	}
	if (++gUsb.txWait == 8U) {
		txResume();
	}
}

bool txQueue(const uint8_t *data, unsigned len)
{
	if (!gUsb.txReady || gUsb.txBusy || !data || len == 0U) {
		return false;
	}
	if (len > kTxBufSize) {
		len = kTxBufSize;
	}
	unsigned idx = gUsb.txEnq;
	unsigned nextIdx = (idx + 1U) % kTxGpdCount;
	QmuGpd *g = txGpdAt(idx);
	QmuGpd *sentinel = txGpdAt(nextIdx);
	uint64_t pa = gUsb.txBufPa;
	uint64_t nextPa = gUsb.txGpdPa + static_cast<uint64_t>(nextIdx) * kGpdStride;

	memcpy(gUsb.txBuf, data, len);
	cacheClean(gUsb.txBuf, len);

	sentinel->dw0_info &= ~GPD_HWO;
	cacheClean(sentinel, kGpdStride);

	g->dw0_info = gpdTxExt(pa, nextPa);
	g->next_gpd = static_cast<uint32_t>(nextPa);
	g->buffer = static_cast<uint32_t>(pa);
	g->dw3_info = len;
	if ((len % bulkMaxPkt(linkIsHighSpeed())) == 0U) {
		if (gUsb.gen2cp) {
			g->dw0_info |= GPD_ZLP;
		} else {
			g->dw3_info |= GPD_OLD_ZLP;
		}
	}
	cacheClean(g, kGpdStride);
	__asm__ volatile ("dmb sy" ::: "memory");
	g->dw0_info |= GPD_HWO | GPD_IOC;
	cacheClean(g, kGpdStride);

	gUsb.txIdx = idx;
	gUsb.txEnq = nextIdx;
	gUsb.txBusy = true;
	gUsb.txWait = 0;
	txResume();
	return true;
}

uint8_t gpdChecksum(uint8_t *g)
{
	uint32_t sum = 1U;
	g[1] = 0;
	__asm__ volatile ("dsb sy" ::: "memory");
	for (unsigned i = 0; i < 16U; ++i) {
		sum += g[i];
	}
	return static_cast<uint8_t>(0xFFU - (sum & 0xFFU));
}

void rxArm(unsigned idx)
{
	QmuGpd *g = rxGpdAt(idx);
	uint64_t next = gUsb.rxGpdPa + static_cast<uint64_t>((idx + 1U) % kRxGpdCount) * kGpdStride;
	uint64_t buf = gUsb.rxBufPa + static_cast<uint64_t>(idx) * kRxBufSize;
	bzero(g, kGpdStride);
	g->dw0_info = (kRxBufSize << 16) | GPD_IOC;
	g->next_gpd = static_cast<uint32_t>(next);
	g->buffer = static_cast<uint32_t>(buf);
	uint8_t *raw = reinterpret_cast<uint8_t *>(g);
	raw[14] = static_cast<uint8_t>(((buf >> 32) & 0xFU) | (((next >> 32) & 0xFU) << 4));
	raw[1] = gpdChecksum(raw);
	cacheClean(g, kGpdStride);
	g->dw0_info |= GPD_HWO;
	cacheClean(g, kGpdStride);
}

int rxStop()
{
	gUsb.rxReady = false;
	uint32_t q = U3D_RXQCSR(kEpBulkOut);
	if (rd32(gUsb.mac, q) & QMU_Q_ACTIVE) {
		wr32(gUsb.mac, q, QMU_Q_STOP);
		for (unsigned spin = 0; spin < 1000U; ++spin) {
			if ((rd32(gUsb.mac, q) & QMU_Q_ACTIVE) == 0U) {
				break;
			}
			IODelay(1);
		}
		if (rd32(gUsb.mac, q) & QMU_Q_ACTIVE) {
			return -1;
		}
	}
	wr32(gUsb.mac, U3D_QISAR0, QMU_RX_DONE_INT(kEpBulkOut));
	return 0;
}

int rxStart()
{
	if (rd32(gUsb.mac, U3D_RXQCSR(kEpBulkOut)) & QMU_Q_ACTIVE) {
		return -1;
	}
	bzero(gUsb.rxGpd, kRxGpdCount * kGpdStride);
	gUsb.rxIdx = 0;
	for (unsigned i = 0; i < kRxGpdCount; ++i) {
		rxArm(i);
	}
	wr32(gUsb.mac, U3D_RXQHIAR(kEpBulkOut), static_cast<uint32_t>((gUsb.rxGpdPa >> 32) & 0xFU));
	wr32(gUsb.mac, U3D_RXQSAR(kEpBulkOut), static_cast<uint32_t>(gUsb.rxGpdPa));
	wr32(gUsb.mac, U3D_QISAR0, QMU_RX_DONE_INT(kEpBulkOut));
	wr32(gUsb.mac, U3D_QIESR0, QMU_RX_DONE_INT(kEpBulkOut));
	wr32(gUsb.mac, U3D_RQERRIR0, 0xFFFFFFFFU);
	wr32(gUsb.mac, U3D_RXQCSR(kEpBulkOut), QMU_Q_START);
	gUsb.rxReady = true;
	return 0;
}

void rxPoll()
{
	if (!gUsb.rxReady) {
		return;
	}
	uint32_t status = rd32(gUsb.mac, U3D_QISAR0) & QMU_RX_DONE_INT(kEpBulkOut);
	if (status) {
		wr32(gUsb.mac, U3D_QISAR0, status);
	}
	uint32_t err = rd32(gUsb.mac, U3D_RQERRIR0);
	if (err) {
		wr32(gUsb.mac, U3D_RQERRIR0, err);
		__atomic_fetch_add(&gUsb.rxErrors, 1U, __ATOMIC_RELAXED);
	}
	for (unsigned n = 0; n < kRxGpdCount; ++n) {
		unsigned i = gUsb.rxIdx;
		volatile QmuGpd *g = reinterpret_cast<volatile QmuGpd *>(rxGpdAt(i));
		cacheInvalidate(const_cast<const QmuGpd *>(rxGpdAt(i)), kGpdStride);
		if (g->dw0_info & GPD_HWO) {
			break;
		}
		uint32_t len = g->dw3_info & 0xFFFFU;
		if (len > kRxBufSize) {
			len = kRxBufSize;
		}
		uint8_t *buf = gUsb.rxBuf + static_cast<uint64_t>(i) * kRxBufSize;
		cacheInvalidate(buf, kRxBufSize);
		if (!rxRingPut(buf, len)) {
			break;
		}
		__atomic_fetch_add(&gUsb.rxBytes, len, __ATOMIC_RELAXED);
		rxArm(i);
		gUsb.rxIdx = (i + 1U) % kRxGpdCount;
	}
	wr32(gUsb.mac, U3D_RXQCSR(kEpBulkOut), QMU_Q_RESUME);
	if ((rd32(gUsb.mac, U3D_RXQCSR(kEpBulkOut)) & QMU_Q_ACTIVE) == 0U) {
		wr32(gUsb.mac, U3D_RXQCSR(kEpBulkOut), QMU_Q_RESUME);
	}
}

int stopDataEndpoints()
{
	int err = txStop();
	err |= rxStop();
	return err;
}

void configEp(unsigned epnum, bool isIn, unsigned type, unsigned maxp,
              unsigned interval, unsigned fifo, unsigned segsz, unsigned slot)
{
	unsigned idx = epnum - 1U;
	if (isIn) {
		uint32_t csr0 = (maxp & 0x7FFU) | TX_DMAREQEN;
		uint32_t csr1 = ((type & 3U) << 4) | ((slot & 0x3FU) << 8);
		uint32_t csr2 = ((fifo >> 4) & 0x1FFFU) | ((segsz & 0xFU) << 16);
		if (type == TYPE_INT) {
			csr2 |= (interval & 0xFFU) << 24;
		}
		wr32(gUsb.mac, U3D_TX1CSR0 + idx * 0x10U, csr0);
		wr32(gUsb.mac, U3D_TX1CSR1 + idx * 0x10U, csr1);
		wr32(gUsb.mac, U3D_TX1CSR2 + idx * 0x10U, csr2);
	} else {
		uint32_t csr0 = (maxp & 0x7FFU) | RX_DMAREQEN;
		uint32_t csr1 = ((type & 3U) << 4) | ((slot & 0x3FU) << 8);
		uint32_t csr2 = ((fifo >> 4) & 0x1FFFU) | ((segsz & 0xFU) << 16);
		wr32(gUsb.mac, U3D_RX1CSR0 + idx * 0x10U, csr0);
		wr32(gUsb.mac, U3D_RX1CSR1 + idx * 0x10U, csr1);
		wr32(gUsb.mac, U3D_RX1CSR2 + idx * 0x10U, csr2);
	}
}

int configureAllEndpoints()
{
	uint32_t txBytes = rd32(gUsb.mac, U3D_CAP_EPNTXFFSZ);
	uint32_t rxBytes = rd32(gUsb.mac, U3D_CAP_EPNRXFFSZ);
	if (txBytes > 0x20000U || rxBytes > 0x20000U) {
		return -1;
	}
	uint32_t txUnits = txBytes / kFifoUnit;
	uint32_t rxUnits = rxBytes / kFifoUnit;
	uint32_t txBase = 0, rxBase = 0;
	if (!gUsb.u3Ip) {
		txUnits >>= 1;
		rxUnits = txUnits;
		txBase = kEp0MaxPkt;
		rxBase = txBase + txUnits * kFifoUnit;
	}
	if (txUnits < 3U || rxUnits < 2U) {
		return -1;
	}
	if (stopDataEndpoints() != 0) {
		return -1;
	}
	bool hs = linkIsHighSpeed();
	unsigned maxp = bulkMaxPkt(hs);
	unsigned intv = hs ? kHsNotifyIntv : kFsNotifyIntv;
	configEp(kEpIntIn, true, TYPE_INT, kNotifyMaxPkt, intv, txBase, 9U, 0U);
	configEp(kEpBulkOut, false, TYPE_BULK, maxp, 0U, rxBase, 9U, 1U);
	configEp(kEpBulkIn, true, TYPE_BULK, maxp, 0U, txBase + kFifoUnit, 9U, 1U);
	if (txStart() != 0 || rxStart() != 0) {
		(void)stopDataEndpoints();
		return -1;
	}
	__atomic_store_n(&gUsb.configured, 1U, __ATOMIC_RELEASE);
	gUsb.stage = 5U;
	return 0;
}

// ---------------------------------------------------------------------------
// EP0 Control Engine
// ---------------------------------------------------------------------------
void ep0Abort()
{
	gUsb.ep0State = EP0_SETUP;
	gUsb.ep0Ptr = nullptr;
	gUsb.ep0Len = 0;
	gUsb.ep0Sent = 0;
	gUsb.ep0Wait = 0;
	gUsb.ep0Zlp = false;
	gUsb.ep0TxArmed = false;
	gUsb.dtrPending = false;
}

void ep0Arm()
{
	uint32_t csr = rd32(gUsb.mac, U3D_EP0CSR) & EP0_W1C_BITS;
	csr &= ~(EP0_MAXPKTSZ_MSK | EP0_DPHTX | EP0_SENDSTALL);
	csr |= kEp0MaxPkt;
	wr32(gUsb.mac, U3D_EP0CSR, csr);
	wr32(gUsb.mac, U3D_EPIESR, EP0ISR | SETUPENDISR);
	ep0Abort();
}

void ep0FifoWrite(const uint8_t *src, unsigned len)
{
	unsigned i = 0;
	while (i + 4U <= len) {
		uint32_t w = static_cast<uint32_t>(src[i]) |
		             (static_cast<uint32_t>(src[i + 1U]) << 8) |
		             (static_cast<uint32_t>(src[i + 2U]) << 16) |
		             (static_cast<uint32_t>(src[i + 3U]) << 24);
		gUsb.mac[U3D_FIFO0 >> 2] = w;
		i += 4U;
	}
	if (len - i >= 2U) {
		wr16(gUsb.mac, U3D_FIFO0, static_cast<uint16_t>(src[i] | (src[i + 1U] << 8)));
		i += 2U;
	}
	if (i < len) {
		wr8(gUsb.mac, U3D_FIFO0, src[i]);
	}
}

void ep0FifoRead(uint8_t *dst, unsigned len)
{
	unsigned i = 0;
	while (i + 4U <= len) {
		uint32_t w = gUsb.mac[U3D_FIFO0 >> 2];
		dst[i] = static_cast<uint8_t>(w);
		dst[i + 1U] = static_cast<uint8_t>(w >> 8);
		dst[i + 2U] = static_cast<uint8_t>(w >> 16);
		dst[i + 3U] = static_cast<uint8_t>(w >> 24);
		i += 4U;
	}
	if (i < len) {
		uint32_t w = rd32(gUsb.mac, U3D_FIFO0);
		for (unsigned j = 0; i + j < len; ++j) {
			dst[i + j] = static_cast<uint8_t>(w >> (8U * j));
		}
	}
}

void ep0StartStatus(uint32_t csr)
{
	gUsb.ep0Wait = 0;
	gUsb.ep0State = EP0_STATUS;
	wr32(gUsb.mac, U3D_EP0CSR, csr | EP0_DATAEND);
}

void ep0Status()
{
	uint32_t csr = rd32(gUsb.mac, U3D_EP0CSR) & EP0_W1C_BITS;
	ep0StartStatus(csr | EP0_SETUPPKTRDY);
}

void ep0Stall(uint32_t pktrdy)
{
	uint32_t csr = rd32(gUsb.mac, U3D_EP0CSR) & EP0_W1C_BITS;
	wr32(gUsb.mac, U3D_EP0CSR, csr | EP0_SENDSTALL | pktrdy);
	ep0Abort();
}

void ep0PollTx()
{
	if (gUsb.ep0State != EP0_TX) {
		return;
	}
	uint32_t csr = rd32(gUsb.mac, U3D_EP0CSR);
	if (csr & (EP0_TXPKTRDY | EP0_FIFOFULL)) {
		return;
	}
	unsigned n = gUsb.ep0Len - gUsb.ep0Sent;
	if (n > kEp0MaxPkt) {
		n = kEp0MaxPkt;
	}
	if (n > 0U) {
		ep0FifoWrite(gUsb.ep0Ptr + gUsb.ep0Sent, n);
	}
	gUsb.ep0Sent += n;
	gUsb.ep0Wait = 0;
	if (n < kEp0MaxPkt || (gUsb.ep0Sent == gUsb.ep0Len && !gUsb.ep0Zlp)) {
		gUsb.ep0State = EP0_TX_END;
	}
	csr = rd32(gUsb.mac, U3D_EP0CSR) & EP0_W1C_BITS;
	wr32(gUsb.mac, U3D_EP0CSR, csr | EP0_TXPKTRDY);
	gUsb.ep0TxArmed = (rd32(gUsb.mac, U3D_EP0CSR) & EP0_FIFOFULL) != 0U;
}

void ep0Send(const uint8_t *data, unsigned len, unsigned wLength)
{
	if (!data) {
		len = 0;
	}
	if (len > wLength) {
		len = wLength;
	}
	gUsb.ep0Ptr = data;
	gUsb.ep0Len = len;
	gUsb.ep0Sent = 0;
	gUsb.ep0State = EP0_TX;
	gUsb.ep0Wait = 0;
	gUsb.ep0Zlp = (len < wLength) && ((len % kEp0MaxPkt) == 0U);
	ep0PollTx();
}

const uint8_t *buildConfigDesc(unsigned type, unsigned *outLen)
{
	static uint8_t cfg[kConfigDescLen];
	memcpy(cfg, kConfigDesc, kConfigDescLen);
	cfg[1] = static_cast<uint8_t>(type);
	bool hs = linkIsHighSpeed();
	if (type == USB_DT_OTHER_SPEED_CONFIG) {
		hs = !hs;
	}
	if (hs) {
		for (unsigned i = 0; i + 1U < kConfigDescLen; i += cfg[i]) {
			if (cfg[i] < 2U || cfg[i] > kConfigDescLen - i) {
				break;
			}
			if (cfg[i + 1U] == USB_DT_ENDPOINT && cfg[i] >= 7U) {
				unsigned xfer = cfg[i + 3U] & 3U;
				if (xfer == 2U) {
					cfg[i + 4U] = kHsBulkMaxPkt & 0xFFU;
					cfg[i + 5U] = kHsBulkMaxPkt >> 8;
				} else if (xfer == 3U) {
					cfg[i + 6U] = kHsNotifyIntv;
				}
			}
		}
	}
	*outLen = kConfigDescLen;
	return cfg;
}

void handleGetDescriptor(uint16_t wValue, uint16_t wLength)
{
	unsigned type = (wValue >> 8) & 0xFFU;
	unsigned idx = wValue & 0xFFU;
	const uint8_t *data = nullptr;
	unsigned len = 0;

	switch (type) {
	case USB_DT_DEVICE:
		data = kDeviceDesc;
		len = sizeof(kDeviceDesc);
		break;
	case USB_DT_CONFIG:
	case USB_DT_OTHER_SPEED_CONFIG:
		if (idx != 0U || (type == USB_DT_OTHER_SPEED_CONFIG && !gUsb.highSpeedPolicy)) {
			ep0Stall(0);
			return;
		}
		data = buildConfigDesc(type, &len);
		break;
	case USB_DT_DEVICE_QUALIFIER:
		if (gUsb.highSpeedPolicy && idx == 0U) {
			data = kQualifierDesc;
			len = sizeof(kQualifierDesc);
		}
		break;
	case USB_DT_STRING:
		if (idx == 0U) {
			data = kLangDesc;
			len = sizeof(kLangDesc);
		} else if (idx == 1U) {
			data = makeStringDesc("MediaTek", &len);
		} else if (idx == 2U) {
			data = makeStringDesc("UniXNU PJH110 Serial", &len);
		} else if (idx == 3U) {
			data = makeStringDesc("PJH110-MT6896", &len);
		}
		break;
	default:
		break;
	}
	if (!data) {
		ep0Stall(0);
		return;
	}
	ep0Send(data, len, wLength);
}

void handleSetup(const uint8_t *s)
{
	uint8_t bmReq = s[0];
	uint8_t bReq = s[1];
	uint16_t wVal = static_cast<uint16_t>(s[2] | (s[3] << 8));
	uint16_t wIdx = static_cast<uint16_t>(s[4] | (s[5] << 8));
	uint16_t wLen = static_cast<uint16_t>(s[6] | (s[7] << 8));
	uint32_t csr = rd32(gUsb.mac, U3D_EP0CSR) & EP0_W1C_BITS;

	if (wLen > 0U) {
		uint32_t dir = (bmReq & 0x80U) ? EP0_DPHTX : 0U;
		wr32(gUsb.mac, U3D_EP0CSR, (csr & ~EP0_DPHTX) | EP0_SETUPPKTRDY | dir);
	}

	if ((bmReq & 0x60U) == 0x00U) { // Standard
		switch (bReq) {
		case USB_REQ_GET_DESCRIPTOR:
			if (wLen == 0U) {
				ep0Status();
			} else {
				handleGetDescriptor(wVal, wLen);
			}
			return;
		case USB_REQ_SET_ADDRESS:
			if (bmReq != 0U || wIdx != 0U || wLen != 0U || wVal > 127U) {
				ep0Stall(wLen ? 0U : EP0_SETUPPKTRDY);
				return;
			}
			{
				uint32_t conf = rd32(gUsb.mac, U3D_DEVICE_CONF);
				conf &= ~(0x7FU << 24);
				conf |= (static_cast<uint32_t>(wVal & 0x7FU) << 24);
				wr32(gUsb.mac, U3D_DEVICE_CONF, conf);
			}
			ep0Status();
			return;
		case USB_REQ_SET_CONFIGURATION:
			if (bmReq != 0U || wIdx != 0U || wLen != 0U || wVal > 1U) {
				ep0Stall(wLen ? 0U : EP0_SETUPPKTRDY);
				return;
			}
			if ((wVal == 1U && configureAllEndpoints() != 0) ||
			    (wVal == 0U && stopDataEndpoints() != 0)) {
				ep0Stall(EP0_SETUPPKTRDY);
				return;
			}
			ep0Status();
			return;
		case USB_REQ_GET_CONFIGURATION: {
			static const uint8_t cfgVals[2] = { 0, 1 };
			ep0Send(&cfgVals[gUsb.configured ? 1 : 0], 1, wLen);
			return;
		}
		case USB_REQ_GET_STATUS: {
			static const uint8_t zero[2] = { 0, 0 };
			ep0Send(zero, 2, wLen);
			return;
		}
		case USB_REQ_SET_FEATURE:
		case USB_REQ_CLEAR_FEATURE:
		case USB_REQ_SET_INTERFACE:
			ep0Status();
			return;
		case USB_REQ_GET_INTERFACE: {
			static const uint8_t zero = 0;
			ep0Send(&zero, 1, wLen);
			return;
		}
		default:
			break;
		}
	}

	// CDC Class Requests on Interface 0
	if ((bmReq & 0x60U) == 0x20U && (bmReq & 0x1FU) == 0x01U && wIdx == 0U) {
		switch (bReq) {
		case 0x20: // SET_LINE_CODING
			if (bmReq != 0x21U || wVal != 0U || wLen != 7U) {
				ep0Stall(wLen ? 0U : EP0_SETUPPKTRDY);
				return;
			}
			gUsb.ep0State = EP0_RX;
			gUsb.ep0Len = 7U;
			gUsb.ep0Sent = 0;
			return;
		case 0x21: // GET_LINE_CODING
			if (bmReq != 0xA1U || wVal != 0U || wLen == 0U) {
				ep0Stall(wLen ? 0U : EP0_SETUPPKTRDY);
				return;
			}
			ep0Send(gUsb.lineCoding, 7U, wLen);
			return;
		case 0x22: // SET_CONTROL_LINE_STATE
		case 0x23: // SEND_BREAK
			if (bmReq != 0x21U || wLen != 0U) {
				ep0Stall(wLen ? 0U : EP0_SETUPPKTRDY);
				return;
			}
			if (bReq == 0x22) {
				gUsb.pendingDtr = wVal & 1U;
				gUsb.dtrPending = true;
			} else if (bReq == 0x23 && wVal != 0U) {
				__atomic_store_n(&gUsb.rebootReq, 1U, __ATOMIC_RELEASE);
			}
			ep0Status();
			return;
		default:
			break;
		}
	}

	ep0Stall(wLen ? 0U : EP0_SETUPPKTRDY);
}

void ep0PollRx()
{
	uint32_t csr = rd32(gUsb.mac, U3D_EP0CSR);
	if (gUsb.ep0State != EP0_RX || (csr & EP0_RXPKTRDY) == 0U) {
		return;
	}
	uint32_t count = rd32(gUsb.mac, U3D_RXCOUNT0);
	if (count > gUsb.ep0Len - gUsb.ep0Sent) {
		count = gUsb.ep0Len - gUsb.ep0Sent;
	}
	ep0FifoRead(gUsb.ep0Buf + gUsb.ep0Sent, count);
	gUsb.ep0Sent += count;

	csr &= EP0_W1C_BITS & ~EP0_DPHTX;
	csr |= EP0_RXPKTRDY;
	if (count < kEp0MaxPkt || gUsb.ep0Sent >= gUsb.ep0Len) {
		if (gUsb.ep0Sent >= 7U) {
			memcpy(gUsb.lineCoding, gUsb.ep0Buf, 7U);
			gUsb.lineCodingValid = true;
			uint32_t baud = static_cast<uint32_t>(gUsb.lineCoding[0]) |
			                (static_cast<uint32_t>(gUsb.lineCoding[1]) << 8) |
			                (static_cast<uint32_t>(gUsb.lineCoding[2]) << 16) |
			                (static_cast<uint32_t>(gUsb.lineCoding[3]) << 24);
			if (baud == 1200U) {
				__atomic_store_n(&gUsb.rebootReq, 1U, __ATOMIC_RELEASE);
			}
		}
		ep0StartStatus(csr);
		return;
	}
	wr32(gUsb.mac, U3D_EP0CSR, csr);
}

void ep0Poll()
{
	uint32_t events = rd32(gUsb.mac, U3D_EPISR) & rd32(gUsb.mac, U3D_EPIER);
	events &= EP0ISR | SETUPENDISR;
	if (events) {
		wr32(gUsb.mac, U3D_EPISR, events);
	}
	uint32_t csr = rd32(gUsb.mac, U3D_EP0CSR);
	if (gUsb.ep0State == EP0_STATUS && (events & SETUPENDISR) == 0U &&
	    (csr & (EP0_DATAEND | EP0_SENTSTALL)) == 0U) {
		if (gUsb.dtrPending) {
			__atomic_store_n(&gUsb.dtr, gUsb.pendingDtr, __ATOMIC_RELEASE);
			if (gUsb.pendingDtr != 0U) {
				gUsb.stage = 6U;
			}
		}
		ep0Abort();
	}

	if ((events & SETUPENDISR) || ((csr & EP0_SETUPPKTRDY) && gUsb.ep0State != EP0_SETUP)) {
		ep0Abort();
	}
	if (csr & EP0_SENTSTALL) {
		uint32_t c = (csr & EP0_W1C_BITS & ~EP0_SENDSTALL) | EP0_SENTSTALL;
		wr32(gUsb.mac, U3D_EP0CSR, c);
		ep0Abort();
		csr = rd32(gUsb.mac, U3D_EP0CSR);
	}

	bool drained = gUsb.ep0TxArmed && ((csr & (EP0_TXPKTRDY | EP0_FIFOFULL)) == 0U);
	if (gUsb.ep0State == EP0_TX) {
		if ((events & EP0ISR) || drained) {
			ep0PollTx();
		}
		return;
	}
	if (gUsb.ep0State == EP0_TX_END) {
		if ((events & EP0ISR) == 0U && !drained) {
			++gUsb.ep0Wait;
			return;
		}
		ep0StartStatus(csr & EP0_W1C_BITS & ~EP0_TXPKTRDY);
		return;
	}
	if (gUsb.ep0State == EP0_STATUS) {
		++gUsb.ep0Wait;
		return;
	}
	if (gUsb.ep0State == EP0_RX) {
		ep0PollRx();
		return;
	}

	if (csr & EP0_SETUPPKTRDY) {
		unsigned count = rd32(gUsb.mac, U3D_RXCOUNT0);
		if (count != 8U) {
			return;
		}
		uint8_t setup[8];
		ep0FifoRead(setup, 8U);
		ep0Abort();
		__atomic_fetch_add(&gUsb.setupCount, 1U, __ATOMIC_RELAXED);
		handleSetup(setup);
	}
}

void pollLink()
{
	uint32_t intr = rd32(gUsb.mac, U3D_COMMON_USB_INTR);
	uint32_t link = rd32(gUsb.mac, U3D_DEV_LINK_INTR);
	uint32_t conf = rd32(gUsb.mac, U3D_DEVICE_CONF);
	if (link) {
		wr32(gUsb.mac, U3D_DEV_LINK_INTR, link);
	}
	if (intr) {
		wr32(gUsb.mac, U3D_COMMON_USB_INTR, intr);
	}
	if (intr & 0x4U) { // RESET_INTR
		__atomic_fetch_add(&gUsb.resetCount, 1U, __ATOMIC_RELAXED);
		(void)stopDataEndpoints();
		__atomic_store_n(&gRxHead, 0U, __ATOMIC_RELEASE);
		__atomic_store_n(&gRxTail, 0U, __ATOMIC_RELEASE);
		gShellLineLen = 0;
		gShellBannerSent = false;
		wr32(gUsb.mac, U3D_DEVICE_CONF, conf & ~(0x7FU << 24));
		wr32(gUsb.mac, U3D_EPISR, EP0ISR | SETUPENDISR);
		gUsb.lineCodingValid = false;
		ep0Arm();
		gUsb.stage = 4U;
	}
}

// ---------------------------------------------------------------------------
// Hardware Initialization (verified MT6896 MTU3 + T-PHY v2 + GICv3 mask)
// ---------------------------------------------------------------------------
bool maskUsbGicSpi()
{
	IODeviceMemory *gicMem = IODeviceMemory::withRange(kGicdPa, kGicdSz);
	IOMemoryMap *gicMap = gicMem ? gicMem->map() : nullptr;
	if (!gicMap) {
		OSSafeReleaseNULL(gicMem);
		return false;
	}
	volatile uint32_t *gicd = reinterpret_cast<volatile uint32_t *>(gicMap->getVirtualAddress());
	uint32_t regIdx = kUsbGicIntId / 32U; // 5
	uint32_t bit = 1U << (kUsbGicIntId % 32U); // bit 0
	wr32(gicd, 0x0180U + regIdx * 4U, bit); // GICD_ICENABLER[5]
	wr32(gicd, 0x0280U + regIdx * 4U, bit); // GICD_ICPENDR[5]
	uint32_t enabled = rd32(gicd, 0x0100U + regIdx * 4U) & bit; // GICD_ISENABLER[5]
	OSSafeReleaseNULL(gicMap);
	OSSafeReleaseNULL(gicMem);
	return enabled == 0U;
}

void phyHsSlewCal()
{
	wr32(gUsb.phy, PHY_USBPHYACR5, rd32(gUsb.phy, PHY_USBPHYACR5) | PHY_PA5_HSTX_SRCAL_EN);
	IODelay(1);
	wr32(gUsb.phy, PHY_U2FREQ_FMMONR1, rd32(gUsb.phy, PHY_U2FREQ_FMMONR1) | PHY_FM_FRCK_EN);

	uint32_t tmp = rd32(gUsb.phy, PHY_U2FREQ_FMCR0);
	tmp &= ~(0xFFFFFFU | (3U << 26));
	tmp |= 1024U;
	wr32(gUsb.phy, PHY_U2FREQ_FMCR0, tmp);
	wr32(gUsb.phy, PHY_U2FREQ_FMCR0, tmp | PHY_FM_FREQDET_EN);

	unsigned spin = 0;
	for (; spin < 200U; ++spin) {
		if (rd32(gUsb.phy, PHY_U2FREQ_FMMONR1) & PHY_FM_VALID) {
			break;
		}
		IODelay(1);
	}
	uint32_t fmOut = (spin < 200U) ? rd32(gUsb.phy, PHY_U2FREQ_VALUE) : 0U;
	wr32(gUsb.phy, PHY_U2FREQ_FMCR0, rd32(gUsb.phy, PHY_U2FREQ_FMCR0) & ~PHY_FM_FREQDET_EN);
	wr32(gUsb.phy, PHY_U2FREQ_FMMONR1, rd32(gUsb.phy, PHY_U2FREQ_FMMONR1) & ~PHY_FM_FRCK_EN);

	uint32_t calib = 4U;
	if (fmOut > 0U) {
		uint32_t v = (26U * 28U * 1024U) / fmOut;
		calib = (v + 500U) / 1000U;
		if (calib > 7U) {
			calib = 7U;
		}
	}
	tmp = rd32(gUsb.phy, PHY_USBPHYACR5);
	tmp &= ~(PHY_PA5_HSTX_SRCTRL | PHY_PA5_HSTX_SRCAL_EN);
	tmp |= (calib << 12);
	wr32(gUsb.phy, PHY_USBPHYACR5, tmp);
}

bool usbHwStart()
{
	gUsb.connected = false;
	clrBits(gUsb.mac, U3D_POWER_MANAGEMENT, 1U << 6); // disconnect
	clrBits(gUsb.mac, U3D_USB3_CONFIG, 1U);

	// IPPC device soft reset
	setBits(gUsb.ippc, IPPC_DEV_RST_CTRL, IPPC_DEV_SW_RST);
	IODelay(5);
	clrBits(gUsb.ippc, IPPC_DEV_RST_CTRL, IPPC_DEV_SW_RST);

	// Power/enable U2 device port in peripheral mode
	clrBits(gUsb.ippc, IPPC_PW_CTRL2, IPPC_DEV_PDN);
	clrBits(gUsb.ippc, IPPC_U2_CTRL0, IPPC_U2_DIS | IPPC_U2_PDN | IPPC_U2_HOST);
	setBits(gUsb.ippc, IPPC_U2_CTRL0, IPPC_U2_OTG_SEL | IPPC_U2_FORCE_IDDIG | IPPC_U2_RG_IDDIG);

	// USB2 T-PHY v2 init
	uint32_t dtm0 = rd32(gUsb.phy, PHY_U2PHYDTM0) & ~PHY_DTM0_CLEAR_MASK;
	wr32(gUsb.phy, PHY_U2PHYDTM0, dtm0);
	wr32(gUsb.phy, PHY_U2PHYDTM1, rd32(gUsb.phy, PHY_U2PHYDTM1) & ~(1U << 16));
	uint32_t acr0 = rd32(gUsb.phy, PHY_USBPHYACR0);
	acr0 &= ~(3U << 6);
	acr0 |= (1U << 5) | (1U << 15);
	wr32(gUsb.phy, PHY_USBPHYACR0, acr0);
	wr32(gUsb.phy, PHY_USBPHYACR5, rd32(gUsb.phy, PHY_USBPHYACR5) & ~(1U << 11));
	wr32(gUsb.phy, PHY_U2PHYACR4, rd32(gUsb.phy, PHY_U2PHYACR4) & ~0x300U);
	uint32_t acr1 = rd32(gUsb.phy, PHY_USBPHYACR1);
	acr1 &= ~((0x7U << 12) | (0x7U << 8));
	acr1 |= (3U << 12) | (3U << 8);
	wr32(gUsb.phy, PHY_USBPHYACR1, acr1);
	uint32_t acr6 = rd32(gUsb.phy, PHY_USBPHYACR6);
	acr6 &= ~((1U << 23) | 0xFFU);
	acr6 |= (0xBU << 4) | 2U;
	wr32(gUsb.phy, PHY_USBPHYACR6, acr6);
	uint32_t dtm1 = rd32(gUsb.phy, PHY_U2PHYDTM1);
	dtm1 |= PHY_DTM1_FORCE_IDDIG | PHY_DTM1_RG_IDDIG | PHY_DTM1_VBUSVALID | PHY_DTM1_AVALID;
	dtm1 &= ~PHY_DTM1_SESSEND;
	wr32(gUsb.phy, PHY_U2PHYDTM1, dtm1);
	wr32(gUsb.phy, PHY_USBPHYACR6, rd32(gUsb.phy, PHY_USBPHYACR6) | (1U << 20));

	// Wait for IPPC USB clocks
	unsigned retry = 0;
	for (; retry < 1000U; ++retry) {
		uint32_t s1 = rd32(gUsb.ippc, IPPC_PW_STS1);
		uint32_t s2 = rd32(gUsb.ippc, IPPC_PW_STS2);
		if (s1 != UINT32_MAX && s2 != UINT32_MAX &&
		    (s1 & IPPC_STS1_USB_CLOCKS) == IPPC_STS1_USB_CLOCKS &&
		    (s2 & IPPC_STS2_USB2_MAC)) {
			break;
		}
		IODelay(100);
	}
	if (retry == 1000U) {
		gUsb.stage = 12U;
		return false;
	}

	phyHsSlewCal();

	// MAC clean init
	wr32(gUsb.mac, U3D_LV1IECR, ~0U);
	wr32(gUsb.mac, U3D_EPIECR, ~0U);
	wr32(gUsb.mac, U3D_EPISR, ~0U);
	wr32(gUsb.mac, U3D_COMMON_USB_INTR, ~0U);
	wr32(gUsb.mac, U3D_DEV_LINK_INTR, ~0U);
	wr32(gUsb.mac, U3D_QISAR0, ~0U);
	wr32(gUsb.mac, U3D_DEVICE_CONF, 0U);

	gUsb.hwVersion = (rd32(gUsb.ippc, IPPC_HW_SUB_ID) >> 16) & 0xFFFFU;
	gUsb.epinfo = rd32(gUsb.mac, U3D_CAP_EPINFO);
	gUsb.gen2cp = gUsb.hwVersion >= 0x1003U;
	gUsb.u3Ip = (rd32(gUsb.ippc, IPPC_DEV_CAP) & 0xFFU) != 0U;
	if (gUsb.gen2cp) {
		wr32(gUsb.mac, U3D_QFCR, ~0U);
	}

	clrBits(gUsb.mac, U3D_MISC_CTRL, MISC_VBUS_ON | MISC_VBUS_FRC_EN);
	clrBits(gUsb.mac, U3D_USB3_CONFIG, 1U);
	if (gUsb.highSpeedPolicy) {
		setBits(gUsb.mac, U3D_POWER_MANAGEMENT, 1U << 5); // HS_ENABLE
	} else {
		clrBits(gUsb.mac, U3D_POWER_MANAGEMENT, 1U << 5);
	}
	wr32(gUsb.mac, U3D_USB2_TEST_MODE, 0U);
	clrBits(gUsb.mac, U3D_LINK_RESET_INFO, 0xF0000U);
	setBits(gUsb.mac, U3D_POWER_MANAGEMENT, 1U << 10);

	ep0Arm();

	// Force VBUS valid
	clrBits(gUsb.ippc, IPPC_U2_CTRL0, IPPC_U2_OTG_SEL);
	setBits(gUsb.mac, U3D_MISC_CTRL, MISC_VBUS_FRC_EN | MISC_VBUS_ON);

	if (!maskUsbGicSpi()) {
		gUsb.stage = 13U;
		return false;
	}

	// Enable completion status for polling (GIC SPI 160 stays masked)
	wr32(gUsb.mac, U3D_LV1IESR, kPollLv1Mask);
	wr32(gUsb.mac, U3D_COMMON_USB_INTR_ENABLE, 7U);
	wr32(gUsb.mac, U3D_DEV_LINK_INTR_ENABLE, 1U);

	// Soft-connect D+ pullup
	setBits(gUsb.mac, U3D_POWER_MANAGEMENT, (1U << 6) | (1U << 0));
	gUsb.connected = true;
	gUsb.stage = 3U;
	IOLog("MtkUsb: MTU3 CDC-ACM online (ver=0x%x u3=%u hs=%u dmaPa=0x%llx)\n",
	      gUsb.hwVersion, gUsb.u3Ip ? 1U : 0U, gUsb.highSpeedPolicy ? 1U : 0U,
	      static_cast<unsigned long long>(gUsb.dmaPa));
	return true;
}

// ---------------------------------------------------------------------------
// Interactive Serial Console Commands
// ---------------------------------------------------------------------------
void cmdStatus()
{
	char buf[384];
	uint32_t cancel = __atomic_load_n(&mtk_autoreset_cancel, __ATOMIC_RELAXED);
	uint32_t rem = __atomic_load_n(&mtk_autoreset_remaining, __ATOMIC_RELAXED);
	uint32_t elap = __atomic_load_n(&mtk_autoreset_elapsed, __ATOMIC_RELAXED);

	snprintf(buf, sizeof(buf),
	         "=== UniXNU PJH110 (MT6896) Status (t=%us, autoreset=%s %us) ===\n"
	         "CPUFREQ: est=[%u/%u/%u/%u]MHz req=[%u/%u/%u]kHz\n"
	         "TLBI:    mask=0x%x 0toN=%llu Nto0=%llu lazy=%llu to=%llu\n"
	         "DISPLAY: stage=%u swaps=%u rej=%u xfers=%u frames=%u clients=%u vsync=%uHz aks=%u/%u\n",
	         elap, cancel ? "OFF" : "ON", rem,
	         __atomic_load_n(&mt6896_cpufreq_est_mhz[0], __ATOMIC_RELAXED),
	         __atomic_load_n(&mt6896_cpufreq_est_mhz[1], __ATOMIC_RELAXED),
	         __atomic_load_n(&mt6896_cpufreq_est_mhz[2], __ATOMIC_RELAXED),
	         __atomic_load_n(&mt6896_cpufreq_est_mhz[3], __ATOMIC_RELAXED),
	         __atomic_load_n(&mt6896_cpufreq_req_khz[0], __ATOMIC_RELAXED),
	         __atomic_load_n(&mt6896_cpufreq_req_khz[1], __ATOMIC_RELAXED),
	         __atomic_load_n(&mt6896_cpufreq_req_khz[2], __ATOMIC_RELAXED),
	         __atomic_load_n(&mt6896_tlbi_online_mask, __ATOMIC_RELAXED),
	         static_cast<unsigned long long>(__atomic_load_n(&mt6896_tlbi_flushes_0toN, __ATOMIC_RELAXED)),
	         static_cast<unsigned long long>(__atomic_load_n(&mt6896_tlbi_flushes_Nto0, __ATOMIC_RELAXED)),
	         static_cast<unsigned long long>(__atomic_load_n(&mt6896_tlbi_lazy_skips, __ATOMIC_RELAXED)),
	         static_cast<unsigned long long>(__atomic_load_n(&mt6896_tlbi_timeouts, __ATOMIC_RELAXED)),
	         __atomic_load_n(&native_legacy_stage, __ATOMIC_RELAXED),
	         __atomic_load_n(&native_legacy_swap_accepted_count, __ATOMIC_RELAXED),
	         __atomic_load_n(&native_legacy_swap_rejected_count, __ATOMIC_RELAXED),
	         __atomic_load_n(&native_legacy_transfer_calls, __ATOMIC_RELAXED),
	         __atomic_load_n(&native_legacy_frame_count, __ATOMIC_RELAXED),
	         __atomic_load_n(&native_legacy_client_calls, __ATOMIC_RELAXED),
	         __atomic_load_n(&native_legacy_vsync_hz, __ATOMIC_RELAXED),
	         __atomic_load_n(&native_aks_opens, __ATOMIC_RELAXED),
	         __atomic_load_n(&native_aks_calls, __ATOMIC_RELAXED));
	shellPuts(buf);

	buf[0] = '\0';
	pjh110_input_pstore_summary(buf, sizeof(buf));
	shellPuts(buf);

	snprintf(buf, sizeof(buf),
	         "USB:     st=%u cfg=%u dtr=%u spd=%u setup=%u rst=%u tx=%u(err=%u) rx=%uB(err=%u)\n",
	         gUsb.stage,
	         __atomic_load_n(&gUsb.configured, __ATOMIC_RELAXED),
	         __atomic_load_n(&gUsb.dtr, __ATOMIC_RELAXED),
	         __atomic_load_n(&gUsb.speed, __ATOMIC_RELAXED),
	         __atomic_load_n(&gUsb.setupCount, __ATOMIC_RELAXED),
	         __atomic_load_n(&gUsb.resetCount, __ATOMIC_RELAXED),
	         __atomic_load_n(&gUsb.txPackets, __ATOMIC_RELAXED),
	         __atomic_load_n(&gUsb.txErrors, __ATOMIC_RELAXED),
	         __atomic_load_n(&gUsb.rxBytes, __ATOMIC_RELAXED),
	         __atomic_load_n(&gUsb.rxErrors, __ATOMIC_RELAXED));
	shellPuts(buf);
}

void cmdPs()
{
	char line[96];
	unsigned count = 0;
	for (int pid = 0; pid <= 1024; ++pid) {
		char name[48];
		name[0] = '\0';
		proc_name(pid, name, static_cast<int>(sizeof(name)));
		if (name[0] == '\0') {
			continue;
		}
		++count;
		snprintf(line, sizeof(line), "%5d  %s\n", pid, name);
		shellPuts(line);
	}
	snprintf(line, sizeof(line), "Total: %u processes\n", count);
	shellPuts(line);
}

void cmdReboot()
{
	shellPuts("Rebooting to ColorOS via PSCI SYSTEM_RESET...\n");
	const char *note = "\n*** MT6896 USB REBOOT: user requested PSCI reset\n";
	for (const char *p = note; *p != '\0'; ++p) {
		mt6896_pstore_putc(*p);
	}
	IOSleep(150);
	register uint64_t x0 __asm__ ("x0") = 0x84000009ULL;
	__asm__ volatile ("smc #0" : "+r"(x0) :: "x1", "x2", "x3", "x4", "x5", "x6", "x7",
	                  "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	for (;;) {
		__asm__ volatile ("wfe");
	}
}

void handleShellCommand(const char *cmd)
{
	while (*cmd == ' ' || *cmd == '\t') {
		++cmd;
	}
	if (*cmd == '\0') {
		shellPuts("pjh110> ");
		return;
	}
	if (strcmp(cmd, "help") == 0 || strcmp(cmd, "?") == 0) {
		shellPuts(
		    "UniXNU PJH110 USB Serial Commands:\n"
		    "  status        - show CPUFREQ, TLBI, DISPLAY, INPUT, USB telemetry\n"
		    "  ps            - list running processes\n"
		    "  log / dmesg   - replay kernel/pstore console ring from start\n"
		    "  stay          - cancel auto-reset countdown (keep iPadOS running)\n"
		    "  timer <sec>   - set auto-reset countdown in seconds (0 = cancel)\n"
		    "  quiet         - pause live log streaming\n"
		    "  verbose       - resume live log streaming\n"
		    "  reboot        - reboot immediately back to ColorOS\n");
	} else if (strcmp(cmd, "status") == 0) {
		cmdStatus();
	} else if (strcmp(cmd, "ps") == 0) {
		cmdPs();
	} else if (strcmp(cmd, "log") == 0 || strcmp(cmd, "dmesg") == 0) {
		gUsb.logPos = 0;
		gShellQuiet = false;
		shellPuts("--- Replaying console ring ---\n");
	} else if (strcmp(cmd, "stay") == 0) {
		__atomic_store_n(&mtk_autoreset_cancel, 1U, __ATOMIC_RELEASE);
		__atomic_store_n(&mtk_autoreset_remaining, 0U, __ATOMIC_RELEASE);
		shellPuts("Auto-reset CANCELLED. Type 'reboot' anytime to return to ColorOS.\n");
	} else if (strncmp(cmd, "timer ", 6) == 0) {
		uint32_t sec = 0;
		for (const char *p = cmd + 6; *p >= '0' && *p <= '9'; ++p) {
			sec = sec * 10U + static_cast<uint32_t>(*p - '0');
		}
		if (sec == 0U) {
			__atomic_store_n(&mtk_autoreset_cancel, 1U, __ATOMIC_RELEASE);
			__atomic_store_n(&mtk_autoreset_remaining, 0U, __ATOMIC_RELEASE);
			shellPuts("Auto-reset disabled.\n");
		} else {
			__atomic_store_n(&mtk_autoreset_remaining, sec, __ATOMIC_RELEASE);
			__atomic_store_n(&mtk_autoreset_cancel, 0U, __ATOMIC_RELEASE);
			char msg[64];
			snprintf(msg, sizeof(msg), "Auto-reset set to %u seconds.\n", sec);
			shellPuts(msg);
		}
	} else if (strcmp(cmd, "quiet") == 0) {
		gShellQuiet = true;
		shellPuts("Live log streaming paused (type 'verbose' to resume).\n");
	} else if (strcmp(cmd, "verbose") == 0) {
		gShellQuiet = false;
		shellPuts("Live log streaming resumed.\n");
	} else if (strcmp(cmd, "reboot") == 0 || strcmp(cmd, "coloros") == 0) {
		cmdReboot();
	} else {
		shellPuts("Unknown command (try 'help', 'status', 'ps', 'stay', 'reboot')\n");
	}
	shellPuts("pjh110> ");
}

void shellPollRx()
{
	uint8_t ch = 0;
	while (rxRingGet(&ch)) {
		if (ch == '\r' || ch == '\n') {
			shellPuts("\n");
			gShellLine[gShellLineLen] = '\0';
			handleShellCommand(gShellLine);
			gShellLineLen = 0;
		} else if (ch == 0x7F || ch == 0x08) {
			if (gShellLineLen > 0U) {
				--gShellLineLen;
				shellTxPutBytes("\b \b", 3U);
			}
		} else if (ch == 0x03) { // Ctrl-C
			gShellLineLen = 0;
			shellPuts("^C\npjh110> ");
		} else if (ch >= 0x20 && ch < 0x7F && gShellLineLen + 1U < sizeof(gShellLine)) {
			gShellLine[gShellLineLen++] = static_cast<char>(ch);
			char echo = static_cast<char>(ch);
			shellTxPutBytes(&echo, 1U);
		}
	}
}

// ---------------------------------------------------------------------------
// Kernel Worker Threads
// ---------------------------------------------------------------------------
void usbPollThread(void *, wait_result_t)
{
	if (!usbHwStart()) {
		IOLog("MtkUsb: hardware start failed (stage=%u)\n", gUsb.stage);
		return;
	}
	unsigned fastPolls = 0;
	uint32_t lastState = EP0_SETUP;
	uint32_t lastSetup = 0;

	for (;;) {
		IOLockLock(gUsb.lock);
		(void)rd32(gUsb.mac, U3D_LV1ISR);
		pollLink();
		ep0Poll();
		uint32_t curState = gUsb.ep0State;
		uint32_t curSetup = __atomic_load_n(&gUsb.setupCount, __ATOMIC_RELAXED);
		IOLockUnlock(gUsb.lock);

		if (curState != lastState || curSetup != lastSetup) {
			lastState = curState;
			lastSetup = curSetup;
			fastPolls = (curState == EP0_SETUP) ? 16U : 64U;
		}
		if (fastPolls > 0U) {
			--fastPolls;
			IODelay(125);
		} else {
			IOSleep(1);
		}
	}
}

void usbIoThread(void *, wait_result_t)
{
	char chunk[1024];
	for (;;) {
		if (__atomic_load_n(&gUsb.rebootReq, __ATOMIC_ACQUIRE) != 0U) {
			cmdReboot();
		}
		bool cfg = __atomic_load_n(&gUsb.configured, __ATOMIC_ACQUIRE) != 0U;
		bool dtr = __atomic_load_n(&gUsb.dtr, __ATOMIC_ACQUIRE) != 0U;

		if (cfg && dtr && !gShellBannerSent) {
			gShellBannerSent = true;
			shellPuts("\n=== UniXNU PJH110 (MT6896) USB CDC-ACM Console ===\n");
			shellPuts("Type 'help', 'status', 'ps', 'stay' (cancel autoreset), or 'reboot'.\n");
			shellPuts("pjh110> ");
		}

		if (cfg) {
			shellPollRx();
			IOLockLock(gUsb.lock);
			if (gUsb.configured) {
				rxPoll();
				txPoll();
				if (gUsb.txReady && !gUsb.txBusy) {
					uint32_t n = shellTxPeek(chunk, sizeof(chunk));
					if (n > 0U) {
						if (txQueue(reinterpret_cast<const uint8_t *>(chunk), n)) {
							shellTxConsume(n);
						}
					} else if (dtr && !gShellQuiet) {
						uint64_t nextPos = gUsb.logPos;
						uint32_t ln = consoleRingCopy(&nextPos, chunk, sizeof(chunk));
						if (ln > 0U && txQueue(reinterpret_cast<const uint8_t *>(chunk), ln)) {
							gUsb.logPos = nextPos;
						}
					} else if (gShellQuiet) {
						uint64_t total = __atomic_load_n(&gConsoleCommitted, __ATOMIC_ACQUIRE);
						gUsb.logPos = total;
					}
				}
			}
			IOLockUnlock(gUsb.lock);
		}
		IOSleep(cfg ? 2 : 10);
	}
}

} // namespace

extern "C" {

void pjh110_usb_console_putc(uint8_t c)
{
	uint64_t idx = __atomic_fetch_add(&gConsoleTotal, 1ULL, __ATOMIC_RELAXED);
	gConsoleRing[idx % kConsoleRingSize] = static_cast<char>(c);
	__atomic_store_n(&gConsoleCommitted, idx + 1ULL, __ATOMIC_RELEASE);
}

void pjh110_usb_pstore_summary(char *buf, size_t cap)
{
	if (!buf || cap == 0U) {
		return;
	}
	snprintf(buf, cap,
	         "*** MT6896 USB: st=%u cfg=%u dtr=%u spd=%u setup=%u rst=%u tx=%u/%u rx=%u/%u\n",
	         gUsb.stage,
	         __atomic_load_n(&gUsb.configured, __ATOMIC_RELAXED),
	         __atomic_load_n(&gUsb.dtr, __ATOMIC_RELAXED),
	         __atomic_load_n(&gUsb.speed, __ATOMIC_RELAXED),
	         __atomic_load_n(&gUsb.setupCount, __ATOMIC_RELAXED),
	         __atomic_load_n(&gUsb.resetCount, __ATOMIC_RELAXED),
	         __atomic_load_n(&gUsb.txPackets, __ATOMIC_RELAXED),
	         __atomic_load_n(&gUsb.txErrors, __ATOMIC_RELAXED),
	         __atomic_load_n(&gUsb.rxBytes, __ATOMIC_RELAXED),
	         __atomic_load_n(&gUsb.rxErrors, __ATOMIC_RELAXED));
}

void pjh110_usb_serial_probe_async(void)
{
	if (__atomic_exchange_n(&gUsbStarted, 1U, __ATOMIC_ACQ_REL) != 0U) {
		return;
	}
	unsigned mode = 1U;
	PE_parse_boot_argn("mtk-usb", &mode, sizeof(mode));
	if (mode == 0U) {
		gUsb.stage = 0U;
		return;
	}
	gUsb.highSpeedPolicy = (mode == 2U);
	gUsb.stage = 1U;

	gUsb.lock = IOLockAlloc();
	gUsb.mmioMem = IODeviceMemory::withRange(kUsbMmioPagePa, kUsbMmioPageSz);
	gUsb.mmioMap = gUsb.mmioMem ? gUsb.mmioMem->map() : nullptr;
	gUsb.phyMem = IODeviceMemory::withRange(kUsbPhyPa, kUsbPhySz);
	gUsb.phyMap = gUsb.phyMem ? gUsb.phyMem->map() : nullptr;
	if (!gUsb.lock || !gUsb.mmioMap || !gUsb.phyMap) {
		gUsb.stage = 10U;
		IOLog("MtkUsb: MMIO map failed\n");
		return;
	}
	uintptr_t pageVa = static_cast<uintptr_t>(gUsb.mmioMap->getVirtualAddress());
	gUsb.mac = reinterpret_cast<volatile uint32_t *>(pageVa + kUsbMacOff);
	gUsb.ippc = reinterpret_cast<volatile uint32_t *>(pageVa + kUsbIppcOff);
	gUsb.phy = reinterpret_cast<volatile uint32_t *>(gUsb.phyMap->getVirtualAddress());

	const IOOptionBits opts = static_cast<IOOptionBits>(kIODirectionInOut) |
	                          static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous);
	gUsb.dmaDesc = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, opts, kDmaSize, 4096U);
	if (!gUsb.dmaDesc) {
		gUsb.stage = 11U;
		IOLog("MtkUsb: DMA alloc failed\n");
		return;
	}
	IOByteCount segLen = 0;
	gUsb.dmaPa = gUsb.dmaDesc->getPhysicalSegment(0, &segLen);
	gUsb.dmaVa = static_cast<uint8_t *>(gUsb.dmaDesc->getBytesNoCopy());
	if (!gUsb.dmaPa || !gUsb.dmaVa || segLen < kDmaSize || gUsb.dmaPa >= (1ULL << 36)) {
		gUsb.stage = 11U;
		IOLog("MtkUsb: DMA invalid pa=0x%llx len=%lu\n",
		      static_cast<unsigned long long>(gUsb.dmaPa), static_cast<unsigned long>(segLen));
		return;
	}
	bzero(gUsb.dmaVa, kDmaSize);
	cacheClean(gUsb.dmaVa, kDmaSize);

	gUsb.txGpd   = reinterpret_cast<QmuGpd *>(gUsb.dmaVa + 0x0000U);
	gUsb.txGpdPa = gUsb.dmaPa + 0x0000U;
	gUsb.txBuf   = gUsb.dmaVa + 0x1000U;
	gUsb.txBufPa = gUsb.dmaPa + 0x1000U;
	gUsb.rxGpd   = reinterpret_cast<QmuGpd *>(gUsb.dmaVa + 0x3000U);
	gUsb.rxGpdPa = gUsb.dmaPa + 0x3000U;
	gUsb.rxBuf   = gUsb.dmaVa + 0x4000U;
	gUsb.rxBufPa = gUsb.dmaPa + 0x4000U;

	gUsb.stage = 2U;
	thread_t t1 = THREAD_NULL, t2 = THREAD_NULL;
	if (kernel_thread_start(usbPollThread, nullptr, &t1) == KERN_SUCCESS) {
		thread_deallocate(t1);
	}
	if (kernel_thread_start(usbIoThread, nullptr, &t2) == KERN_SUCCESS) {
		thread_deallocate(t2);
	}
}

} // extern "C"
