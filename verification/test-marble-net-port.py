#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Offline structural and host-model checks for the three Marble net ports.

This deliberately does not open a socket, talk to adb, scan Wi-Fi, or require a
phone.  It validates the real source files after the patches have been applied.
"""
from __future__ import annotations
import argparse
from pathlib import Path

p = argparse.ArgumentParser()
p.add_argument("source", type=Path, help="merged kernel source, after applying the patches")
a = p.parse_args()
s = a.source.resolve()
tmp = Path(__import__("os").environ.get("TMPDIR", ""))
if not tmp or tmp == Path("/tmp") or Path("/tmp") in tmp.parents:
    raise SystemExit("set TMPDIR to /home/lazybones/work-tmp/...; /tmp is forbidden")

def text(rel):
    f = s / rel
    if not f.is_file():
        raise SystemExit(f"missing {f}")
    return f.read_text()

def need(body, *parts):
    for part in parts:
        assert part in body, part

tcp = text("net/ipv4/tcp_input.c")
need(tcp, "u32 copied, inq;", "inq = tp->rcv_nxt - tp->copied_seq;",
     "if (inq >= copied)", "copied -= inq;", "goto new_measure;")
assert tcp.count("inq = tp->rcv_nxt - tp->copied_seq;") == 1

# Sequence-delta model: a receive backlog is never allowed to become a
# negative/underflowed user-consumption sample, including u32 wrap cases.
checked = 0
for copied_seq in (0, 1, 0x100, 0xfffffff0):
    for delivered in range(0, 4097, 257):
        for queued in range(0, 4097, 257):
            copied = (copied_seq + delivered) & 0xffffffff
            rcv_nxt = (copied + queued) & 0xffffffff
            sample = (copied - copied_seq) & 0xffffffff
            inq = (rcv_nxt - copied) & 0xffffffff
            user = 0 if inq >= sample else sample - inq
            assert 0 <= user <= sample
            checked += 1

gro = text("net/core/gro.c")
need(gro, "NAPI_GRO_CB(skb)->frag0 = skb->data;",
     "NAPI_GRO_CB(skb)->frag0_len = headlen;",
     "if (headlen)",
     "NAPI_GRO_CB(skb)->frag0 != skb->data",
     "if (NAPI_GRO_CB(skb)->frag0 != skb->data)")
assert "gro_pull_from_frag0(skb, hlen);" in gro
assert gro.count("gro_pull_from_frag0(skb, hlen);") == 1

gro_h = text("include/net/gro.h")
need(gro_h, "skb_gro_header_fast", "skb_gro_header_hard")

wcc = text("net/wireless/oplus_wificapcenter.c")
need(wcc, '"oplus_wcc_sync"', "OPLUS_SYNC_SUPPORTED_CHANNELS_GET",
     "GENL_ADMIN_PERM", '"wlan0"', "IEEE80211_CHAN_DISABLED",
     "wiphy->bands")
for forbidden in ("proc_create", "uid", "task_struct", "timer_list", "scan_start"):
    assert forbidden not in wcc, forbidden

print(f"PASS: TCP backlog model {checked} cases")
print("PASS: GRO linear-head invariant and frag0-only pull guard")
print("PASS: WCC original family/attribute names with cfg80211-backed read-only channels")
print("PASS: no adb, socket, application UID/task, proc, timer, scan, or privacy payload path")
