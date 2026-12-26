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
assert "CFLAGS_dsi/dsi_panel.o += -DMARBLE_LEGACY_ALS" in (dsi.parent / "Kbuild").read_text()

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


# Keep the real ABI, registration, queue, notification and DCS write code.
# Only the kernel primitives, MI adjustment and physical transport are mocked.
shim = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include "dsi_display_legacy_als_abi.h"
typedef __u32 u32;
typedef __u16 u16;
typedef int wait_queue_head_t;
struct list_head { int dummy; };
struct mutex { int dummy; };
struct file { void *private_data; int minor; };
struct mipi_dsi_device { unsigned long mode_flags; };
struct dsi_panel {
    const char *name;
    int panel_mode;
    bool panel_initialized;
    struct mipi_dsi_device mipi_device;
    struct { bool lp_mode, bl_inverted_dbv; u32 brightness; } bl_config;
    struct { bool doze, hbm_active; u32 lhbm_nits; } mi;
};
struct dsi_display { struct dsi_panel *panel; };
enum dsi_display_mi_state { DSI_DISPLAY_MI_POWER, DSI_DISPLAY_MI_FPS, DSI_DISPLAY_MI_DBV };
enum { SDE_MODE_DPMS_ON, SDE_MODE_DPMS_LP1, SDE_MODE_DPMS_LP2, SDE_MODE_DPMS_OFF = 5 };
#define DSI_OP_VIDEO_MODE 0
#define MIPI_DSI_MODE_LPM 1
#define MARBLE_LEGACY_ALS 1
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
static int write_error;
static int mipi_dsi_dcs_set_display_brightness(struct mipi_dsi_device *dsi, u32 dbv)
{
    sent = dbv;
    return write_error;
}
static bool dsi_panel_mi_set_backlight(struct dsi_panel *panel, u32 *dbv)
{
    return panel->mi.lhbm_nits != 0;
}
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
    struct dsi_panel p = { .name = "xiaomi 36 0d 0b video mode dsc dsi panel",
        .panel_initialized = true, .bl_config = { .bl_inverted_dbv = true } };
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
    p.mi.lhbm_nits = 1000;
    assert(!dsi_panel_update_backlight(&p, 900));
    p.mi.lhbm_nits = 0;
    assert(!dsi_panel_update_backlight(&secondary, 900) && als.head == als.tail);
    p.mi.hbm_active = true;
    assert(!dsi_panel_update_backlight(&p, 300));
    expect(&als, 7, 1);
    expect(&als, 1, 300);
    p.mi.hbm_active = false;
    assert(!dsi_panel_update_backlight(&p, 8) && sent == 0x0800);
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
