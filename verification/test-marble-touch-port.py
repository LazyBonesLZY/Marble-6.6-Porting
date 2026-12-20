#!/usr/bin/env python3
"""Static/apply check for the narrow Marble Goodix touch port.

The check deliberately does not talk to a device and does not invent an ABI:
it only proves the patch is limited to the external Goodix module and retains
its two audited firmware commands and fail-closed guards.
"""
import argparse
import subprocess
from pathlib import Path


def main():
    p = argparse.ArgumentParser()
    p.add_argument("modules", type=Path, help="external modules Git tree")
    p.add_argument("--applied", action="store_true",
                   help="verify an already-patched external modules tree")
    p.add_argument("--patch", type=Path,
                   default=Path(__file__).parents[1] /
                   "patches/drivers/marble-oplus-touch-game.patch")
    a = p.parse_args()
    patch = a.patch.resolve()
    text = patch.read_text()
    assert "goodix_brl_hw.c" in text and "goodix_ts_core.c" in text
    assert "GOODIX_GAME_CMD" not in text  # constants remain local and audited below
    for needle in ("cmd = level ? 0x17 : 0x18",
                   'proc_create_data("game_switch_enable", 0660',
                   'proc_create_data("oplus_tp_direction", 0660',
                   'of_device_is_compatible(np, "goodix,gt9916S")',
                   'of_node_name_eq(np, "m16t-touch")',
                   "!cd->power_on", "cd->game.updating"):
        assert needle in text, needle
    paths = []
    for line in text.splitlines():
        if line.startswith("+++ b/"):
            paths.append(line[6:])
    assert paths and all(path.startswith("qcom/opensource/touch-drivers/")
                         for path in paths), paths
    if a.applied:
        core = (a.modules.resolve() /
                "qcom/opensource/touch-drivers/goodix_berlin_driver/goodix_ts_core.c").read_text()
        hw = (a.modules.resolve() /
              "qcom/opensource/touch-drivers/goodix_berlin_driver/goodix_brl_hw.c").read_text()
        assert '"game_switch_enable", 0660' in core
        assert '"oplus_tp_direction", 0660' in core
        assert "cmd = level ? 0x17 : 0x18" in core
        assert "__brl_send_cmd" in hw
    else:
        subprocess.run(["git", "-C", str(a.modules.resolve()), "apply", "--check",
                        "--whitespace=error-all", str(patch)], check=True)
    print("marble touch port: apply check and audited guards passed")


if __name__ == "__main__":
    main()
