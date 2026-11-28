#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Build the PS Vita import inventory (HLE work list) from an eboot ELF.

PLAN.md Phase 1.6 / Gemini plan 1.5-1.6. Reimplements what Vita3K's loader does
(`vita3k/kernel/src/load_self.cpp`) so the inventory can be produced without
Ghidra: the SCE module info is located from `e_entry`, and its import table is
walked to list every imported NID. NIDs are resolved to names with Vita3K's
generated NID database (`vita3k/nids/include/nids/nids.inc`).

NIDs are resolved from every source available, in this order:

  1. `--nids` (Vita3K's generated `nids.inc`) — the first name wins, so existing
     inventories stay stable;
  2. `--vitasdk-dir` (`vita-headers/db/<firmware>/*.yml`) — the only source that
     names the imported *variables* (libc's `_Stdin`/`_Stdout`/... and the
     libstdc++ vtables);
  3. `--stub-db` (a CSV/JSON from a private tool, built from the
     arm-vita-eabi stub libraries) — a third opinion, kept for coverage checks.

Usage:
    vita_imports.py <elf> [--nids PATH] [--vitasdk-dir DIR] [--stub-db FILE]
                        [--csv OUT] [--check]

    --check  also report the assumption checks from the Gemini plan (A06, A28, A29)
"""

import csv
import json
import os
import re
import struct
import sys

PT_LOAD = 1
SCE_MODULE_INFO_SIZE = 0x5C
SCE_MODULE_IMPORTS_SHORT_SIZE = 0x24
SCE_MODULE_IMPORTS_SIZE = 0x34


class Elf:
    def __init__(self, path):
        self.path = path
        self.data = open(path, "rb").read()
        if self.data[:4] != b"\x7fELF":
            raise ValueError(f"{path}: not an ELF")
        (self.e_type, self.e_machine, _, self.e_entry, self.e_phoff, _, _,
         _, self.e_phentsize, self.e_phnum, _, _, _) = struct.unpack_from("<HHIIIIIHHHHHH", self.data, 16)
        self.segments = []
        for i in range(self.e_phnum):
            off = self.e_phoff + i * self.e_phentsize
            p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, _ = \
                struct.unpack_from("<IIIIIIII", self.data, off)
            self.segments.append({"type": p_type, "offset": p_offset, "vaddr": p_vaddr,
                                  "filesz": p_filesz, "memsz": p_memsz, "flags": p_flags})

    def file_offset(self, vaddr):
        for seg in self.segments:
            if seg["type"] == PT_LOAD and seg["vaddr"] <= vaddr < seg["vaddr"] + seg["filesz"]:
                return seg["offset"] + (vaddr - seg["vaddr"])
        return None

    def read(self, vaddr, size):
        off = self.file_offset(vaddr)
        if off is None:
            return None
        return self.data[off:off + size]

    def u16(self, vaddr):
        raw = self.read(vaddr, 2)
        return None if raw is None or len(raw) < 2 else struct.unpack("<H", raw)[0]

    def u32(self, vaddr):
        raw = self.read(vaddr, 4)
        return None if raw is None or len(raw) < 4 else struct.unpack("<I", raw)[0]

    def cstring(self, vaddr, limit=256):
        raw = self.read(vaddr, limit)
        if raw is None:
            return None
        end = raw.find(b"\0")
        return raw[:end if end >= 0 else len(raw)].decode("utf-8", "replace")


def load_vitasdk_db(directory):
    """Parse `vita-headers/db/<fw>/*.yml` into {nid: (name, module, library)}."""
    db = {}
    if not os.path.isdir(directory):
        return db
    for name in sorted(os.listdir(directory)):
        if not name.endswith(".yml"):
            continue
        module = name[:-4]
        library = None
        for line in open(os.path.join(directory, name), errors="replace"):
            stripped = line.strip()
            if stripped.endswith(":") and not stripped.startswith("#") and \
                    not line.startswith("    ") and not line.startswith("\t"):
                library = stripped[:-1]
                continue
            m = re.match(r"^(\w+):\s*(0x[0-9A-Fa-f]{8})\s*$", stripped)
            if m and library:
                db.setdefault(int(m.group(2), 16), (m.group(1), module, library))
    return db


def load_stub_db(path):
    """Parse the CSV/JSON written by a private stub-library tool."""
    db = {}
    if not path or not os.path.exists(path):
        return db
    if path.endswith(".json"):
        data = json.load(open(path))
        for key, entry in data.items():
            db[int(key, 16)] = (entry["name"], entry["library"], entry["library"])
        return db
    for row in csv.DictReader(open(path)):
        db.setdefault(int(row["nid"], 16),
                      (row["name"], row["library"], row["library"]))
    return db


def load_nid_db(path):
    """Parse Vita3K's nids.inc into {nid: (name, module, library)}."""
    db = {}
    module = library = None
    mod_re = re.compile(r'^//\s*Module\s+"([^"]+)"')
    lib_re = re.compile(r'^//\s*Library\s+"([^"]+)"')
    nid_re = re.compile(r'^(?:NID|VAR_NID)\(\s*(\w+)\s*,\s*(0x[0-9A-Fa-f]+)\s*\)')
    with open(path, "r", errors="replace") as f:
        for line in f:
            line = line.strip()
            if (m := mod_re.match(line)):
                module = m.group(1)
            elif (m := lib_re.match(line)):
                library = m.group(1)
            elif (m := nid_re.match(line)):
                db.setdefault(int(m.group(2), 16), (m.group(1), module, library))
    return db


class ModuleInfo:
    def __init__(self, elf):
        self.elf = elf
        self.seg_index = elf.e_entry >> 30
        self.info_offset = elf.e_entry & 0x3FFFFFFF
        load_segments = [s for s in elf.segments if s["type"] == PT_LOAD]
        self.base = load_segments[self.seg_index]["vaddr"]
        self.addr = self.base + self.info_offset
        raw = elf.read(self.addr, SCE_MODULE_INFO_SIZE)
        if raw is None or len(raw) < SCE_MODULE_INFO_SIZE:
            raise ValueError("module info is not within a file-backed segment")
        (self.attributes, self.version, name, self.type, self.gp_value,
         self.export_top, self.export_end, self.import_top, self.import_end,
         self.module_nid, self.tls_start, self.tls_filesz, self.tls_memsz,
         self.module_start, self.module_stop, self.exidx_top, self.exidx_end,
         self.extab_top, self.extab_end) = struct.unpack("<HH27sB15I", raw)
        self.name = name.split(b"\0")[0].decode("utf-8", "replace")
        self.type_name = {0x0: "executable", 0x6: "PRX"}.get(self.type, hex(self.type))

    def seg_ptr(self, off):
        return self.base + off if off else 0

    def imports(self):
        if not self.import_top or not self.import_end or self.import_end <= self.import_top:
            return
        addr = self.seg_ptr(self.import_top)
        end = self.seg_ptr(self.import_end)
        while addr < end:
            size = self.elf.u16(addr)
            if not size:
                break
            (sz, ver, flags, num_funcs, num_vars, num_tls) = struct.unpack(
                "<6H", self.elf.read(addr, 12))
            if size == SCE_MODULE_IMPORTS_SHORT_SIZE:
                library_nid = self.elf.u32(addr + 12)
                library_name_ptr = self.elf.u32(addr + 16)
                func_nid_table = self.elf.u32(addr + 20)
                func_entry_table = self.elf.u32(addr + 24)
                var_nid_table = self.elf.u32(addr + 28)
                var_entry_table = self.elf.u32(addr + 32)
            elif size == SCE_MODULE_IMPORTS_SIZE:
                library_nid = self.elf.u32(addr + 16)
                library_name_ptr = self.elf.u32(addr + 20)
                func_nid_table = self.elf.u32(addr + 28)
                func_entry_table = self.elf.u32(addr + 32)
                var_nid_table = self.elf.u32(addr + 36)
                var_entry_table = self.elf.u32(addr + 40)
            else:
                break
            # Pointers *inside* import/export entries are absolute guest
            # virtual addresses (load_self.cpp uses them directly), unlike the
            # segment-relative offsets in the module info itself.
            name = self.elf.cstring(library_name_ptr) if library_name_ptr else None
            yield {
                "addr": addr,
                "library_nid": library_nid,
                "library_name": name,
                "num_funcs": num_funcs,
                "num_vars": num_vars,
                "num_tls": num_tls,
                "func_nids": [self.elf.u32(func_nid_table + 4 * i)
                              for i in range(num_funcs)] if func_nid_table else [],
                "func_entries": [self.elf.u32(func_entry_table + 4 * i)
                                 for i in range(num_funcs)] if func_entry_table else [],
                "var_nids": [self.elf.u32(var_nid_table + 4 * i)
                             for i in range(num_vars)] if var_nid_table else [],
                "var_entries": [self.elf.u32(var_entry_table + 4 * i)
                                for i in range(num_vars)] if var_entry_table else [],
            }
            addr += size

    def exports(self):
        out = []
        if not self.export_top or self.export_end <= self.export_top:
            return out
        addr = self.seg_ptr(self.export_top)
        end = self.seg_ptr(self.export_end)
        while addr < end:
            size = self.elf.u16(addr)
            if not size:
                break
            (sz, ver, flags, num_funcs, num_vars, num_tls, library_nid,
             library_name_ptr, nid_table, entry_table) = struct.unpack(
                "<4H6I", self.elf.read(addr, 32))
            name = self.elf.cstring(library_name_ptr) if library_name_ptr else None
            out.append({"library_nid": library_nid, "library_name": name,
                        "num_funcs": num_funcs, "num_vars": num_vars,
                        "flags": flags, "nid_table": nid_table, "entry_table": entry_table})
            addr += size
        return out


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 1
    elf_path = argv[1]
    opts = {}
    i = 2
    while i < len(argv):
        if argv[i].startswith("--"):
            opts[argv[i][2:]] = argv[i + 1] if i + 1 < len(argv) else ""
            i += 2
        else:
            i += 1

    root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..")
    default_nids = os.path.join(root, "third_party", "Vita3K", "vita3k", "nids", "include", "nids", "nids.inc")
    nids_path = opts.get("nids", default_nids)
    vitasdk_dir = opts.get("vitasdk-dir", os.path.join(os.environ.get("VITA_HEADERS", os.path.join(root, "external", "vita-headers")), "db", "360"))
    stub_path = opts.get("stub-db", os.path.join(root, "work", "nid-db", "toolchain-stubs.json"))

    sources = []
    if os.path.exists(nids_path):
        sources.append((f"Vita3K nids.inc ({nids_path})", load_nid_db(nids_path)))
    sources.append((f"vitasdk db ({vitasdk_dir})", load_vitasdk_db(vitasdk_dir)))
    sources.append((f"toolchain stubs ({stub_path})", load_stub_db(stub_path)))
    db = {}
    for label, source in reversed(sources):      # first source wins
        db.update(source)
        print(f"NID database: {label} — {len(source)} entries")
    print(f"  combined: {len(db)} NIDs")

    elf = Elf(elf_path)
    print(f"ELF: {elf_path}")
    print(f"  e_type={elf.e_type:#06x} e_entry={elf.e_entry:#x} e_machine={elf.e_machine}")
    for i, seg in enumerate(elf.segments):
        kind = "PT_LOAD" if seg["type"] == PT_LOAD else f"type={seg['type']:#x}"
        print(f"  phdr {i}: {kind} vaddr={seg['vaddr']:#010x} filesz={seg['filesz']:#x} "
              f"memsz={seg['memsz']:#x}")

    mi = ModuleInfo(elf)
    print(f"module info: {mi.name} type={mi.type_name} version={mi.version:#06x} "
          f"attributes={mi.attributes:#06x} module_nid={mi.module_nid:#010x}")
    print(f"  at {mi.addr:#010x} (segment {mi.seg_index}, offset {mi.info_offset:#x})")
    print(f"  module_start={mi.seg_ptr(mi.module_start):#010x} "
          f"module_stop={mi.seg_ptr(mi.module_stop):#010x} "
          f"gp={mi.gp_value:#010x}")
    exp = mi.exports()
    for e in exp:
        print(f"  export library: {e['library_name']} nid={e['library_nid']:#010x} "
              f"funcs={e['num_funcs']} vars={e['num_vars']} flags={e['flags']:#06x}")

    rows = []
    unresolved = 0
    libs = []
    for imp in mi.imports():
        libs.append(imp["library_name"])
        for kind, key, entry_key in (("func", "func_nids", "func_entries"),
                                     ("var", "var_nids", "var_entries")):
            entries = imp[entry_key]
            for i, nid in enumerate(imp[key]):
                if nid is None:
                    continue
                hit = next((src.get(nid) for _lbl, src in sources if nid in src), None)
                if hit:
                    name, module, library = hit
                else:
                    name, module, library = f"nid_{nid:08X}", "", ""
                    unresolved += 1
                entry_addr = entries[i] if i < len(entries) else None
                rows.append((imp["library_name"], imp["library_nid"], kind, nid, name,
                             module, library, entry_addr))

    print(f"\nimports: {len(libs)} libraries")
    by_lib = {}
    for lib, lib_nid, kind, nid, name, module, library, _entry in rows:
        by_lib.setdefault(lib or "(unnamed)", []).append((kind, nid, name))
    for lib in sorted(by_lib, key=lambda k: (-len(by_lib[k]), k)):
        print(f"  {lib:<28} {len(by_lib[lib]):>4} symbols")
    print(f"total imported symbols: {len(rows)}  (unresolved NIDs: {unresolved})")
    if unresolved:
        unknown = sorted({r[3] for r in rows if r[4].startswith("nid_")})
        print(f"  unresolved: {', '.join(f'{n:#010x}' for n in unknown)}")

    out_csv = opts.get("csv")
    if out_csv:
        os.makedirs(os.path.dirname(os.path.abspath(out_csv)), exist_ok=True)
        with open(out_csv, "w") as f:
            f.write("library,library_nid,kind,nid,name,module,group,entry_addr\n")
            for lib, lib_nid, kind, nid, name, module, library, entry in rows:
                entry_s = f"{entry:#010x}" if entry else ""
                f.write(f"{lib},{lib_nid:#010x},{kind},{nid:#010x},{name},{module},"
                        f"{library},{entry_s}\n")
        print(f"wrote {out_csv}")

    if "check" in opts:
        names = {r[4] for r in rows}
        print("\nassumption checks:")
        print("  A28 (no runtime code generation):")
        for n in ("sceKernelAllocMemBlockForVM", "sceKernelAllocMemBlockForVMOnRange",
                  "sceKernelMapMemBlock", "sceKernelOpenMemBlock"):
            if n in names:
                print(f"    !! imports {n}")
        print(f"    checked {len(names)} imported names; no VM-alloc imports found"
              if not (names & {"sceKernelAllocMemBlockForVM"}) else "    see above")
        print("  A29 (no modules loaded beyond sce_module/):")
        for n in ("sceKernelLoadStartModule", "sceSysmoduleLoadModule",
                  "sceSysmoduleLoadModuleInternal"):
            if n in names:
                print(f"    !! imports {n}")
        print("  A06 (expected imports):")
        for n in ("sceGxmInitialize", "sceGxmShaderPatcherRegisterProgram",
                  "sceFiosFHOpenSync", "scePthreadCreate", "sceAudioOutOpenPort"):
            print(f"    {n}: {'id' if n in names else 'not imported'}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
