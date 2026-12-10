/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2025 Hairo R. Carela
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This software is distributed on an "AS IS" basis, WITHOUT WARRANTY OF ANY
 * KIND, either express or implied.
 *
 ****************************************************************************/
#include <sys/types.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>

#include "system.h"
#include "power-target.h"
#include "power.h"
#include "powermgmt.h"
#include "panic.h"
#include "sysfs.h"

#include "tick.h"
#include "kernel.h"      /* sleep(), HZ                 */
#include "thread.h"      /* create_thread() for the charge-limit poll */

#ifdef HAVE_TRIMUI_SAFE_POWEROFF
/* The NextUI/MinUI launcher runs poweroff_next (safe AXP2202 PMIC shutdown:
 * kill SD users -> sync -> unmount -> PMIC off) when it finds this flag after
 * a pak exits. So just drop the flag; the real poweroff happens once we quit. */
void trimui_safe_poweroff(void)
{
    int fd = open("/tmp/poweroff", O_WRONLY | O_CREAT, 0644);
    if (fd >= 0)
        close(fd);
}
#endif

#ifdef HAVE_TRIMUI_DEEP_SLEEP
/* Run NextUI's own `suspend` helper ($SYSTEM_PATH/bin/suspend): stops wifi/bt,
 * `echo mem > /sys/power/state`, restores on resume. Blocks until the power
 * button (the only enabled wake source) wakes the device. */
void trimui_deep_sleep(void)
{
    const char *sys = getenv("SYSTEM_PATH");
    char cmd[256];
    if (!sys || !*sys)
        sys = "/mnt/SDCARD/.system/tg5040";   /* Brick default if env is bare */
    snprintf(cmd, sizeof cmd, "'%s/bin/suspend'", sys);
    system(cmd);
}
#endif

static char* get_path(const char *env_key)
{
    char *p = getenv(env_key);
    return (p && *p) ? p : NULL;
}

/* The power thread asks for these every HZ/2, but each read is I2C to the PMIC.
 * Capacity moves ~1% in minutes; a plug-in may take a couple of seconds to show. */
#define STATUS_REFRESH_TICKS   (2*HZ)
#define CAPACITY_REFRESH_TICKS (10*HZ)

/* True, restamping *read_at, when a reading taken then (0 = never) is due. */
static bool refresh_due(long *read_at, long interval)
{
    if (*read_at && TIME_BEFORE(current_tick, *read_at + interval))
        return false;
    *read_at = current_tick ? current_tick : 1;
    return true;
}

bool charging_state(void)
{
    static long read_at;
    static bool charging;

    if (refresh_due(&read_at, STATUS_REFRESH_TICKS))
    {
        char buf[12] = {0};
        char *path = get_path("BATTERY_STATUS");

        if (path)
            sysfs_get_string(path, buf, sizeof(buf));
        charging = (strncmp(buf, "Charging", 8) == 0);
    }
    return charging;
}

/* USB file transfer: umtprd runs only while USB power is present, caught on the
 * read the power thread makes anyway.  The double fork leaves no zombie; closing
 * our fds keeps umtprd from holding a pipe the BT aplay child needs EOF on. */
static void usb_transfer_edge(bool plugged)
{
    char *script = get_path("MTP_SCRIPT");
    long maxfd = sysconf(_SC_OPEN_MAX);
    pid_t pid;

    if (!script)
        return;
    pid = fork();
    if (pid == 0)
    {
        if (fork() == 0)
        {
            for (long fd = 3; fd < maxfd; fd++)
                close(fd);
            execl("/bin/sh", "sh", script, plugged ? "start" : "stop",
                  (char *)NULL);
        }
        _exit(0);
    }
    if (pid > 0)
        waitpid(pid, NULL, 0);
}

static void cpu_hold_copy(bool on);

/* A copy shows as USB interrupts, one per 512-byte packet.  Its speed follows the
 * clock yet leaves the CPU half idle, so Dynamic never climbs: pin the CPU instead.
 * Quiet reads bridge the gaps between files. */
