#!/usr/bin/env python3
from pathlib import Path
import os,subprocess,sys,tempfile
repo=Path(__file__).resolve().parents[1]; root=Path(sys.argv[1]).resolve(); ps=sorted(repo.glob('patches/kernel/marble-oplus-mm-*.patch'))
work_base=os.environ.get('MARBLE_WORK_TMP')
with tempfile.TemporaryDirectory(dir=work_base if work_base and Path(work_base).is_dir() else None) as d:
 w=Path(d)/'src'; subprocess.run(['cp','-a','--reflink=auto',str(root),str(w)],check=True)
 for p in ps: subprocess.run(['git','apply','--check',str(p)],cwd=w,check=True); subprocess.run(['git','apply',str(p)],cwd=w,check=True)
 v=(w/'mm/vmscan.c').read_text(); r=(w/'mm/oplus_reclaim.c').read_text(); i=(w/'drivers/iommu/dma-iommu.c').read_text()
 assert 'trace_android_vh_tune_swappiness(&swappiness);' in v and 'cgroup_reclaim(sc)' in v and 'sc->proactive' in v
 assert 'vm_swap_full()' in r and 'alloc_adjust_ctrl' in r and 'kswapd_nice' in r and '-EOPNOTSUPP' in r and 'oplus_skip_dma_reclaim' in i
print('cumulative-apply=ok; guard-audit=ok')
