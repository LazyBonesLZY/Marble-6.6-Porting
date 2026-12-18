#!/usr/bin/env python3
"""Check the actual Marble OPlus battery helpers against benign host test doubles."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
from tempfile import TemporaryDirectory

kernel = Path(sys.argv[1]) / "drivers/power/supply"
src = (kernel / "qti_battery_charger.c").read_text()
hdr = (kernel / "qti_battery_charger.h").read_text()


def find(pattern, text=src):
    match = re.search(pattern, text, re.M | re.S)
    if not match:
        raise ValueError(pattern)
    return match.group()


def function(name):
    return find(r"^[^\n]+\b" + name + r"\([^;{}]*?\n\{.*?^\}")


props = find(r"enum battery_property_id \{.*?^\};", hdr)
callback = find(r"if \(len == sizeof\(\*resp_msg\) &&\s+"
                r"\(resp_msg->property_id == BATT_SOH \|\|.*?"
                r"resp_msg->value\);")
shim = r"""
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CONFIG_OPLUS_BATTERY_TELEMETRY 1
#define PMIC_GLINK_STATE_DOWN 0
#define BC_WAIT_TIME_MS 1000
#define MSG_OWNER_BC 32778
#define MSG_TYPE_REQ_RESP 1
#define PSY_TYPE_BATTERY 0
#define upper_32_bits(x) ((u32)((x) >> 32))
#define lower_32_bits(x) ((u32)(x))
#define pr_debug(...) do {} while (0)
#define pr_err(...) do {} while (0)
#define msecs_to_jiffies(n) (n)
#define atomic_read(p) atomic_load(p)
#define atomic64_read(p) atomic_load(p)
#define atomic64_set(p, n) atomic_store(p, n)
typedef uint32_t u32;
typedef uint64_t u64;
struct hdr_stub { u32 owner, type, opcode; };
struct battery_charger_req_msg { struct hdr_stub hdr; u32 property_id, battery_id, value; };
struct response { u32 property_id, value; };
struct class { int live; };
struct device { void *data; };
struct device_attribute;
struct psy_state { struct device *psy; u32 prop_count, opcode_get; };
struct battery_chg_dev {
    struct device *dev, *oplus_battery_dev;
    struct class *oplus_battery_class;
    struct psy_state psy_list[1];
    int state_sem, rw_lock, ack;
    _Atomic int state;
    _Atomic u64 oplus_battery_reply;
    bool initialized, debug_battery_detected, block_tx, error_prop;
    void *client;
};
static struct battery_chg_dev *target;
static u32 sent_property, response_value;
enum transport { OK, WRONG_PROPERTY, NO_PROPERTY, SEND_ERROR, TIMEOUT, REMOTE_ERROR };
static enum transport mode;
static int txs;
static void accept_reply(struct battery_chg_dev *, struct response *, unsigned int);
static void down_read(int *p) { assert(!*p); ++*p; }
static void up_read(int *p) { assert(*p == 1); --*p; }
static void mutex_lock(int *p) { down_read(p); }
static void mutex_unlock(int *p) { up_read(p); }
static void reinit_completion(int *p) { *p = 0; }
static int pmic_glink_write(void *client, const void *data, int len)
{
    const struct battery_charger_req_msg *req = data;
    struct response reply = { req->property_id, response_value };
    assert(target->rw_lock == 1 && !target->state_sem);
    assert(client == target->client && len == sizeof(*req));
    assert(req->hdr.owner == MSG_OWNER_BC && req->hdr.type == MSG_TYPE_REQ_RESP);
    assert(req->hdr.opcode == 50 && !req->battery_id && !req->value);
    sent_property = req->property_id;
    ++txs;
    switch (mode) {
    case WRONG_PROPERTY:
        reply.property_id = req->property_id == BATT_SOH ? BATT_CYCLE_COUNT : BATT_SOH;
        accept_reply(target, &reply, sizeof(reply));
        break;
    case NO_PROPERTY:
        /* An ordinary completion for another native request doesn't provide a value. */
        break;
    case SEND_ERROR:
        return -EIO;
    case TIMEOUT:
        return 0;
    case REMOTE_ERROR:
        target->error_prop = true;
        break;
    case OK:
        accept_reply(target, &reply, sizeof(reply));
        break;
    }
    target->ack = 1;
    return 0;
}
static int wait_for_completion_timeout(int *p, int t)
{
    assert(t == BC_WAIT_TIME_MS);
    return *p;
}

