/*
 * Exynos 9611 (SM-A515F, Galaxy A51) USB 2.0 device-mode PHY glue for redwood_dwc3.c.
 * Register addresses and init sequence match devices/a51/uefi PlatformUsbfnLib/BoardInit.c.
 */
#include <stdint.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include "redwood_usb_glue.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void delay(int usec);

#define CMU_TOP_PA              0x12100000ULL
#define CMU_USB_PA              0x13030000ULL
#define CMU_GATE_FORCE_ON       ((1u << 21) | (1u << 20))

#define PMU_PA                  0x11860000ULL
#define PMU_USBDRD_PHY_CTRL     0x0704u
#define PMU_PHY_MASK            0x3u

#define USBCON_PA               0x131D0000ULL
#define USBCON_SIZE             0x1000u
#define DWC3_PA                 0x13200000ULL
#define DWC3_SIZE               0x10000u

#define CTRL_VER                0x00u
#define LINK_CTRL               0x04u
#define LINK_PORT               0x08u
#define CLKRST                  0x20u
#define COMBO_PMA_CTRL          0x48u
#define UTMI                    0x50u
#define HSP                     0x54u
#define HSP_TUNE                0x58u
#define HSP_TEST                0x5Cu

#define LINKCTRL_PIPE3_FORCE_RX_ELEC_IDLE (1u << 18)
#define LINKCTRL_PIPE3_FORCE_PHY_STATUS   (1u << 17)
#define LINKCTRL_PIPE3_FORCE_EN           (1u << 16)
#define LINKCTRL_DIS_QACT_LINKGATE        (1u << 12)
#define LINKCTRL_DIS_QACT_ID0             (1u << 11)
#define LINKCTRL_DIS_QACT_VBUS_VALID      (1u << 10)
#define LINKCTRL_DIS_QACT_BVALID          (1u << 9)
#define LINKCTRL_FORCE_QACT               (1u << 8)
#define LINKCTRL_BUS_FILTER_BYPASS(x)     (((x) & 0xFu) << 4)
#define LINKPORT_HUB_PORT_SEL_OCD_U3      (1u << 3)
#define LINKPORT_HUB_PORT_SEL_OCD_U2      (1u << 2)

#define CLKRST_PHY_SW_RST                 (1u << 3)
#define CLKRST_PHY_RST_SEL                (1u << 2)
#define CLKRST_PORT_RST                   (1u << 1)
#define CLKRST_LINK_SW_RST                (1u << 0)

#define PMA_LOW_PWR                       (1u << 4)
#define UTMI_FORCE_VBUSVALID              (1u << 5)
#define UTMI_FORCE_BVALID                 (1u << 4)
#define UTMI_DP_PULLDOWN                  (1u << 3)
#define UTMI_DM_PULLDOWN                  (1u << 2)
#define UTMI_FORCE_SUSPEND                (1u << 1)
#define UTMI_FORCE_SLEEP                  (1u << 0)
#define HSP_VBUSVLDEXTSEL                 (1u << 13)
#define HSP_VBUSVLDEXT                    (1u << 12)
#define HSP_EN_UTMISUSPEND                (1u << 9)
#define HSP_COMMONONN                     (1u << 8)

#define TUNE_TXVREF(x)                    (((uint32_t)(x) & 0xFu) << 28)
#define TUNE_TXRISE(x)                    (((uint32_t)(x) & 0x3u) << 24)
#define TUNE_TXRES(x)                     (((uint32_t)(x) & 0x3u) << 21)
#define TUNE_TXPREEMPA_PLUS               (1u << 20)
#define TUNE_TXPREEMPA(x)                 (((uint32_t)(x) & 0x3u) << 18)
#define TUNE_HSXV(x)                      (((uint32_t)(x) & 0x3u) << 16)
#define TUNE_TXFSLS(x)                    (((uint32_t)(x) & 0xFu) << 12)
#define TUNE_SQRX(x)                      (((uint32_t)(x) & 0x7u) << 8)
#define TUNE_OTG(x)                       (((uint32_t)(x) & 0x7u) << 4)
#define TUNE_COMPDIS(x)                   (((uint32_t)(x) & 0x7u) << 0)
#define TUNE_MASK                         (TUNE_TXVREF(0xF) | TUNE_TXRISE(3) | TUNE_TXRES(3) | TUNE_TXPREEMPA_PLUS | \
                                           TUNE_TXPREEMPA(3) | TUNE_HSXV(3) | TUNE_TXFSLS(0xF) | TUNE_SQRX(7) | \
                                           TUNE_OTG(7) | TUNE_COMPDIS(7))