#define USB_COPY_MIN_IRQS    1000   /* per status read */
#define USB_COPY_QUIET_READS 5      /* ~10 s */

static unsigned long udc_irq_count(const char *irq_name)
{
    char line[256];
    unsigned long total = 0;
    FILE *f = fopen("/proc/interrupts", "re");

    if (!f)
        return 0;
    while (fgets(line, sizeof line, f))
    {
        char *p = strchr(line, ':');

        if (p && strstr(line, irq_name))
        {
            char *end;

            p++;
            for (unsigned long n = strtoul(p, &end, 10); end != p;
                 n = strtoul(p, &end, 10))
            {
                total += n;
                p = end;
            }
            break;
        }
    }
    fclose(f);
    return total;
}

static void usb_copy_track(bool plugged)
{
    static unsigned long last;
    static int quiet;
    char *irq = get_path("UDC_IRQ");
    unsigned long now;

    if (!irq)
        return;
    if (!plugged)
    {
        last = 0;
        cpu_hold_copy(false);
        return;
    }
    now = udc_irq_count(irq);
    if (last && now - last >= USB_COPY_MIN_IRQS)
    {
        quiet = 0;
        cpu_hold_copy(true);
    }
    else if (++quiet >= USB_COPY_QUIET_READS)
    {
        cpu_hold_copy(false);
    }
    last = now;
}

unsigned int power_input_status(void)
{
    static long read_at;
    static int present;

    if (refresh_due(&read_at, STATUS_REFRESH_TICKS))
    {
        char *path = get_path("POWER_STATUS");
        int now = 0;

        if (path)
            sysfs_get_int(path, &now);
        if (!now != !present)
            usb_transfer_edge(now);
        present = now;
        usb_copy_track(present);
    }
    return present ? POWER_INPUT_USB_CHARGER : POWER_INPUT_NONE;
}

/* A computer has enumerated the USB gadget (MTP/adb): the UDC reads
 * "configured" then, never on a wall charger. */
bool retrohh_usb_host_connected(void)
{
    char *path = get_path("UDC_STATE");
    char state[16] = {0};

    return path && sysfs_get_string(path, state, sizeof state)
        && !strncmp(state, "configured", 10);
}

unsigned int power_get_battery_capacity(void)
{
    static long read_at;
    static int level = -1;          /* -1 = unknown, as _battery_level() reports */

    if (refresh_due(&read_at, CAPACITY_REFRESH_TICKS))
    {
        char *path = get_path("CAPACITY_STATUS");

        if (path)
            sysfs_get_int(path, &level);
    }
    return level;
}

/* Trimpod: CPU frequency control over the policy's own steps (A133: 408 MHz to
 * 2 GHz, H700: 480 MHz to 1.5 GHz).
 * Pins the policy to a single frequency via scaling_min/max_freq. This is a
 * runtime-only change -- launch.sh saves the system cpufreq state and restores
 * it when Trimpod exits, so it never affects the device permanently. */
#define CPUFREQ_POLICY "/sys/devices/system/cpu/cpufreq/policy0"
#define CPUFREQ_INT    "/sys/devices/system/cpu/cpufreq/interactive"
#define CPU_FREQ_FILE  ROCKBOX_DIR "/cpu_freq.txt"
#define CPU_MAX_STEPS  32

static int cpu_steps[CPU_MAX_STEPS];    /* ascending kHz */
static int cpu_nsteps;

int retrohh_cpu_steps(const int **khz)
{
    static bool read;
    char buf[512];

    if (!read && sysfs_get_string(CPUFREQ_POLICY "/scaling_available_frequencies",
                                  buf, sizeof buf))
    {
        for (char *p = strtok(buf, " "); p && cpu_nsteps < CPU_MAX_STEPS;
             p = strtok(NULL, " "))
        {
            int f = atoi(p), i = cpu_nsteps++;

            for (; i > 0 && cpu_steps[i - 1] > f; i--)
                cpu_steps[i] = cpu_steps[i - 1];
            cpu_steps[i] = f;
        }
    }
    read = true;
    *khz = cpu_steps;
    return cpu_nsteps;
}

