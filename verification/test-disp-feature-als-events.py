#!/usr/bin/env python3
"""Exercise the stock Marble ALS subscriptions and backlight delivery across wake."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
from tempfile import TemporaryDirectory

dsi = Path(sys.argv[1]) / "qcom/opensource/display-drivers/msm/dsi"
als_src = (dsi / "dsi_display_legacy_als.c").read_text()
disp_src = (dsi / "dsi_display.c").read_text()
panel_src = (dsi / "dsi_panel.c").read_text()
mi_src = (dsi / "dsi_panel_mi.c").read_text()
kbuild_src = (dsi.parent / "Kbuild").read_text()
assert "CFLAGS_dsi/dsi_panel.o += -DMARBLE_LEGACY_ALS" in kbuild_src
assert "CFLAGS_dsi/dsi_panel_mi.o += -DMARBLE_LEGACY_ALS" in kbuild_src

m_ioctl = re.search(
    r"static long als_ioctl\([^\n]+\)\s*\{(?P<body>.*?)\n\}",
    als_src,
    re.S,
)
assert m_ioctl, "als_ioctl() not found in dsi_display_legacy_als.c"
body = m_ioctl.group("body")

assert not re.search(
    r"if\s*\(\s*iminor\(file_inode\(file\)\)\s*==\s*1\s*\)\s*return\s+doze_ioctl",
    body,
), "minor 1 (/dev/mi_display/disp_feature) unconditionally short-circuits to doze_ioctl()"

assert re.search(
    r"if\s*\(\s*iminor\(file_inode\(file\)\)\s*==\s*1\s*&&\s*\(\s*cmd\s*==\s*MI_SET_DOZE\s*\|\|\s*cmd\s*==\s*MI_GET_DOZE\s*\)\s*\)\s*return\s+doze_ioctl",
    body,
), "minor 1 must dispatch only MI_SET_DOZE/MI_GET_DOZE to doze_ioctl()"

assert "LEGACY_ALS_REGISTER" in body and "LEGACY_ALS_DEREGISTER" in body, (
    "als_ioctl() must still handle LEGACY_ALS_REGISTER and LEGACY_ALS_DEREGISTER"
)

m_splash = re.search(
    r"if\s*\(is_skip_op_required\(display\)\)\s*\{(?P<body>.*?)return\s+0;\s*\}",
    disp_src,
    re.S,
)
assert m_splash, "cont-splash early return in dsi_display_enable() not found"
assert re.search(
    r"dsi_display_mi_notify\(\s*display\s*,\s*DSI_DISPLAY_MI_POWER\s*,\s*SDE_MODE_DPMS_ON\s*\)",
    m_splash.group("body"),
), "cont-splash path in dsi_display_enable() must notify DSI_DISPLAY_MI_POWER = SDE_MODE_DPMS_ON"


def function(src, signature):
    start = src.index(signature)
    return src[start:src.index("\n}", start) + 2]


# Keep the real ABI, registration, queue, notification, MI HBM/LHBM and DCS write code.
# Only the kernel primitives and physical DSI transport are mocked.
shim = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include "dsi_display_legacy_als_abi.h"
typedef __u32 u32;
typedef __u16 u16;
typedef __u8 u8;
typedef int wait_queue_head_t;
struct list_head { int dummy; };
struct mutex { int dummy; };
struct file { void *private_data; int minor; };
struct mipi_dsi_device { unsigned long mode_flags; };
struct dsi_display_mode_priv_info { int dummy; };
struct dsi_display_mode { struct dsi_display_mode_priv_info *priv_info; };
enum dsi_panel_mi_doze {
    DSI_PANEL_MI_DOZE_OFF,
    DSI_PANEL_MI_DOZE_LBM,
    DSI_PANEL_MI_DOZE_HBM,
};
enum dsi_cmd_set_type {
    DSI_CMD_SET_MI_BL_SYNC_ON,
    DSI_CMD_SET_MI_BL_SYNC_OFF,
    DSI_CMD_SET_MI_HBM_ON,
    DSI_CMD_SET_MI_HBM_OFF,
    DSI_CMD_SET_MI_LHBM_HLPM_WHITE_1000NIT,
    DSI_CMD_SET_MI_LHBM_NORMAL_WHITE_1000NIT,
    DSI_CMD_SET_MI_LHBM_OFF_TO_HLPM,
    DSI_CMD_SET_MI_LHBM_OFF_TO_LLPM,
    DSI_CMD_SET_MI_LHBM_OFF_TO_HBM,
    DSI_CMD_SET_MI_LHBM_OFF_TO_NORMAL,
};
struct dsi_panel_mi {
    bool doze, hbm_active, hbm_reg53, lhbm, aod_als_applying;
    bool doze_continuous_bl, doze_hw_active, doze_fallback_active;
    bool gamma_pending, bl_sync, lhbm_white_valid;
    u32 lhbm_nits, last_bl_lvl, last_normal_bl_lvl, doze_request;
    u32 aod_als_dbv, aod_als_ceiling, bl_on, dbv_skip[2], bl_sync_threshold;
    u32 doze_hbm_dbv, doze_lbm_dbv;
    u32 lhbm_alpha_max, lhbm_alpha_or, lhbm_df_min, lhbm_b2_min;
    enum dsi_panel_mi_doze doze_active;
    const u16 *lhbm_alpha;
    size_t lhbm_alpha_size;
    u8 lhbm_white[6];
};
struct dsi_panel {
    const char *name;
    int panel_mode;
    bool panel_initialized;
    struct dsi_display_mode *cur_mode;
    struct mipi_dsi_device mipi_device;
    struct { bool lp_mode, bl_inverted_dbv; u32 brightness, bl_max_level, bl_min_level; } bl_config;
    struct dsi_panel_mi mi;
};
struct dsi_display { struct dsi_panel *panel; };
enum dsi_display_mi_state { DSI_DISPLAY_MI_POWER, DSI_DISPLAY_MI_FPS, DSI_DISPLAY_MI_DBV };
enum { SDE_MODE_DPMS_ON, SDE_MODE_DPMS_LP1, SDE_MODE_DPMS_LP2, SDE_MODE_DPMS_OFF = 5 };
#define DSI_OP_VIDEO_MODE 0
#define MIPI_DSI_MODE_LPM 1
#define MIPI_DCS_SET_DISPLAY_BRIGHTNESS 0x51
#define MARBLE_LEGACY_ALS 1
#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define swab16 __builtin_bswap16
#define DSI_ERR(...) ((void)0)
#define unlikely(x) (x)
#define READ_ONCE(x) (x)
#define lockdep_assert_held(lock) ((void)0)
#define spin_lock_irqsave(lock, flags) ((flags) = 0)
#define spin_unlock_irqrestore(lock, flags) ((void)(flags))
#define wake_up_interruptible(wait) ((void)0)
#define test_bit(n, p) ((*(p) >> (n)) & 1UL)
#define set_bit(n, p) (*(p) |= 1UL << (n))
#define clear_bit(n, p) (*(p) &= ~(1UL << (n)))
#define test_and_set_bit(n, p) (test_bit(n, p) ? 1 : (set_bit(n, p), 0))
#define file_inode(f) (f)
#define iminor(f) ((f)->minor)
#define __user
#define copy_from_user(d, s, n) (memcpy(d, s, n), 0)
#define doze_ioctl(...) (-ENOTTY)
static struct als_client *listeners[3];
#define list_for_each_entry(c, head, link) \
    for (int i = 0; i < 3 && ((c) = listeners[i]); ++i)
static u32 sent;
static enum dsi_cmd_set_type last_cmd_set;
static u32 last_cmd_dbv;
static int write_error;
static int mipi_dsi_dcs_set_display_brightness(struct mipi_dsi_device *dsi, u32 dbv)
{
    sent = dbv;
    return write_error;
}
static int dsi_panel_tx_cmd_set(struct dsi_panel *panel, enum dsi_cmd_set_type type)
{
    (void)panel;
    last_cmd_set = type;
    return write_error;
}
static int dsi_panel_mi_tx_with_dbv(struct dsi_panel *panel,
    enum dsi_cmd_set_type type, u32 dbv)
{
    last_cmd_dbv = dbv;
    return dsi_panel_tx_cmd_set(panel, type);
}
static void dsi_panel_mi_update_param(struct dsi_panel *panel,
    enum dsi_cmd_set_type type, u8 reg, u32 val)
{
    (void)panel;
    (void)type;
    if (reg == MIPI_DCS_SET_DISPLAY_BRIGHTNESS)
        last_cmd_dbv = val;
}
static int dsi_panel_mi_update_cmd_set(struct dsi_panel *panel,
    enum dsi_cmd_set_type type, u8 reg, const u8 *val, size_t len)
{
    (void)panel;
    (void)type;
    (void)reg;
    (void)val;
    (void)len;
    return 0;
}
static bool dsi_panel_mi_has_doze(struct dsi_panel *panel) { (void)panel; return false; }
static bool dsi_panel_mi_track_doze_dbv(struct dsi_panel *panel) { return panel != NULL; }
static int dsi_panel_mi_exit_hw_doze(struct dsi_panel *panel) { (void)panel; return 0; }
static u32 dsi_panel_mi_clamp_continuous_doze_dbv(struct dsi_panel *panel, u32 b) { (void)panel; return b; }
static u32 dsi_panel_mi_continuous_doze_dbv(struct dsi_panel *panel) { return panel->mi.last_bl_lvl; }
static enum dsi_panel_mi_doze dsi_panel_mi_doze_target(struct dsi_panel *panel) { (void)panel; return DSI_PANEL_MI_DOZE_LBM; }
static int dsi_panel_mi_set_doze(struct dsi_panel *panel, bool doze) { panel->mi.doze = doze; return 0; }
static bool dsi_panel_mi_aod_als_supported(struct dsi_panel *panel) { (void)panel; return false; }
static void dsi_panel_mi_update_gamma(struct dsi_panel *panel) { panel->mi.gamma_pending = false; }
static void dsi_panel_mi_queue_dimming(struct dsi_panel *panel) { (void)panel; }
"""

