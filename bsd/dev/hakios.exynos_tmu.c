/*
 * Ported to the Starbite iOS 27 (xnu-12377) STARLTE tree from HakiOS/Scion (Scion-Project/scion-kernel,
 * drivers/power/exynos/hakios.exynos_tmu.c, APSL), keeping Scion's notes below. What differs here:
 *   - Steps 1 and 2 as there (reads; kern.hakios.temp.* and the functions the CPU governor calls). Step 3 is this tree's
 *     own since 17 November 2026 (until then nothing stopped a hot run here): a zone at tmu_stop degrees (110, as there)
 *     three reads in a row ends the run through the system's own way down, reboot_kernel(RB_HALT): the file systems
 *     synced and unmounted, then power off by PS_HOLD (herolte_ufs.c's starlte_halt_restart, which sweethalt=1 arms).
 *     Without sweethalt=1 there is no power off in this tree, so the run ends as the USB console's "return" does
 *     (loader_return(): the amplifiers, the camera and the modem quiesced, then a reset into recovery). No battery
 *     temperature takes part (none is read in this tree).
 *   - Each reading of the G3D's sensor is passed to the GPU's clock (starlte_gpu_thermal(), bsd/dev/starlte_gpu.c):
 *     455 MHz at most from 85 C, 260 MHz from 95 C.
 *   - No writes at all: tmu_enable= and tmu_ungate= are not here. A block the boot left stopped reads nothing; a closed
 *     PCLK gate means the TMU's registers are never touched.
 *   - No battery temperature (no battery driver in this tree): kern.hakios.temp.battery_c is not published.
 *   - No kern.hakios.thermal_* (the POCO's names; hakios.thermal_provider.c is not in this tree).
 *   - Started from IOKitBSDInit (just before the CPU governor, hakios_exynos_cpufreq_gov_start), not by STARTUP().
 *   - The thermal governor (9 Dec 2026; thermgov=, on (1) by default with tmu= since 10 Dec: phone 1 ran thermgov=1 on 9 Dec
 *     (T1: the start burst 71.8 C against 78-80 C, an 8-minute load held at 73.7 C, flicks 0-3 % slower at level 1), and
 *     the release was tuned on its readings (thermgov_hold=, thermgov_filter=; docs/ios27/THERMAL.md in scion-kernel): every
 *     reading, the hottest zone and the battery's temperature (starlte_charger.c's thermistor, with sweetchg=1 or 2; read
 *     only) step the state machine of bsd/sys/hakios.thermal_gov.h (scion-kernel's drivers/power/exynos/hakios.thermal_gov.h,
 *     tested on the host by tools/thermal-gov-test.sh): levels 1-5 from 70, 75, 80, 85 and 95 C (the battery from 40, 42,
 *     44, 46 C), each capping the M3s, then the A55s and the GPU, in the CPU governor (hakios_thermal_gov_caps(), read
 *     every window) and starlte_gpu_thermal(). One line in the log for each change of level ("thermgov: level ..."), and
 *     sysctl kern.hakios.thermgov.*. Without a usable SoC reading for 3 readings, or with this driver stopped for 5 s, the
 *     level is at least 3: never nothing. The 110 C stop below is unchanged. The tuned release (8 C, 10 readings, a
 *     30-reading hold, the release average) has NOT run on a phone.
 *   - kern.hakios.thermal_max_mc (9 Dec 2026): the POCO's name for kern.hakios.temp.max_mc, the same value (the hottest
 *     zone, millidegrees; -273000 none read), for user space that reads the POCO's name (the Metal frontend's compile
 *     queue, scion-kernel PR 462).
 *   - The registers' facts and arithmetic: bsd/sys/hakios.exynos_tmu.h (Scion's, unchanged).
 *   The rest of Scion's notes follow, step 3 and the writes included, as they were.
 *
 * The Galaxy S9's temperatures: the Exynos 9810's TMU, read by the kernel itself, published, and a stop for a phone that
 * gets too hot. Nothing without boot-arg tmu=N, and then only its first N steps, each said in the log before it is taken.
 *
 * Why. Under Android the S9 is kept cool by Linux's thermal framework and Samsung's APM firmware (ACPM): they slow the
 * big cores from 83 degrees, take them away at 96, slow the GPU from 88. HakiOS has none of that. With bootcpu=4 cpus=8
 * the four M3s run at the loader's clock, the Mali-G72 at whatever mali=N set, and nothing would notice the heat. This
 * driver is the S9's counterpart of the POCO's drivers/power/hakios.thermal.c (whose sysctls it also fills, so that
 * whatever reads those on the POCO reads the same here) and battguard.c's way of ending a run.
 *
 * The hardware (hakios.exynos_tmu.h has every register, field and line of the BSP it comes from). Two TMU blocks:
 * TMU_TOP at 0x10070000 (the BIG zone: sensors 1, 2, 3, 4, 6; LITTLE: sensor 5) and TMU_SUB at 0x10074000 (G3D: sensor 1;
 * ISP: sensor 2). Each sensor gives a 9-bit code, all the time while the block's CORE_EN is set, in CURRENT_TEMP
 * (0x40/0x44/0x48). The codes are made degrees with each sensor's fuses, which the block shows as its TRIMINFO registers
 * (one per sensor: [8:0] the code at 25 degrees, [17:9] the code at 85; bit 23 of TRIMINFO0 says one- or two-point
 * calibration), as exynos9810_tmu_initialize() and code_to_temp_with_sensorinfo() do. Android itself never reads the codes
 * this way in normal use: with CONFIG_EXYNOS_ACPM_THERMAL (the S9's defconfig) the temperature comes from the APM firmware
 * over IPC (exynos9810_tmu_read -> exynos_acpm_tmu_set_read_temp). The register path used here is the BSP's own all_temp
 * sysfs file (all_temp_show), which reads the same CURRENT_TEMP registers with the same arithmetic. The APM's IPC is not
 * used: it needs Linux's TMU_IPC_INIT first, and its "balance" mode for BIG is the firmware's and not written down; this
 * driver takes the hottest sensor of each zone, which is never cooler than Android's figure.
 *
 * The clock. The TMU's bus clock is CMU_PERIS's BUSIF_TMU PCLK (gate +0x2014, Q-channel +0x3004 of 0x10020000;
 * cmucal-sfr.c:36, 1656, 1675, 7016-7018, 7070-7073). A gate forced shut (MANUAL set, CG_VAL clear) would make a read of
 * the TMU stop the bus, so step 1 reads the gate first and does not touch the TMU behind a closed one (tmu_ungate=1 opens
 * it, read back).
 *
 * THE STEPS (tmu=N does the first N):
 *   1  reads only, once at start and then every tmu_poll ms: the CMU gate; of each block CONTROL (CORE_EN, THERM_TRIP_EN,
 *      TRIP_MODE), CONTROL1, STATUS, AVG_CON, TRIM0, EMUL_CON; of each sensor of the four zones (and sensor 0) its TRIMINFO,
 *      its calibration, its code and temperature, its RISE7/RISE6 thresholds and interrupt enables as the boot left them
 *      (Android writes its "hot" trip, 115 degrees, as RISE7: a value there says the boot loader armed the block's own
 *      thermal trip); then a summary line every tmu_log seconds and at once when the hottest zone passes a multiple of 5
 *      from 60, or the point where Android would start to cool that zone
 *   2  publishes: sysctl kern.hakios.temp.* (big_mc, little_mc, g3d_mc, isp_mc, max_mc in millidegrees; hottest, sensors,
 *      reads, battery_c) and the POCO's kern.hakios.thermal_max_mc, thermal_hottest, thermal_sensors, thermal_reads, and
 *      hakios_thermal_max_mc() for other drivers; -273000 is "not read"
 *   3  acts: (not in this port; see above)
 *
 * Status (Scion): run on the phone with tmu=3 since 1 November (the zones read, kern.hakios.temp; the S9's default).
 * Not known: whether S-Boot leaves the TMU running and its PCLK open (step 1 says), whether the APM, which owns the TMU
 * under Android, changes its registers while HakiOS runs, and the BIG zone's "balance" mode.
 * Status (this port): built and linked; not yet run in this tree (S-Boot -> shim -> XNU, not Scion's loader).
 *
 * Boot-args (this port):
 *   tmu=<1-2>            the steps: 1 reads, 2 publishes (0, or none: nothing mapped, nothing read; 3 is taken as 2)
 *   tmu_poll=<ms>        how often to read (200 to 60000; 1000, the BIG zone's polling-delay)
 *   tmu_log=<s>          a summary this often (0: only on a rise; 60)
 */
