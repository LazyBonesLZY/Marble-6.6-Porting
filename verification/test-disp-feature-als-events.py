#!/usr/bin/env python3
"""Verify /dev/mi_display/disp_feature accepts legacy ALS event ioctls and cont-splash notifies ON."""
from pathlib import Path
import re
import sys

modules = Path(sys.argv[1])
als_src = (modules / "qcom/opensource/display-drivers/msm/dsi/dsi_display_legacy_als.c").read_text()
disp_src = (modules / "qcom/opensource/display-drivers/msm/dsi/dsi_display.c").read_text()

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

print("OK: disp_feature ALS event ioctl and cont-splash MI_POWER notify verified")
