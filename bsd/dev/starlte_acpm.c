/*
 * The Galaxy S9's (STARLTE, Exynos 9810) client of the APM's ACPM firmware, the only one on its mailbox in this tree.
 * Through it go the S2MPS18 PMIC's registers (IPC channel 2, over SPEEDY 0x141C0000, which the APM owns: the touch screen's
 * supplies, vdd_g3d for starlte_gpu.c, the SD card's and the RTC's registers) and the DVFS requests (ipc channel index 0:
 * the fixed CPU rates at boot, the GPU's clock, the CPU governor through hakios.exynos_acpm_dvfs.c).
 *
 * Contract: the other drivers call <sys/hakios.exynos_acpm.h> (starlte_pmic_read/write, starlte_acpm_dvfs*,
 * starlte_acpm_sram_read): each call finds the firmware's channel table on first use and fails when there is none.
 * The touch driver, which powers its supplies through it and asks for the CPU rates from its thread, uses
 * starlte_acpm_priv.h. Polled; one request at a time under a mutex, so thread context only.
 * (Split out of bsd/dev/starlte_touch.c, where it began as the touch supplies' way to the PMIC.)
 *
 * Protocol from the vendor drivers/soc/samsung/acpm (acpm_ipc.c
 * acpm_ipc_send_data, fw_header/framework.h, acpm_mfd.c):
 *   SRAM 0x02039000, framework at +0x7f00: +0x08 channel array offset,
 *   +0x18 ipc_ap_max; channels are 0x48 bytes: +0x00 id, +0x10/+0x14
 *   AP->APM rear/front, +0x18 AP->APM base, +0x28/+0x2c APM->AP
 *   rear/front, +0x30 APM->AP base, +0x34 q_len, +0x38 q_elem_size (all
 *   SRAM offsets). Send: slot at base + size * front, front = next, then
 *   INTGR0 (mailbox +0x08) = (1 << id) << 16. Reply: APM->AP queue entry
 *   whose word 0 bits 21:16 match the sequence; consume by advancing rear,
 *   INTCR1 (+0x20) = 1 << id when empty.
 *   PMIC command: w0 = type << 8 | reg (type 1 = PMIC, 0 = TOP), w1 =
 *   function (0 read, 1 write | value << 8); reply w1 [15:8] value,
 *   [31:24] result (0 ok).
 */
#if defined(ARM64_BOARD_CONFIG_STARLTE)
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/locks.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.exynos_acpm.h>
#include <sys/hakios.xnu.h>
#include "starlte_acpm_priv.h"

static inline uint32_t
acpm_io_rd(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile ("dmb oshld" ::: "memory");
	return v;
}

