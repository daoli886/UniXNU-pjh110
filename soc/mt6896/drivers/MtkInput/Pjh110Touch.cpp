// SPDX-License-Identifier: BSD-2-Clause-Patent
// PJH110 (MT6896) FocalTech FT3683G touch driver over SPI2.
// Hardware sequence and register offsets are ported from the live-device
// verified YukinoXNU PJH110 xnu_touch.c:
//   power: MT6368 VMC 1.8 V (SPMI SID 5, vsel 0x1dad/0x0f index 4,
//          en 0x1ca4 bit0) + wl2868c LDO7 2.8 V on I2C3 (addr 0x2f,
//          0x09=0xa2, 0x0e|=0xc0), FT3683G reset byte on GPIO212.
//   SPI2 (0x11012000, mode 0, hardware CS0): FTS SPI-v2 read/write with
//          CRC16 (poly 0x8408, init 0xffff).
//   report: register 0x01, 23 bytes in one 32-byte FIFO packet, payload at
//          rx[7], count in payload[1], 6-byte records at payload[2+6*i];
//          x=((r0&0xf)<<8)|r1, y=((r2&0xf)<<8)|r3, lift event=1.
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/clock.h>
#include <kern/debug.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <IOKit/IOLib.h>
#include <stdint.h>
#include <string.h>
#include "Pjh110Input.h"

extern "C" vm_offset_t ml_io_map(vm_offset_t, vm_size_t);

#define SPI2_BASE     0x11012000UL
#define TOPCKGEN_BASE 0x10000000UL
#define PERAO_BASE    0x11036000UL
#define IOCFG_RM_BASE 0x11C20000UL
#define PIO_BASE      0x10005000UL

#define I2C3_BASE     0x11D02000UL
#define IIC_WRAP_BASE 0x11D07000UL
#define PMIF_BASE     0x1C804000UL

#define I2C3_GATE_BIT 2U
#define I2C3_SCL_PIN  129U
#define I2C3_SDA_PIN  130U
#define WL_ADDR       0x2FU
#define WL_RESET_PIN0 149U
#define WL_RESET_PIN1 159U

#define PMIF_SWINF2_ACC    0x0880U
#define PMIF_SWINF2_WDATA  0x0884U
#define PMIF_SWINF2_RDATA  0x0894U
#define PMIF_SWINF2_VLDCLR 0x08A4U
#define PMIF_SWINF2_STA    0x08A8U
#define PMIF_INIT_DONE     0x0000U
#define PMIF_SWINF_ISSUE   0x03B8U

#define VMC_SID       0x05U
#define VMC_VSEL_REG  0x1DADU
#define VMC_EN_REG    0x1CA4U
#define VMC_VSEL_18V  0x04U

#define SPI_CFG0    0x00
#define SPI_CFG1    0x04
#define SPI_TX_DATA 0x10
#define SPI_RX_DATA 0x14
#define SPI_CMD     0x18
#define SPI_STATUS0 0x1c
#define SPI_STATUS1 0x20
#define SPI_PAD_SEL 0x24
#define SPI_CFG2    0x28
#define SPI_CFG3    0x40

#define CMD_ACT       (1U << 0)
#define CMD_RESUME    (1U << 1)
#define CMD_RST       (1U << 2)
#define CMD_PAUSE_EN  (1U << 4)
#define CMD_CPHA      (1U << 8)
#define CMD_CPOL      (1U << 9)
#define CMD_TXMSBF    (1U << 12)
#define CMD_RXMSBF    (1U << 13)
#define CMD_FINISH_IE (1U << 16)
#define CMD_PAUSE_IE  (1U << 17)
#define CMD_NONIDLE   (1U << 19)
#define CMD_BASE      (CMD_TXMSBF | CMD_RXMSBF | CMD_FINISH_IE | CMD_PAUSE_IE | CMD_NONIDLE | CMD_PAUSE_EN)

#define SPI_SOURCE_HZ 26000000U
#define SPI_SPEED_HZ  6500000U

#define TP_RESET_PIN 212U
#define TP_IRQ_PIN   135U
#define TP_PADS      109U

#define FTS_REG_CHIP_ID1   0xA3U
#define FTS_REG_CHIP_ID2   0x9FU
#define FTS_CHIP_ID1       0x56U
#define FTS_CHIP_ID2_A     0x62U
#define FTS_CHIP_ID2_B     0x72U
#define FTS_REG_POWER_MODE 0xA5U
#define FTS_REG_TOUCH_DATA 0x01U