#if defined(ARM64_BOARD_CONFIG_STARLTE)
#include <stdint.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <IOKit/IOPlatformExpert.h>        /* PE_halt_restart (step 3) */
#include <sys/param.h>
#include <sys/reboot.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/hakios.exynos_soc.h>
#include <sys/hakios.exynos_tmu.h>
#include <sys/hakios.thermal_gov.h>
#include <sys/hakios.log.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void starlte_gpu_thermal(int32_t g3d_mc, unsigned at_least);    /* bsd/dev/starlte_gpu.c: the GPU's clock down when hot */
extern int32_t starlte_charger_battery_dc(void);        /* bsd/dev/starlte_charger.c: the battery, 0.1 C; -2730 not known */
extern void loader_return(void);                        /* bsd/dev/starlte_usbcon.c: the drivers quiesced, a reset into recovery */

SYSCTL_DECL(_kern_hakios);

#define CMU_PERIS_PA            ((uint32_t)EXYNOS_CMU_PERIS_PA)     /* cmucal-sfr.c:36 */
#define CMU_PERIS_TMU_GATE      EXYNOS_TMU_CMU_PERIS_TMU_GATE         /* :1656 CLK_CON_GAT_GOUT_BLK_PERIS_UID_BUSIF_TMU_IPCLKPORT_PCLK */
#define CMU_PERIS_TMU_QCH       EXYNOS_TMU_CMU_PERIS_TMU_QCH         /* :1675 QCH_CON_BUSIF_TMU_QCH */
#define GATE_MANUAL             (1u << 20)      /* :7017 */
#define GATE_CG_VAL             (1u << 21)      /* :7016 */
#define NOT_READ_MC             (-273000)

static vm_offset_t block_va[2], cmu_va;
static const uint32_t block_pa[2] = { TMU_TOP_PA, TMU_SUB_PA };
static const char *const block_name[2] = { "TMU_TOP", "TMU_SUB" };
static struct tmu_cal cal[2][8];
static uint32_t steps, poll_ms = 1000, log_seconds = 60;
#define STRIKES                 3               /* reads in a row at or above tmu_stop before the run ends */
static uint32_t stop_celsius = 110;
static int strikes;
static bool stopping;
static uint64_t last_log;
static volatile uint64_t reads;
static int last_step;
static bool warned_cools[TMU_NZONES];
static thread_call_t call;

/* step 2's values (sysctl) */
static int temp_zone_mc[TMU_NZONES] = { NOT_READ_MC, NOT_READ_MC, NOT_READ_MC, NOT_READ_MC };
static int temp_max_mc = NOT_READ_MC, temp_reads;
static char temp_hottest[16] = "", temp_sensors[400] = "";

