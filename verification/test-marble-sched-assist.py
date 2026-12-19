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
for module in ('oplus_bsp_sched_assist', 'oplus_bsp_frame_boost', 'oplus_bsp_game_opt',
               'oplus_hans', 'storage_log'):
    assert module + '.o' in (walt / 'Makefile').read_text()
    assert 'module_init(' in (walt / (module + '.c')).read_text()
print('PASS: prepared overlay and Kbuild entries')
