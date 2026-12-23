#!/usr/bin/env python3
"""Verify KGSL OPlus GPU minidump nodes (snapshot_control, snapshot_hashid)
and aw882xx single-probe aw_cali.bin handling on a patched vendor modules tree."""

from pathlib import Path
import re
import sys


def main() -> int:
    if len(sys.argv) != 2:
        print(f"Usage: {sys.argv[0]} MODULES_ROOT", file=sys.stderr)
        return 2

    root = Path(sys.argv[1])
    kgsl_dir = root / "qcom/opensource/graphics-kernel"
    aw_dir = root / "qcom/opensource/audio-kernel/asoc/codecs/aw882xx/src"

    dev_h = (kgsl_dir / "kgsl_device.h").read_text(encoding="utf-8")
    snap_c = (kgsl_dir / "kgsl_snapshot.c").read_text(encoding="utf-8")
    disp_c = (kgsl_dir / "adreno_dispatch.c").read_text(encoding="utf-8")
    hwsched_c = (kgsl_dir / "adreno_hwsched.c").read_text(encoding="utf-8")

    # 1. KGSL struct fields
    assert "bool snapshot_control;" in dev_h, "missing snapshot_control in struct kgsl_device"
    assert "int snapshotfault;" in dev_h, "missing snapshotfault in struct kgsl_device"
    assert "char snapshot_hashid[96];" in dev_h, "missing snapshot_hashid[96] in struct kgsl_snapshot"

    # 2. KGSL sysfs attributes & safe handlers
    assert re.search(
        r"SNAPSHOT_ATTR\(snapshot_control,\s*0644,\s*snapshot_control_show,\s*snapshot_control_store\)",
        snap_c,
    ), "missing 0644 snapshot_control attr"
    assert re.search(
        r"SNAPSHOT_ATTR\(snapshot_hashid,\s*0444,\s*snapshot_hashid_show,\s*NULL\)",
        snap_c,
    ), "missing 0444 RO snapshot_hashid attr"
    assert "&attr_snapshot_control.attr," in snap_c, "snapshot_control missing from snapshot_attrs[]"
    assert "&attr_snapshot_hashid.attr," in snap_c, "snapshot_hashid missing from snapshot_attrs[]"
    assert "READ_ONCE(device->snapshot_control)" in snap_c, "snapshot_control not read safely"
    assert "kstrtobool(buf, &val)" in snap_c, "snapshot_control_store should use kstrtobool"
    assert "device->snapshot_control = false;" in snap_c, "snapshot_control must default to false (0)"
    assert "snapshot_control_on" not in snap_c, "avoid racy global snapshot_control_on"
    assert '"%d@%s@%s"' in snap_c, "missing OnePlusOSS snapshot_hashid format"
    assert '"0@unknown@%s"' in snap_c, "missing NULL-context fallback for snapshot_hashid"
    assert "kgsl_get_reason(device->snapshotfault, gmu_fault)" in snap_c, "missing kgsl_get_reason call"

    # 3. Fault type wired on both dispatch and hwsched (SM7475 Adreno 725 uses hwsched)
    assert "device->snapshotfault = fault;" in disp_c, "snapshotfault not wired in adreno_dispatch.c"
    assert hwsched_c.count("device->snapshotfault = fault;") >= 2, (
        "snapshotfault must be wired in both hwsched fault handlers"
    )

    # 4. aw882xx aw_cali.bin single-probe caching
    calib_c = (aw_dir / "aw882xx_calib.c").read_text(encoding="utf-8")
    aw_dev_c = (aw_dir / "aw882xx_device.c").read_text(encoding="utf-8")
    assert "g_cali_file_missing" in calib_c, "missing cached missing flag for aw_cali.bin"
    assert "firmware_request_nowarn(&fw, AWINIC_CALI_FILE" in calib_c, (
        "aw_cali.bin should use firmware_request_nowarn()"
    )
    assert "request_firmware(&fw, AWINIC_CALI_FILE" not in calib_c, (
        "raw request_firmware(aw_cali.bin) should be replaced"
    )
    assert 'aw_dev_dbg(aw_dev->dev, "read nvram cali failed, use default Re")' in aw_dev_c, (
        "repeated fallback log should be aw_dev_dbg"
    )

    print("PASS: KGSL OPlus GPU minidump & aw882xx cali-once checks passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