SYSCTL_NODE(_kern_hakios, OID_AUTO, temp, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "the Exynos 9810's TMU (bsd/dev/hakios.exynos_tmu.c, tmu=2)");
SYSCTL_INT(_kern_hakios_temp, OID_AUTO, big_mc, CTLFLAG_RD | CTLFLAG_LOCKED, &temp_zone_mc[0], 0, "the big cores' hottest sensor, millidegrees");
SYSCTL_INT(_kern_hakios_temp, OID_AUTO, little_mc, CTLFLAG_RD | CTLFLAG_LOCKED, &temp_zone_mc[1], 0, "the little cores' sensor, millidegrees");
SYSCTL_INT(_kern_hakios_temp, OID_AUTO, g3d_mc, CTLFLAG_RD | CTLFLAG_LOCKED, &temp_zone_mc[2], 0, "the GPU's sensor, millidegrees");
SYSCTL_INT(_kern_hakios_temp, OID_AUTO, isp_mc, CTLFLAG_RD | CTLFLAG_LOCKED, &temp_zone_mc[3], 0, "the camera ISP's sensor, millidegrees");
SYSCTL_INT(_kern_hakios_temp, OID_AUTO, max_mc, CTLFLAG_RD | CTLFLAG_LOCKED, &temp_max_mc, 0, "the hottest zone, millidegrees (-273000: none read)");
SYSCTL_STRING(_kern_hakios_temp, OID_AUTO, hottest, CTLFLAG_RD | CTLFLAG_LOCKED, temp_hottest, 0, "the hottest zone's name");
SYSCTL_STRING(_kern_hakios_temp, OID_AUTO, sensors, CTLFLAG_RD | CTLFLAG_LOCKED, temp_sensors, 0,
    "every sensor in degrees: \"big1=41.0 big2=40.5 ...\"");
SYSCTL_INT(_kern_hakios_temp, OID_AUTO, reads, CTLFLAG_RD | CTLFLAG_LOCKED, &temp_reads, 0, "how many times the sensors were read");
/* the POCO's name for max_mc (hakios.thermal_provider.c there): the same value, the same meaning */
SYSCTL_INT(_kern_hakios, OID_AUTO, thermal_max_mc, CTLFLAG_RD | CTLFLAG_LOCKED, &temp_max_mc, 0,
    "the hottest zone, millidegrees (-273000: none read); the same as kern.hakios.temp.max_mc");


/*
 * Every zone's last reading for other drivers (the CPU governor, bsd/dev/hakios.exynos_cpufreq.c), whatever the step:
 * the zones in tmu_zones' order (0 BIG, 1 LITTLE, 2 G3D, 3 ISP), millidegrees, NOT_READ_MC before the first reading.
 * Asked directly: the governor read kern.hakios.temp.* through kernel_sysctlbyname at first, and got nothing on the phone.
 */
static volatile int32_t last_zone_mc[TMU_NZONES] = { NOT_READ_MC, NOT_READ_MC, NOT_READ_MC, NOT_READ_MC };
static volatile uint64_t last_zone_at;

int32_t hakios_exynos_tmu_zone_mc(unsigned zone);

int32_t
hakios_exynos_tmu_zone_mc(unsigned zone)
{
	return zone < TMU_NZONES ? last_zone_mc[zone] : NOT_READ_MC;
}

/* for the CPU governor's fall-back: how long ago the zones were last read, ms */
uint64_t hakios_exynos_tmu_age_ms(void);

uint64_t
hakios_exynos_tmu_age_ms(void)
{
	uint64_t ns;

	if (last_zone_at == 0) {
		return UINT64_MAX;      /* (Starbite) never read: as old as can be */
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - last_zone_at, &ns);
	return ns / NSEC_PER_MSEC;
}