#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define PTR_ERR(p) ((long)(intptr_t)(p))
#define ERR_PTR(n) ((void *)(intptr_t)(n))
#define dev_warn(...) (++warnings)
static int class_failure, device_failure, warnings, live_devices;
static struct class object;
static struct device child;
static void *oplus_battery_groups = &object;
static struct class *class_create(const char *name)
{
    assert(!strcmp(name, "oplus_chg") && !object.live);
    if (class_failure)
        return ERR_PTR(-EEXIST);
    object.live = 1;
    return &object;
}
static void class_destroy(struct class *class)
{
    assert(class == &object && object.live && !live_devices);
    object.live = 0;
}
static struct device *device_create_with_groups(const struct class *class, struct device *parent,
                                             u64 devt, void *data, void *groups, const char *name)
{
    assert(class == &object && object.live && parent == target->dev);
    assert(!devt && data == target && groups == oplus_battery_groups && !strcmp(name, "battery"));
    if (device_failure)
        return ERR_PTR(-ENOMEM);
    ++live_devices;
    child.data = data;
    return &child;
}
static void device_unregister(struct device *device)
{
    assert(device == &child && object.live && live_devices == 1 && target->initialized);
    --live_devices;
}
static void *dev_get_drvdata(struct device *device) { return device->data; }
static int sysfs_emit(char *buf, const char *format, int value)
{
    return snprintf(buf, 64, format, value);
}
"""
end = r"""
int main(void)
{
    struct device parent = {};
    struct battery_chg_dev provider = {
        .dev = &parent, .initialized = true, .state = 1,
        .psy_list = { { .prop_count = BATT_PROP_MAX, .opcode_get = 50 } }
    };
    target = &provider;
    struct psy_state *p = &provider.psy_list[PSY_TYPE_BATTERY];
    char out[64];

    class_failure = 1;
    oplus_battery_register(&provider);
    assert(warnings == 1 && !object.live && !live_devices && !provider.oplus_battery_dev && !txs);
    class_failure = 0; device_failure = 1;
    oplus_battery_register(&provider);
    assert(warnings == 2 && !object.live && !live_devices && !provider.oplus_battery_dev && !txs);
    device_failure = 0;
    oplus_battery_register(&provider);
    assert(object.live && live_devices == 1 && provider.oplus_battery_dev == &child && !txs);

    response_value = 93;
    assert(oplus_battery_metric(&child, BATT_SOH, out) == 3 && !strcmp(out, "93\n") &&
           sent_property == BATT_SOH);
    response_value = 0;
    assert(oplus_battery_metric(&child, BATT_CYCLE_COUNT, out) == 2 && !strcmp(out, "0\n") &&
           sent_property == BATT_CYCLE_COUNT);
    response_value = 4999999;
    assert(oplus_battery_metric(&child, BATT_CHG_FULL_DESIGN, out) == 5 && !strcmp(out, "4999\n") &&
           sent_property == BATT_CHG_FULL_DESIGN);

    response_value = 4687999;
    assert(battery_fcc_show(&child, NULL, out) == 5 && !strcmp(out, "4687\n") &&
           sent_property == BATT_CHG_FULL);
    response_value = 5100550;
    assert(battery_fcc_show(&child, NULL, out) == 5 && !strcmp(out, "5100\n"));
    for (u32 n = 0; n < 8192; n++) {
        int expected = n < 1000 ? -ENODATA : (int)(n / 1000);
        assert(oplus_battery_decode(BATT_CHG_FULL, n) == expected);
    }
    assert(oplus_battery_decode(BATT_CHG_FULL, INT_MAX) == INT_MAX / 1000);
    assert(oplus_battery_decode(BATT_CHG_FULL, INT_MAX + 1U) == -ENODATA);
    assert(oplus_battery_decode(BATT_CHG_FULL, UINT32_MAX) == -ENODATA);
    u32 cases[] = {0, 1, 100, 101, INT_MAX, INT_MAX + 1U, UINT32_MAX};
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        u32 n = cases[i];
        assert(oplus_battery_decode(BATT_SOH, n) == (n > 0 && n <= 100 ? (int)n : -ENODATA));
        assert(oplus_battery_decode(BATT_CYCLE_COUNT, n) == (n <= INT_MAX ? (int)n : -ENODATA));
        assert(oplus_battery_decode(BATT_CHG_FULL_DESIGN, n) ==
               (n >= 1000 && n <= INT_MAX ? (int)(n / 1000) : -ENODATA));
    }
    assert(oplus_battery_decode(BATT_CHG_FULL_DESIGN, 999) == -ENODATA);
    assert(oplus_battery_decode(BATT_CHG_FULL_DESIGN, 1000) == 1);
    assert(oplus_battery_decode(BATT_PRESENT, 1) == -EINVAL);

    response_value = 99;
    const int failures[] = { -ENODATA, -ENODATA, -EIO, -ETIMEDOUT, -ENODATA };
    for (mode = WRONG_PROPERTY; mode <= REMOTE_ERROR; ++mode) {
        atomic_store(&provider.oplus_battery_reply, ((u64)(BATT_SOH + 1) << 32) | 100);
        memset(out, 0x55, sizeof(out));
        assert(oplus_battery_metric(&child, BATT_SOH, out) == failures[mode - 1] && out[0] == 0x55);
        assert(!provider.rw_lock && !provider.state_sem);
        memset(out, 85, sizeof(out));
        assert(battery_fcc_show(&child, NULL, out) == failures[mode - 1] && out[0] == 85);
    }
    mode = OK;
    int before = txs;
    provider.state = 0;
    assert(oplus_battery_metric(&child, BATT_SOH, out) == -ENOTCONN && txs == before);
    assert(battery_fcc_show(&child, NULL, out) == -ENOTCONN && txs == before);
    assert(read_property_id(&provider, p, BATT_SOH) == 0 && txs == before);
    provider.state = 1; provider.initialized = false;
    assert(oplus_battery_metric(&child, BATT_SOH, out) == -ENOTCONN && txs == before);
    provider.initialized = true; provider.debug_battery_detected = provider.block_tx = true;
    assert(oplus_battery_metric(&child, BATT_SOH, out) == -EAGAIN && txs == before);
    assert(read_property_id(&provider, p, BATT_SOH) == 0 && txs == before);
    assert(battery_fcc_show(&child, NULL, out) == -EAGAIN && txs == before);
    provider.debug_battery_detected = provider.block_tx = false;
    p->prop_count = BATT_SOH;
    assert(oplus_battery_metric(&child, BATT_SOH, out) == -EOPNOTSUPP && txs == before);
    p->prop_count = BATT_CHG_FULL;
    assert(battery_fcc_show(&child, NULL, out) == -EOPNOTSUPP && txs == before);
    p->prop_count = BATT_PROP_MAX;
    assert(oplus_battery_metric(&child, BATT_SOH, out) == 3 && !strcmp(out, "99\n") && txs == before + 1);

    oplus_battery_unregister(&provider);
    assert(!object.live && !live_devices);
    puts("PASS: four original-name readings, 8195 FCC conversion boundaries, stale/missing/blocked transport rejection and existing lifecycle");
    return 0;
}
"""
order = ("battery_chg_xfer", "battery_read_property", "read_property_id",
         "oplus_battery_decode", "oplus_battery_metric", "battery_fcc_show", "oplus_battery_register",
         "oplus_battery_unregister")
unit = (props + "\n" + shim + "\n" +
        "static void accept_reply(struct battery_chg_dev *bcdev, struct response *resp_msg, unsigned int len){\n"
        + callback + "\n}\n" + "\n".join(map(function, order)) + "\n" + end)
assert "static DEVICE_ATTR_RO(battery_fcc);" in src
assert "&dev_attr_battery_fcc.attr," in src
with TemporaryDirectory(prefix="oplus-batt-host-") as tmp:
    f = Path(tmp) / "check.c"
    exe = Path(tmp) / "check"
    f.write_text(unit)
    subprocess.run(shlex.split(os.environ.get("CC", "cc")) +
                   ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers", "-Wno-unused-parameter", "-O2", "-g",
                    "-fsanitize=undefined", "-fno-sanitize-recover=all", str(f), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
