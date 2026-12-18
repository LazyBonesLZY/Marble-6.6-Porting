#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
from pathlib import Path
import hashlib
import re
import sys

old,new,out=map(Path,sys.argv[1:4])
features=Path(__file__).resolve().parent
assert hashlib.sha256(old.read_bytes()).hexdigest()=='065f37fdc2e013208bb6bfc03df53adb6783c15bcd8955384746f9433c23188d'
before,after=old.read_text(),new.read_text()
for name in ('add_to_swap','__read_swap_cache_async','__delete_from_swap_cache'):
    def span(src):
        m=re.search(r'(?m)^(?:bool|struct page \*|void )\s*'+name+r'\(',src)
        assert m,name
        return src[m.start():src.index('\n}',m.end())+2]
    assert span(before)==span(after),name

def extract(text,i):
    m=re.search(r'(?m)^int add_to_swap_cache\(',text)
    assert m
    body=text[m.start():text.index('\n}',m.end())+2]
    assert body.count('xas_load(&xas)')==1
    return (body.replace('int add_to_swap_cache(',f'static int fixture_{i}_add_to_swap_cache(',1)
                .replace('xas_load(&xas)','fixture_observe_explicit_xas_load(&xas)'))

out.write_text('\n'.join([(features/'swap-cache-fixture-prefix.c').read_text(),
    extract(before,'before'),extract(after,'after'),
    (features/'swap-cache-fixture-suffix.c').read_text()]))