/* The fastest step not above khz; the slowest if none is. */
static int cpu_step_at_most(int khz)
{
    const int *steps;
    int n = retrohh_cpu_steps(&steps), best = n ? steps[0] : 0;

    for (int i = 0; i < n; i++)
        if (steps[i] <= khz)
            best = steps[i];
    return best;
}

static int cpu_floor(void)
{
    const int *steps;

    return retrohh_cpu_steps(&steps) ? steps[0] : 0;
}

static int cpu_ceiling(void)
{
    const int *steps;
    int n = retrohh_cpu_steps(&steps);

    return n ? steps[n - 1] : 0;
}

/* This file is the SINGLE owner of the CPU Frequency policy (Settings -> Power
 * -> CPU): the two modes are defined here once, persisted here, and applied here
 * both at startup (retrohh_cpu_apply_saved) and on a live menu change. launch.sh
 * only saves the system's original cpufreq state on entry and restores it on
 * exit -- it sets no governor/frequency of its own. */

/* "Pinned": LOCK the cores at a single fixed frequency by collapsing the scaling
 * window to one value (scaling_min == scaling_max == khz). The `performance`
 * governor then simply holds scaling_max_freq -- which is khz, not the top -- so the
 * clock is fixed at the chosen step (no scaling up or down). */
static void cpu_set_freq(int khz)
{
    if (khz <= 0)
        return;
    char gov[] = "performance";          /* holds scaling_max_freq, = khz here */
    sysfs_set_string(CPUFREQ_POLICY "/scaling_governor", gov);
    /* lower the floor first so min<=max always holds, then pin both to khz */
    sysfs_set_int(CPUFREQ_POLICY "/scaling_min_freq", cpu_floor());
    sysfs_set_int(CPUFREQ_POLICY "/scaling_max_freq", khz);
    sysfs_set_int(CPUFREQ_POLICY "/scaling_min_freq", khz);
}

/* Trimpod "Dynamic": the tuned `interactive` governor across the full range --
 * idles at the lowest step (cool) and ramps to the top only under sustained load. The
 * interactive tunables are global and reset to defaults whenever the governor is
 * (re)selected, so they are re-applied here every time: hispeed_freq caps the
 * load-jump and above_hispeed_delay slows the climb, so 30fps peak-meter bursts
 * don't spike to the top while the visualizer/decode still ramp. */
static void cpu_set_dynamic(void)
{
    char gov[] = "interactive";
    if (cpu_ceiling())                   /* 0 would clamp max to the floor */
    {
        sysfs_set_int(CPUFREQ_POLICY "/scaling_min_freq", cpu_floor());
        sysfs_set_int(CPUFREQ_POLICY "/scaling_max_freq", cpu_ceiling());
    }
    sysfs_set_string(CPUFREQ_POLICY "/scaling_governor", gov);
    /* tunables live under the governor's dir, present only once it is active */
    sysfs_set_int(CPUFREQ_INT "/target_loads", 95);
    sysfs_set_int(CPUFREQ_INT "/hispeed_freq", 1008000);
    sysfs_set_int(CPUFREQ_INT "/above_hispeed_delay", 20000);
    sysfs_set_int(CPUFREQ_INT "/timer_rate", 30000);
    sysfs_set_int(CPUFREQ_INT "/min_sample_time", 100000);
}

/* The user's choice in kHz (0 = Dynamic).  Holds override it without changing
 * it; each is independent, and the choice returns only once none is active. */