#define HSP_TEST_SIDDQ                    (1u << 24)
#define HSP_TEST_LINESTATE(x)             (((x) >> 20) & 3u)

#define GUSB2_PHYIF_16                    (1u << 3)
#define GUSB2_USBTRDTIM(n)                ((uint32_t)(n) << 10)
#define GUSB2_USBTRDTIM_MASK              GUSB2_USBTRDTIM(0xF)
#define GUSB2_ULPI_UTMI                   (1u << 4)
#define GUSB3_SUSPHY                      (1u << 17)

static vm_offset_t usbcon, pmu, cmu_top, cmu_usb;
static bool mapped;
static const char *const linestates[4] = { "SE0", "J", "K", "SE1" };

static inline uint32_t rd(vm_offset_t b, uint32_t o) { return *(volatile uint32_t *)(b + o); }
static inline void
wr(vm_offset_t b, uint32_t o, uint32_t v)
{
	*(volatile uint32_t *)(b + o) = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static bool
map_all(usb_glue_say_t say)
{
	if (!mapped) {
		pmu = ml_io_map(PMU_PA, 0x1000);
		usbcon = ml_io_map(USBCON_PA, USBCON_SIZE);
		cmu_top = ml_io_map(CMU_TOP_PA, 0x3000);
		cmu_usb = ml_io_map(CMU_USB_PA, 0x3000);
		if (pmu == 0 || usbcon == 0 || cmu_top == 0 || cmu_usb == 0) {
			say("usb: exynos9611: could not map PMU/USBCON/CMU\n");
			return false;
		}
		mapped = true;
	}
	return true;
}

static void
clocks_on(void)
{
	static const uint32_t top_offs[] = { 0x2090, 0x2098 };
	static const uint32_t usb_offs[] = { 0x2034, 0x2038, 0x203C, 0x2040, 0x2044 };
	for (unsigned i = 0; i < sizeof(top_offs) / sizeof(top_offs[0]); i++) {
		wr(cmu_top, top_offs[i], rd(cmu_top, top_offs[i]) | CMU_GATE_FORCE_ON);
	}
	for (unsigned i = 0; i < sizeof(usb_offs) / sizeof(usb_offs[0]); i++) {
		wr(cmu_usb, usb_offs[i], rd(cmu_usb, usb_offs[i]) | CMU_GATE_FORCE_ON);
	}
}

static void
say_usbcon(usb_glue_say_t say, const char *when)
{
	uint32_t test = rd(usbcon, HSP_TEST);
	say("usb: exynos9611: %s: PMU %08x; VER %08x LINK_CTRL %08x CLKRST %08x UTMI %08x HSP %08x TEST %08x (SIDDQ %u, line %s)\n",
	    when, rd(pmu, PMU_USBDRD_PHY_CTRL), rd(usbcon, CTRL_VER), rd(usbcon, LINK_CTRL),
	    rd(usbcon, CLKRST), rd(usbcon, UTMI), rd(usbcon, HSP), test,
	    (test & HSP_TEST_SIDDQ) ? 1 : 0, linestates[HSP_TEST_LINESTATE(test)]);
}

static bool
e9611_look(usb_glue_say_t say, __unused uint32_t flags)
{
	if (!map_all(say)) {
		return false;
	}
	clocks_on();
	say_usbcon(say, "1: as found");
	uint32_t ver = rd(usbcon, CTRL_VER);
	return ver != 0 && ver != 0xffffffffu;
}

static void
change(uint32_t off, uint32_t set, uint32_t clear)
{
	wr(usbcon, off, (rd(usbcon, off) & ~clear) | set);
}

static int
e9611_phy_on(usb_glue_say_t say, __unused uint32_t flags)
{
	if (!map_all(say)) {
		return ENXIO;
	}
	clocks_on();
	wr(pmu, PMU_USBDRD_PHY_CTRL, rd(pmu, PMU_USBDRD_PHY_CTRL) | PMU_PHY_MASK);
	delay(10);
	uint32_t ver = rd(usbcon, CTRL_VER);
	if (ver == 0 || ver == 0xffffffffu) {
		say("usb: exynos9611: 2: USBCON VER %08x: not answering\n", ver);
		return ENXIO;
	}

	change(LINK_CTRL, LINKCTRL_DIS_QACT_ID0 | LINKCTRL_DIS_QACT_VBUS_VALID |
	    LINKCTRL_DIS_QACT_BVALID | LINKCTRL_DIS_QACT_LINKGATE, LINKCTRL_FORCE_QACT);
	delay(500);
	change(LINK_CTRL, LINKCTRL_FORCE_QACT, 0);
	delay(500);

	change(CLKRST, CLKRST_LINK_SW_RST, 0);
	delay(10);
	change(CLKRST, 0, CLKRST_LINK_SW_RST);

	change(CLKRST, CLKRST_PHY_SW_RST | CLKRST_PHY_RST_SEL | CLKRST_PORT_RST, 0);
	change(UTMI, 0, UTMI_FORCE_SUSPEND | UTMI_FORCE_SLEEP | UTMI_DP_PULLDOWN | UTMI_DM_PULLDOWN);
	change(HSP, HSP_EN_UTMISUSPEND | HSP_COMMONONN, 0);
	delay(100);

	change(LINK_CTRL, LINKCTRL_BUS_FILTER_BYPASS(0xF), 0);
	change(UTMI, UTMI_FORCE_BVALID | UTMI_FORCE_VBUSVALID, 0);
	change(HSP, HSP_VBUSVLDEXTSEL | HSP_VBUSVLDEXT, 0);
	change(HSP_TUNE, TUNE_TXVREF(0xF) | TUNE_TXPREEMPA(3) | TUNE_TXRES(3) | TUNE_TXRISE(3) |
	    TUNE_HSXV(3) | TUNE_TXFSLS(3) | TUNE_SQRX(7) | TUNE_COMPDIS(7) | TUNE_OTG(2), TUNE_MASK);
	change(HSP_TEST, 0, HSP_TEST_SIDDQ);
	delay(10);
	change(CLKRST, CLKRST_PHY_RST_SEL, CLKRST_PHY_SW_RST | CLKRST_PORT_RST);
	delay(75);
	change(LINK_PORT, LINKPORT_HUB_PORT_SEL_OCD_U3 | LINKPORT_HUB_PORT_SEL_OCD_U2, 0);
	change(LINK_CTRL, LINKCTRL_PIPE3_FORCE_EN | LINKCTRL_PIPE3_FORCE_RX_ELEC_IDLE, LINKCTRL_PIPE3_FORCE_PHY_STATUS);
	change(COMBO_PMA_CTRL, PMA_LOW_PWR, 0);
	say_usbcon(say, "2: done");
	return 0;
}

static void
e9611_phy_state(char *out, unsigned size)
{
	if (!mapped) {
		snprintf(out, size, "(not mapped)");
		return;
	}
	uint32_t test = rd(usbcon, HSP_TEST), utmi = rd(usbcon, UTMI);
	snprintf(out, size, "line %s, UTMI %08x (VBUS %u), SIDDQ %u",
	    linestates[HSP_TEST_LINESTATE(test)], utmi,
	    (utmi & UTMI_FORCE_VBUSVALID) ? 1 : 0, (test & HSP_TEST_SIDDQ) ? 1 : 0);
}

static void
e9611_phy_off(void)
{
	if (!mapped) {
		return;
	}
	change(UTMI, UTMI_FORCE_SUSPEND | UTMI_FORCE_SLEEP, UTMI_FORCE_BVALID | UTMI_FORCE_VBUSVALID);
	change(HSP, 0, HSP_VBUSVLDEXTSEL | HSP_VBUSVLDEXT);
	change(HSP_TEST, HSP_TEST_SIDDQ, 0);
	change(CLKRST, CLKRST_PHY_SW_RST | CLKRST_PHY_RST_SEL, 0);
	wr(pmu, PMU_USBDRD_PHY_CTRL, rd(pmu, PMU_USBDRD_PHY_CTRL) & ~PMU_PHY_MASK);
}

static const struct redwood_usb_glue exynos9611_glue = {
	.name = "exynos9611",
	.dwc3_pa = DWC3_PA,
	.dwc3_size = DWC3_SIZE,
	.look = e9611_look,
	.phy_on = e9611_phy_on,
	.phy_state = e9611_phy_state,
	.phy_off = e9611_phy_off,
	.gusb2_set = GUSB2_PHYIF_16 | GUSB2_USBTRDTIM(5),
	.gusb2_clear = GUSB2_PHYIF_16 | GUSB2_USBTRDTIM_MASK | GUSB2_ULPI_UTMI,
	.gfladj_mask = 0,
	.gfladj_value = 0,
	.gusb3_set = GUSB3_SUSPHY,
	.keep_guctl = true,
};

const struct redwood_usb_glue *
redwood_usb_glue_exynos9611(void)
{
	return &exynos9611_glue;
}
