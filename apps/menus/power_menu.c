/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Trimpod: the Power (Device) settings menu -- Display Poweroff, Idle
 * Poweroff, CPU Frequency, Charge Limit -- on one do_menu page.  CPU and
 * Charge Limit are inline value knobs (LEFT/RIGHT cycle, applied live); the
 * others are plain settings rows.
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

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>          /* snprintf for the value labels */
#include "config.h"
#include "lang.h"
#include "settings.h"
#include "menu.h"
#include "exported_menus.h"

/* CPU Frequency: inline selector over the policy's cpufreq steps; applied and
 * persisted live (power-target.c owns cpu_freq.txt). */
extern int  retrohh_cpu_steps(const int **khz); /* ascending kHz; count */
extern int  retrohh_cpu_get_choice(void);       /* kHz; 0 = Dynamic */
extern void retrohh_cpu_set_choice(int khz);    /* persistence lives in power-target.c */

/* Charge Limit: caps charging at a % while Trimpod runs (power-target.c). The
 * row is hidden entirely when the standalone Battery Care daemon owns charging. */
extern bool retrohh_charge_limit_hidden(void);
extern int  retrohh_charge_limit_get_target(void);
extern void retrohh_charge_limit_cycle(int dir);

/* Index of the first step at or above khz (the top one if none is). */
static int trimpod_cpu_nearest_index(const int *steps, int n, int khz)
{
    int idx = n - 1;
    for (int i = 0; i < n; i++)
        if (steps[i] >= khz) { idx = i; break; }
    return idx;
}

/* ---- do_menu inline value-row callbacks (struct menu_value_cb) ----------- *
 * get() returns the current label, cycle() steps the value and applies +
 * persists it live.  Stateless -- the current index is derived from the saved
 * choice each call. */
static const char *tp_cpu_value_get(void *ctx, char *buf, int len)
{
    (void)ctx;
    const int *steps;
    int n = retrohh_cpu_steps(&steps);
    int khz = retrohh_cpu_get_choice();
    if (khz <= 0 || n == 0)
        return "Dynamic";
    snprintf(buf, len, "%d MHz", steps[trimpod_cpu_nearest_index(steps, n, khz)] / 1000);
    return buf;
}
static void tp_cpu_value_cycle(void *ctx, int dir)
{
    (void)ctx;
    const int *steps;
    int n = retrohh_cpu_steps(&steps);
    /* Virtual list: index 0 = "Dynamic" (first), 1..n = the fixed steps. */
    int khz = retrohh_cpu_get_choice();
    int vidx = khz <= 0 ? 0 : trimpod_cpu_nearest_index(steps, n, khz) + 1;
    vidx += (dir < 0 ? -1 : 1);
    if (vidx < 0) vidx = 0;
    if (vidx > n) vidx = n;
    retrohh_cpu_set_choice(vidx == 0 ? 0 : steps[vidx - 1]);
}
static const struct menu_value_cb trimpod_cpu_value =
    { tp_cpu_value_get, tp_cpu_value_cycle, NULL };

/* Charge Limit: inline value 75/80/85/90/95/100% (100% = no cap), wrapping. The
 * row is omitted from the menu entirely when the Battery Care daemon is running
 * (see trimpod_power_page), so it's only shown when Trimpod manages. */
static const char *tp_charge_value_get(void *ctx, char *buf, int len)
{
    (void)ctx;
    snprintf(buf, len, "%d%%", retrohh_charge_limit_get_target());
    return buf;
}
static void tp_charge_value_cycle(void *ctx, int dir)
{
    (void)ctx;
    retrohh_charge_limit_cycle(dir);
}
static const struct menu_value_cb trimpod_charge_value =
    { tp_charge_value_get, tp_charge_value_cycle, NULL };

/* The page, in order: Display Poweroff, Idle Poweroff, CPU Frequency, Charge
 * Limit.  Setting rows label from their setting lang_id. */
MENUITEM_VALUE(tp_pw_cpu, ID2P(LANG_TRIMPOD_CPU), &trimpod_cpu_value, Icon_NOICON);
MENUITEM_SETTING(tp_pw_screenoff, &global_settings.backlight_timeout, NULL);
MENUITEM_SETTING(tp_pw_idlepoweroff, &global_settings.poweroff, NULL);
MENUITEM_VALUE(tp_pw_charge, "Charge Limit", &trimpod_charge_value, Icon_NOICON);
/* Two variants: the Charge Limit row is present only when Trimpod manages
 * charging.  When the Battery Care daemon owns the bit the row is simply absent
 * (the "_nobatt" menu) rather than shown disabled -- see trimpod_power_page. */
MAKE_MENU(trimpod_power_menu, ID2P(LANG_TRIMPOD_DEVICE), NULL, Icon_Submenu_Entered,
          &tp_pw_screenoff, &tp_pw_idlepoweroff, &tp_pw_cpu, &tp_pw_charge);
MAKE_MENU(trimpod_power_menu_nobatt, ID2P(LANG_TRIMPOD_DEVICE), NULL, Icon_Submenu_Entered,
          &tp_pw_screenoff, &tp_pw_idlepoweroff, &tp_pw_cpu);

int trimpod_power_page(void)
{
    const struct menu_item_ex *m = retrohh_charge_limit_hidden()
                                 ? &trimpod_power_menu_nobatt : &trimpod_power_menu;
    do_menu(m, NULL, NULL, false);
    return 0;
}