static int cpu_choice_khz;
static unsigned cpu_holds;
#define CPU_HOLD_VISUALIZER 1   /* Dynamic: a low pin can't keep up with projectM */
#define CPU_HOLD_COPY       2   /* pinned, and wins: see usb_copy_track() */
#define CPU_COPY_KHZ        1800000 /* or the fastest step below it */

static void cpu_apply(void)
{
    if (cpu_holds & CPU_HOLD_COPY)
        cpu_set_freq(cpu_step_at_most(CPU_COPY_KHZ));
    else if ((cpu_holds & CPU_HOLD_VISUALIZER) || cpu_choice_khz <= 0)
        cpu_set_dynamic();
    else
        cpu_set_freq(cpu_choice_khz);
}

static void cpu_hold(unsigned hold, bool on)
{
    unsigned holds = on ? (cpu_holds | hold) : (cpu_holds & ~hold);

    if (holds != cpu_holds)
    {
        cpu_holds = holds;
        cpu_apply();
    }
}

static void cpu_hold_copy(bool on)
{
    cpu_hold(CPU_HOLD_COPY, on);
}

void retrohh_cpu_hold_dynamic(void)
{
    cpu_hold(CPU_HOLD_VISUALIZER, true);
}

void retrohh_cpu_release_dynamic(void)
{
    cpu_hold(CPU_HOLD_VISUALIZER, false);
}

int retrohh_cpu_get_choice(void)
{
    return cpu_choice_khz;
}

/* Menu change: persisted for retrohh_cpu_apply_saved, and live unless a hold
 * has the CPU.  khz <= 0 -> Dynamic; otherwise the pinned step in kHz. */