static inline void
acpm_io_wr(vm_offset_t base, uint32_t off, uint32_t v)
{
	__asm__ volatile ("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = v;
}

#define ACPM_MBOX_PA            0x14100000u
#define ACPM_SRAM_PA            0x02039000u
#define ACPM_SRAM_SIZE          0x30000u
#define ACPM_INITDATA           0x7f00u
#define ACPM_PMIC_CH            2u

static vm_offset_t acpm_mbox, acpm_sram;
static uint32_t acpm_ch;                /* SRAM offset of channel 2 */
static uint32_t acpm_chans, acpm_ap_max;
static uint32_t acpm_seq;
/* One ACPM command at a time: touch power and the CPU rates (starlte_touch.c's thread), vdd_g3d from
 * bsd/dev/starlte_gpu.c (starlte_pmic_read/write below). */
static LCK_GRP_DECLARE(acpm_lck_grp, "starlte_acpm");
static LCK_MTX_DECLARE(acpm_lock, &acpm_lck_grp);

static inline uint32_t
acpm_rd(uint32_t off)
{
	return acpm_io_rd(acpm_sram, off);
}

static inline void
acpm_wr(uint32_t off, uint32_t v)
{
	acpm_io_wr(acpm_sram, off, v);
}

static bool
acpm_init(void)
{
	acpm_mbox = ml_io_map(ACPM_MBOX_PA, 0x1000);
	acpm_sram = ml_io_map(ACPM_SRAM_PA, ACPM_SRAM_SIZE);
	uint32_t chans = acpm_rd(ACPM_INITDATA + 0x08);
	uint32_t ap_max = acpm_rd(ACPM_INITDATA + 0x18);
	char build[26];
	for (unsigned i = 0; i < 24; i += 4) {
		uint32_t w = acpm_rd(ACPM_INITDATA + 0x60 + i);
		for (unsigned b = 0; b < 4; b++) {
			char c = (char)(w >> (8 * b));
			build[i + b] = (c >= 32 && c < 127) ? c : '.';
		}
	}
	build[24] = 0;
	printf("STARLTE ACPM: channels at %#x, ap_max %u, build \"%s\"\n", chans, ap_max, build);
	if (!ap_max || ap_max > 32 || chans >= ACPM_SRAM_SIZE - ap_max * 0x48) {
		return false;
	}
	acpm_chans = chans;
	acpm_ap_max = ap_max;
	for (uint32_t i = 0; i < ap_max; i++) {
		uint32_t c = chans + i * 0x48;
		if (acpm_rd(c) == ACPM_PMIC_CH) {
			acpm_ch = c;
			printf("STARLTE ACPM: ch %u at %#x type %u q_len %u elem %u tx base %#x rx base %#x poll %u\n",
			    ACPM_PMIC_CH, c, acpm_rd(c + 0x0c), acpm_rd(c + 0x34), acpm_rd(c + 0x38),
			    acpm_rd(c + 0x18), acpm_rd(c + 0x30), acpm_rd(c + 0x44));
			uint32_t qlen = acpm_rd(c + 0x34), esz = acpm_rd(c + 0x38);
			if (!qlen || qlen > 64 || esz < 16 || esz > 64 || (esz & 3)) {
				return false;
			}
			return true;
		}
	}
	printf("STARLTE ACPM: no channel %u\n", ACPM_PMIC_CH);
	return false;
}

/* SRAM offset of the descriptor for channel id, or 0. */
static uint32_t
acpm_find(uint32_t id)
{
	for (uint32_t i = 0; i < acpm_ap_max; i++) {
		uint32_t c = acpm_chans + i * 0x48;
		if (acpm_rd(c) == id) {
			uint32_t qlen = acpm_rd(c + 0x34), esz = acpm_rd(c + 0x38);
			return (qlen && qlen <= 64 && esz >= 16 && esz <= 64 && !(esz & 3)) ? c : 0;
		}
	}
	return 0;
}

/* One command on channel id (descriptor c), polled; reply copied back. */
static bool
acpm_send_on_locked(uint32_t c, uint32_t id, uint32_t cmd[4])
{
	uint32_t qlen = acpm_rd(c + 0x34), esz = acpm_rd(c + 0x38);
	uint32_t tx_rear = acpm_rd(c + 0x10), tx_front = acpm_rd(c + 0x14), tx_base = acpm_rd(c + 0x18);
	uint32_t rx_rear = acpm_rd(c + 0x28), rx_front = acpm_rd(c + 0x2c), rx_base = acpm_rd(c + 0x30);

	uint32_t front = acpm_rd(tx_front), next = (front + 1) % qlen;
	for (unsigned us = 0; next == acpm_rd(tx_rear); us++) {
		if (us > 100000) {
			printf("STARLTE ACPM: tx queue full\n");
			return false;
		}
		delay(1);
	}
	if (++acpm_seq >= 64) {
		acpm_seq = 1;
	}
	uint32_t seq = acpm_seq;
	cmd[0] = (cmd[0] & ~(0x3fu << 16)) | (seq << 16);
	uint32_t slot = tx_base + esz * front;
	for (uint32_t i = 0; i < esz / 4; i++) {
		acpm_wr(slot + 4 * i, i < 4 ? cmd[i] : 0);
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	acpm_wr(tx_front, next);
	__asm__ volatile ("dsb sy" ::: "memory");
	acpm_io_wr(acpm_mbox, 0x08, (1u << id) << 16);    /* INTGR0 */

	for (unsigned us = 0; us < 100000; us++) {
		uint32_t rear = acpm_rd(rx_rear), rfront = acpm_rd(rx_front);
		for (uint32_t i = rear; i != rfront; i = (i + 1) % qlen) {
			uint32_t e = rx_base + esz * i;
			if (((acpm_rd(e) >> 16) & 0x3fu) != seq) {
				continue;
			}
			for (uint32_t w = 0; w < 4; w++) {
				cmd[w] = acpm_rd(e + 4 * w);
			}
			if (i != rear) {
				/* Keep the queue packed: move the rear entry here. */
				for (uint32_t w = 0; w < esz / 4; w++) {
					acpm_wr(e + 4 * w, acpm_rd(rx_base + esz * rear + 4 * w));
				}
			}
			rear = (rear + 1) % qlen;
			acpm_wr(rx_rear, rear);
			__asm__ volatile ("dsb sy" ::: "memory");
			if (rear == acpm_rd(rx_front)) {
				acpm_io_wr(acpm_mbox, 0x20, 1u << id);    /* INTCR1 */
			}
			return true;
		}
		delay(1);
	}
	printf("STARLTE ACPM: ch %u: no reply to seq %u (rx rear %u front %u, intsr1 %#x)\n", id, seq,
	    acpm_rd(rx_rear), acpm_rd(rx_front), acpm_io_rd(acpm_mbox, 0x28));
	return false;
}

static bool
acpm_send_on(uint32_t c, uint32_t id, uint32_t cmd[4])
{
	lck_mtx_lock(&acpm_lock);
	bool ok = acpm_send_on_locked(c, id, cmd);
	lck_mtx_unlock(&acpm_lock);
	return ok;
}

static bool
acpm_send(uint32_t cmd[4])
{
	return acpm_send_on(acpm_ch, ACPM_PMIC_CH, cmd);
}

/*
 * CPU clocks through ACPM DVFS (vendor cal-if/acpm_dvfs.c): cmd = { domain, kHz, 0 = FREQ_REQ |
 * 1 = FREQ_GET, 0 }; ACPM sets the voltage itself. Domains (acpm_dvfs_exynos9810.h): cpucl0 = 2 (the
 * Cortex-A55s), cpucl1 = 3 (the Mongoose M3s). Linux sends these on ipc channel *index* 0 (its
 * acpm_dvfs.ch_num is never set), the DT names channel 5. S-Boot leaves both clusters at ~1.05 GHz
 * (measured, starlte_smp.c), where Settings' scrolling is CPU-bound (sbca's profile, boot65). So
 * by default: A55s 1690000 kHz, M3s 1794000 kHz, levels of exynos9810.dtsi (the M3s' limit with all
 * four busy and no OCP, max-freq-wo-ocp; there is no thermal control here, so not the 2.7 GHz
 * single-core level). Boot-arg starcpu=0: leave them; starcpu=LITTLE[,BIG] in kHz: those.
 * FREQ_GET answered 0 kHz on channel 0 earlier, so the result is judged by the clock survey.
 */
void
starlte_acpm_cpu_dvfs(void)
{
	char arg[32] = "";
	uint32_t little = 1690000, big = 1794000;
	if (PE_parse_boot_argn("starcpu", arg, sizeof(arg))) {
		if (arg[0] == '0' && arg[1] == 0) {
			printf("STARLTE DVFS: starcpu=0: CPU clocks left as S-Boot set them\n");
			return;
		}
		char *end = arg;
		little = (uint32_t)strtoul(arg, &end, 10);
		big = *end == ',' ? (uint32_t)strtoul(end + 1, NULL, 10) : big;
	}
	if (little > 1794000 || big > 1794000) {
		printf("STARLTE DVFS: %u/%u kHz above 1794000: not without thermal control\n", little, big);
		return;
	}
	/* channel index 0 as Linux, then the descriptor whose id is 5 as the DT says */
	uint32_t descs[2] = { acpm_chans, acpm_find(5) };
	for (unsigned d = 0; d < 2; d++) {
		uint32_t c = descs[d];
		if (c == 0) {
			continue;
		}
		uint32_t id = acpm_rd(c);
		uint32_t set0[4] = { 2, little, 0, 0 }, set1[4] = { 3, big, 0, 0 };
		bool ok0 = acpm_send_on(c, id, set0), ok1 = ok0 && acpm_send_on(c, id, set1);
		uint32_t get0[4] = { 2, 0, 1, 0 }, get1[4] = { 3, 0, 1, 0 };
		if (ok1) {
			(void)acpm_send_on(c, id, get0);
			(void)acpm_send_on(c, id, get1);
		}
		printf("STARLTE DVFS: channel id %u: cpucl0 %u kHz %s (reply %#x %#x %#x), cpucl1 %u kHz %s (reply %#x %#x "
		    "%#x); FREQ_GET says %u / %u kHz\n", id, little, ok0 ? "sent" : "no reply", set0[0], set0[1], set0[2], big,
		    ok1 ? "sent" : "no reply", set1[0], set1[1], set1[2], get0[1], get1[1]);
		if (ok1) {
			break;
		}
	}
	/*
	 * Not the buses: asking ACPM for MIF 2093000 / INT 667000 kHz here (DT levels) froze the phone
	 * at once, the display going green (boot69): the memory clock changes under the display's DMA
	 * with nothing coordinating it. Left as S-Boot set them.
	 */
}

bool
starlte_acpm_pmic_rd(uint32_t type, uint32_t reg, uint8_t *val)
{
	uint32_t cmd[4] = { (type & 0xfu) << 8 | (reg & 0xffu), 0, 0, 0 };
	if (!acpm_send(cmd) || (cmd[1] >> 24)) {
		printf("STARLTE ACPM: read %u:%#x failed (result %u)\n", type, reg, cmd[1] >> 24);
		return false;
	}
	*val = (uint8_t)(cmd[1] >> 8);
	return true;
}

bool
starlte_acpm_pmic_wr(uint32_t type, uint32_t reg, uint8_t val)
{
	uint32_t cmd[4] = { (type & 0xfu) << 8 | (reg & 0xffu), 1u | (uint32_t)val << 8, 0, 0 };
	if (!acpm_send(cmd) || (cmd[1] >> 24)) {
		printf("STARLTE ACPM: write %u:%#x=%#x failed (result %u)\n", type, reg, val, cmd[1] >> 24);
		return false;
	}
	return true;
}

/*
 * PMIC registers for other drivers (type 1 = PMIC, 0 = TOP), through the
 * same ACPM channel; the channel is looked up on first use if the touch
 * thread has not done it yet.
 */
bool
starlte_acpm_ready(void)
{
	lck_mtx_lock(&acpm_lock);
	bool ok = acpm_ch || acpm_init();
	lck_mtx_unlock(&acpm_lock);
	return ok;
}

uint32_t
starlte_acpm_ap_channels(void)
{
	return acpm_ap_max;
}

bool
starlte_pmic_read(uint32_t type, uint32_t reg, uint8_t *val)
{
	return starlte_acpm_ready() && starlte_acpm_pmic_rd(type, reg, val);
}

bool
starlte_pmic_write(uint32_t type, uint32_t reg, uint8_t val)
{
	return starlte_acpm_ready() && starlte_acpm_pmic_wr(type, reg, val);
}

/*
 * One ACPM DVFS request (cmd { domain, kHz, FREQ_REQ, 0 } on ipc channel index 0, as starlte_acpm_cpu_dvfs()):
 * for other drivers, the GPU's clock (domain g3d = 4) from bsd/dev/starlte_gpu.c.
 */
bool
starlte_acpm_dvfs(uint32_t domain, uint32_t khz)
{
	if (!starlte_acpm_ready() || acpm_chans == 0) {
		return false;
	}
	uint32_t cmd[4] = { domain, khz, 0, 0 };
	bool ok = acpm_send_on(acpm_chans, acpm_rd(acpm_chans), cmd);
	printf("STARLTE DVFS: domain %u %u kHz %s (reply %#x %#x %#x)\n", domain, khz, ok ? "sent" : "no reply",
	    cmd[0], cmd[1], cmd[2]);
	return ok;
}

/*
 * The CPU governor's way onto this client (bsd/dev/hakios.exynos_acpm_dvfs.c, for hakios.exynos_cpufreq.c, cpufreq_gov=1):
 * one DVFS request on the same descriptor as starlte_acpm_dvfs() (channel index 0), under this file's lock and sequence
 * numbers, so that the APM's mailbox has one client; no log line (the governor logs once a second). And the SRAM read, 32
 * bits, for the APM's fvmap: only above its faulting first pages (0x3000), read only.
 */
bool
starlte_acpm_dvfs_ready(void)
{
	return starlte_acpm_ready() && acpm_chans != 0;
}

bool
starlte_acpm_dvfs_send(uint32_t cmd[4])
{
	if (!starlte_acpm_dvfs_ready()) {
		return false;
	}
	return acpm_send_on(acpm_chans, acpm_rd(acpm_chans), cmd);
}

/*
 * One request on the channel whose id is `id` (its descriptor found by id, as acpm_find()), for the channels other than the
 * PMIC's and DVFS's: MIF's FVP table on channel 1 (starlte_mif_dark.c, mif_dark=), as Samsung's exynos9810_bus_mif.c sends it
 * and Scion's hakios.exynos_acpm.c request_queue()/request_buffer() do. A queue (q_len > 1) goes as every request here
 * (acpm_send_on_locked()); a single-slot buffer (q_len <= 1): INTCR1 cleared, the four words at the request base, the
 * doorbell, INTSR1's bit waited for (1 s), the answer's four words from the answer base, INTCR1 cleared again. False: no
 * such channel, or no answer.
 */
bool
starlte_acpm_send_id(uint32_t id, uint32_t cmd[4])
{
	if (!starlte_acpm_ready() || id >= 16) {
		return false;
	}
	lck_mtx_lock(&acpm_lock);
	uint32_t c = 0;
	for (uint32_t i = 0; i < acpm_ap_max; i++) {
		if ((acpm_rd(acpm_chans + i * 0x48) & 0xffu) == id) {
			c = acpm_chans + i * 0x48;
			break;
		}
	}
	bool ok = false;
	uint32_t qlen = c != 0 ? acpm_rd(c + 0x34) : 0, esz = c != 0 ? acpm_rd(c + 0x38) : 0;
	uint32_t in_base = c != 0 ? acpm_rd(c + 0x18) : 0, out_base = c != 0 ? acpm_rd(c + 0x30) : 0;
	if (c == 0) {
		printf("STARLTE ACPM: no channel %u\n", id);
	} else if (qlen > 1) {
		ok = qlen <= 64 && esz >= 16 && esz <= 64 && !(esz & 3) && acpm_send_on_locked(c, id, cmd);
	} else if (in_base >= 0x3000u && in_base <= ACPM_SRAM_SIZE - 16 && out_base >= 0x3000u && out_base <= ACPM_SRAM_SIZE - 16) {
		if (++acpm_seq >= 64) {
			acpm_seq = 1;
		}
		cmd[0] = (cmd[0] & ~(0x3fu << 16)) | (acpm_seq << 16);
		acpm_io_wr(acpm_mbox, 0x20, 1u << id);    /* INTCR1 */
		for (uint32_t w = 0; w < 4; w++) {
			acpm_wr(in_base + 4 * w, cmd[w]);
		}
		__asm__ volatile ("dsb sy" ::: "memory");
		acpm_io_wr(acpm_mbox, 0x08, (1u << id) << 16);    /* INTGR0 */
		for (unsigned us = 0; us < 1000000; us += 50) {
			if (acpm_io_rd(acpm_mbox, 0x28) & (1u << id)) {    /* INTSR1 */
				for (uint32_t w = 0; w < 4; w++) {
					cmd[w] = acpm_rd(out_base + 4 * w);
				}
				acpm_io_wr(acpm_mbox, 0x20, 1u << id);
				ok = true;
				break;
			}
			delay(50);
		}
		if (!ok) {
			printf("STARLTE ACPM: ch %u (a buffer): no answer\n", id);
		}
	} else {
		printf("STARLTE ACPM: ch %u: its buffers are not where they may be touched (%#x, %#x)\n", id, in_base, out_base);
	}
	lck_mtx_unlock(&acpm_lock);
	return ok;
}

bool
starlte_acpm_sram_read(uint32_t off, uint32_t *value)
{
	if (acpm_sram == 0 || (off & 3) || off < 0x3000u || off > ACPM_SRAM_SIZE - 4) {
		return false;
	}
	*value = acpm_rd(off);
	return true;
}
#endif /* ARM64_BOARD_CONFIG_STARLTE */
