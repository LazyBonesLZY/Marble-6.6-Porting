"""Verify Rootless debug type data without changing the module-loader policy."""
from hashlib import sha256
from mmap import ACCESS_READ, mmap
from struct import Struct, unpack_from

_SECTION = Struct("<IIQQQQIIQQ")
_HEADER = Struct("<HBBIIIII")


def require_rootless_btf_config(lines):
    required = {"CONFIG_DEBUG_INFO_BTF=y", "CONFIG_DEBUG_INFO_BTF_MODULES=y"}
    if missing := required - set(lines):
        raise ValueError("Rootless BTF missing after olddefconfig; check pahole: " + ", ".join(sorted(missing)))


def _read_btf(path, kinds):
    def fail(reason):
        raise ValueError(f"{path.name}: {reason}")

    with path.open("rb") as file, mmap(file.fileno(), 0, access=ACCESS_READ) as elf:
        if len(elf) < 64 or elf[:6] != b"\x7fELF\x02\x01":
            fail("not little-endian ELF64")
        kind, machine = unpack_from("<HH", elf, 16)
        if machine != 183 or kind not in kinds:
            fail("wrong ARM64 ELF type")
        shoff, = unpack_from("<Q", elf, 40)
        es, n, strings = unpack_from("<HHH", elf, 58)
        if (es != _SECTION.size or not 0 < strings < n or shoff < 64
                or shoff + n * es > len(elf)):
            fail("unusable ELF section table")

        def at(i):
            return _SECTION.unpack_from(elf, shoff + i * es)

        _, _, _, _, table, tlen, *_ = at(strings)
        if not tlen or table + tlen > len(elf):
            fail("unusable ELF section names")
        hits = [row for idx in range(n)
                if (row := at(idx))[0] + 5 <= tlen
                and elf[table + row[0]:table + row[0] + 5] == b".BTF\0"]
        if len(hits) != 1:
            fail("missing or duplicate .BTF")
        _, sect_type, flags, va, offset, size, *_ = hits[0]
        if sect_type != 1 or size < _HEADER.size or offset + size > len(elf):
            fail("unusable .BTF section")
        data = elf[offset:offset + size]
    magic, version, _, header_len, toff, tlen, soff, slen = _HEADER.unpack_from(data)
    if (magic != 0xeb9f or version != 1 or not _HEADER.size <= header_len <= size
            or max(toff + tlen, soff + slen) > size - header_len):
        fail("unusable BTF data")
    return flags, va, data


def require_image_btf(vmlinux, image, system_map):
    flags, addr, btf = _read_btf(vmlinux, {2, 3})  # EXEC or DYN
    needed = {"_text", "__start_BTF", "__stop_BTF"}
    named = {}
    for line in system_map.read_text().splitlines():
        cols = line.split()
        if len(cols) == 3 and cols[-1] in needed:
            if cols[-1] in named:
                raise ValueError("Duplicate BTF boundary in System.map")
            named[cols[-1]] = int(cols[0], 16)
    if (not flags & 2 or named.keys() != needed or named["__start_BTF"] != addr
            or named["__stop_BTF"] - addr != len(btf) or addr < named["_text"]):
        raise ValueError("BTF boundaries do not match vmlinux")
    with image.open("rb") as target:
        target.seek(addr - named["_text"])
        if target.read(len(btf)) != btf:
            raise ValueError("Image BTF differs from vmlinux")
    return sha256(btf).hexdigest()


def module_btf_sha256(module):
    _, _, btf = _read_btf(module, {1})
    # Shape + digest are not a standalone proof of the split base. The hosted
    # workflow builds this module against this run's vmlinux and Module.symvers.
    return sha256(btf).hexdigest()