void retrohh_cpu_set_choice(int khz)
{
    cpu_choice_khz = khz > 0 ? khz : 0;
    cpu_apply();

    int fd = open(CPU_FREQ_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
        return;
    char buf[16];
    int n = (khz <= 0) ? snprintf(buf, sizeof buf, "dynamic\n")
                       : snprintf(buf, sizeof buf, "%d\n", khz);
    if (n > 0)
        write(fd, buf, n);
    close(fd);
}

/* Apply the persisted CPU Frequency choice. Called once at app startup; the menu
 * applies live on change. Default (no saved file) is Dynamic. */
void retrohh_cpu_apply_saved(void)
{
    char buf[16] = {0};
    int khz = 0;                         /* 0 / "dynamic" -> Dynamic */
    int fd = open(CPU_FREQ_FILE, O_RDONLY);
    if (fd >= 0)
    {
        int r = read(fd, buf, sizeof buf - 1);
        close(fd);
        if (r > 0)
            khz = atoi(buf);             /* "dynamic" -> 0 */
    }
    cpu_choice_khz = khz > 0 ? khz : 0;
    cpu_apply();
}

/* ---- Trimpod: Charge Limit (Settings -> Power) --------------------------- *
 * Caps charging at a target % by toggling the AXP2202 charger-enable bit (reg
 * 0x19 bit 1, via axp_reg: the regmap debugfs file is read-only on H700) -- the
 * same mechanism as the standalone Battery Care app, but in-process (no daemon)
 * and only while Trimpod runs. A 60s poll
 * thread does the read-modify-write with 5% hysteresis. launch.sh re-enables
 * the charger on exit (unless the daemon is running) so quitting never leaves
 * charging capped -- even on SIGKILL, which the in-app path can't catch.
 *
 * If the standalone Battery Care daemon is already running we DEFER entirely:
 * the poll thread is never started and the menu row is read-only (showing the
 * daemon's target, else 100%).  Only one of the two ever writes the bit.
 *
 * Every fs access is checked and the register is only ever written from a value
 * derived from a *successful* read, so any failure is a true no-op. */
#define BATT_CAP_FILE     "/sys/class/power_supply/axp2202-battery/capacity"
#define BATT_USB_FILE     "/sys/class/power_supply/axp2202-usb/online"
#define BATT_TARGET_FILE  ROCKBOX_DIR "/charge_limit.txt"
#define BATT_DAEMON_PID   "/tmp/battery-care-daemon.pid"
#define BATT_AXP_REG      "/sys/class/axp/axp_reg"  /* "0xRR" selects, "0xRRVV" writes */
#define BATT_CHARGER_BIT  0x02   /* reg 0x19 bit 1 = charger enable */
#define BATT_HYST         5      /* re-enable when cap <= target - HYST */
#define BATT_OFF          100    /* target == 100 -> no cap (shown "100%") */
#define BATT_POLL_SECONDS 60
/* Step/max/default/Off-label/wrap mirror the standalone Battery Care app
 * (pak/src/settings.c); the MINIMUM is 75 here (Trimpod-specific) vs the app's
 * 50, so the in-app range is 75..100 in steps of 5, default 100 = Off. */
#define BATT_MIN          75
#define BATT_STEP         5

/* Clamp to [BATT_MIN, BATT_OFF] and snap to the step grid (mirrors the Battery
 * Care app's clamp_step). */
static int batt_clamp_step(int v)
{
    if (v < BATT_MIN) v = BATT_MIN;
    if (v > BATT_OFF) v = BATT_OFF;
    return ((v + BATT_STEP / 2) / BATT_STEP) * BATT_STEP;
}

static bool batt_available;          /* probe ok and not deferred to the daemon */
static bool batt_locked;             /* daemon present -> hide the Charge Limit row */
static int  batt_target = BATT_OFF;

/* Detect the standalone Battery Care daemon by name: its pidfile points at a
 * live process whose cmdline contains "battery-care-daemon" (mirrors the app's
 * own is_our_daemon check; a stale pidfile fails the cmdline test). */
static bool batt_daemon_running(void)
{
    FILE *f = fopen(BATT_DAEMON_PID, "re");
    if (!f)
        return false;
    int pid = -1;
    if (fscanf(f, "%d", &pid) != 1)
        pid = -1;
    fclose(f);
    if (pid <= 0)
        return false;

    char path[64];
    snprintf(path, sizeof path, "/proc/%d/cmdline", pid);
    f = fopen(path, "re");
    if (!f)
        return false;                /* pid not alive -> stale pidfile */
    char buf[256];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    if (n == 0)
        return false;
    for (size_t i = 0; i < n; i++)
        if (buf[i] == '\0') buf[i] = ' ';
    buf[n] = '\0';
    return strstr(buf, "battery-care-daemon") != NULL;
}

static bool batt_axp_write(unsigned v)
{
    FILE *f = fopen(BATT_AXP_REG, "we");
    if (!f)
        return false;
    bool ok = fprintf(f, "0x%x\n", v) > 0;
    return fclose(f) == 0 && ok;
}

/* reg 0x19 as an int, or -1 on any failure (so callers never write a value
 * derived from a bad read). */
static int batt_read_reg19(void)
{
    if (!batt_axp_write(0x19))
        return -1;
    FILE *f = fopen(BATT_AXP_REG, "re");
    if (!f)
        return -1;
    unsigned reg, val;
    bool ok = fscanf(f, "REG[%x]=%x", &reg, &val) == 2 && reg == 0x19;
    fclose(f);
    return ok ? (int)(val & 0xff) : -1;
}

static bool batt_write_reg19(int v)
{
    return batt_axp_write(0x1900 | (v & 0xff));
}

/* Always safe to call: ensure the charger bit is set (charging enabled). */
static void batt_restore_charger(void)
{
    int cur = batt_read_reg19();
    if (cur >= 0 && !(cur & BATT_CHARGER_BIT))
        batt_write_reg19(cur | BATT_CHARGER_BIT);
}

static void batt_save_target(void)
{
    FILE *f = fopen(BATT_TARGET_FILE, "we");
    if (!f)
        return;
    fprintf(f, "%d\n", batt_target);
    fclose(f);
}

static void batt_load_target(void)
{
    batt_target = BATT_OFF;          /* default: no cap */
    FILE *f = fopen(BATT_TARGET_FILE, "re");
    if (!f)
        return;
    int t = 0;
    if (fscanf(f, "%d", &t) == 1)
        batt_target = batt_clamp_step(t);
    fclose(f);
}

/* One poll tick: cap/uncap with hysteresis. No-op unless actively capping and
 * on USB power; each read is checked so a failure writes nothing. */
static void batt_care_tick(void)
{
    if (!batt_available || batt_target >= BATT_OFF)
        return;
    int usb = 0;
    if (!sysfs_get_int(BATT_USB_FILE, &usb) || usb != 1)
        return;                      /* only manage while on USB power */
    int cap = 0;
    if (!sysfs_get_int(BATT_CAP_FILE, &cap))
        return;
    int cur = batt_read_reg19();
    if (cur < 0)
        return;
    bool on = (cur & BATT_CHARGER_BIT) != 0;
    if (cap >= batt_target && on)
        batt_write_reg19(cur & ~BATT_CHARGER_BIT);   /* reached cap: stop charging */
    else if (cap <= batt_target - BATT_HYST && !on)
        batt_write_reg19(cur | BATT_CHARGER_BIT);    /* dropped below: resume      */
}

static long batt_care_stack[DEFAULT_STACK_SIZE / sizeof(long)];
static const char batt_care_thread_name[] = "battery care";

static void batt_care_thread(void)
{
    while (1)
    {
        sleep(HZ * BATT_POLL_SECONDS);
        batt_care_tick();
    }
}

/* Called once at startup (apps/main.c, RETRO_HANDHELD). Decides ownership for
 * the whole session: defer to the daemon if present, else probe the hardware
 * and -- only if usable -- start the poll thread. */
void retrohh_charge_limit_init(void)
{
    batt_load_target();

    if (batt_daemon_running())
    {
        batt_locked = true;          /* daemon owns charging -> hide our row */
        batt_available = false;
        return;                      /* never start the loop -- daemon owns it */
    }

    /* Needs the battery level and a register that takes writes (root passes
     * access(W_OK) regardless, so write its own value back). */
    int reg = batt_read_reg19();
    if (reg < 0 || !batt_write_reg19(reg) || access(BATT_CAP_FILE, R_OK) != 0)
    {
        batt_available = false;
        return;
    }
    batt_available = true;

    /* Self-heal: start from charging-enabled (clears any "off" left stranded by a
     * prior hard force-off / crash that skipped launch.sh), then re-apply the
     * saved cap on top.  So simply relaunching Trimpod fixes a stranded charger. */
    batt_restore_charger();
    if (batt_target < BATT_OFF)
        batt_care_tick();            /* re-apply the saved cap immediately */

    create_thread(batt_care_thread, batt_care_stack, sizeof batt_care_stack,
                  0, batt_care_thread_name
                  IF_PRIO(, PRIORITY_BACKGROUND) IF_COP(, CPU));
}

/* Menu hooks (power_menu.c). The row is hidden entirely when the daemon owns
 * charging or the hardware isn't usable. */
bool retrohh_charge_limit_hidden(void)
{
    return batt_locked || !batt_available;
}

int retrohh_charge_limit_get_target(void)
{
    return batt_target;
}

void retrohh_charge_limit_cycle(int dir)
{
    if (retrohh_charge_limit_hidden())
        return;                      /* defensive: row isn't shown when hidden */
    /* Step by BATT_STEP and wrap 100<->75, matching the Battery Care app's cycle. */
    int v = batt_target + ((dir < 0) ? -BATT_STEP : BATT_STEP);
    if (v < BATT_MIN) v = BATT_OFF;
    if (v > BATT_OFF) v = BATT_MIN;
    batt_target = v;
    batt_save_target();
    if (batt_target >= BATT_OFF)
        batt_restore_charger();      /* Off -> resume charging now */
    else
        batt_care_tick();            /* apply the new cap immediately */
}
