#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Compare two captures of *the same moment* draw by draw: the emulator's and ours.

The two producers cannot be compared position by position - they issue a different number of draws
(373 against 409 in the first pair compared) - so this pairs draws by **what the draw is**: the draw
parameters plus the content hash of the index buffer. Guest addresses are ignored, because the
renderer's ring buffers put the same bytes at different addresses in different runs.

Then, per shared geometry, it compares:

  * the **program**, by its USSE code rather than its GXP container. A container that came out of the
    shader patcher carries bytes each implementation writes for itself - `source_guid`,
    `binary_guid`, `sdk_version`, `compiler_version`, the register and data-buffer counts - so the
    container hash differs for the same shader (GUARDRAILS 61; seven "different vertex programs" were
    one shader with four differing bytes). Note the limit of this: a **patched vertex** program's code
    is *generated* by the patcher, so two patcher implementations may emit different (equally valid)
    instruction sequences for the same layout - a difference there is a patcher difference, not a
    different material. Fragment code is copied, so it is comparable;
  * the per-draw render state, decoded from the `SetState` payloads as the capturer wrote them
    (`src/runtime/gxm.c`: region clip at `data+2`, viewport as seven `u32` from `data+2`, depth
    func/write and polygon mode as `u8 is_front` at `data+2` then the value at `data+3`, cull and
    two-sided at `data+2`, and the blend attachment in a fragment program command's kind-7 `aux` as
    `{u32 1; VkPipelineColorBlendAttachmentState}`).

What it does *not* compare, and what to use instead: **stream and uniform content** and the texture
bindings live in the `W2048_DIGEST` stream, not in a capture - `compare_digests.py` compares those
(and its docstring carries the caveat that its `prog` field hashes the whole container). The render
target and the digest's `state` field both hash guest pointers, which differ by construction, so
neither is compared here; the *decoded* per-draw state below replaces `state`. A geometry whose
program bytes are not fully in a capture (the emulator's recorder truncates a body occasionally, and
a program created before the capture window is not in it at all) is reported as **unresolved** and
left out of the program tally rather than counted as a difference.

    compare_captures.py --emu work/dumps/vk-race/qt-race.capture \
                        --port work/dumps/race-fix/capture
    compare_captures.py --emu ... --port ... --verbose      # every differing geometry
    compare_captures.py --emu ... --port ... --strict       # fail on program differences too

