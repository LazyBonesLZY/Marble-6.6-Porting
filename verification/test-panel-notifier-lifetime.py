#!/usr/bin/env python3
"""Ensure panel-notifier teardown waits for callbacks before module removal."""
from pathlib import Path
import sys

root = Path(sys.argv[1]).resolve()
impl = {
    root / "drivers/soc/qcom/panel_event_notifier.c",
    root / "include/linux/soc/qcom/panel_event_notifier.h",
}
raw = []
for path in root.rglob("*.c"):
    if path in impl:
        continue
    text = path.read_text(errors="ignore")
    if "panel_event_notifier_unregister(" in text:
        raw.append(str(path.relative_to(root)))
assert not raw, f"unsynchronized panel notifier teardown: {raw}"
expected = (
    "drivers/hwmon/qti_amoled_ecm.c",
    "drivers/thermal/mi_thermal_interface.c",
    "drivers/input/fingerprint/fpc_1540/fpc1020_tee.c",
    "drivers/input/fingerprint/goodix_tee/gf_spi.c",
    "drivers/input/touchscreen/xiaomi/xiaomi_touch.c",
    "drivers/input/touchscreen/synaptics_s3907/synaptics_tcm_core.c",
    "drivers/input/touchscreen/fst2/fts.c",
    "drivers/input/touchscreen/fts_spi/fts.c",
    "kernel/oplus_dfr_power/theia_main.c",
)
for rel in expected:
    text = (root / rel).read_text()
    assert "panel_event_notifier_unregister_sync(" in text, rel
goodix = root.parent / "modules/qcom/opensource/touch-drivers/goodix_berlin_driver/goodix_ts_core.c"
if goodix.is_file():
    text = goodix.read_text(errors="ignore")
    assert "panel_event_notifier_unregister(" not in text, str(goodix)
    assert "panel_event_notifier_unregister_sync(" in text, str(goodix)
print("PASS: all panel notifier teardown callsites use synchronous unregister")