/* FT3683G/FT3681 report: payload at rx[7], count in payload[1], records at
 * payload[2+6*i]. 23 bytes (3 records) fit one 32-byte FIFO packet. */
#define FTS_TOUCH_LEN    6U
#define FTS_TOUCH_HEADER 2U
#define FTS_TOUCH_POINTS 10U
#define FTS_TOUCH_BYTES  23U
#define FTS_REPORT_RX    32U
#define FTS_PARSE_POINTS 3U

volatile uint32_t pjh110_touch_stats[16];

namespace {
struct TouchState {
    vm_offset_t spi, topck, perao, rm, pio, i2c, iic, pmif;
    int up;
    int attempted;
    int id, id2, e1, e2;
    uint8_t last_rx[FTS_REPORT_RX];
    int last_st;
    unsigned open_ok, open_attempts;
    unsigned ok_cnt, crc_err, spi_err, used_off;
    int finger_down;
    int irq_level;
};
TouchState tp;
int touch_poll_busy;

inline void delay(unsigned us) { IODelay(us); }
inline uint32_t rd32(vm_offset_t b, uint32_t o) { return *(volatile uint32_t *)(b + o); }
inline void wr32(vm_offset_t b, uint32_t o, uint32_t v) { *(volatile uint32_t *)(b + o) = v; }
inline uint16_t rd16(vm_offset_t b, uint32_t o) { return *(volatile uint16_t *)(b + o); }
inline void wr16(vm_offset_t b, uint32_t o, uint16_t v) { *(volatile uint16_t *)(b + o) = v; }
inline uint8_t rd8(vm_offset_t b, uint32_t o) { return *(volatile uint8_t *)(b + o); }
inline void wr8(vm_offset_t b, uint32_t o, uint8_t v) { *(volatile uint8_t *)(b + o) = v; }

void pin_mode(vm_offset_t base, unsigned pin, unsigned function)
{
    unsigned shift = (pin % 8) * 4;
    uint32_t off = 0x300U + (pin / 8U) * 16U;
    uint32_t v = rd32(base, off);
    v = (v & ~(15U << shift)) | ((function & 15U) << shift);
    wr32(base, off, v);
}

void pin_dir_out(vm_offset_t base, unsigned pin)
{
    wr32(base, 0x004U + (pin / 32U) * 0x10U, 1U << (pin % 32U));
}

void pin_out(vm_offset_t base, unsigned pin, int high)
{
    wr32(base, (high ? 0x104U : 0x108U) + (pin / 32U) * 0x10U, 1U << (pin % 32U));
}

uint32_t pin_din_get(unsigned pin)
{
    return (rd32(tp.pio, 0x200U + (pin / 32U) * 0x10U) >> (pin % 32U)) & 1U;
}

/* ---- SPI2 ------------------------------------------------------------- */

void spi_reset(void)
{
    uint32_t cmd = rd32(tp.spi, SPI_CMD);
    wr32(tp.spi, SPI_CMD, cmd | CMD_RST);
    wr32(tp.spi, SPI_CMD, cmd & ~CMD_RST);
}

void spi_cs(int active)
{
    uint32_t cmd = rd32(tp.spi, SPI_CMD);
    if (active) {
        wr32(tp.spi, SPI_CMD, cmd | CMD_PAUSE_EN);
    } else {
        wr32(tp.spi, SPI_CMD, cmd & ~CMD_PAUSE_EN);
        spi_reset();
    }
}

void spi_drain(void)
{
    for (int i = 0; i < 64 && rd32(tp.spi, SPI_STATUS1); ++i)
        (void)rd32(tp.spi, SPI_RX_DATA);
}

uint32_t spi_divider(uint32_t *cs_time_out)
{
    uint32_t divider = (SPI_SOURCE_HZ + SPI_SPEED_HZ - 1) / SPI_SPEED_HZ;
    uint32_t half = (divider + 1) / 2;
    if (!half || half > 0xffff) return 0;
    *cs_time_out = half * 2;
    return half;
}

void spi_write_words(const uint8_t *p, uint32_t n)
{
    for (uint32_t i = 0; i < n; i += 4) {
        uint32_t word = 0;
        for (uint32_t j = 0; j < 4 && i + j < n; ++j)
            word |= (uint32_t)p[i + j] << (8 * j);
        wr32(tp.spi, SPI_TX_DATA, word);
    }
}

void spi_read_words(uint8_t *p, uint32_t n)
{
    for (uint32_t i = 0; i < n; i += 4) {
        uint32_t word = rd32(tp.spi, SPI_RX_DATA);
        for (uint32_t j = 0; j < 4 && i + j < n; ++j)
            p[i + j] = (uint8_t)(word >> (8 * j));
    }
}

int spi_transfer(const uint8_t *tx, uint8_t *rx, uint32_t size)
{
    if (!size || size > 32) return -1;
    uint32_t cs_time;
    uint32_t half = spi_divider(&cs_time);
    if (!half) return -1;

    spi_cs(1);
    spi_drain();

    wr32(tp.spi, SPI_CFG2, (half - 1) | ((half - 1) << 16));
    wr32(tp.spi, SPI_CFG0, (cs_time - 1) | ((cs_time - 1) << 16));

    uint32_t cfg = rd32(tp.spi, SPI_CFG1);
    cfg &= ~(0xffff0000U | 0xff00U | 0xffU);
    cfg |= ((size - 1) & 0xffffU) << 16;
    cfg |= (cs_time - 1) & 0xffU;
    wr32(tp.spi, SPI_CFG1, cfg);
    wr32(tp.spi, SPI_CFG3, 0);

    spi_write_words(tx, size);
    wr32(tp.spi, SPI_CMD,
         CMD_BASE | (rd32(tp.spi, SPI_CMD) & (CMD_CPOL | CMD_CPHA)) | CMD_ACT);

    uint32_t polls = 0;
    for (;;) {
        uint32_t s0 = rd32(tp.spi, SPI_STATUS0);
        if (s0 & 0x3U) break;
        if (++polls >= 200000) { spi_cs(0); return -2; }
        __asm__ volatile("yield" ::: "memory");
    }
    (void)rd32(tp.spi, SPI_STATUS0);
    spi_read_words(rx, size);

    spi_cs(0);
    spi_drain();
    return 0;
}

uint16_t fts_crc16(const uint8_t *p, uint32_t len)
{
    uint16_t crc = 0xFFFF;
    while (len--) {
        crc ^= *p++;
        for (int i = 0; i < 8; ++i)
            crc = (crc & 1U) ? (uint16_t)((crc >> 1) ^ 0x8408U) : (uint16_t)(crc >> 1);
    }
    return crc;
}

int fts_read_reg(uint8_t reg, uint8_t *value)
{
    uint8_t tx[32], rx[32];
    for (int attempt = 0; attempt < 3; ++attempt) {
        memset(tx, 0, sizeof(tx));
        memset(rx, 0, sizeof(rx));
        tx[0] = reg;
        tx[1] = 0xA0;
        tx[2] = 0;
        tx[3] = 1;
        int st = spi_transfer(tx, rx, 10);
        delay(200);
        if (st) continue;
        if (rx[3] & 0xA0) continue;
        if (fts_crc16(rx + 7, 1) != (uint16_t)(rx[8] | (rx[9] << 8))) continue;
        *value = rx[7];
        return 0;
    }
    return -4;
}

int fts_write_reg(uint8_t reg, uint8_t value)
{
    uint8_t tx[32], rx[32];
    memset(tx, 0, sizeof(tx));
    memset(rx, 0, sizeof(rx));
    tx[0] = reg;
    tx[1] = 0x00;
    tx[2] = 0x00;
    tx[3] = 0x01;
    tx[7] = value;
    int st = spi_transfer(tx, rx, 8);
    delay(200);
    if (st) return -2;
    if (rx[3] & 0xA0) return -3;
    return 0;
}

void spi_soft_recover(void)
{
    if (!tp.spi) return;
    spi_cs(0);
    spi_reset();
    spi_drain();
    (void)rd32(tp.spi, SPI_STATUS0);
    wr32(tp.spi, SPI_CMD, CMD_BASE & ~CMD_PAUSE_EN);
}

int fts_read_report(uint8_t *rx)
{
    if (!rx) return -1;
    uint8_t tx[FTS_REPORT_RX];
    int last = -4;
    memset(tx, 0, sizeof(tx));
    for (int attempt = 0; attempt < 3; ++attempt) {
        memset(rx, 0, FTS_REPORT_RX);
        memset(tx, 0, sizeof(tx));
        tx[0] = FTS_REG_TOUCH_DATA;
        tx[1] = 0xA0;
        tx[2] = (uint8_t)((FTS_TOUCH_BYTES >> 8) & 0xff);
        tx[3] = (uint8_t)(FTS_TOUCH_BYTES & 0xff);
        int st = spi_transfer(tx, rx, FTS_REPORT_RX);
        delay(200);
        memcpy(tp.last_rx, rx, sizeof(tp.last_rx));
        tp.last_st = st;
        if (st) {
            tp.spi_err++;
            spi_soft_recover();
            last = -2;
            continue;
        }
        if (rx[3] & 0xA0) {
            tp.crc_err++;
            last = -4;
            continue;
        }
        uint16_t crc = (uint16_t)(rx[7 + FTS_TOUCH_BYTES] |
                                  ((uint16_t)rx[8 + FTS_TOUCH_BYTES] << 8));
        if (fts_crc16(rx + 7, FTS_TOUCH_BYTES) != crc) {
            tp.crc_err++;
            last = -4;
            continue;
        }
        return 0;
    }
    return last;
}

int spi2_bringup(void)
{
    wr32(tp.topck, 0x88, 7U << 16);
    wr32(tp.topck, 0x84, 0);
    wr32(tp.topck, 0x04, 1U << 30);
    if ((rd32(tp.topck, 0x80) >> 16) & 7U) return -1;
    uint32_t gate = rd32(tp.perao, 0x3c);
    wr32(tp.perao, 0x3c, gate | (1U << 19));
    if (!(rd32(tp.perao, 0x3c) & (1U << 19))) return -2;

    for (unsigned i = 0; i < 4; ++i) pin_mode(tp.pio, TP_PADS + i, 1);
    uint32_t rm = rd32(tp.rm, 0x10);
    wr32(tp.rm, 0x10, (rm & ~(7U << 21)) | (2U << 21));

    wr32(tp.spi, SPI_PAD_SEL, 0);
    wr32(tp.spi, SPI_CFG3, 0);
    wr32(tp.spi, SPI_CMD, CMD_BASE & ~CMD_PAUSE_EN);
    spi_reset();

    if (rd32(tp.spi, SPI_STATUS1)) {
        uint8_t dummy_tx[4] = { 0xFF, 0xFF, 0xFF, 0xFF };
        uint8_t dummy_rx[4];
        (void)spi_transfer(dummy_tx, dummy_rx, 4);
    }
    return 0;
}

/* ---- I2C3 (PIO only) -------------------------------------------------- */

int i2c3_init(void)
{
    if (rd32(tp.iic, 0xE00) & (1U << I2C3_GATE_BIT)) {
        wr32(tp.iic, 0xE04, 1U << I2C3_GATE_BIT);
        for (int i = 0; i < 1000 && (rd32(tp.iic, 0xE00) & (1U << I2C3_GATE_BIT)); ++i)
            delay(10);
    }
    if (rd32(tp.iic, 0xE00) & (1U << I2C3_GATE_BIT)) return -1;

    pin_mode(tp.pio, I2C3_SCL_PIN, 1);
    pin_mode(tp.pio, I2C3_SDA_PIN, 1);

    uint32_t mux = rd32(tp.topck, 0xC0);
    unsigned sel = (mux >> 8) & 3U;
    unsigned rate = (sel == 0) ? 26000000U : 78000000U;
    unsigned target = 100000U;
    unsigned opt = (rate + 2U * target - 1U) / (2U * target);
    unsigned best = ~0U, bs = 0, bst = 0;
    for (unsigned s = 1; s <= 8; ++s) {
        unsigned step = (opt + s - 1U) / s;
        if (step > 64U) continue;
        unsigned mul = step * s;
        if (mul < best) { best = mul; bs = s; bst = step; }
    }
    if (!bs) return -2;
    uint16_t timing = (uint16_t)(((bs - 1U) << 8) | (bst - 1U));

    wr16(tp.i2c, 0x50, 1);
    delay(1000);
    wr16(tp.i2c, 0x50, 0);
    wr16(tp.i2c, 0x24, 0);
    wr16(tp.i2c, 0x38, 1);
    wr16(tp.i2c, 0x0C, 0xFFFF);
    wr16(tp.i2c, 0x34, 0x0003);
    wr16(tp.i2c, 0x20, timing);
    wr16(tp.i2c, 0x30, 0);
    wr16(tp.i2c, 0x28, 0x8001);
    wr16(tp.i2c, 0x1C, 2);
    wr16(tp.i2c, 0x10, 0x28);
    return 0;
}

int i2c3_xfer(uint8_t addr, const uint8_t *tx, unsigned nt, uint8_t *rx, unsigned nr)
{
    if ((!nt && !nr) || nt > 8 || nr > 8 || (nt && !tx) || (nr && !rx)) return -1;
    if ((rd16(tp.i2c, 0x24) & 1U) || !rd16(tp.i2c, 0x20)) return -2;

    uint16_t mask = rd16(tp.i2c, 0x08);
    uint16_t control = rd16(tp.i2c, 0x10);
    wr16(tp.i2c, 0x08, 0);
    wr16(tp.i2c, 0x0C, 0x021F);
    wr16(tp.i2c, 0x38, 1);

    control &= (uint16_t)~(2U | 4U | 16U | 256U | 512U);
    control |= 0x28;
    if (nt && nr) control |= 0x12;
    wr16(tp.i2c, 0x10, control);

    wr16(tp.i2c, 0x94, (uint16_t)((addr << 1) | (nt ? 0 : 1)));
    wr16(tp.i2c, 0x14, (uint16_t)(nt ? nt : nr));
    wr16(tp.i2c, 0x44, (uint16_t)(nt && nr ? nr : 0));
    wr16(tp.i2c, 0x18, (uint16_t)(nt && nr ? 2 : 1));
    for (unsigned i = 0; i < nt; ++i) wr8(tp.i2c, 0x00, tx[i]);

    wr16(tp.i2c, 0x24, (uint16_t)(nt && nr ? 1 : 0x4001));

    uint16_t status = 0;
    unsigned spins = 0;
    for (;;) {
        status = rd16(tp.i2c, 0x0C);
        if (status & 0x020F) break;
        if (++spins >= 2000000U) {
            wr16(tp.i2c, 0x08, mask);
            return -3;
        }
        __asm__ volatile("yield" ::: "memory");
    }

    int error = (status & 0x020E) != 0;
    if (!error && nr) {
        if ((rd16(tp.i2c, 0xF4) & 31U) < nr) error = 1;
        else for (unsigned i = 0; i < nr; ++i) rx[i] = rd8(tp.i2c, 0x00);
    }
    wr16(tp.i2c, 0x0C, status);
    wr16(tp.i2c, 0x08, mask);
    return error ? -4 : 0;
}

int wl_read(uint8_t reg, uint8_t *value)
{
    return i2c3_xfer(WL_ADDR, &reg, 1, value, 1);
}

int wl_write(uint8_t reg, uint8_t value)
{
    uint8_t buf[2] = { reg, value };
    return i2c3_xfer(WL_ADDR, buf, 2, 0, 0);
}

void wl_reset_pins(void)
{
    pin_mode(tp.pio, WL_RESET_PIN0, 0);
    pin_mode(tp.pio, WL_RESET_PIN1, 0);
    pin_dir_out(tp.pio, WL_RESET_PIN0);
    pin_dir_out(tp.pio, WL_RESET_PIN1);
    pin_out(tp.pio, WL_RESET_PIN0, 1);
    pin_out(tp.pio, WL_RESET_PIN1, 1);
    delay(1000);
}

/* ---- SPMI (PMIF SWINF2) ----------------------------------------------- */

int spmi_wait_state(uint32_t expected)
{
    for (uint32_t i = 0; i < 200000U; ++i) {
        uint32_t status = rd32(tp.pmif, PMIF_SWINF2_STA);
        if (((status >> 1) & 0x7U) == expected) return 0;
        __asm__ volatile("yield" ::: "memory");
    }
    return -1;
}

int spmi_read(uint32_t addr, uint8_t *value)
{
    if (!value) return -1;
    if (spmi_wait_state(0U)) return -1;
    wr32(tp.pmif, PMIF_SWINF2_ACC, (3U << 30) | (VMC_SID << 24) | addr);
    if (spmi_wait_state(6U)) return -2;
    uint32_t data = rd32(tp.pmif, PMIF_SWINF2_RDATA);
    wr32(tp.pmif, PMIF_SWINF2_VLDCLR, 1U);
    if (spmi_wait_state(0U)) return -3;
    *value = (uint8_t)(data & 0xFFU);
    return 0;
}

int spmi_write(uint32_t addr, uint8_t value)
{
    if (spmi_wait_state(0U)) return -1;
    wr32(tp.pmif, PMIF_SWINF2_WDATA, value);
    wr32(tp.pmif, PMIF_SWINF2_ACC,
         (3U << 30) | (1U << 29) | (VMC_SID << 24) | addr);
    for (uint32_t i = 0; i < 200000U; ++i) {
        uint32_t st = (rd32(tp.pmif, PMIF_SWINF2_STA) >> 1) & 0x7U;
        if (st == 6U) {
            wr32(tp.pmif, PMIF_SWINF2_VLDCLR, 1U);
            return spmi_wait_state(0U);
        }
        if (st == 0U) return 0;
        __asm__ volatile("yield" ::: "memory");
    }
    return -2;
}

int vmc_power_up(void)
{
    uint8_t vsel = 0, en = 0, chk = 0;
    if (spmi_read(VMC_VSEL_REG, &vsel)) return -1;
    if (spmi_read(VMC_EN_REG, &en)) return -1;

    (void)spmi_write(VMC_VSEL_REG, (uint8_t)((vsel & ~0x0FU) | VMC_VSEL_18V));
    delay(2000);

    for (int i = 0; i < 3; ++i) {
        (void)spmi_write(VMC_EN_REG, (uint8_t)(en | 0x01U));
        delay(2000);
        if (!spmi_read(VMC_EN_REG, &chk) && (chk & 0x01U)) return 0;
    }
    return -1;
}

int wl_power_up(void)
{
    for (int attempt = 0; attempt < 3; ++attempt) {
        uint8_t id = 0;
        if (!wl_read(0x00, &id) && id == 0x82 &&
            !wl_write(0x09, 0xA2)) {
            uint8_t en = 0;
            if (!wl_read(0x0E, &en) && !wl_write(0x0E, (uint8_t)(en | 0xC0)))
                return 0;
        }
        delay(2000);
    }
    return -1;
}

/* ---- touch report ----------------------------------------------------- */

void report_frame(const uint8_t *rx, struct pjh110_touch_frame *f)
{
    const uint8_t *p = rx + 7;
    memset(f, 0, sizeof(*f));
    unsigned n = p[1] & 0x0FU;
    if (n > FTS_TOUCH_POINTS) n = FTS_TOUCH_POINTS;
    if (n > FTS_PARSE_POINTS) n = FTS_PARSE_POINTS;
    for (unsigned i = 0; i < n; ++i) {
        const uint8_t *r = p + FTS_TOUCH_HEADER + i * FTS_TOUCH_LEN;
        unsigned ev = r[0] >> 6;
        unsigned id = r[2] >> 4;
        if (id >= 10) continue;
        if (ev == 1) {
            f->mask &= ~(1U << id);
            continue;
        }
        unsigned x = ((r[0] & 0x0FU) << 8) | r[1];
        unsigned y = ((r[2] & 0x0FU) << 8) | r[3];
        if (x >= 1080 || y >= 2412) continue;
        f->x[id] = (uint16_t)x;
        f->y[id] = (uint16_t)y;
        f->mask |= 1U << id;
    }
}
} // namespace