actual = "\n".join([
    als_src[als_src.index("#define EVENT_DEPTH"):als_src.index("static DEFINE_SPINLOCK")],
    als_src[als_src.index("static struct als_source source;"):als_src.index("static void push_event(")],
    als_src[als_src.index("#define MI_SET_DOZE"):als_src.index("static long doze_ioctl")],
    function(als_src, "static void push_event("),
    function(als_src, "static void publish_locked("),
    m_ioctl.group(0),
    function(mi_src, "bool dsi_panel_mi_is_m16t("),
    function(als_src, "static void publish_backlight_locked("),
    function(als_src, "static void publish_power_locked("),
    function(als_src, "void dsi_legacy_als_backlight("),
    function(als_src, "void dsi_legacy_als_notify("),
    function(mi_src, "bool dsi_panel_mi_set_backlight("),
    function(mi_src, "static u32 dsi_panel_mi_normal_dbv("),
    function(mi_src, "static int dsi_panel_mi_lhbm_on("),
    function(mi_src, "static int dsi_panel_mi_lhbm_off("),
    function(mi_src, "int dsi_panel_mi_set_lhbm("),
    function(panel_src, "static int dsi_panel_update_backlight("),
])

tests = r"""
static long subscribe(struct als_client *client, int minor, u32 type)
{
    struct file f = { .private_data = client, .minor = minor };
    struct legacy_als_request req = { .type = type };
    return als_ioctl(&f, 0x400c4407, (unsigned long)&req);
}

static void expect(struct als_client *client, u32 type, u32 value)
{
    assert(client->head != client->tail);
    struct legacy_als_event ev = client->events[client->head++ % EVENT_DEPTH];
    assert(!ev.display && ev.length == 16 && ev.type == type && ev.value == value);
}

int main(void)
{
    struct als_client als = {0}, old = {0}, late = {0};
    struct dsi_display_mode_priv_info priv = {0};
    struct dsi_display_mode mode = { .priv_info = &priv };
    struct dsi_panel p = {
        .name = "xiaomi 36 0d 0b video mode dsc dsi panel",
        .panel_initialized = true,
        .cur_mode = &mode,
        .bl_config = { .bl_inverted_dbv = true, .bl_max_level = 4095, .bl_min_level = 1 },
        .mi = { .hbm_reg53 = true, .lhbm = true },
    };
    struct dsi_display display = { &p };
    struct dsi_panel secondary = p;
    primary = &display;
    listeners[0] = &als;
    listeners[1] = &old;
    listeners[2] = &late;
    publish_locked(LEGACY_ALS_POWER, SDE_MODE_DPMS_OFF); /* dsi_legacy_als_init */
    /* The actual disp_feature consumer requests mask 0x83, not 0x71. */
    assert(!subscribe(&als, 1, 1) && !subscribe(&als, 1, 7) && !subscribe(&als, 1, 0));
    assert(als.subscriptions == 0x83 && subscribe(&als, 1, 2) == -EOPNOTSUPP);
    assert(!subscribe(&old, 0, 5) && !subscribe(&old, 0, 6));
    expect(&als, 0, 5);
    dsi_legacy_als_notify(primary, DSI_DISPLAY_MI_POWER, SDE_MODE_DPMS_ON);
    expect(&als, 0, 0);
    assert(!dsi_panel_update_backlight(&p, 300) && sent == 0x2c01);
    expect(&als, 7, 0);
    expect(&als, 1, 300);
    p.bl_config.brightness = 340;
    dsi_legacy_als_notify(primary, DSI_DISPLAY_MI_DBV, 300);
    expect(&old, 6, 300);
    expect(&old, 5, 340);
    assert(!dsi_panel_update_backlight(&p, 300) && als.head == als.tail);

    /* Full OFF must deliver the zero -> lit edge needed to reset the filter. */
    dsi_legacy_als_notify(primary, DSI_DISPLAY_MI_POWER, SDE_MODE_DPMS_OFF);
    expect(&als, 0, 5);
    expect(&als, 1, 0);
    assert(!subscribe(&late, 1, 1));
    expect(&late, 1, 0);
    assert(!dsi_panel_update_backlight(&p, 100)); /* superseded before ON */
    assert(!dsi_panel_update_backlight(&p, 0));
    dsi_legacy_als_notify(primary, DSI_DISPLAY_MI_POWER, SDE_MODE_DPMS_ON);
    expect(&als, 0, 0);
    write_error = -EIO;
    assert(dsi_panel_update_backlight(&p, 100) == -EIO && als.head == als.tail);
    write_error = 0;
    assert(!dsi_panel_update_backlight(&p, 300));
    expect(&als, 7, 0);
    expect(&als, 1, 300);
    expect(&late, 1, 300);

    /* NOLP restores 0x51 before POWER_ON; AOD is not a normal sample. */
    p.name = "xiaomi 36 02 0a video mode dsc dsi panel";
    dsi_legacy_als_notify(primary, DSI_DISPLAY_MI_POWER, SDE_MODE_DPMS_LP1);
    expect(&als, 0, 1);
    p.mi.doze = true;
    assert(!dsi_panel_update_backlight(&p, 152));
    p.mi.doze = false;
    assert(!dsi_panel_update_backlight(&p, 300) && als.head == als.tail);
    dsi_legacy_als_notify(primary, DSI_DISPLAY_MI_POWER, SDE_MODE_DPMS_ON);
    expect(&als, 0, 0);
    expect(&als, 7, 0);
    expect(&als, 1, 300);
    assert(!dsi_panel_mi_set_lhbm(&p, 1000));
    assert(!dsi_panel_update_backlight(&p, 900) && als.head == als.tail);
    assert(!dsi_panel_mi_set_lhbm(&p, 0));
    expect(&als, 1, 900);
    assert(!dsi_panel_update_backlight(&secondary, 900) && als.head == als.tail);

    /* Real hbm_reg53 HBM entry must publish translated 0..2047 DBV (never 2048..4095). */
    assert(!dsi_panel_update_backlight(&p, 2348) && p.mi.hbm_active);
    assert(last_cmd_set == DSI_CMD_SET_MI_HBM_ON && last_cmd_dbv == 300);
    expect(&als, 7, 1);
    expect(&als, 1, 300);
    assert(!dsi_panel_update_backlight(&p, 4095) && sent == swab16(2047));
    expect(&als, 1, 2047);
    assert(!dsi_panel_update_backlight(&p, 8) && !p.mi.hbm_active);
    assert(last_cmd_set == DSI_CMD_SET_MI_HBM_OFF && last_cmd_dbv == 8);
    expect(&als, 7, 0);
    expect(&als, 1, 8);
    /* Direct jump from normal straight to max HBM (4095 -> HBM=1, BACKLIGHT=2047). */
    assert(!dsi_panel_update_backlight(&p, 4095) && p.mi.hbm_active);
    assert(last_cmd_set == DSI_CMD_SET_MI_HBM_ON && last_cmd_dbv == 2047);
    expect(&als, 7, 1);
    expect(&als, 1, 2047);
    assert(!dsi_panel_update_backlight(&p, 8) && !p.mi.hbm_active);
    expect(&als, 7, 0);
    expect(&als, 1, 8);
    assert(!dsi_panel_update_backlight(&p, 12) && sent == 0x0c00);
    expect(&als, 1, 12);

    /* AOD FOD wake: lhbm_nits=1000 spans NOLP + POWER_ON, then lhbm_off delivers 300. */
    dsi_legacy_als_notify(primary, DSI_DISPLAY_MI_POWER, SDE_MODE_DPMS_LP1);
    expect(&als, 0, 1);
    p.mi.doze = true;
    assert(!dsi_panel_update_backlight(&p, 152));
    assert(!dsi_panel_mi_set_lhbm(&p, 1000) && p.mi.lhbm_nits == 1000);
    p.mi.doze = false;
    assert(!dsi_panel_update_backlight(&p, 300) && als.head == als.tail);
    dsi_legacy_als_notify(primary, DSI_DISPLAY_MI_POWER, SDE_MODE_DPMS_ON);
    expect(&als, 0, 0);
    assert(als.head == als.tail);
    assert(!dsi_panel_mi_set_lhbm(&p, 0) && !p.mi.lhbm_nits);
    expect(&als, 7, 0);
    expect(&als, 1, 300);

    /* OFF FOD wake directly into sunlight HBM (2348 -> HBM=1, BACKLIGHT=300 on finger lift). */
    dsi_legacy_als_notify(primary, DSI_DISPLAY_MI_POWER, SDE_MODE_DPMS_OFF);
    expect(&als, 0, 5);
    expect(&als, 1, 0);
    assert(!dsi_panel_mi_set_lhbm(&p, 1000));
    assert(!dsi_panel_update_backlight(&p, 2348) && als.head == als.tail);
    dsi_legacy_als_notify(primary, DSI_DISPLAY_MI_POWER, SDE_MODE_DPMS_ON);
    expect(&als, 0, 0);
    assert(als.head == als.tail);
    assert(!dsi_panel_mi_set_lhbm(&p, 0) && p.mi.hbm_active);
    expect(&als, 7, 1);
    expect(&als, 1, 300);
    assert(!dsi_panel_update_backlight(&p, 8) && !p.mi.hbm_active);
    expect(&als, 7, 0);
    expect(&als, 1, 8);

    /* Long sleep via AOD: panel powers down without writing 0x51=0. */
    dsi_legacy_als_notify(primary, DSI_DISPLAY_MI_POWER, SDE_MODE_DPMS_LP2);
    expect(&als, 0, 2);
    p.mi.doze = true;
    assert(!dsi_panel_update_backlight(&p, 152));
    dsi_legacy_als_notify(primary, DSI_DISPLAY_MI_POWER, SDE_MODE_DPMS_OFF);
    expect(&als, 0, 5);
    expect(&als, 7, 0);
    expect(&als, 1, 0);
    p.mi.doze = false;
    assert(!dsi_panel_update_backlight(&p, 8) && als.head == als.tail);
    dsi_legacy_als_notify(primary, DSI_DISPLAY_MI_POWER, SDE_MODE_DPMS_ON);
    expect(&als, 0, 0);
    expect(&als, 1, 8);

    /* A failed NOLP restore must not promote the AOD floor to normal DBV. */
    dsi_legacy_als_notify(primary, DSI_DISPLAY_MI_POWER, SDE_MODE_DPMS_LP1);
    expect(&als, 0, 1);
    p.mi.doze = true;
    assert(!dsi_panel_update_backlight(&p, 152));
    p.mi.doze = false;
    write_error = -EIO;
    assert(dsi_panel_update_backlight(&p, 300) == -EIO);
    dsi_legacy_als_notify(primary, DSI_DISPLAY_MI_POWER, SDE_MODE_DPMS_ON);
    expect(&als, 0, 0);
    assert(als.head == als.tail && old.head == old.tail);
}
"""

with TemporaryDirectory() as td:
    exe = Path(td) / "als-wake"
    subprocess.run(shlex.split(os.environ.get("CC", "cc")) + [
        "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
        "-fsanitize=undefined", "-fno-sanitize-recover=all", "-I", str(dsi),
        "-x", "c", "-", "-o", str(exe),
    ], input=shim + actual + tests, text=True, check=True)
    subprocess.run([exe], check=True)

print("OK: disp_feature 0x83 ALS, OFF/DOZE wake, 0x51, HBM and legacy events")
