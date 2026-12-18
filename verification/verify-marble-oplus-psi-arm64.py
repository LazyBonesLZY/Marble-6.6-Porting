#!/usr/bin/env python3
"""Compile isolated PSI candidates using the exact completed Kbuild command."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json,os,re,shlex,subprocess
from pathlib import Path
def digest(path): return sha256(path.read_bytes()).hexdigest()
def output(args,**kw): return subprocess.run(args,check=True,text=True,stdout=subprocess.PIPE,stderr=subprocess.PIPE,**kw).stdout
def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--kernel-src',type=Path,required=True)
    p.add_argument('--kernel-out',type=Path,required=True)
    p.add_argument('--toolchain-bin',type=Path,required=True)
    p.add_argument('--scratch',type=Path,required=True)
    a=p.parse_args()
    k,o,tc,q=[getattr(a,x).resolve() for x in ('kernel_src','kernel_out','toolchain_bin','scratch')]
    command=(o/'kernel/sched/.build_utility.o.cmd').read_text().splitlines()[0]
    assert command.startswith('savedcmd_kernel/sched/build_utility.o :='),command[:120]
    cmd=shlex.split(command.split(' := ',1)[1])
    assert cmd[0]=='clang' and '-flto=thin' in cmd and '-fsanitize=kcfi' in cmd
    assert '--target=aarch64-linux-gnu' in cmd and '-c' in cmd
    assert cmd[-1]==str(k/'kernel/sched/build_utility.c')
    for name in ('before','after'):
        assert (q/name/'build_utility.c').read_bytes()==(k/'kernel/sched/build_utility.c').read_bytes()
        assert (q/name/'psi.c').is_file()
    env=dict(os.environ,PATH=str(tc)+':'+os.environ['PATH'])
    if (tc/'clang.real').exists():
        real=tc/'clang.real'
        assert real.is_file()
    def build(name):
        builddir=q/name
        argv=[str(tc/'clang')]+[f'-Wp,-MMD,{builddir}/.build_utility.o.d' if x.startswith('-Wp,-MMD,') else x
                              for x in cmd[1:-1]]
        assert argv[argv.index('-o')+1]=='kernel/sched/build_utility.o'
        assert str(o) not in argv[argv.index('-o')+1]
        obj=builddir/'build_utility.o'
        elf=builddir/'build_utility.elf'
        argv[argv.index('-o')+1]=str(obj)
        argv.extend(('-iquote',str(k/'kernel/sched'),str(builddir/'build_utility.c')))
        with (builddir/'clang.log').open('w') as log:
            subprocess.run(argv,cwd=o,env=env,stdout=log,stderr=subprocess.STDOUT,check=True)
        # Prove the genuine aggregate picked up the candidate rather than the
        # frozen source through its fallback quote include path.
        dep=(builddir/'.build_utility.o.d').read_text()
        assert str(builddir/'psi.c') in dep and str(k/'kernel/sched/psi.c') not in dep
        link=[str(tc/'ld.lld'),'-m','aarch64elf','-r','--lto-O2','-o',str(elf),str(obj)]
        with (builddir/'ld.log').open('w') as log:
            subprocess.run(link,cwd=q,env=env,stdout=log,stderr=subprocess.STDOUT,check=True)
        hdr=output([str(tc/'llvm-readelf'),'-h',str(elf)])
        assert 'AArch64' in hdr and 'REL (Relocatable file)' in hdr
        defs=output([str(tc/'llvm-nm'),'--extern-only','--format=posix',str(elf)])
        syms=sorted(tuple(line.split()[:2]) for line in defs.splitlines() if line.strip())
        sized=output([str(tc/'llvm-nm'),'-S','--format=posix',str(elf)])
        labels=[x.split() for x in sized.splitlines() if re.match(r'^psi_group_change(?:\.\S+)?\s',x)]
        assert len(labels)==1,labels
        objdump=output([str(tc/'llvm-objdump'),'-dr',
                         f'--disassemble-symbols={labels[0][0]}',str(elf)])
        (builddir/'psi_group_change.asm').write_text(objdump)
        function_size=int(labels[0][3],16)
        assert function_size>0
        return {'source_sha256':digest(builddir/'psi.c'),'clang_exit':0,'ld_lld_exit':0,
                'bitcode_sha256':digest(obj),'arm64_relocatable_elf_sha256':digest(elf),
                'psi_group_change_text_bytes':function_size,
                'external_definitions':sum(x[1]!='U' for x in syms),
                'external_references':sum(x[1]=='U' for x in syms)},syms
    with ThreadPoolExecutor(max_workers=2) as pool:
        (before,old),(after,new)=list(pool.map(build,('before','after')))
    assert old==new, (set(old)-set(new),set(new)-set(old))
    assert after['psi_group_change_text_bytes']<before['psi_group_change_text_bytes'], (before,after)
    result=dict(before=before,after=after,
                frozen_prepared_config_sha256=digest(o/'.config'),
                compiler=output([str(tc/'clang'),'--version'],env=env).splitlines()[0],
                kbuild_scope='kernel/sched/build_utility.o compiled with its exact ARM64 ThinLTO/KCFI flags',
                locality='isolated psi.c overrides; source/output of 47 intentionally read-only',
                external_symbol_name_type_sets_equal=True)
    (q/'arm64-proof.json').write_text(json.dumps(result,indent=2,sort_keys=True)+'\n')
    print(json.dumps(result,indent=2,sort_keys=True))
if __name__=='__main__': main()