static inline uint32_t
rd(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static void
text_of(char *out, size_t size, int32_t mc)
{
	int32_t tenth = mc / 100, whole = tenth / 10, frac = tenth % 10;

	snprintf(out, size, "%s%d.%d", (tenth < 0 && whole == 0) ? "-" : "", whole, frac < 0 ? -frac : frac);
}

static uint32_t
code_of(unsigned block, unsigned sensor)
{
	return (rd(block_va[block], tmu_temp_reg(sensor)) >> tmu_temp_shift(sensor)) & 0x1ffu;
}

/* step 1's look at what the boot left, once */
static void
describe(void)
{
	char one[16], two[16];

	for (unsigned b = 0; b < 2; b++) {
		vm_offset_t va = block_va[b];
		uint32_t ctrl = rd(va, TMU_CONTROL), t0 = rd(va, TMU_TRIMINFO(0));

		say("tmu: 1: %s %#x: CONTROL %08x (CORE_EN %u, THERM_TRIP_EN %u, TRIP_MODE %u, VREF %u, SLOPE %u), CONTROL1 %08x "
		    "(NUM_PROBE %u, LPI %u), STATUS %08x, AVG_CON %08x, COUNTER %08x/%08x, TRIM0 %08x, EMUL_CON %08x; %s-point calibration\n",
		    block_name[b], block_pa[b], ctrl, ctrl & TMU_CTRL_CORE_EN ? 1 : 0, ctrl & TMU_CTRL_TRIP_EN ? 1 : 0,
		    TMU_CTRL_TRIP_MODE(ctrl), (ctrl >> TMU_CTRL_VREF_SHIFT) & 0x1f, (ctrl >> TMU_CTRL_SLOPE_SHIFT) & 0xf,
		    rd(va, TMU_CONTROL1), TMU_CON1_NUM_PROBE(rd(va, TMU_CONTROL1)), rd(va, TMU_CONTROL1) & TMU_CON1_LPI ? 1 : 0,
		    rd(va, TMU_STATUS), rd(va, TMU_AVG_CON), rd(va, TMU_COUNTER_VALUE0), rd(va, TMU_COUNTER_VALUE1), rd(va, TMU_TRIM0),
		    rd(va, TMU_EMUL_CON), TMU_TRIM_CAL_TYPE(t0) ? "two" : "one");
		if (rd(va, TMU_EMUL_CON) & TMU_EMUL_ENABLE) {
			say("tmu: 1: %s: EMULATION IS ON: its readings are a made-up temperature, not the chip's\n", block_name[b]);
		}
		if (!(ctrl & TMU_CTRL_CORE_EN)) {
			say("tmu: 1: %s: CORE_EN is clear: the boot left it stopped and this port never starts it; its zones read nothing\n",
			    block_name[b]);
		}
		for (unsigned s = 0; s < 8; s++) {
			uint16_t used = 0;

			for (unsigned z = 0; z < TMU_NZONES; z++) {
				if (tmu_zones[z].block == b && (tmu_zones[z].sensors & (1u << s))) {
					used = 1;
				}
			}
			if (!used && s != 0) {
				continue;
			}
			uint32_t trim = rd(va, TMU_TRIMINFO(s)), code = code_of(b, s), thd = rd(va, tmu_thd_reg(s));
			uint32_t r7 = (thd >> 16) & 0x1ff, r6 = thd & 0x1ff;
			const struct tmu_cal *c = &cal[b][s];

			text_of(one, sizeof(one), tmu_code_to_mc(c, code));
			text_of(two, sizeof(two), tmu_code_to_mc(c, r7));
			say("tmu: 1: %s sensor %u%s: TRIMINFO %08x (25 C = %u, 85 C = %u%s), code %u = %s C; RISE7 %u (%s C) RISE6 %u, "
			    "INTEN %08x\n", block_name[b], s, used ? "" : " (in no zone)", trim, c->error1, c->error2,
			    c->fell_back == 1 ? ", fuse empty: the dt's 55" : c->fell_back == 2 ? ", second point unusable: one-point" : "",
			    code, one, r7, r7 ? two : "-", r6, rd(va, tmu_inten_reg(s)));
		}
	}
}

int32_t hakios_exynos_tmu_zone_now_mc(unsigned zone);

/*
 * A zone's hottest sensor, read now, for the CPU governor above its all-core rates: two M3s at 2314000 kHz go from 46 C to 92 C
 * in the few seconds that a reading a second sees five of (phone 2, 5 November). Registers only; nothing changes.
 */
int32_t
hakios_exynos_tmu_zone_now_mc(unsigned zone)
{
	int32_t hottest = NOT_READ_MC;

	if (zone >= TMU_NZONES || reads == 0) {
		return NOT_READ_MC;
	}
	for (unsigned s = 0; s < 8; s++) {
		if (tmu_zones[zone].sensors & (1u << s)) {
			uint32_t code = code_of(tmu_zones[zone].block, s);
			int32_t mc = tmu_code_to_mc(&cal[tmu_zones[zone].block][s], code);

			if (tmu_reading_ok(code, mc) && mc > hottest) {
				hottest = mc;
			}
		}
	}
	return hottest;
}

/*
 * The thermal governor (see the head; hakios.thermal_gov.h has the levels and the rules). Stepped by look() on this driver's
 * thread call, one reading at a time; read by the CPU governor's thread through hakios_thermal_gov_caps() (the level and
 * the time of the last step, plain atomics: the caps follow from the level and the boot's configuration).
 */
static uint32_t tg_mode = 1;                    /* thermgov=: 0 off, 1 on (the default since 10 Dec), 2 stepped and said,
                                                 * nothing capped */
static uint32_t tg_park;                        /* thermgov_park=: at level 5, 0 none, 1 two M3s parked, 2 all four */
static struct tgov_cfg tg_cfg = TGOV_CFG_DEFAULT;
static struct tgov tg = TGOV_INIT;
static volatile uint32_t tg_level;              /* tg.level, for the CPU governor */
static volatile uint64_t tg_at;                 /* mach time of the last step (or of the start, before one) */
static bool tg_on;
static int tg_k_mode, tg_k_level, tg_k_soc_mc = NOT_READ_MC, tg_k_batt_dc = TGOV_NOT_READ_DC, tg_k_big, tg_k_lit, tg_k_gpu;
static int tg_k_keep = 4, tg_k_changes, tg_k_rejected;
static char tg_k_cause[40] = "none", tg_k_trips[40] = "", tg_k_batt_trips[40] = "";

SYSCTL_NODE(_kern_hakios, OID_AUTO, thermgov, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "the thermal governor (bsd/sys/hakios.thermal_gov.h)");
SYSCTL_INT(_kern_hakios_thermgov, OID_AUTO, mode, CTLFLAG_RD | CTLFLAG_LOCKED, &tg_k_mode, 0, "thermgov=: 0 off, 1 on, 2 log only");
SYSCTL_INT(_kern_hakios_thermgov, OID_AUTO, level, CTLFLAG_RD | CTLFLAG_LOCKED, &tg_k_level, 0, "the level, 0 (none) to 5");
SYSCTL_STRING(_kern_hakios_thermgov, OID_AUTO, cause, CTLFLAG_RD | CTLFLAG_LOCKED, tg_k_cause, 0, "what holds the level");
SYSCTL_INT(_kern_hakios_thermgov, OID_AUTO, soc_mc, CTLFLAG_RD | CTLFLAG_LOCKED, &tg_k_soc_mc, 0, "the last SoC reading used, mC");
SYSCTL_INT(_kern_hakios_thermgov, OID_AUTO, battery_dc, CTLFLAG_RD | CTLFLAG_LOCKED, &tg_k_batt_dc, 0,
    "the last battery reading used, 0.1 C (-2730: none)");
SYSCTL_INT(_kern_hakios_thermgov, OID_AUTO, big_khz, CTLFLAG_RD | CTLFLAG_LOCKED, &tg_k_big, 0, "the M3s' cap, kHz (0: none)");
SYSCTL_INT(_kern_hakios_thermgov, OID_AUTO, lit_khz, CTLFLAG_RD | CTLFLAG_LOCKED, &tg_k_lit, 0, "the A55s' cap, kHz (0: none)");
SYSCTL_INT(_kern_hakios_thermgov, OID_AUTO, gpu_khz, CTLFLAG_RD | CTLFLAG_LOCKED, &tg_k_gpu, 0, "the GPU's cap, kHz (0: none)");
SYSCTL_INT(_kern_hakios_thermgov, OID_AUTO, m3s, CTLFLAG_RD | CTLFLAG_LOCKED, &tg_k_keep, 0, "M3s the level leaves to the scheduler");
SYSCTL_INT(_kern_hakios_thermgov, OID_AUTO, changes, CTLFLAG_RD | CTLFLAG_LOCKED, &tg_k_changes, 0, "level changes since start");
SYSCTL_INT(_kern_hakios_thermgov, OID_AUTO, rejected, CTLFLAG_RD | CTLFLAG_LOCKED, &tg_k_rejected, 0, "SoC readings not believed");
SYSCTL_STRING(_kern_hakios_thermgov, OID_AUTO, trips, CTLFLAG_RD | CTLFLAG_LOCKED, tg_k_trips, 0, "the SoC trips, C");
SYSCTL_STRING(_kern_hakios_thermgov, OID_AUTO, battery_trips, CTLFLAG_RD | CTLFLAG_LOCKED, tg_k_batt_trips, 0,
    "the battery's trips, C (0: none)");

/* a level's caps as this boot applies them: none in log-only mode; the parking only as thermgov_park= allows */
static struct tgov_caps
tg_caps_of(uint32_t level, uint32_t *m3_keep)
{
	struct tgov_caps c = tgov_caps_of[level > TGOV_TOP ? TGOV_TOP : level];

	*m3_keep = c.m3_park && tg_park != 0 ? (tg_park >= 2 ? 0 : 2) : 4;
	if (tg_mode != 1) {
		c = (struct tgov_caps){ 0, 0, 0, 0 };
		*m3_keep = 4;
	}
	return c;
}

/*
 * For the CPU governor, every window: the level its caps come from (0: none, thermgov=0, or no tmu=) and those caps; at
 * least the fail-safe level when this driver has not stepped the governor for 5 s. Returns whether the governor is on.
 */
bool hakios_thermal_gov_caps(struct tgov_caps *caps, uint32_t *level, uint32_t *m3_keep, bool *stale);

bool
hakios_thermal_gov_caps(struct tgov_caps *caps, uint32_t *level, uint32_t *m3_keep, bool *stale)
{
	uint64_t at = __atomic_load_n(&tg_at, __ATOMIC_ACQUIRE), now = mach_absolute_time(), ns = 0;
	uint32_t raw = __atomic_load_n(&tg_level, __ATOMIC_ACQUIRE);

	if (!__atomic_load_n(&tg_on, __ATOMIC_ACQUIRE)) {
		*caps = (struct tgov_caps){ 0, 0, 0, 0 };
		*level = 0;
		*m3_keep = 4;
		*stale = false;
		return false;
	}
	if (now > at) {
		absolutetime_to_nanoseconds(now - at, &ns);
	}
	*level = tgov_effective(true, raw, ns / NSEC_PER_MSEC, &tg_cfg);
	*stale = *level != raw;
	*caps = tg_caps_of(*level, m3_keep);
	return true;
}

static void
tg_trips_text(char *out, size_t size, const int32_t *trip, int32_t unit)
{
	out[0] = 0;
	for (uint32_t k = 1; k < TGOV_LEVELS; k++) {
		char one[12];

		if (k == TGOV_TOP && unit == 10) {
			break;
		}
		if (trip[k] % unit == 0) {
			snprintf(one, sizeof(one), "%s%d", k > 1 ? "," : "", trip[k] / unit);
		} else {
			snprintf(one, sizeof(one), "%s%d.%d", k > 1 ? "," : "", trip[k] / unit, trip[k] % unit / (unit / 10));
		}
		strlcat(out, one, size);
	}
}

static void
tg_mhz_text(char *out, size_t size, const char *what, uint32_t khz)
{
	if (khz == 0) {
		snprintf(out, size, "%s not capped", what);
	} else {
		snprintf(out, size, "%s <= %u MHz", what, khz / 1000);
	}
}

/* one reading: the hottest zone (hot its index) or NOT_READ_MC; the caps' change said in one line */
static unsigned
tg_step(int32_t hottest_mc, unsigned hot)
{
	struct tgov_in in = { .soc_mc = hottest_mc, .batt_dc = starlte_charger_battery_dc() };
	uint32_t before = tg.level, keep;
	struct tgov_caps c;

	if (!tg_on) {
		return 0;
	}
	if (tgov_step(&tg, &tg_cfg, in)) {
		char soc[16], batt[16], big[32], lit[32], gpu[32];

		c = tg_caps_of(tg.level, &keep);
		if (hottest_mc == NOT_READ_MC || tg.missed != 0) {
			snprintf(soc, sizeof(soc), "-");
		} else {
			text_of(soc, sizeof(soc), hottest_mc);
		}
		if (tg.batt_dc == TGOV_NOT_READ_DC) {
			snprintf(batt, sizeof(batt), "-");
		} else {
			text_of(batt, sizeof(batt), tg.batt_dc * 100);
		}
		tg_mhz_text(big, sizeof(big), "M3s", c.big_khz);
		tg_mhz_text(lit, sizeof(lit), "A55s", c.lit_khz);
		tg_mhz_text(gpu, sizeof(gpu), "GPU", c.gpu_khz);
		say("thermgov: level %u -> %u (%s; %s %s C, battery %s C%s): %s, %s, %s, %u M3s%s\n", before, tg.level,
		    tgov_cause_name(tg.cause), tg.missed != 0 ? "SoC" : tmu_zones[hot].name, soc, batt,
		    tg.missed != 0 ? ", no SoC reading used" : "", big, lit, gpu, keep, tg_mode == 2 ? " (thermgov=2: said only, "
		    "nothing capped)" : "");
		tg_k_changes = (int)tg.changes;
	}
	c = tg_caps_of(tg.level, &keep);
	__atomic_store_n(&tg_level, tg.level, __ATOMIC_RELEASE);
	__atomic_store_n(&tg_at, mach_absolute_time(), __ATOMIC_RELEASE);
	tg_k_level = (int)tg.level;
	strlcpy(tg_k_cause, tgov_cause_name(tg.cause), sizeof(tg_k_cause));
	tg_k_soc_mc = tg.seen ? tg.last_mc : NOT_READ_MC;
	tg_k_batt_dc = tg.batt_dc;
	tg_k_big = (int)c.big_khz;
	tg_k_lit = (int)c.lit_khz;
	tg_k_gpu = (int)c.gpu_khz;
	tg_k_keep = (int)keep;
	tg_k_rejected = (int)tg.rejected;
	return c.gpu_khz == 260000 ? 2 : c.gpu_khz != 0 ? 1 : 0;
}

/* the boot-arguments, at start (see the head and docs/ios27/THERMAL.md) */
static void
tg_start(void)
{
	char list[48];
	uint32_t value;
	const char *batt_note;
	struct tgov_cfg cfg = tg_cfg;

	(void)PE_parse_boot_argn("thermgov", &tg_mode, sizeof(tg_mode));
	tg_mode = tg_mode > 2 ? 2 : tg_mode;
	tg_k_mode = (int)tg_mode;
	if (tg_mode == 0) {
		say("thermgov: off (thermgov=0): no caps below the CPU governor's own 83 C cooling and the GPU's 85 C\n");
		return;
	}
	if (PE_parse_boot_arg_str("thermgov_trips", list, sizeof(list)) && !tgov_parse_trips(list, cfg.soc_mc, 5, 1000, false)) {
		say("thermgov: thermgov_trips=%s does not read (five whole degrees, ascending, as 70,75,80,85,95): the defaults\n", list);
	}
	if (PE_parse_boot_arg_str("thermgov_batt", list, sizeof(list)) && !tgov_parse_trips(list, cfg.batt_dc, 4, 10, true)) {
		say("thermgov: thermgov_batt=%s does not read (four degrees, ascending, as 40,42,44,46; or 0): the defaults\n", list);
	}
	if (PE_parse_boot_argn("thermgov_hyst", &value, sizeof(value))) {
		cfg.soc_hyst_mc = (int32_t)MIN(value, 100u) * 1000;
	}
	if (PE_parse_boot_argn("thermgov_dwell", &value, sizeof(value))) {
		cfg.dwell = value;
	}
	if (PE_parse_boot_argn("thermgov_hold", &value, sizeof(value))) {
		cfg.hold = value;
	}
	if (PE_parse_boot_argn("thermgov_filter", &value, sizeof(value))) {
		cfg.filter = value;
	}
	if (PE_parse_boot_argn("thermgov_failsafe", &value, sizeof(value))) {
		cfg.failsafe = value;
	}
	(void)PE_parse_boot_argn("thermgov_park", &tg_park, sizeof(tg_park));
	tg_park = MIN(tg_park, 2u);
	if (!tgov_cfg_ok(&cfg)) {
		say("thermgov: the trips asked for do not hold together (ascending, SoC 50-105 C, battery 30-60 C, hysteresis 1-10 C, "
		    "dwell 1-60, hold 0-600, filter 0-4, fail-safe 1-5): the defaults\n");
	} else {
		tg_cfg = cfg;
	}
	if (tg_cfg.soc_mc[TGOV_TOP] >= (int32_t)stop_celsius * 1000) {
		say("thermgov: the top trip %d C is not under tmu_stop=%u: the defaults\n", tg_cfg.soc_mc[TGOV_TOP] / 1000, stop_celsius);
		tg_cfg = (struct tgov_cfg)TGOV_CFG_DEFAULT;
	}
	tg_trips_text(tg_k_trips, sizeof(tg_k_trips), tg_cfg.soc_mc, 1000);
	if (tg_cfg.batt_dc[1] == 0) {
		strlcpy(tg_k_batt_trips, "0", sizeof(tg_k_batt_trips));
	} else {
		tg_trips_text(tg_k_batt_trips, sizeof(tg_k_batt_trips), tg_cfg.batt_dc, 10);
	}
	/* the battery: the charger driver reads its thermistor every second with sweetchg=1 or 2, from a little after this
	 * line (phone 1, 9 Dec: "battery 34.4 C" on the first level line, 33 s after start), so say what the boot argument
	 * allows, not whether a reading has come yet */
	value = 0;
	(void)PE_parse_boot_argn("sweetchg", &value, sizeof(value));
	batt_note = value == 0 ? (tg_cfg.batt_dc[1] == 0 ? "" : " (NOT read in this boot: sweetchg=1 or 2 reads the battery)") :
	    starlte_charger_battery_dc() == TGOV_NOT_READ_DC ? " (from the charger's first reading)" : "";
	value = 0;
	(void)PE_parse_boot_argn("cpufreq_gov", &value, sizeof(value));
	say("thermgov: %s; levels 1-5 from %s C on the hottest zone, 1-4 from %s C on the battery%s; up on the reading over a "
	    "trip; down a level after %u readings under the trip less %d C (the higher of the reading and its average, 1/%u), "
	    "%u readings at the least at a level; fail-safe level %u; parking at level 5: %s%s\n", tg_mode == 2 ?
	    "said only, nothing capped (thermgov=2)" : "on", tg_k_trips, tg_k_batt_trips, batt_note, tg_cfg.dwell,
	    tg_cfg.soc_hyst_mc / 1000, 1u << tg_cfg.filter, tg_cfg.hold, tg_cfg.failsafe, tg_park == 0 ? "off" : tg_park == 1 ?
	    "two M3s" : "all four M3s (untested)", value == 0 ? "; WITHOUT cpufreq_gov=1 the CPU caps are not applied (the "
	    "GPU's are)" : "");
	__atomic_store_n(&tg_at, mach_absolute_time(), __ATOMIC_RELEASE);
	__atomic_store_n(&tg_on, true, __ATOMIC_RELEASE);
}

/*
 * Step 3's end of a run, on a thread of its own (the reading's thread call must not sleep in a shutdown): the system's
 * own way down when this boot can power off (PE_halt_restart is starlte_halt_restart with sweethalt=1), which syncs and
 * unmounts first; the console's "return" otherwise, and if the shutdown comes back.
 */
static void
too_hot_thread(__unused void *arg, __unused wait_result_t wr)
{
	if (PE_halt_restart != NULL) {
		(void)reboot_kernel(RB_HALT, NULL);
	}
	loader_return();
}

static void
look(void)
{
	int32_t zone_mc[TMU_NZONES], hottest = INT32_MIN;
	unsigned hot = 0, good = 0, gpu_level;
	char list[sizeof(temp_sensors)], one[16], item[32];

	list[0] = 0;
	for (unsigned z = 0; z < TMU_NZONES; z++) {
		const struct tmu_zone *zone = &tmu_zones[z];

		zone_mc[z] = INT32_MIN;
		for (unsigned s = 0; s < 8; s++) {
			if (!(zone->sensors & (1u << s))) {
				continue;
			}
			uint32_t code = code_of(zone->block, s);
			int32_t mc = tmu_code_to_mc(&cal[zone->block][s], code);

			if (!tmu_reading_ok(code, mc)) {
				snprintf(item, sizeof(item), "%s%u=? ", zone->name, s);
			} else {
				text_of(one, sizeof(one), mc);
				snprintf(item, sizeof(item), "%s%u=%s ", zone->name, s, one);
				good++;
				if (mc > zone_mc[z]) {
					zone_mc[z] = mc;
				}
			}
			strlcat(list, item, sizeof(list));
		}
		if (zone_mc[z] != INT32_MIN && zone_mc[z] > hottest) {
			hottest = zone_mc[z];
			hot = z;
		}
	}

	reads++;
	for (unsigned z = 0; z < TMU_NZONES; z++) {
		last_zone_mc[z] = zone_mc[z] == INT32_MIN ? NOT_READ_MC : zone_mc[z];
	}
	last_zone_at = mach_absolute_time();
	gpu_level = tg_step(good != 0 ? hottest : NOT_READ_MC, hot);
	starlte_gpu_thermal(zone_mc[2] == INT32_MIN ? NOT_READ_MC : zone_mc[2], gpu_level);     /* zone 2: the G3D */
	if (steps >= 2) {
		for (unsigned z = 0; z < TMU_NZONES; z++) {
			temp_zone_mc[z] = zone_mc[z] == INT32_MIN ? NOT_READ_MC : zone_mc[z];
		}
		temp_reads = (int)reads;
		strlcpy(temp_sensors, list, sizeof(temp_sensors));
		if (good != 0) {
			temp_max_mc = hottest;
			strlcpy(temp_hottest, tmu_zones[hot].name, sizeof(temp_hottest));
		}
	}
	if (good == 0) {
		if (reads == 1 || reads % 60 == 0) {
			say("tmu: no sensor gives a reading (%s): is the block running? (step 1's CORE_EN)\n", list);
		}
		return;
	}

	uint64_t now = mach_absolute_time(), ns;
	int step = hottest >= 60000 ? hottest / 5000 : 0;       /* a step each 5 degrees from 60 */

	absolutetime_to_nanoseconds(now - last_log, &ns);
	text_of(one, sizeof(one), hottest);
	if (step > last_step || last_log == 0 || (log_seconds != 0 && ns / NSEC_PER_SEC >= log_seconds)) {
		say("tmu: %u sensors read; hottest %s at %s C; %s\n", good, tmu_zones[hot].name, one, list);
		last_log = now;
	}
	last_step = step;
	for (unsigned z = 0; z < TMU_NZONES; z++) {
		if (zone_mc[z] != INT32_MIN && zone_mc[z] >= tmu_zones[z].android_cools_mc && !warned_cools[z]) {
			warned_cools[z] = true;
			text_of(one, sizeof(one), zone_mc[z]);
			say("tmu: WARNING: %s at %s C: Android would be cooling it from %d C; here the CPU governor (cpufreq_gov=1) slows "
			    "the cores and the GPU's clock comes down from 85 C%s\n", tmu_zones[z].name, one,
			    tmu_zones[z].android_cools_mc / 1000, steps >= 3 ? "" : " (and without tmu=3 nothing stops the run)");
		} else if (zone_mc[z] != INT32_MIN && zone_mc[z] < tmu_zones[z].android_cools_mc - 5000) {
			warned_cools[z] = false;
		}
	}

	if (steps < 3 || stopping) {
		return;
	}
	strikes = hottest >= (int32_t)stop_celsius * 1000 ? strikes + 1 : 0;
	text_of(one, sizeof(one), hottest);
	if (strikes > 0 && strikes < STRIKES) {
		say("tmu: 3: %s %s C (limit %u): %d of %d reads in a row\n", tmu_zones[hot].name, one, stop_celsius, strikes, STRIKES);
	}
	if (strikes >= STRIKES) {
		thread_t thread;

		stopping = true;
		say("\n--- tmu: TOO HOT: %s reads %s C (tmu_stop=%u, Android's hot trip %d), %d reads in a row ---\n--- tmu: %s ---\n"
		    "--- tmu: sensors: %s ---\n", tmu_zones[hot].name, one, stop_celsius, TMU_ANDROID_HOT_MC / 1000, STRIKES,
		    PE_halt_restart != NULL ? "shutting the system down and powering the phone off" :
		    "no power off in this boot (sweethalt=0): ending the run as the console's return does, into recovery", list);
		if (kernel_thread_start(too_hot_thread, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		} else {
			loader_return();        /* (no thread to shut down from: the reset at least takes the heat away) */
		}
	}
}

static void
tick(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint64_t deadline;

	look();
	clock_interval_to_deadline(poll_ms, NSEC_PER_MSEC, &deadline);
	thread_call_enter_delayed(call, deadline);
}

/* (Starbite) from IOKitBSDInit, before hakios_exynos_cpufreq_gov_start(); with no tmu= (or tmu=0) nothing at all */
void hakios_exynos_tmu_start(void);

void
hakios_exynos_tmu_start(void)
{
	uint32_t value = 0;

	if (!PE_parse_boot_argn("tmu", &steps, sizeof(steps)) || steps == 0) {
		steps = 0;
		return;
	}
	steps = steps > 3 ? 3 : steps;
	if (PE_parse_boot_argn("tmu_stop", &value, sizeof(value)) && value >= 90 && value <= 125) {
		stop_celsius = value;
	}
	value = 0;
	if (PE_parse_boot_argn("tmu_poll", &value, sizeof(value)) && value >= 200 && value <= 60000) {
		poll_ms = value;
	}
	if (PE_parse_boot_argn("tmu_log", &value, sizeof(value)) && value <= 86400) {
		log_seconds = value;
	}
	say("tmu: steps 1-%u (1 reads, 2 publishes kern.hakios.temp, 3 ends a run at %u C three reads in a row); every %u ms%s\n",
	    steps, stop_celsius, poll_ms, steps >= 3 ? "" : "; NOTHING STOPS A HOT RUN without tmu=3");
	tg_start();     /* (before the TMU is mapped: if it never reads, the governor fails safe 5 s on) */

	say("tmu: 1: reading CMU_PERIS's TMU gate (%#x +%#x) and Q-channel (+%#x)\n", CMU_PERIS_PA, CMU_PERIS_TMU_GATE, CMU_PERIS_TMU_QCH);
	cmu_va = ml_io_map(CMU_PERIS_PA, 0x4000);
	if (cmu_va == 0) {
		say("tmu: could not map CMU_PERIS; off\n");
		return;
	}
	uint32_t gate = rd(cmu_va, CMU_PERIS_TMU_GATE), qch = rd(cmu_va, CMU_PERIS_TMU_QCH);
	bool closed = (gate & GATE_MANUAL) && !(gate & GATE_CG_VAL);

	say("tmu: 1: gate %08x (MANUAL %u, CG_VAL %u)%s, Q-channel %08x (ENABLE %u, CLOCK_REQ %u)\n", gate, gate & GATE_MANUAL ? 1 : 0,
	    gate & GATE_CG_VAL ? 1 : 0, closed ? ": CLOSED" : ": open", qch, qch & 1, (qch >> 1) & 1);
	if (closed) {
		say("tmu: the TMU's clock is shut: its registers are not touched (this port never opens it); off\n");
		return;
	}
	for (unsigned b = 0; b < 2; b++) {
		block_va[b] = ml_io_map(block_pa[b], TMU_SIZE);
		if (block_va[b] == 0) {
			say("tmu: could not map %s at %#x; off\n", block_name[b], block_pa[b]);
			return;
		}
	}
	for (unsigned b = 0; b < 2; b++) {
		uint32_t t0 = rd(block_va[b], TMU_TRIMINFO(0));

		for (unsigned s = 0; s < 8; s++) {
			cal[b][s] = tmu_cal_of(rd(block_va[b], TMU_TRIMINFO(s)), t0);
		}
	}
	describe();
	if (steps >= 2) {
		say("tmu: 2: publishing kern.hakios.temp.*\n");
	}
	call = thread_call_allocate(tick, NULL);
	if (call == NULL) {
		say("tmu: no thread call; off\n");
		return;
	}
	tick(NULL, NULL);
}
#endif /* ARM64_BOARD_CONFIG_STARLTE */