int pjh110_touch_open(void)
{
    if (tp.up) return 1;
    if (tp.attempted) return 0;
    tp.attempted = 1;
    if (!kernel_map) return 0;

    tp.spi = ml_io_map(SPI2_BASE, 0x1000);
    tp.topck = ml_io_map(TOPCKGEN_BASE, 0x1000);
    tp.perao = ml_io_map(PERAO_BASE, 0x1000);
    tp.rm = ml_io_map(IOCFG_RM_BASE, 0x1000);
    tp.pio = ml_io_map(PIO_BASE, 0x1000);
    tp.i2c = ml_io_map(I2C3_BASE, 0x1000);
    tp.iic = ml_io_map(IIC_WRAP_BASE, 0x1000);
    tp.pmif = ml_io_map(PMIF_BASE, 0x1000);
    if (!tp.spi || !tp.topck || !tp.perao || !tp.rm || !tp.pio ||
        !tp.i2c || !tp.iic || !tp.pmif) {
        IOLog("MtkInput: TP map failed\n");
        return 0;
    }

    int spi_ok = spi2_bringup() == 0;

    pin_mode(tp.pio, TP_RESET_PIN, 0);
    pin_dir_out(tp.pio, TP_RESET_PIN);
    pin_out(tp.pio, TP_RESET_PIN, 0);
    pin_mode(tp.pio, TP_IRQ_PIN, 0);

    wl_reset_pins();
    int i2c_ok = 0;
    for (int attempt = 0; attempt < 3 && !i2c_ok; ++attempt) {
        i2c_ok = i2c3_init() == 0;
        if (!i2c_ok) delay(2000);
    }

    uint8_t id1 = 0, id2 = 0;
    int e1 = -1, e2 = -1, ok = 0;
    unsigned attempts = 0;
    if (spi_ok) {
        for (attempts = 1; attempts <= 3; ++attempts) {
            pin_out(tp.pio, TP_RESET_PIN, 0);
            delay(2000);
            wl_reset_pins();
            if ((rd32(tp.pmif, PMIF_INIT_DONE) & 1U) &&
                (rd32(tp.pmif, PMIF_SWINF_ISSUE) & 1U))
                (void)vmc_power_up();
            delay(10000);
            if (i2c_ok) (void)wl_power_up();
            delay(10000);
            pin_out(tp.pio, TP_RESET_PIN, 1);
            delay(200000);

            id1 = 0; id2 = 0;
            e1 = fts_read_reg(FTS_REG_CHIP_ID1, &id1);
            e2 = fts_read_reg(FTS_REG_CHIP_ID2, &id2);
            tp.id = id1;
            tp.id2 = id2;
            tp.e1 = e1;
            tp.e2 = e2;
            tp.last_st = e1 ? e1 : e2;
            ok = (e1 == 0 && e2 == 0 && id1 == FTS_CHIP_ID1 &&
                  (id2 == FTS_CHIP_ID2_A || id2 == FTS_CHIP_ID2_B));
            if (ok) break;
            delay(20000);
        }
    }

    tp.open_ok = ok ? 1U : 0U;
    tp.open_attempts = attempts;
    pjh110_touch_stats[0] = ok ? 1U : 0U;
    pjh110_touch_stats[1] = id1;
    pjh110_touch_stats[2] = id2;
    pjh110_touch_stats[3] = attempts;
    if (ok) {
        (void)fts_write_reg(0x00, 0x00);
        (void)fts_write_reg(FTS_REG_POWER_MODE, 0x00);
        tp.up = 1;
        IOLog("MtkInput: TP open ok=1 id=%02x%02x attempts=%u spi=%d i2c=%d\n",
              id1, id2, attempts, spi_ok, i2c_ok);
        return 1;
    }
    IOLog("MtkInput: TP open ok=0 spi=%d i2c=%d attempts=%u id1=%02x/%d id2=%02x/%d\n",
          spi_ok, i2c_ok, attempts, id1, e1, id2, e2);
    return 0;
}

