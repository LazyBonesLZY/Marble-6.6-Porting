"""Check rootless host-tool preflight without building an image."""
import importlib.util
import sys
from pathlib import Path
from unittest import TestCase, main
from unittest.mock import patch

path = Path(__file__).resolve().parents[1] / "ci" / "marble-build.py"
spec = importlib.util.spec_from_file_location("marble_build", path)
build = importlib.util.module_from_spec(spec)
sys.path.insert(0, str(path.parent))
try:
    spec.loader.exec_module(build)
finally:
    sys.path.pop(0)


class HeaderArchiveTools(TestCase):
    def test_no_archive_no_lookup(self):
        with patch.object(build.shutil, "which", return_value=None) as which:
            for config in (set(), {"# CONFIG_IKHEADERS is not set"}):
                build.require_kheaders_tools(config)
            which.assert_not_called()

    def test_enabled_y_or_m_requires_cpio(self):
        for mode in ("y", "m"):
            with self.subTest(mode=mode), patch.object(
                build.shutil, "which", side_effect=lambda tool: None if tool == "cpio" else tool
            ):
                with self.assertRaisesRegex(SystemExit, r"^CONFIG_IKHEADERS requires host tools: cpio$"):
                    build.require_kheaders_tools({f"CONFIG_IKHEADERS={mode}"})

    def test_names_only_missing_programs(self):
        with patch.object(build.shutil, "which", side_effect=lambda tool: None if tool in {"cpio", "xz"} else tool):
            with self.assertRaisesRegex(SystemExit, r"host tools: cpio, xz$"):
                build.require_kheaders_tools({"CONFIG_IKHEADERS=m"})

    def test_enabled_with_dependencies(self):
        with patch.object(build.shutil, "which", side_effect=lambda tool: f"/bin/{tool}") as which:
            build.require_kheaders_tools({"CONFIG_IKHEADERS=m"})
            self.assertEqual([args.args[0] for args in which.call_args_list], ["cpio", "perl", "tar", "xz"])


if __name__ == "__main__":
    main()
