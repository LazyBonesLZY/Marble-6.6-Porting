#!/usr/bin/env python3
"""Run the prepared Goodix proc writers with a stubbed touch controller."""
from pathlib import Path
import subprocess
import sys
import tempfile

folder = Path(sys.argv[1]) / 'qcom/opensource/touch-drivers/goodix_berlin_driver'
core = (folder / 'goodix_ts_core.c').read_text()
header = (folder / 'goodix_ts_core.h').read_text()


def function(source, signature):
    start = source.index(signature)
    return source[start:source.index('\n}', start) + 2]


shim = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
typedef uint32_t u32;
#define __user
#define BIT(n) (1U << (n))
#define GESTURE_DOUBLE_TAP BIT(0)
#define GESTURE_SINGLE_TAP BIT(1)
#define GESTURE_FOD_PRESS BIT(2)
#define CORE_INIT_STAGE2 2
#define READ_ONCE(v) (v)
#define atomic_read(p) (*(p))
#define goodix_game_privileged() true
#define pde_data(f) (f)
#define file_inode(f) ((f)->cd)
#define copy_from_user(d,s,n) (memcpy(d,s,n), 0)
#define mutex_lock(p) assert(!(*(p))++)
#define mutex_unlock(p) assert(--(*(p)) == 0)
#define GOODIX_NORMAL_GESTURE_DELAY_MS 300
#define msecs_to_jiffies(ms) (ms)
#define pm_wakeup_event(dev, ms) do { assert((dev) != NULL && (ms) >= 800); ++woke; } while (0)
#define queue_delayed_work(...) (++queued)
#define strim(s) (s)
#define kstrtoint(s,b,p) (*(p) = strtol(s, NULL, b), 0)
#define kstrtou32(s,b,p) (*(p) = strtoul(s, NULL, b), 0)
static unsigned int queued, woke;
struct goodix_bus_interface { void *dev; };
struct goodix_ts_core {
    struct goodix_bus_interface *bus;
    struct {
        int lock, double_tap_enable;
        bool master_configured, indep_configured, updating;
        u32 gesture_bitmap;
    } game;
    int init_stage, suspended;
    bool gesture_wq, nonui_enabled;
    unsigned int gesture_type;
};
struct file { struct goodix_ts_core *cd; };
'''
checks = r'''
#define WRITE(fn,s) assert(fn(&file, s, strlen(s), NULL) == (ssize_t)strlen(s))
#define MASTER(s) WRITE(goodix_double_tap_write,s)
#define MASK(s) WRITE(goodix_double_tap_indep_write,s)
#define CHECK(mode,bits) do { \
    assert(cd.game.double_tap_enable == (mode)); \
    assert(goodix_effective_gesture_type(&cd) == (GESTURE_FOD_PRESS | (bits))); \
    assert(cd.game.lock == 0); \
    assert(woke == queued); \
} while (0)
int main(void)
{
    int dummy_dev = 1;
    struct goodix_bus_interface bus = { .dev = &dummy_dev };
    struct goodix_ts_core cd = { .bus = &bus, .init_stage = CORE_INIT_STAGE2, .gesture_wq = true,
        .suspended = 1, .gesture_type = GESTURE_FOD_PRESS };
    struct file file = { &cd };
    MASK("65536"); CHECK(1, GESTURE_SINGLE_TAP);
    MASK("0"); CHECK(0, 0);
    MASTER("0");
    unsigned int before = queued;
    MASK("0065538"); CHECK(0, 0);
    assert(cd.game.gesture_bitmap == 65538 && queued == before && woke == before);
    MASTER("1"); CHECK(1, GESTURE_SINGLE_TAP | GESTURE_DOUBLE_TAP);
    MASTER("2"); MASK("0"); CHECK(2, 0);
    MASTER("1"); CHECK(1, 0);
    MASK("65536"); CHECK(1, GESTURE_SINGLE_TAP);
    MASTER("3"); CHECK(3, GESTURE_SINGLE_TAP | GESTURE_DOUBLE_TAP);
    assert(cd.game.gesture_bitmap == 65536);
    MASK("2"); CHECK(3, GESTURE_SINGLE_TAP | GESTURE_DOUBLE_TAP);
    MASTER("1"); CHECK(1, GESTURE_DOUBLE_TAP);
    MASK("0"); CHECK(1, 0);
    MASK("65536"); CHECK(1, GESTURE_SINGLE_TAP);
    cd.game.updating = true;
    assert(goodix_double_tap_indep_write(&file, "0", 1, NULL) == -EBUSY);
    CHECK(1, GESTURE_SINGLE_TAP);
}
'''
code = '\n'.join((shim, function(header, 'static inline unsigned int goodix_effective_gesture_type('),
                  function(core, 'static void goodix_queue_gesture_work('),
                  function(core, 'static void goodix_apply_oplus_gestures_locked('),
                  function(core, 'static ssize_t goodix_double_tap_write('),
                  function(core, 'static ssize_t goodix_double_tap_indep_write('), checks))
with tempfile.TemporaryDirectory(prefix='marble-gestures-') as d:
    exe = Path(d) / 'gestures'
    subprocess.run(['cc', '-std=gnu11', '-Wall', '-Werror', '-x', 'c', '-', '-o', exe],
                   input=code, text=True, check=True)
    subprocess.run([exe], check=True)
print('PASS: Goodix bitmap-only, explicit off, pocket, DT+ST override, resume and update guards')