Pictures are a separate tool: `compare_frames.py` pairs the `.ppm` dumps by name, reports the pixel
distance and writes amplified differences - and its own docstring carries the traps (the emulator's
PPM is BGR for every format except exactly R8G8B8A8Unorm, and both readbacks assume 4 bytes a texel,
so 16-bit targets like this game's U2F10F10F10 scene buffer are not readable by either).

Exit status: 0 when every shared geometry agrees on the state **both sides set**; 1 when a state both
sides set disagrees (or, with `--strict`, when a program differs); 2 when a capture cannot be read.
A field one side never sets is reported and does not fail the run: the renderer then uses its own
initial value, which is not the same fact as a disagreement - and `PolygonMode`/`CullMode`/
`DepthWriteEnable` are usually exactly that, one side setting the API default out loud.
"""

import argparse
import hashlib
import struct
import sys

# SCE_GXM_COLOR_BASE_FORMAT_U2F10F10F10 | the swizzle this game uses: the 960x544 scene target.
WORLD_FORMAT = 1090519040

# Fields that both sides normally differ on for reasons that are not a divergence. See the docstring.
BENIGN = ("pm_front", "pm_back", "vis_buffer", "vis_index")


def read_capture(path):
    """Pages as {page address: bytes} plus the command list, or None when the file is not a capture."""
    try:
        data = open(path, "rb").read()
    except OSError:
        return None
    if len(data) < 20 or data[:4] != b"W204":
        return None
    version, frame, block_count, command_count = struct.unpack_from("<IIII", data, 4)
    offset = 20
    pages = {}
    for _ in range(block_count):
        address, size = struct.unpack_from("<II", data, offset)
        offset += 8
        pages[address] = data[offset:offset + size]
        offset += size
    commands = []
    for _ in range(command_count):
        opcode, flags, kind, _ = struct.unpack_from("<BBBB", data, offset)
        offset += 4
        payload = data[offset:offset + 32]
        offset += 32
        aux_size, = struct.unpack_from("<I", data, offset)
        offset += 4
        aux = data[offset:offset + aux_size]
        offset += aux_size
        commands.append((opcode, kind, payload, aux))
    return {"version": version, "frame": frame, "pages": pages, "commands": commands}


def guest_read(capture, address, size):
    """Bytes at a guest address from the captured pages, or None when a page is not in the capture."""
    page = address & ~0xFFF
    out = b""
    while size > 0:
        if page not in capture["pages"]:
            return None
        chunk = capture["pages"][page]
        within = address - page
        take = min(size, len(chunk) - within)
        if take <= 0:
            return None
        out += chunk[within:within + take]
        address += take
        size -= take
        page = address & ~0xFFF
    return out


def u16(buffer, offset):
    return struct.unpack_from("<H", buffer, offset)[0]


def u32(buffer, offset):
    return struct.unpack_from("<I", buffer, offset)[0]


def digest_form(sha_hex):
    """`scene.cpp` memcpy's the first 8 hash bytes into a u64 and prints that as hex."""
    return bytes(reversed(bytes.fromhex(sha_hex[:16]))).hex()


def program_code_id(capture, object_address):
    """The USSE code identity of the patched program object at an address, or None."""
    header = guest_read(capture, object_address, 8)
    if header is None:
        return None
    gxp = u32(header, 4)
    head = guest_read(capture, gxp, 12)
    if head is None or head[:4] != b"GXP\0":
        return None
    size = u32(head, 8)
    body = guest_read(capture, gxp, size)
    if body is None or len(body) != size:
        return None
    primary = 64 + u32(body, 64)
    secondary = u32(body, 68)
    end = 72 + u32(body, 76) if secondary else primary
    if end <= primary:
        end = primary + u32(body, 60) * 8
    return hashlib.sha256(body[primary:end]).hexdigest()[:16]


STREAM = ("region", "viewport", "depth_bias", "df_front", "df_back", "dw_front", "dw_back",
          "pm_front", "pm_back", "line_width", "stencil", "stencil_ref", "two_sided", "cull",
          "frag_enable", "vis_buffer", "vis_index", "blend", "vprog", "fprog")


def draws(path):
    """Every draw of a capture with what it is and the render state it ran with."""
    capture = read_capture(path)
    if capture is None:
        return None
    code_ids = {}
    for opcode, kind, payload, aux in capture["commands"]:
        if opcode == 9 and u16(payload, 0) == 1 and u32(payload, 2) != 0:
            code_ids[u32(payload, 2)] = program_code_id(capture, u32(payload, 2))

    state = {}
    out = []
    for opcode, kind, payload, aux in capture["commands"]:
        if opcode == 9:
            identifier = u16(payload, 0)
            if identifier == 0:
                state["region"] = struct.unpack_from("<5I", payload, 2)
            elif identifier == 1:
                state["fprog" if payload[6] else "vprog"] = u32(payload, 2)
                if payload[6] and kind == 7 and len(aux) >= 8:
                    state["blend"] = u32(aux, 4)   # blendEnable, the first word of the attachment
            elif identifier == 2:
                state["viewport"] = struct.unpack_from("<7I", payload, 0)[1:]
            elif identifier == 3:
                state["depth_bias"] = struct.unpack_from("<3I", payload, 2)
            elif identifier == 4:
                state["df_front" if payload[2] else "df_back"] = u32(payload, 3)
            elif identifier == 5:
                state["dw_front" if payload[2] else "dw_back"] = u32(payload, 3)
            elif identifier == 6:
                state["pm_front" if payload[2] else "pm_back"] = u32(payload, 3)
            elif identifier == 7:
                state["line_width"] = u32(payload, 2)
            elif identifier == 8:
                state["stencil"] = payload[2:12].hex()
            elif identifier == 10:
                state["stencil_ref"] = u32(payload, 2)
            elif identifier == 12:
                state["two_sided"] = u32(payload, 2)
            elif identifier == 13:
                state["cull"] = u32(payload, 2)
            elif identifier == 15:
                state["frag_enable"] = u32(payload, 2)
            elif identifier == 16:
                state["vis_buffer"] = (u32(payload, 2), u32(payload, 6))
            elif identifier == 17:
                state["vis_index"] = u32(payload, 2)
        elif opcode == 4:
            index_address, count, instances = u32(payload, 8), u32(payload, 12), u32(payload, 16)
            index_hash = None
            if index_address and count:
                body = guest_read(capture, index_address, count * 2)
                if body is not None:
                    index_hash = hashlib.sha256(body).hexdigest()[:16]
            snapshot = dict(state)
            snapshot["vprog"] = code_ids.get(state.get("vprog"))
            snapshot["fprog"] = code_ids.get(state.get("fprog"))
            out.append({"geometry": (count, instances, index_hash), "state": snapshot,
                        "resolved": snapshot["vprog"] is not None and snapshot["fprog"] is not None})
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[1])
    parser.add_argument("--emu", required=True, help="the emulator's capture")
    parser.add_argument("--port", required=True, help="our capture")
    parser.add_argument("--verbose", action="store_true", help="list every differing geometry")
    parser.add_argument("--strict", action="store_true",
                        help="also fail when a program code differs (see the patcher caveat above)")
    args = parser.parse_args()

    emu, port = draws(args.emu), draws(args.port)
    if emu is None or port is None:
        print("compare_captures: cannot read a capture", file=sys.stderr)
        return 2

    def index(seq):
        table = {}
        for entry in seq:
            table.setdefault(entry["geometry"], []).append(entry)
        return table

    emu_by_geometry, port_by_geometry = index(emu), index(port)
    shared = set(emu_by_geometry) & set(port_by_geometry)
    print(f"draws: emulator {len(emu)}, ours {len(port)}; "
          f"geometries {len(emu_by_geometry)} / {len(port_by_geometry)}; shared {len(shared)}")

    def signature(entry, fields):
        return tuple(str(entry["state"].get(field)) for field in fields)

    program_fields = ("vprog", "fprog")
    comparable = [g for g in shared
                  if all(e["resolved"] for e in emu_by_geometry[g] + port_by_geometry[g])]
    same_program = [g for g in comparable
                    if sorted(signature(e, program_fields) for e in emu_by_geometry[g])
                    == sorted(signature(e, program_fields) for e in port_by_geometry[g])]
    print(f"  same program code on every draw of the geometry: {len(same_program)}/{len(comparable)}"
          f" ({len(shared) - len(comparable)} unresolved, program bytes not fully in a capture)")
    for geometry in sorted(set(comparable) - set(same_program)):
        left = sorted(signature(e, program_fields) for e in emu_by_geometry[geometry])
        right = sorted(signature(e, program_fields) for e in port_by_geometry[geometry])
        for a, b in zip(left, right):
            if a != b:
                print(f"    draws {geometry[0]:>6} idx {(geometry[2] or '?')[:12]}: "
                      f"emu {a[0]}/{a[1]}  our {b[0]}/{b[1]}")
                break

    state_fields = tuple(f for f in STREAM if f not in program_fields + BENIGN)
    same_state = [g for g in shared
                  if sorted(signature(e, state_fields) for e in emu_by_geometry[g])
                  == sorted(signature(e, state_fields) for e in port_by_geometry[g])]
    print(f"  same render state (ignoring {', '.join(BENIGN)}): {len(same_state)}/{len(shared)}")

    differing = sorted(set(shared) - set(same_state))
    hard = 0
    if differing:
        print(f"  {len(differing)} geometry(ies) differ in state:")
        for geometry in (differing if args.verbose else differing[:8]):
            left = sorted(signature(e, state_fields) for e in emu_by_geometry[geometry])
            right = sorted(signature(e, state_fields) for e in port_by_geometry[geometry])
            for a, b in zip(left, right):
                names = [f for f, x, y in zip(state_fields, a, b) if x != y]
                if not names:
                    continue
                both = [f for f, x, y in zip(state_fields, a, b) if x != y and x != "None" and y != "None"]
                hard += 1 if both else 0
                print(f"    draws {geometry[0]:>6} idx {(geometry[2] or '?')[:12]} differs in {names}"
                      f"{'' if both else ' (one side never sets it)'}")
                for name, x, y in zip(state_fields, a, b):
                    if x != y:
                        print(f"        {name:12} emu {x}   our {y}")
    program_difference = set(comparable) - set(same_program)
    return 1 if hard or (args.strict and program_difference) else 0


if __name__ == "__main__":
    sys.exit(main())
