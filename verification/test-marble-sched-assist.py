#!/usr/bin/env python3
"""Check packaging of a prepared source, not runtime behaviour."""
from pathlib import Path
import sys

root = Path(sys.argv[1])
source = Path(__file__).resolve().parents[1] / 'kernel-overlay'
for path in source.rglob('*'):
    if path.is_file():
        assert (root / path.relative_to(source)).read_bytes() == path.read_bytes(), path
walt = root / 'kernel/sched/walt'
makefile = (walt / 'Makefile').read_text().splitlines()
modules = next(line.split('+=', 1)[1].split() for line in makefile
               if line.startswith('obj-$(CONFIG_OPLUS_FEATURE_SCHED_ASSIST) +='))
for module in ('oplus_bsp_sched_assist', 'oplus_bsp_frame_boost', 'oplus_bsp_game_opt',
               'oplus_hans', 'storage_log'):
    assert module + '.o' in modules, module
    # Composite modules put module_init in their linked _main.o, not <module>.c.
    objects = next((line.split(':=', 1)[1].split() for line in makefile
                    if line.startswith(module + '-y :=')), [module + '.o'])
    sources = [(walt / obj).with_suffix('.c').read_text() for obj in objects]
    assert sum(src.count('module_init(') for src in sources) == 1, module
print('PASS: prepared overlay and Kbuild entries')
