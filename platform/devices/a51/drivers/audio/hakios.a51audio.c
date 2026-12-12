/* A51 Exynos9611 Audio Driver: TI TAS2562 Smart Amp + ABOX UAIF2
 * Experimental speaker output. Host checks do not establish audible playback.
 * Wired headphones, capture and route switching are not implemented here.
 */
#include <kern/startup.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/hakios.audio.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void loader_log_line(const char *line);
extern void hakios_audio_set_sink(const char *name, hakios_audio_sink_t sink);

/* Init log is cached in ordinary kernel memory, never assumed-reserved RAM.
 * Only the startup thread appends; userland reads after startup completes.
 */
static char audio_diag[4096];
static size_t audio_diag_used;
static uint32_t sink_calls, sink_frames, sink_status, sink_cursor_moves, sink_peak;
static void a51audio_log(const char *line)
{
    loader_log_line(line);
    if (strncmp(line, "a51audio:", 9) == 0) printf("%s", line);
    size_t n = strlen(line);
    if (n > sizeof(audio_diag) - 1 - audio_diag_used)
        n = sizeof(audio_diag) - 1 - audio_diag_used;
    memcpy(audio_diag + audio_diag_used, line, n);
    audio_diag_used += n;
    audio_diag[audio_diag_used] = 0;
}
static int audio_diagnostic SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    char output[4352];
    snprintf(output, sizeof(output), "%s\nsink_calls=%u accepted_frames=%u last_dma_status=%08x cursor_moves=%u accepted_pcm_peak=%u\n",
        audio_diag, sink_calls, sink_frames, sink_status, sink_cursor_moves, sink_peak);
    return SYSCTL_OUT(req, output, strlen(output) + 1);
}
SYSCTL_PROC(_kern, OID_AUTO, hakios_a51audio, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, audio_diagnostic, "A", "Cached A51 speaker diagnostics");

static inline uint32_t audio_rd(vm_offset_t address)
{
    return *(volatile uint32_t *)address;
}

