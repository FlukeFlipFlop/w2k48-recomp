#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Decrypt a PS Vita SELF/fself into a decrypted fake SELF.

PLAN.md Phase 1.2/1.3. Vita3K's installer decrypts the PFS layer of a NoNpDrm
dump, but the SELF *segments* stay AES-128-CTR encrypted + zlib compressed on
disk; the emulator only decrypts them in memory at load time
(`vita3k/modules/module_parent.cpp` -> `decrypt_fself`). This tool performs the
same decryption offline so the code can be analysed with Ghidra.

The algorithm follows Vita3K's `packages/src/sce_utils.cpp`
(`decrypt_fself` / `get_segments`, credited there to TeamMolecule's sceutils):
AES-128-CBC key unwrapping from the SELF metadata, then per-segment
AES-128-CTR + zlib inflate. Keys are read from that same source file so the tool
stays in sync with the emulator.

Output is a fake SELF (decrypted ELF embedded at 0x1000), which
`vita-unmake-fself` converts to a plain ELF.

Usage:
    decrypt_self.py <input.self> --rif <license.rif> -o <output.self>
    decrypt_self.py <already-plain.self> -o <output.self>      # MaiDump eboot_origin.bin
                    [--vita3k-src PATH] [--quiet]
"""

import argparse
import os
import re
import struct
import sys
import zlib

from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

HEADER_LEN = 0x1000
ELF_HEADER_SIZE = 52
PHDR_SIZE = 32
METADATA_OFFSET_FIXUP = 48
METADATA_INFO_SIZE = 64
METADATA_HEADER_SIZE = 32
METADATA_SECTION_SIZE = 48
RIF_KEY_OFFSET = 0x50

class SelfError(Exception):
    pass


# --------------------------------------------------------------------- keys

def parse_keys_from_source(path):
    with open(path, "r", errors="replace") as f:
        text = f.read()
    entries = []
    for m in re.finditer(r"SCE_KEYS\.register_keys\(([^;]*?)\);", text, re.S):
        args = [a.strip() for a in m.group(1).split(",")]
        if len(args) < 5:
            continue
        def enum(arg):
            return arg.split("::")[-1].strip()
        def unquote(arg):
            return arg.strip().strip('"')
        try:
            entry = (
                enum(args[0]), enum(args[1]), int(args[2], 0),
                unquote(args[3]), unquote(args[4]),
                int(args[5], 0) if len(args) > 5 else 0,
                int(args[6], 0) if len(args) > 6 else 0xFFFFFFFFFFFFFFFF,
                enum(args[7]) if len(args) > 7 else "NONE",
            )
        except ValueError:
            continue
        entries.append(entry)
    return entries


SCE_TYPE_IDS = {"SELF": 1, "SRVK": 2, "SPKG": 3, "DEV": 0xC0}
SELF_TYPE_IDS = {0x00: "NONE", 0x07: "KERNEL", 0x08: "APP", 0x09: "BOOT",
                 0x0B: "SECURE", 0x0D: "USER"}


class KeyStore:
    def __init__(self, entries):
        self.store = {}
        self.expected_src = None
        for keytype, scetype, keyrev, key, iv, minver, maxver, selftype in entries:
            self.store.setdefault((keytype, SCE_TYPE_IDS.get(scetype, scetype), selftype),
                                  []).append((minver, maxver, keyrev, key, iv))

    def get(self, keytype, scetype, sysver, keyrev, selftype):
        if not self.store:
            raise SelfError(
                "a key is needed but no key table is available: pass --vita3k-src "
                "<Vita3K>/vita3k/packages/src/sce_utils.cpp (expected at "
                f"{self.expected_src or 'third_party/Vita3K/vita3k/packages/src/sce_utils.cpp'})")
        for minver, maxver, rev, key, iv in self.store.get((keytype, scetype, selftype), []):
            if minver <= sysver <= maxver and rev == keyrev:
                return bytes.fromhex(key), bytes.fromhex(iv)
        raise SelfError(f"no {keytype} key for sce_type={scetype} self_type={selftype} "
                        f"rev={keyrev} sysver={sysver:#x}")


# --------------------------------------------------------------------- aes

def aes_cbc_decrypt(key, iv, data):
    dec = Cipher(algorithms.AES(key), modes.CBC(iv)).decryptor()
    return dec.update(data) + dec.finalize()


def aes_ctr_crypt(key, iv, data):
    # Vita SELF segments use a 128-bit big-endian counter; pyca's CTR uses the
    # full 16-byte IV as the initial counter block, matching EVP_aes_128_ctr.
    dec = Cipher(algorithms.AES(key), modes.CTR(iv)).decryptor()
    return dec.update(data) + dec.finalize()


# --------------------------------------------------------------------- self

class SelfFile:
    def __init__(self, path):
        self.path = path
        self.data = open(path, "rb").read()
        d = self.data
        if len(d) < HEADER_LEN:
            raise SelfError("file too small to be a SELF")
        self.magic, self.version = struct.unpack_from("<II", d, 0)
        if self.magic != 0x00454353:
            raise SelfError(f"not a SELF (magic {self.magic:#x})")
        self.platform = d[8]
        self.key_revision = d[9]
        (self.sce_type,) = struct.unpack_from("<H", d, 10)
        (self.metadata_offset,) = struct.unpack_from("<I", d, 12)
        (self.header_length,) = struct.unpack_from("<Q", d, 16)
        (self.data_length,) = struct.unpack_from("<Q", d, 24)
        (self.self_filesize,) = struct.unpack_from("<Q", d, 0x20)
        (self.self_offset,) = struct.unpack_from("<Q", d, 0x30)
        (self.appinfo_offset,) = struct.unpack_from("<Q", d, 0x38)
        (self.elf_offset,) = struct.unpack_from("<Q", d, 0x40)
        (self.phdr_offset,) = struct.unpack_from("<Q", d, 0x48)
        (self.section_info_offset,) = struct.unpack_from("<Q", d, 0x58)
        (self.sceversion_offset,) = struct.unpack_from("<Q", d, 0x60)
        (self.controlinfo_offset,) = struct.unpack_from("<Q", d, 0x68)
        (self.controlinfo_length,) = struct.unpack_from("<Q", d, 0x70)

        (self.auth_id,) = struct.unpack_from("<Q", d, self.appinfo_offset)
        (self.vendor_id, self.self_type) = struct.unpack_from("<II", d, self.appinfo_offset + 8)
        (self.sys_version,) = struct.unpack_from("<Q", d, self.appinfo_offset + 16)

        (self.e_phnum,) = struct.unpack_from("<H", d, self.elf_offset + 44)
        self.phdrs = []
        for i in range(self.e_phnum):
            p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align = \
                struct.unpack_from("<IIIIIIII", d, self.phdr_offset + i * PHDR_SIZE)
            self.phdrs.append({"type": p_type, "offset": p_offset, "vaddr": p_vaddr,
                               "filesz": p_filesz, "memsz": p_memsz, "flags": p_flags,
                               "align": p_align})
        self.segments = []
        for i in range(self.e_phnum):
            seg_off, seg_len, comp, enc = struct.unpack_from(
                "<QQQQ", d, self.section_info_offset + i * 32)
            self.segments.append({"offset": seg_off, "length": seg_len,
                                  "compression": comp, "encryption": enc})

    def encrypted(self):
        return self.segments[0]["encryption"] != 2

    def segment_keys(self, keystore, klic):
        """Replicate Vita3K get_segments(): unwrap metadata, return per-segment keys."""
        dat = self.data[self.metadata_offset + METADATA_OFFSET_FIXUP:self.header_length]
        sysver = self.sys_version
        self_type_name = SELF_TYPE_IDS.get(self.self_type, "NONE")
        if self.self_type == 0x08:  # SelfType::APP -> npdrm keyed metadata
            keytype = 1 if self.key_revision >= 2 else 0
            np_key, np_iv = keystore.get("NPDRM", self.sce_type, sysver, keytype, "APP")
            predec = aes_cbc_decrypt(np_key, np_iv, klic[:16])
            dec_in = aes_cbc_decrypt(predec, np_iv, dat[:METADATA_INFO_SIZE])
        else:
            dec_in = dat[:METADATA_INFO_SIZE]

        md_key, md_iv = keystore.get("METADATA", self.sce_type, sysver, self.key_revision,
                                     self_type_name)
        info = aes_cbc_decrypt(md_key, md_iv, dec_in)
        meta_key, meta_iv = info[0:16], info[32:48]

        dec1 = aes_cbc_decrypt(meta_key, meta_iv, dat[METADATA_INFO_SIZE:])
        section_count, key_count = struct.unpack_from("<II", dec1, 12)
        vault_start = METADATA_HEADER_SIZE + section_count * METADATA_SECTION_SIZE
        vault = [dec1[vault_start + 16 * i:vault_start + 16 * (i + 1)] for i in range(key_count)]

        segs = {}
        for i in range(section_count):
            base = METADATA_HEADER_SIZE + i * METADATA_SECTION_SIZE
            offset, size, _type, seg_idx, _ht, _hi, encryption, key_idx, iv_idx = \
                struct.unpack_from("<QQiiii Iii".replace(" ", ""), dec1, base)
            compression = struct.unpack_from("<I", dec1, base + 44)[0]
            if encryption == 3:  # EncryptionType::AES128CTR
                segs[seg_idx] = {
                    "offset": offset,
                    "size": size,
                    "key": vault[key_idx],
                    "iv": vault[iv_idx],
                    "compressed": compression == 2,
                }
        return segs

    def module_name(self, elf_image):
        """Read the SCE module info name out of a decrypted ELF image."""
        (e_entry,) = struct.unpack_from("<I", self.data, self.elf_offset + 24)
        seg, offset = e_entry >> 30, e_entry & 0x3FFFFFFF
        for i, phdr in enumerate(self.phdrs):
            if i != seg:
                continue
            info_at = phdr["offset"] + offset
            raw = elf_image[info_at + 4:info_at + 31]
            return raw.split(b"\0")[0].decode("utf-8", "replace")
        return None

    def decrypt(self, keystore, klic, verbose=True):
        # MaiDump stores the patch's eboot in `mai_moe/eboot_origin.bin` as a SELF whose segments
        # are already plain (encryption type 2): the hook is patched into the *sibling* eboot.bin,
        # and this copy is what a 01.04 reference should be built from. Repackaging it through the
        # same fake-SELF path keeps the output identical in shape to a decrypted retail SELF.
        segs = None if not self.encrypted() else self.segment_keys(keystore, klic)

        # Place every segment at its declared ELF p_offset; phdr order is not
        # necessarily p_offset order (the modules interleave PT_SCE_RELA).
        elf_size = max(p["offset"] + p["filesz"] for p in self.phdrs)
        (e_phoff,) = struct.unpack_from("<I", self.data, self.elf_offset + 28)
        elf = bytearray(elf_size)
        elf[0:ELF_HEADER_SIZE] = self.data[self.elf_offset:self.elf_offset + ELF_HEADER_SIZE]
        for i, phdr in enumerate(self.phdrs):
            struct.pack_into("<IIIIIIII", elf, e_phoff + i * PHDR_SIZE,
                             phdr["type"], phdr["offset"], phdr["vaddr"], 0,
                             phdr["filesz"], phdr["memsz"], phdr["flags"], phdr["align"])

        for i, phdr in enumerate(self.phdrs):
            if phdr["filesz"] == 0:
                continue
            if segs is None:
                section = self.segments[i]
                if section["encryption"] != 2:
                    raise SelfError(f"segment {i}: encryption type {section['encryption']} "
                                    f"is neither AES128CTR nor plain")
                # `length` is the on-disk length, which for a deflated segment is the *compressed*
                # size; a stored one may leave it zero (then it is p_filesz).
                on_disk = section["length"] or phdr["filesz"]
                plain = self.data[section["offset"]:section["offset"] + on_disk]
                if section["compression"] == 2:
                    plain = zlib.decompress(plain)
                if verbose:
                    print(f"  segment {i}: {on_disk:#x} on disk -> {len(plain):#x} plain "
                          f"({'deflate' if section['compression'] == 2 else 'stored'}, "
                          f"already decrypted)")
            else:
                seg = segs.get(i)
                if seg is None:
                    raise SelfError(f"segment {i} has no AES128CTR metadata section")
                raw = self.data[seg["offset"]:seg["offset"] + seg["size"]]
                plain = aes_ctr_crypt(seg["key"], seg["iv"], raw)
                if seg["compressed"]:
                    plain = zlib.decompress(plain)
                if verbose:
                    print(f"  segment {i}: {seg['size']:#x} on disk -> {len(plain):#x} "
                          f"decrypted ({'deflate' if seg['compressed'] else 'stored'})")
            if len(plain) != phdr["filesz"]:
                raise SelfError(f"segment {i}: decrypted size {len(plain):#x} != "
                                f"p_filesz {phdr['filesz']:#x}")
            elf[phdr["offset"]:phdr["offset"] + phdr["filesz"]] = plain

        # Rebuild as a fake SELF: 0x1000-byte header + the decrypted ELF.
        # Field-for-field the same container Vita3K's decrypt_fself produces, so
        # that its GUI "Decrypt all selfs" output can be diffed byte-for-byte.
        header = bytearray(HEADER_LEN)
        appinfo_offset, elf_offset = 0x80, 0xA0
        phdr_offset = (elf_offset + ELF_HEADER_SIZE + 0xF) & ~0xF
        section_info_offset = (phdr_offset + PHDR_SIZE) * self.e_phnum
        sceversion_offset = section_info_offset + 32 * self.e_phnum
        controlinfo_offset = sceversion_offset + 16
        controlinfo_size = 0x110 + 0x110 + 0x50
        struct.pack_into("<IIHHIQ", header, 0, 0x00454353, 3, 0xC0, 1, 0x600, HEADER_LEN)
        struct.pack_into("<Q", header, 0x18, len(elf))                      # elf_filesize
        struct.pack_into("<Q", header, 0x20, HEADER_LEN + len(elf))         # self_filesize
        struct.pack_into("<Q", header, 0x30, 4)                             # self_offset
        struct.pack_into("<Q", header, 0x38, appinfo_offset)
        struct.pack_into("<Q", header, 0x40, elf_offset)
        struct.pack_into("<Q", header, 0x48, phdr_offset)
        struct.pack_into("<Q", header, 0x58, section_info_offset)
        struct.pack_into("<Q", header, 0x60, sceversion_offset)
        struct.pack_into("<Q", header, 0x68, controlinfo_offset)
        struct.pack_into("<Q", header, 0x70, controlinfo_size)
        struct.pack_into("<QIIQQ", header, appinfo_offset, self.auth_id, 0, 8,
                         0x1000000000000, 0)
        header[elf_offset:elf_offset + ELF_HEADER_SIZE] = elf[:ELF_HEADER_SIZE]
        for i, phdr in enumerate(self.phdrs):
            struct.pack_into("<IIIIIIII", header, phdr_offset + i * PHDR_SIZE,
                             phdr["type"], phdr["offset"], phdr["vaddr"], 0,
                             phdr["filesz"], phdr["memsz"], phdr["flags"],
                             min(phdr["align"], 0x1000) if phdr["align"] else 0)
            struct.pack_into("<QQQQ", header, section_info_offset + i * 32,
                             HEADER_LEN + phdr["offset"], phdr["filesz"], 1, 2)
        struct.pack_into("<4I", header, sceversion_offset, 1, 0, 16, 0)
        struct.pack_into("<3I", header, controlinfo_offset, 5, 0x110, 1)
        control_6 = controlinfo_offset + 0x110
        struct.pack_into("<4I", header, control_6, 6, 0x110, 1, 0)
        struct.pack_into("<I", header, control_6 + 0x10, 1)                 # is_used
        struct.pack_into("<2I", header, control_6 + 0x110, 7, 0x50)
        return bytes(header) + bytes(elf), bytes(elf)


def read_klic(rif_path):
    data = open(rif_path, "rb").read()
    if len(data) < RIF_KEY_OFFSET + 16:
        raise SelfError(f"{rif_path}: too small to be a RIF")
    return data[RIF_KEY_OFFSET:RIF_KEY_OFFSET + 16]


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("input")
    ap.add_argument("--rif", default=None,
                    help="license .rif (work.bin) for the title; not needed when the SELF's "
                         "segments are already decrypted (a MaiDump `mai_moe/eboot_origin.bin`)")
    ap.add_argument("-o", "--output", required=True,
                    help="decrypted fake SELF (input for vita-unmake-fself)")
    ap.add_argument("--elf", default=None,
                    help="also write a standalone ELF image (e_type = ET_EXEC)")
    ap.add_argument("--elf-etype", choices=("exec", "raw"), default="exec",
                    help="e_type for --elf: 'exec' (ET_EXEC, friendly to generic "
                         "tools) or 'raw' (keep Sony's 0xFE00, required by "
                         "PRX-aware loaders such as VitaLoader Redux)")
    ap.add_argument("--vita3k-src", default=None,
                    help="path to vita3k/packages/src/sce_utils.cpp for the key table")
    ap.add_argument("--quiet", action="store_true")
    args = ap.parse_args(argv[1:])

    here = os.path.dirname(os.path.abspath(__file__))
    src = args.vita3k_src or os.path.join(here, "..", "Vita3K", "vita3k",
                                          "packages", "src", "sce_utils.cpp")
    if os.path.exists(src):
        entries = parse_keys_from_source(src)
        if not args.quiet:
            print(f"key table: {len(entries)} entries from {src}")
    else:
        # No key table: fine for a plain FSELF; an encrypted input fails in KeyStore.get().
        entries = []
        if not args.quiet:
            print(f"key table: none ({src} not found; only a plain FSELF can be processed)")

    self_file = SelfFile(args.input)
    klic = read_klic(args.rif) if args.rif else None
    if self_file.encrypted() and klic is None:
        raise SelfError(f"{args.input}: segments are encrypted; --rif is required")
    if not args.quiet:
        print(f"{args.input}: sce_type={self_file.sce_type} key_revision={self_file.key_revision} "
              f"self_type={self_file.self_type:#x} sys_version={self_file.sys_version:#x} "
              f"segments={self_file.e_phnum} encrypted={self_file.encrypted()}")

    ks = KeyStore(entries)
    ks.expected_src = src
    decrypted, elf = self_file.decrypt(ks, klic, verbose=not args.quiet)
    with open(args.output, "wb") as f:
        f.write(decrypted)
    if not args.quiet:
        print(f"wrote {args.output} ({len(decrypted)} bytes)")

    if args.elf:
        # Sony's e_type 0xFE00 is not understood by generic tooling, so the
        # default stamps ET_EXEC; PRX-aware loaders need the original value.
        elf = bytearray(elf)
        if args.elf_etype == "exec":
            struct.pack_into("<H", elf, 16, 2)
        with open(args.elf, "wb") as f:
            f.write(elf)
        if not args.quiet:
            (etype,) = struct.unpack_from("<H", elf, 16)
            print(f"wrote {args.elf} ({len(elf)} bytes, e_type={etype:#06x})")

    # Self-check: the SCE module info is inside the decrypted payload, so its
    # name must be present verbatim. Doesn't depend on a title-specific string.
    blob = bytes(elf)
    name = self_file.module_name(blob)
    if name and name.encode() in blob:
        print(f"  verified: module info name {name!r} found in decrypted payload")
    else:
        print(f"  warning: module info name ({name!r}) not found in payload — "
              f"decryption may have failed")
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