int pjh110_touch_poll(struct pjh110_touch_frame *frame)
{
    if (!tp.up || !tp.spi) return -1;
    if (__atomic_exchange_n(&touch_poll_busy, 1, __ATOMIC_ACQUIRE)) return 0;

    int result = 0;
    uint8_t rx[FTS_REPORT_RX];
    if (!frame) goto out;

    if (!tp.finger_down) {
        tp.irq_level = (int)pin_din_get(TP_IRQ_PIN);
        if (tp.irq_level) {
            tp.used_off++;
            goto out;
        }
    }

    if (fts_read_report(rx) == 0) {
        report_frame(rx, frame);
        tp.ok_cnt++;
        tp.finger_down = frame->mask != 0;
        result = 1;
    }
    pjh110_touch_stats[4] = tp.ok_cnt;
    pjh110_touch_stats[5] = tp.crc_err;
    pjh110_touch_stats[6] = tp.spi_err;
    pjh110_touch_stats[7] = (uint32_t)tp.irq_level;
    pjh110_touch_stats[8] = (uint32_t)tp.finger_down;
    pjh110_touch_stats[9] = tp.used_off;

out:
    __atomic_store_n(&touch_poll_busy, 0, __ATOMIC_RELEASE);
    return result;
}

int pjh110_touch_down(void)
{
    return tp.up ? tp.finger_down : 0;
}