static inline void audio_wr(vm_offset_t address, uint32_t val)
{
    *(volatile uint32_t *)address = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

/* =========================================================================
 * CMGP GPIO for HSI2C3 (Bit-banged I2C) & TAS2562 Hardware Reset
 * Exynos 9611 CMGP Base: 0x11C20000
 * Banks:
 *   gpm0: offset 0x000 (gpm0-0 = spk_en / ti,reset-gpio)
 *   gpm2: offset 0x040 (gpm2-0 = SCL, hsi2c3_bus)
 *   gpm3: offset 0x060 (gpm3-0 = SDA, hsi2c3_bus)
 * Registers per bank:
 *   +0x00: CON (function: 0 = input, 1 = output)
 *   +0x04: DAT (bit 0 = pin data)
 *   +0x08: PUD (pull-up/down: 0 = none, 1 = pulldown, 3 = pullup)
 *   +0x0C: DRV (drive strength: 3 = 4x)
 * ========================================================================= */
static vm_offset_t amp_gpio;

static inline int amp_read_scl(void)
{
    return (int)(audio_rd(amp_gpio + 0x040 + 4) & 1u);
}

static inline int amp_read_sda(void)
{
    return (int)(audio_rd(amp_gpio + 0x060 + 4) & 1u);
}

/* Configure open-drain pin state: released (high-Z with pullup) or low (driving 0) */
static void amp_line(unsigned bank, bool released)
{
    vm_offset_t p = amp_gpio + bank;
    if (released) {
        /* Input mode: line pulled HIGH by internal pull-up */
        audio_wr(p + 0, audio_rd(p + 0) & ~15u);
    } else {
        /* Output mode driving LOW (0) */
        audio_wr(p + 4, audio_rd(p + 4) & ~1u);
        audio_wr(p + 0, (audio_rd(p + 0) & ~15u) | 1u);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    delay(5);
}

/* Wait for SCL to go high (clock stretching support) */
static int amp_high(void)
{
    amp_line(0x040, true); /* SCL released */
    for (unsigned i = 0; i < 2000; i++) {
        if (amp_read_scl() != 0) return 0;
        delay(1);
    }
    return -1; /* Clock stretch timeout or stuck low */
}

/* I2C START condition */
static int amp_start(void)
{
    amp_line(0x060, true); /* SDA high */
    if (amp_high() != 0) return -1; /* SCL high */
    if (!amp_read_sda()) return -2; /* SDA stuck low */
    delay(5);
    amp_line(0x060, false); /* SDA low while SCL high */
    delay(5);
    amp_line(0x040, false); /* SCL low */
    delay(5);
    return 0;
}

/* I2C STOP condition */
static void amp_stop(void)
{
    amp_line(0x040, false); /* SCL low */
    amp_line(0x060, false); /* SDA low */
    delay(5);
    (void)amp_high();       /* SCL high */
    delay(5);
    amp_line(0x060, true);  /* SDA high while SCL high */
    delay(5);
}

/* Write single byte over I2C and check ACK */
static int amp_write_byte(uint8_t byte)
{
    for (int i = 7; i >= 0; i--) {
        amp_line(0x060, !!(byte & (1 << i)));
        delay(2);
        if (amp_high() != 0) return -1;
        delay(5);
        amp_line(0x040, false);
        delay(2);
    }
    /* Read ACK from slave */
    amp_line(0x060, true); /* Release SDA */
    delay(2);
    if (amp_high() != 0) return -1;
    delay(3);
    int ack = (amp_read_sda() == 0); /* 0 = ACK, 1 = NACK */
    delay(2);
    amp_line(0x040, false);
    delay(2);
    return ack ? 0 : -2; /* -2 = NACK */
}

/* Read single byte over I2C */
static int amp_read_byte(uint8_t *val, bool send_ack)
{
    uint8_t byte = 0;
    amp_line(0x060, true); /* Release SDA to sample */
    for (int i = 7; i >= 0; i--) {
        if (amp_high() != 0) return -1;
        delay(3);
        if (amp_read_sda()) {
            byte |= (1 << i);
        }
        delay(2);
        amp_line(0x040, false);
        delay(2);
    }
    /* Send ACK or NACK to slave */
    amp_line(0x060, !send_ack);
    delay(2);
    if (amp_high() != 0) return -1;
    delay(5);
    amp_line(0x040, false);
    amp_line(0x060, true);
    delay(2);
    *val = byte;
    return 0;
}

/* Bus recovery: release hung slave holding SDA low */
static void amp_bus_recovery(void)
{
    amp_line(0x060, true); /* SDA released */
    for (int i = 0; i < 9; i++) {
        amp_line(0x040, false);
        delay(5);
        if (amp_high() != 0) break;
        delay(5);
        if (amp_read_sda() != 0) break;
    }
    amp_stop();
}

/* Write 8-bit register on TAS2562 (I2C 0x4C) */
static int amp_write_reg(uint8_t reg, uint8_t val)
{
    int ret = amp_start();
    if (ret != 0) goto out;
    ret = amp_write_byte(0x98); /* 0x4C << 1 | 0 */
    if (ret != 0) goto out;
    ret = amp_write_byte(reg);
    if (ret != 0) goto out;
    ret = amp_write_byte(val);
out:
    amp_stop();
    return ret;
}

/* Read 8-bit register on TAS2562 (I2C 0x4C) */
static int amp_read_reg(uint8_t reg, uint8_t *val)
{
    int ret = amp_start();
    if (ret != 0) goto out;
    ret = amp_write_byte(0x98);
    if (ret != 0) goto out;
    ret = amp_write_byte(reg);
    if (ret != 0) goto out;
    /* Repeated START */
    ret = amp_start();
    if (ret != 0) goto out;
    ret = amp_write_byte(0x99); /* 0x4C << 1 | 1 */
    if (ret != 0) goto out;
    ret = amp_read_byte(val, false); /* Send NACK for single-byte read */
out:
    amp_stop();
    return ret;
}

/* Cached Book / Page tracking */
static int current_book = -1;
static int current_page = -1;

static int amp_select_book_page(uint8_t book, uint8_t page)
{
    int ret = 0;
    if (current_book != (int)book) {
        /* Book select is only accessible on page zero. */
        ret = amp_write_reg(0, 0);
        if (ret != 0) { current_page = -1; return ret; }
        current_page = 0;
        ret = amp_write_reg(127, book); /* Book register is 127 */
        if (ret != 0) return ret;
        current_book = book;
    }
    if (current_page != (int)page) {
        ret = amp_write_reg(0, page);   /* Page register is 0 */
        if (ret != 0) return ret;
        current_page = page;
    }
    return 0;
}

static int amp_write(uint8_t book, uint8_t page, uint8_t reg, uint8_t val)
{
    int ret = amp_select_book_page(book, page);
    if (ret != 0) return ret;
    ret = amp_write_reg(reg, val);
    if (ret) {
        char line[120];
        snprintf(line, sizeof(line), "a51audio: amp_write failed book=%u page=%u reg=%02x err=%d\n", book, page, reg, ret);
        a51audio_log(line);
    }
    return ret;
}

static int amp_read(uint8_t book, uint8_t page, uint8_t reg, uint8_t *val)
{
    int ret = amp_select_book_page(book, page);
    if (ret != 0) return ret;
    ret = amp_read_reg(reg, val);
    if (ret) {
        char line[120];
        snprintf(line, sizeof(line), "a51audio: amp_read failed book=%u page=%u reg=%02x err=%d\n", book, page, reg, ret);
        a51audio_log(line);
    }
    return ret;
}

/* =========================================================================
 * Audio DMA Ring Buffer in Reserved Audio DRAM (0xE9400000, 64KB)
 * ========================================================================= */
#define A51_DMA_BASE_PA      0xE9400000UL
#define A51_DMA_BUFFER_SIZE  (64 * 1024)
#define A51_DMA_FRAMES       (A51_DMA_BUFFER_SIZE / HAKIOS_AUDIO_FRAME)

/* The A51 media-speaker path is RDMA7 (or normal fallback RDMA0) -> SPUS OUTx -> SIFS1 -> UAIF2.
 * The Android DT places RDMAx at ABOX + 0x1000 + x * 0x100, with a 0x100-byte register bank. */
enum {
    RDMA_REG_CTRL = 0x00, RDMA_REG_CTRL1 = 0x04,
    RDMA_REG_BASE = 0x08, RDMA_REG_END = 0x0c,
    RDMA_REG_PERIOD = 0x10, RDMA_REG_START = 0x14,
    RDMA_REG_VOLUME = 0x18, RDMA_REG_VOL_CHANGE = 0x1c,
    RDMA_REG_BANK_LIMIT = 0x20, RDMA_REG_STATUS = 0x30
};
static inline uint32_t a51_rdma_off(uint32_t id, uint32_t reg)
{
    return 0x1000u + id * 0x100u + reg;
}
static uint32_t active_rdma_id = 7;

static int16_t *dma_virt_buffer = NULL;
static vm_offset_t abox_base = 0;
static volatile uint32_t dma_write_frame_offset = 0;
static bool audio_sink_active = false;

/* BUF_OFFSET is the DMA period size, not a software producer pointer.
 * Read STATUS to keep writes ahead of the hardware consumer. Generic audio
 * serializes this sink.
 */
#define A51_DMA_PERIOD 4096u
static bool dma_writer_started;
static uint32_t dma_last_read;

/* Samsung abox_rdma_pointer(): period offset in units of 16 bytes, plus bytes in the period. */
static uint32_t a51_dma_read_frame(uint32_t status)
{
    uint32_t offset = ((status >> 16) & 0x1fffu) << 4;
    uint32_t count = status & 0x1fffu;

    if (!(status & (1u << 31)) || offset >= A51_DMA_BUFFER_SIZE ||
        offset % A51_DMA_PERIOD != 0 || count >= A51_DMA_PERIOD) {
        return A51_DMA_FRAMES;
    }
    return (offset + count) / HAKIOS_AUDIO_FRAME;
}

static void a51_dcache_clean(const volatile void *addr, size_t len)
{
    uintptr_t p = (uintptr_t)addr & ~63UL;
    uintptr_t end = ((uintptr_t)addr + len + 63UL) & ~63UL;
    for (; p < end; p += 64) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static uint32_t a51_audio_sink(const int16_t *frames, uint32_t count)
{
    sink_calls++;
    if (!audio_sink_active || !dma_virt_buffer || !abox_base) return 0;
    if (!count) return 0;
    uint32_t status = audio_rd(abox_base + a51_rdma_off(active_rdma_id, RDMA_REG_STATUS));
    sink_status = status;
    uint32_t read_frame = a51_dma_read_frame(status);
    if (read_frame >= A51_DMA_FRAMES) return 0;
    volatile uint32_t *words = (volatile uint32_t *)dma_virt_buffer;
    /* Clear consumed samples so idle playback does not loop old sound. */
    if (dma_writer_started) {
        if (read_frame != dma_last_read) sink_cursor_moves++;
        if (read_frame >= dma_last_read) {
            for (uint32_t f = dma_last_read; f < read_frame; f++) words[f] = 0;
            if (read_frame > dma_last_read) {
                a51_dcache_clean(&words[dma_last_read], (read_frame - dma_last_read) * sizeof(uint32_t));
            }
        } else {
            for (uint32_t f = dma_last_read; f < A51_DMA_FRAMES; f++) words[f] = 0;
            for (uint32_t f = 0; f < read_frame; f++) words[f] = 0;
            a51_dcache_clean(&words[dma_last_read], (A51_DMA_FRAMES - dma_last_read) * sizeof(uint32_t));
            if (read_frame > 0) a51_dcache_clean(&words[0], read_frame * sizeof(uint32_t));
        }
    }
    dma_last_read = read_frame;
    uint32_t cur = dma_write_frame_offset;
    uint32_t ahead = (cur + A51_DMA_FRAMES - read_frame) % A51_DMA_FRAMES;
    uint32_t period_frames = A51_DMA_PERIOD / HAKIOS_AUDIO_FRAME;
    if (!dma_writer_started || ahead < period_frames) {
        cur = (read_frame + 2 * period_frames) % A51_DMA_FRAMES;
        ahead = 2 * period_frames;
        dma_writer_started = true;
    }
    uint32_t free_frames = ahead >= A51_DMA_FRAMES - period_frames ? 0 : A51_DMA_FRAMES - ahead - period_frames;
    if (count > free_frames) count = free_frames;
    for (uint32_t i = 0; i < count; i++) {
        /* TAS2562 takes the left slot. Include material panned to the right. */
        int32_t mono = ((int32_t)frames[2 * i] + frames[2 * i + 1]) / 2;
        uint32_t magnitude = mono < 0 ? (uint32_t)-mono : (uint32_t)mono;
        if (magnitude > sink_peak) sink_peak = magnitude;
        uint32_t slot = (uint16_t)mono;
        words[(cur + i) % A51_DMA_FRAMES] = (slot << 16) | slot;
    }
    if (count > 0) {
        if (cur + count <= A51_DMA_FRAMES) {
            a51_dcache_clean(&words[cur], count * sizeof(uint32_t));
        } else {
            uint32_t first = A51_DMA_FRAMES - cur;
            a51_dcache_clean(&words[cur], first * sizeof(uint32_t));
            a51_dcache_clean(&words[0], (count - first) * sizeof(uint32_t));
        }
    }
    dma_write_frame_offset = (cur + count) % A51_DMA_FRAMES;
    sink_frames += count;
    return count;
}

/* Retained PLL_AUD: 26 MHz reference, signed fractional K, AUDIF parent.
 * Do not assume a 73.728 MHz parent or silently claim a measured BCLK.
 */
static uint32_t a51_bclk_div(uint32_t con0, uint32_t con3, uint32_t audif,
    uint32_t *actual)
{
    uint32_t p = (con0 >> 8) & 63, m = (con0 >> 16) & 1023, shift = con0 & 7;
    if (!p || !m || (con0 & 0xa0000000u) != 0xa0000000u) return 0;
    int64_t fixed = (int64_t)m * 65536 + (int16_t)(con3 & 65535);
    if (fixed <= 0) return 0;
    uint64_t parent = (26000000ULL * (uint64_t)fixed) /
        ((uint64_t)p * 65536 * (1u << shift) * ((audif & 511) + 1));
    uint32_t div = (uint32_t)((parent + 768000) / 1536000);
    if (!div || div > 512) return 0;
    *actual = (uint32_t)(parent / div);
    uint32_t error = *actual > 1536000 ? *actual - 1536000 : 1536000 - *actual;
    return error <= 15360 ? div : 0; /* within one percent of 48k/32fs */
}

/* =========================================================================
 * Exynos 9611 DISPAUD Pinmux, Clocks, SysMMU, ABOX Routing & DMA Configuration
 * ========================================================================= */
/* Samsung ra.c: manual gate uses bits 20/21; QCH request only works
 * when ENABLE(bit0)=0. Preserve unrelated fields, disable auto gating(bit28).
 */
static uint32_t a51_gate_value(uint32_t old)
{
    return (old & ~(1u << 28)) | (1u << 20) | (1u << 21);
}
static uint32_t a51_qch_value(uint32_t old)
{
    return (old & ~7u) | 6u; /* manual clock request + PM ignore, QCH disabled */
}
static int clock_wait(vm_offset_t cmu, uint32_t offset, uint32_t mask, uint32_t expected)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < 10000; i++) {
        value = audio_rd(cmu + offset);
        if ((value & mask) == expected) return 0;
        delay(10);
    }
    char line[128];
    snprintf(line, sizeof(line), "a51audio: CMU %04x timed out, read %08x (mask %08x, expected %08x)\n",
        offset, value, mask, expected);
    a51audio_log(line);
    return -1;
}

/* Both ends of the dedicated DISPAUD -> CORE ABOX AXI link must be clocked for
 * DRAM fetches. These are LHM_AXI_D_ABOX's gate and Q-channel in CMU_CORE.
 * UAIF clocks alone can drive a perfectly valid I2S clock with no PCM data. */
static int a51_enable_dram_link(void)
{
    vm_offset_t core = ml_io_map(0x120f0000UL, 0x4000);
    if (!core) return -1;
    uint32_t gate = audio_rd(core + 0x208c), qch = audio_rd(core + 0x3124);
    audio_wr(core + 0x208c, a51_gate_value(gate));
    audio_wr(core + 0x3124, a51_qch_value(qch));
    uint32_t gate_after = audio_rd(core + 0x208c), qch_after = audio_rd(core + 0x3124);
    char line[136];
    snprintf(line, sizeof(line), "a51audio: CORE LHM_AXI_D_ABOX gate %08x -> %08x, qch %08x -> %08x\n",
        gate, gate_after, qch, qch_after);
    a51audio_log(line);
    return (gate_after & ((1u << 28) | (3u << 20))) == (3u << 20) &&
        (qch_after & 7u) == 6u ? 0 : -1;
}

/* Keep the amplifier off until the speaker's DMA has consumed a full period. */
static bool a51_start_playback_route(uint32_t id, uint32_t rdma, uint32_t uaif)
{
    uint32_t ctrl_off = a51_rdma_off(id, RDMA_REG_CTRL);
    uint32_t base_off = a51_rdma_off(id, RDMA_REG_BASE);
    uint32_t end_off = a51_rdma_off(id, RDMA_REG_END);
    uint32_t period_off = a51_rdma_off(id, RDMA_REG_PERIOD);
    uint32_t start_off = a51_rdma_off(id, RDMA_REG_START);
    uint32_t vol_off = a51_rdma_off(id, RDMA_REG_VOLUME);
    uint32_t vol_chg_off = a51_rdma_off(id, RDMA_REG_VOL_CHANGE);
    uint32_t limit_off = a51_rdma_off(id, RDMA_REG_BANK_LIMIT);
    uint32_t status_off = a51_rdma_off(id, RDMA_REG_STATUS);
    uint32_t sbank_off = 0x0220u + id * 4u;
    uint32_t sbank_val = (0x40u << 20); /* 64 SPUS SRAM units, start offset 0 */

    audio_wr(abox_base + 0x0520, uaif);
    audio_wr(abox_base + ctrl_off, rdma);
    for (unsigned i = 0; audio_rd(abox_base + status_off) & (1u << 31); i++) {
        if (i == 200) {
            a51audio_log("a51audio: RDMA did not stop before route setup\n");
            return false;
        }
        delay(100);
    }
    /* Route UAIF2 to SIFS1, steer unused SPUS chains to SIFS2 (4) so idle RDMAs
     * never stall SIFS1, and configure SIFS1 source + 16-bit 2ch MIXP format (9). */
    uint32_t route = (audio_rd(abox_base + 0x0040) & ~(15u << 8)) | (2u << 8);
    uint32_t spus0 = 0x44444444u & ~(15u << (id * 4u));
    uint32_t spus1 = (audio_rd(abox_base + 0x0204) & ~((7u << 16) | 31u)) | ((id & 7u) << 16) | 9u;
    audio_wr(abox_base + 0x0040, route);
    audio_wr(abox_base + 0x0200, spus0);
    audio_wr(abox_base + 0x0204, spus1);
    audio_wr(abox_base + sbank_off, sbank_val);
    /* Samsung's abox_flush_sifs1() flushes only a disconnected input.
     * The connected RDMA path must keep its samples. */
    audio_wr(abox_base + base_off, (uint32_t)A51_DMA_BASE_PA);
    audio_wr(abox_base + end_off, (uint32_t)(A51_DMA_BASE_PA + A51_DMA_BUFFER_SIZE));
    audio_wr(abox_base + period_off, A51_DMA_PERIOD);
    audio_wr(abox_base + start_off, (uint32_t)A51_DMA_BASE_PA);
    audio_wr(abox_base + vol_off, 0x00800000u);
    audio_wr(abox_base + vol_chg_off, 1u);
    /* SBANK_LIMIT uses bits [13:7] in 128-byte units (8 << 7 = 0x400 = 1024B). */
    audio_wr(abox_base + limit_off, 0x400u);
    if (audio_rd(abox_base + base_off) != A51_DMA_BASE_PA ||
        audio_rd(abox_base + end_off) != A51_DMA_BASE_PA + A51_DMA_BUFFER_SIZE ||
        audio_rd(abox_base + period_off) != A51_DMA_PERIOD ||
        audio_rd(abox_base + start_off) != A51_DMA_BASE_PA ||
        audio_rd(abox_base + limit_off) != 0x400u ||
        audio_rd(abox_base + sbank_off) != sbank_val ||
        ((audio_rd(abox_base + 0x0040) ^ route) & (15u << 8)) ||
        audio_rd(abox_base + 0x0200) != spus0 ||
        ((audio_rd(abox_base + 0x0204) ^ spus1) & ((7u << 16) | 31u))) {
        a51audio_log("a51audio: RDMA ring or speaker route readback failed\n");
        return false;
    }
    audio_wr(abox_base + ctrl_off, rdma | 1u);
    audio_wr(abox_base + 0x0520, uaif | 1u);

    uint32_t target_frames = (A51_DMA_PERIOD / HAKIOS_AUDIO_FRAME) + 256u;
    uint32_t start = A51_DMA_FRAMES, frames = 0;
    for (unsigned i = 0; i < 240; i++) { /* 60 ms, nearly three 48 kHz periods */
        delay(250);
        sink_status = audio_rd(abox_base + status_off);
        uint32_t pos = a51_dma_read_frame(sink_status);
        if (pos >= A51_DMA_FRAMES) continue;
        if (start == A51_DMA_FRAMES) start = pos;
        frames = (pos + A51_DMA_FRAMES - start) % A51_DMA_FRAMES;
        if (frames >= target_frames) break;
    }
    char line[224];
    snprintf(line, sizeof(line), "a51audio: RDMA%u SIFS1 UAIF2 route=%08x spus0=%08x spus1=%08x sbank=%08x limit=%08x rdma=%08x status=%08x advanced_frames=%u uaif_error=%08x\n",
        id, audio_rd(abox_base + 0x0040), audio_rd(abox_base + 0x0200),
        audio_rd(abox_base + 0x0204), audio_rd(abox_base + sbank_off),
        audio_rd(abox_base + limit_off), audio_rd(abox_base + ctrl_off), sink_status, frames,
        audio_rd(abox_base + 0x052c));
    a51audio_log(line);
    return frames >= target_frames;
}

static int a51_audio_hardware_init(vm_offset_t cmu)
{
    static const uint16_t gates[] = {0x206c, 0x2040, 0x2008, 0x2018, 0x201c,
        0x2020, 0x202c, 0x2030, 0x203c, 0x2048, 0x204c, 0x2078, 0x207c,
        0x2080, 0x2084, 0x2088, 0x2094, 0x2098, 0x209c, 0x20a4, 0x20b0, 0x20b8};
    static const uint16_t qchs[] = {0x3020, 0x3014, 0x304c, 0x3040, 0x3060};
    char line[224];
    for (unsigned i = 0; i < sizeof(gates)/sizeof(gates[0]); i++) {
        uint32_t before = audio_rd(cmu + gates[i]), desired = a51_gate_value(before);
        audio_wr(cmu + gates[i], desired);
        uint32_t after = audio_rd(cmu + gates[i]);
        snprintf(line, sizeof(line), "gate %04x: %08x -> %08x\n", gates[i], before, after);
        a51audio_log(line);
        if ((after & ((1u << 28)|(3u << 20))) != (3u << 20)) return -1;
    }
    for (unsigned i = 0; i < sizeof(qchs)/sizeof(qchs[0]); i++) {
        uint32_t before = audio_rd(cmu + qchs[i]);
        audio_wr(cmu + qchs[i], a51_qch_value(before));
        uint32_t after = audio_rd(cmu + qchs[i]);
        snprintf(line, sizeof(line), "qch %04x: %08x -> %08x\n", qchs[i], before, after);
        a51audio_log(line);
        if ((after & 7u) != 6u) return -1;
    }
    vm_offset_t pinctrl = ml_io_map(0x14a60000UL, 0x1000);
    if (!pinctrl) return -1;
    audio_wr(pinctrl + 0x40, (audio_rd(pinctrl + 0x40) & ~0xffffu) | 0x2222u);
    audio_wr(pinctrl + 0x48, audio_rd(pinctrl + 0x48) & ~0xffffu);
    audio_wr(pinctrl + 0x4c, (audio_rd(pinctrl + 0x4c) & ~0xffffu) | 0x3333u);
    /* Retain the reference-supported 48k PLL plan used in the later source.
     * cmucal-node.c PLL_RATE_MPSK(1179648071,45,1,0,24319).
     * Fail on a real transition error rather than assuming a successful lock.
     */
    uint32_t con = audio_rd(cmu + 0x160);
    uint32_t mps = (45u << 16) | (1u << 8);
    uint32_t mpsmask = (1023u << 16) | (63u << 8) | 7u;
    const uint32_t pll_enable = 1u << 31, pll_locked = 1u << 29;
    const uint32_t pll_select = 1u << 4, pll_mux_busy = 1u << 7;
    if ((con & mpsmask) != mps || (audio_rd(cmu + 0x16c) & 65535u) != 24319u ||
        (con & (pll_enable | pll_locked)) != (pll_enable | pll_locked)) {
        /* Switch to the oscillator and stop PLL_AUD before changing its rate. */
        audio_wr(cmu + 0x160, con & ~pll_select);
        if (clock_wait(cmu, 0x160, pll_mux_busy, 0)) return -1;
        audio_wr(cmu + 0x160, audio_rd(cmu + 0x160) & ~pll_enable);
        if (clock_wait(cmu, 0x160, pll_locked, 0)) return -1;
        audio_wr(cmu + 0x16c, (audio_rd(cmu + 0x16c) & ~65535u) | 24319u);
        con = audio_rd(cmu + 0x160);
        audio_wr(cmu + 0x160, (con & ~mpsmask) | mps | pll_enable);
    }
    if (clock_wait(cmu, 0x160, pll_locked, pll_locked)) return -1;
    audio_wr(cmu + 0x160, audio_rd(cmu + 0x160) | pll_select);
    if (clock_wait(cmu, 0x160, pll_mux_busy, 0)) return -1;
    audio_wr(cmu + 0x1800, (audio_rd(cmu + 0x1800) & ~((1u << 28) | 511u)) | 47u);
    if (clock_wait(cmu, 0x1800, 1u << 16, 0)) return -1;
    uint32_t bclk = 0;
    uint32_t div = a51_bclk_div(audio_rd(cmu + 0x160), audio_rd(cmu + 0x16c), audio_rd(cmu + 0x1800), &bclk);
    snprintf(line, sizeof(line), "PLL=%08x K=%08x AUDIF=%08x BCLK estimate=%u divider=%u\n",
        audio_rd(cmu + 0x160), audio_rd(cmu + 0x16c), audio_rd(cmu + 0x1800), bclk, div);
    a51audio_log(line);
    if (!div) return -1;
    audio_wr(cmu + 0x182c, (audio_rd(cmu + 0x182c) & ~((1u << 28)|511u)) | (div - 1));
    if (clock_wait(cmu, 0x182c, 1u << 16, 0)) return -1;
    audio_wr(cmu + 0x1018, audio_rd(cmu + 0x1018) & ~((1u << 28)|1u));
    if (clock_wait(cmu, 0x1018, 1u << 16, 0)) return -1;
    if (a51_enable_dram_link() != 0) return -1;
    vm_offset_t sysmmu = ml_io_map(0x14920000UL, 0x1000);
    if (!sysmmu) return -1;
    audio_wr(sysmmu, 0u);
    if (audio_rd(sysmmu) != 0) {
        snprintf(line, sizeof(line), "a51audio: SysMMU bypass failed, control=%08x\n", audio_rd(sysmmu));
        a51audio_log(line);
        return -1;
    }

    /* 5. ABOX system registers & UAIF2 interface */
    abox_base = ml_io_map(0x14a50000UL, 0x10000);
    if (abox_base) {
        /* Power on ABOX system and keep dynamic clocks / Q-channels awake for SPUS/RDMA/UAIF2. */
        audio_wr(abox_base + 0x0010, 1u);
        audio_wr(abox_base + 0x0030, 0x7fffffffu); /* ABOX_DYN_CLOCK_OFF */
        audio_wr(abox_base + 0x0038, 0x7fffffffu); /* ABOX_QCHANNEL_DISABLE */
        audio_wr(abox_base + 0x0050, 0x000004e1u); /* ABOX_TICK_DIV_RATIO */

        /* Samsung clears the timer for the SIFS connected to a serial
         * output. SIFS1 uses bits [31:16], SIFS0 uses [15:0]. */
        audio_wr(abox_base + 0x0280, audio_rd(abox_base + 0x0280) & 0xffffu);

        /* UAIF2 CTRL1: 16-bit 2ch I2S, BCLK polarity 1 (NB_NF), slot_max=1, sbit_max=15 -> 0x0984F000 */
        audio_wr(abox_base + 0x0524, 0x0984F000);

        /* ABOX is I2S master; enable DATA_MODE (bit 4) and stop spk (bit 0) until route verification. */
        uint32_t uaif = (audio_rd(abox_base + 0x0520) & ~((15u << 24) | 31u)) | (4u << 24) | (1u << 4) | (1u << 2);
        audio_wr(abox_base + 0x0520, uaif);

        dma_virt_buffer = (int16_t *)ml_io_map(A51_DMA_BASE_PA, A51_DMA_BUFFER_SIZE);
        if (!dma_virt_buffer) return -1;
        volatile uint32_t *words = (volatile uint32_t *)dma_virt_buffer;
        for (uint32_t f = 0; f < A51_DMA_FRAMES; f++) words[f] = 0;
        a51_dcache_clean(words, A51_DMA_BUFFER_SIZE);
        dma_write_frame_offset = 0;
        dma_writer_started = false;

        static const uint32_t rdma_candidates[] = {7u, 0u};
        for (unsigned c = 0; c < sizeof(rdma_candidates)/sizeof(rdma_candidates[0]); c++) {
            uint32_t id = rdma_candidates[c];
            uint32_t rdma_before = audio_rd(abox_base + a51_rdma_off(id, RDMA_REG_CTRL));
            uint32_t burst = (rdma_before & (15u << 19)) ? (rdma_before & (15u << 19)) : (8u << 19);
            /* FORMAT=9 (16-bit stereo), BUF_UPDATE=1 (bit 5), BUF_TYPE=0 (bit 4, circular ring). */
            uint32_t rdma_ctrl = (rdma_before & ~((15u << 19) | 0x1fffu)) | burst | 0x0920u;
            if (a51_start_playback_route(id, rdma_ctrl, uaif)) {
                active_rdma_id = id;
                return 0;
            }
            snprintf(line, sizeof(line), "a51audio: RDMA%u setup failed: power=%08x ctrl0=%08x ctrl1=%08x bank_limit=%08x sbank=%08x base=%08x end=%08x period=%08x str_point=%08x\n",
                id, audio_rd(abox_base + 0x0014),
                audio_rd(abox_base + a51_rdma_off(id, RDMA_REG_CTRL)),
                audio_rd(abox_base + a51_rdma_off(id, RDMA_REG_CTRL1)),
                audio_rd(abox_base + a51_rdma_off(id, RDMA_REG_BANK_LIMIT)),
                audio_rd(abox_base + 0x0220u + id * 4u),
                audio_rd(abox_base + a51_rdma_off(id, RDMA_REG_BASE)),
                audio_rd(abox_base + a51_rdma_off(id, RDMA_REG_END)),
                audio_rd(abox_base + a51_rdma_off(id, RDMA_REG_PERIOD)),
                audio_rd(abox_base + a51_rdma_off(id, RDMA_REG_START)));
            a51audio_log(line);
            audio_wr(abox_base + 0x0520, uaif);
            audio_wr(abox_base + a51_rdma_off(id, RDMA_REG_CTRL), rdma_ctrl);
        }
    }
    return -1;
}

/* =========================================================================
 * TAS2562 Smart Amp Bring-up (invoked AFTER clocks and pinmux are active!)
 * ========================================================================= */
static int tas2562_bringup(void)
{
    const uint8_t power_mode_mask = 0x03, clock_fault = 0x04;
    char log[256];
    amp_gpio = ml_io_map(0x11c20000UL, 0x1000);
    if (!amp_gpio) {
        a51audio_log("a51audio: failed to map CMGP GPIO (0x11C20000)\n");
        return -1;
    }

    /* 1. Configure internal pull-ups on I2C lines: gpm2-0 (SCL) and gpm3-0 (SDA) */
    audio_wr(amp_gpio + 0x040 + 8, 3u);  /* gpm2-0 PUD = EXYNOS_PIN_PULL_UP */
    audio_wr(amp_gpio + 0x060 + 8, 3u);  /* gpm3-0 PUD = EXYNOS_PIN_PULL_UP */
    audio_wr(amp_gpio + 0x040 + 12, 3u); /* gpm2-0 DRV = 4x */
    audio_wr(amp_gpio + 0x060 + 12, 3u); /* gpm3-0 DRV = 4x */

    /* Release lines to high-Z input */
    amp_line(0x040, true);
    amp_line(0x060, true);
    delay(100);

    /* Diagnostic bus idle check */
    int scl_idle = amp_read_scl();
    int sda_idle = amp_read_sda();
    snprintf(log, sizeof(log), "a51audio: CMGP I2C bus state: SCL=%d, SDA=%d\n", scl_idle, sda_idle);
    a51audio_log(log);

    /* Run bus recovery in case slave was previously stuck in data phase */
    amp_bus_recovery();

    /* 2. Hardware Reset Sequence: gpm0-0 (spk_en / ti,reset-gpio)
     * Active LOW pulse: 20ms LOW, then 20ms HIGH
     */
    vm_offset_t p_rst = amp_gpio + 0x000;
    audio_wr(p_rst + 8, 3u);  /* pull-up */
    audio_wr(p_rst + 12, 3u); /* max drive */
    /* Drive LOW (Reset active) */
    audio_wr(p_rst + 4, audio_rd(p_rst + 4) & ~1u);
    audio_wr(p_rst + 0, (audio_rd(p_rst + 0) & ~15u) | 1u);
    __asm__ volatile("dsb sy" ::: "memory");
    delay(20000); /* 20 ms reset pulse */

    /* Drive HIGH (Reset released / enabled) */
    audio_wr(p_rst + 4, audio_rd(p_rst + 4) | 1u);
    __asm__ volatile("dsb sy" ::: "memory");
    delay(20000); /* 20 ms reset recovery */
    a51audio_log("a51audio: TAS2562 hardware reset completed (gpm0-0 driven HIGH)\n");

    /* Invalidate cached book/page after hardware reset */
    current_book = -1;
    current_page = -1;

    /* 3. Probe: Read Silicon ID from Book 0, Page 0, Reg 0x7D (TAS2562_REVISIONANDPGID) */
    uint8_t id = 0;
    int err = amp_read(0, 0, 0x7D, &id);
    snprintf(log, sizeof(log), "a51audio: TAS2562 probe: silicon_id=0x%02x (err=%d, SCL=%d, SDA=%d)\n",
             id, err, amp_read_scl(), amp_read_sda());
    a51audio_log(log);

    if (err != 0) {
        a51audio_log("a51audio: TAS2562 I2C probe failed; aborting amplifier configuration\n");
        return err;
    }

    /* 4. Software Reset: Book 0, Page 0, Reg 0x01 = 0x01 */
    if (amp_write(0, 0, 0x01, 0x01) != 0) return -1;
    delay(20000); /* 20 ms post-SW-reset settling */
    current_book = -1;
    current_page = -1;

    /* 5. Configure Hardware Settings matching Exynos 9611 Android Kernel */
    /* Book 0, Page 0 */
    if (amp_write(0, 0, 0x04, 0xCF) != 0) return -1; /* MISCCONFIG0: auto retry all faults */
    if (amp_write(0, 0, 0x0A, 0x03) != 0) return -1; /* TDMConfigurationReg4: Exynos slot mode */
    if (amp_write(0, 0, 0x38, 0x0C) != 0) return -1; /* CLOCKCONFIGURATION: matches live LineageOS */
    if (amp_write(0, 0, 0x35, 0x78) != 0) return -1; /* BOOSTSLOPE */
    if (amp_write(0, 0, 0x3B, 0x38) != 0) return -1; /* VBATFILTER */
    if (amp_write(0, 0, 0x3C, 0x3C) != 0) return -1; /* CLASSHRELEASETIMER */

    /* Book 0, Page 0xFD: Class-D & Internal Boost Oscillator (ti,bst-clk-src = 1) */
    if (amp_write(0, 0xFD, 0x0D, 0x0D) != 0) return -1; /* TESTPAGECONFIGURATION */
    if (amp_write(0, 0xFD, 0x19, 0x80) != 0) return -1; /* CLASSDCONFIGURATION1 */
    if (amp_write(0, 0xFD, 0x32, 0x49) != 0) return -1; /* CLASSDCONFIGURATION2 */
    if (amp_write(0, 0xFD, 0x33, 0x8E) != 0) return -1; /* CLASSDCONFIGURATION3 */
    if (amp_write(0, 0xFD, 0x3F, 0x21) != 0) return -1; /* CLASSDCONFIGURATION4 */
    if (amp_write(0, 0xFD, 0x5F, 0xC5) != 0) return -1; /* EFFICIENCYCONFIGURATION: OSC_BOOST_CLK enabled */
    if (amp_write(0, 0xFD, 0x0D, 0x0D) != 0) return -1; /* Confirm test page config */

    /* Book 0, Page 0: Audio format, Volume, Power */
    if (amp_write(0, 0, 0x06, 0x09) != 0) return -1; /* 48 kHz sample rate (matches live LineageOS) */
    if (amp_write(0, 0, 0x07, 0x02) != 0) return -1; /* I2S rising edge (matches ABOX NB_NF 0x0984F000), 1-bit offset */
    if (amp_write(0, 0, 0x08, 0x20) != 0) return -1; /* TDMConfigurationReg2 (matches live LineageOS) */
    if (amp_write(0, 0, 0x09, 0x10) != 0) return -1; /* TDMConfigurationReg3 (matches live LineageOS) */
    if (amp_write(0, 0, 0x0B, 0x42) != 0) return -1; /* IV slot config */
    if (amp_write(0, 0, 0x0C, 0x40) != 0) return -1;
    if (amp_write(0, 0, 0x31, 0x40) != 0) return -1; /* DIGITALINPUTPINPULLDOWN (matches live LineageOS) */
    if (amp_write(0, 0, 0x3E, 0x00) != 0) return -1; /* TAS2562_ICN_SW_REG: disable ICN squelch muting */
    if (amp_write(0, 0, 0x03, 0x20) != 0) return -1; /* Playback Volume/Level (+18 dB, matches live LineageOS) */

    /* 6. Clear latched interrupts while clocks are running and transition to ACTIVE */
    uint8_t pwr = 0xFF, irq = 0xFF;
    for (int retry = 0; retry < 15; retry++) {
        if (amp_write(0, 0, 0x30, 0x1D) != 0) return -1; /* INTERRUPTCONFIGURATION: preserve 0x19 + LTCHINTCLEAR */
        if (amp_read(0, 0, 0x24, &irq) != 0) return -1;   /* TAS2562_LATCHEDINTERRUPTREG0: read and clear */
        if (amp_write(0, 0, 0x02, 0x00) != 0) return -1; /* TAS2562_POWERCONTROL: ACTIVE */
        delay(6000);                 /* 6ms settling */
        if (amp_read(0, 0, 0x02, &pwr) != 0) return -1;
        if (amp_read(0, 0, 0x24, &irq) != 0) return -1;
        if ((pwr & power_mode_mask) == 0 && (irq & clock_fault) == 0) {
            break;
        }
    }
    snprintf(log, sizeof(log), "a51audio: TAS2562 power_mode=0x%02x, latched_irq=0x%02x\n", pwr, irq);
    a51audio_log(log);

    /* Check the mode bits and clock fault before reading optional telemetry. */
    uint8_t liveirq = 0;
    if (amp_read(0, 0, 0x1F, &liveirq) != 0) return -1;
    snprintf(log, sizeof(log), "a51audio: TAS2562 live IRQ=0x%02x\n", liveirq);
    a51audio_log(log);
    if ((pwr & power_mode_mask) != 0 || ((irq | liveirq) & clock_fault) != 0) return -1;

    uint8_t intstatus = 0, vbat_msb = 0, vbat_lsb = 0;
    if (amp_read(0, 0, 0x78, &intstatus) == 0 &&
        amp_read(0, 0, 0x2A, &vbat_msb) == 0 && amp_read(0, 0, 0x2B, &vbat_lsb) == 0) {
        uint32_t vbat_mv = (((uint32_t)vbat_msb << 4) | (vbat_lsb >> 4)) * 61 / 10;
        snprintf(log, sizeof(log), "a51audio: TAS2562 instrumentation: INTSTATUS=0x%02x (ClassD=%d, DAC=%d), VBAT=%u mV\n",
            intstatus, !!(intstatus & 0x04), !!(intstatus & 0x08), vbat_mv);
        a51audio_log(log);
    }
    return 0;
}

/* =========================================================================
 * Driver Initialization Entry Point
 * ========================================================================= */
static void a51audio_init(void)
{
    uint32_t step = 0;
    if (!PE_parse_boot_argn("a51audio", &step, sizeof(step))) {
        step = 4; /* Default to fully enabled audio on A51 */
    }
    if (step == 0) return;

    a51audio_log("a51audio: initializing Galaxy A51 audio subsystem...\n");

    /* 1. Verify PMU DISPAUD power domain */
    vm_offset_t pmu = ml_io_map(0x11860000UL, 0x5000);
    if (!pmu) {
        a51audio_log("a51audio: PMU mapping failed; aborting\n");
        return;
    }
    uint32_t status = audio_rd(pmu + 0x4004);
    if ((status & 0xf) != 0xf) {
        a51audio_log("a51audio: DISPAUD power domain is off\n");
        return;
    }

    /* 2. Map CMU_DISPAUD */
    vm_offset_t cmu = ml_io_map(0x14980000UL, 0x4000);
    if (!cmu) {
        a51audio_log("a51audio: CMU mapping failed; aborting\n");
        return;
    }

    /* 3. Configure Exynos hardware pinmux, clocks, ABOX routing & DMA FIRST */
    /* Samsung abox_pad_retention(false), Exynos9610 PMU layout. The
     * DISPAUD power status alone does not release the I2S pins. */
    uint32_t pad = audio_rd(pmu + 0x3048);
    audio_wr(pmu + 0x3048, pad | (1u << 28));
    char pad_line[100];
    snprintf(pad_line, sizeof(pad_line), "a51audio: ABOX pad release %08x -> %08x\n", pad, audio_rd(pmu + 0x3048));
    a51audio_log(pad_line);
    if (a51_audio_hardware_init(cmu) != 0) {
        a51audio_log("a51audio: hardware setup failed; sink unavailable\n");
        return;
    }

    /* 4. Bring up TAS2562 Smart Amp (now that BCLK is actively running!) */
    int amp_status = tas2562_bringup();

    if (amp_status != 0) {
        if (amp_gpio != 0) {
            (void)amp_write(0, 0, 0x02, 0x02); /* shutdown */
        }
        audio_wr(abox_base + a51_rdma_off(active_rdma_id, RDMA_REG_CTRL),
            audio_rd(abox_base + a51_rdma_off(active_rdma_id, RDMA_REG_CTRL)) & ~1u);
        audio_wr(abox_base + 0x0520, audio_rd(abox_base + 0x0520) & ~1u);
        a51audio_log("a51audio: amp configuration failed; sink unavailable\n");
        return;
    }

    /* 5. Register with Darwin / CoreAudio as primary output sink */
    audio_sink_active = true;
    hakios_audio_set_sink("Galaxy A51 Speaker (TAS2562 / ABOX)", a51_audio_sink);

    char msg[128];
    snprintf(msg, sizeof(msg), "a51audio: registered speaker sink with CoreAudio (amp_status=%d)\n", amp_status);
    a51audio_log(msg);
}

STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, a51audio_init);
