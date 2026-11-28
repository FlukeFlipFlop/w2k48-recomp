# Shader extraction and translation spike (A20 / D13)

**Verified 2026-10-14.** Proves the two facts the graphics plan depends on:
GXP programs can be carved out of game data, and they translate ahead of time.

## Carving GXP programs

Shaders live inside `.rcsmaterial` (and one `.probes`) files, not as loose
shaders:

A private scan tool (`--carve` writes the programs out) finds `GXP\0`, reads the program length from
`SceGxmProgram.size` (u32 at +8: `magic, major, minor, sdk_version, size`), and
writes exactly that many bytes. Verification that the length is interpreted
correctly: consecutive hits in one file are spaced by the program size rounded up
to the container's alignment (e.g. `+0x2340 size=530` → next hit `+0x25c0`), and
Vita3K accepts the carved blobs (below).

Sample: 104 programs carved from
`data/art/published/DLC1/environments/Vineta_K/materials/glass_2uv_rgb_reflect_normal_glow.rcsmaterial`
into `<scratch>/gxp-samples/`. A carved header looks like:

```
00000000: 47 58 50 00 01 04 00 00 12 02 00 00 d7 1e b5 89  GXP.............
          magic       maj min sdk  size=0x212    binary_guid
```

## The parameter table, read out of the data

**Verified 2026-10-15** by parsing carved programs with the offsets below (`SceGxmProgram` at
`+40` is `parameters_offset`, and it is relative to *itself*, not to the start of the file):

```
program + 40 + parameters_offset -> 16-byte records, name at record + name_offset
  +0  name_offset (s32, relative to the record)
  +4  category:4 | type:4 | component_count:4 | container_index:4   (low nibble first)
  +8  semantic (u8), +9 semantic_index (u8)
  +12 resource_index (u32): a float offset into the uniform buffer for a uniform,
                            a register index for a vertex attribute
```

Check, rather than trust: the names must come out as real shader parameters. From
`glass_2uv_rgb_reflect_normal_glow_00002340.gxp` (5 parameters): `position` (attribute,
4 components, register 0), `Uv1_Uv2` (attribute, register 4 - the next 4-register slot),
`world` (uniform at float 0), `viewProj` (uniform at float 16), `fogColour` (uniform at float
32). A parameter table read with the wrong offsets cannot produce those strings *and* that
packing. This is what `sceGxmProgramFindParameterByName`, `...BySemantic`,
`...GetResourceIndex` and `sceGxmSetUniformDataF` need, and the public SDK headers do not
contain it (they ship `gxm/types.h`, `gxm/structs.h` and `gxm/program.h` as references to
files that are not in the release).

## Translating ahead of time

Vita3K's own GXP frontend recompiles a carved program to GLSL/SPIR-V, with no
game running:

```bash
Vita3K --recompile-shader <scratch>/gxp-samples/glass_..._00002340.gxp
# -> "Generated GLSL: #version 430 ... layout(binding = 2, std140) uniform GxmRenderVertBufferBlock ..."
```

Exit code 0 and readable GLSL out (fragment shader for this material). This is
the concrete basis for D13 (ahead-of-time shader translation) and for the
Phase 4.4 work item: the translator is self-contained enough to be driven
per-program.

## Runtime set ⊆ static set (the A20 check)

Vita3K's shader log dumps every program it actually registers, as
`<log_path>/shaderlog/<title>/<module>/vk13-<hash>.gxp` (the file is exactly
`SceGxmProgram.size` bytes, so it can be hashed and compared with the census).

After one menu-boot session (`<scratch>/vita3k-run/run2.log`):

- 15 runtime GXP programs registered.
- **0 of them missing from the static census** (10,679 unique SHA-256 over
  44,777 instances).

So for the boot/menu workload, every shader the game asked for exists statically
in the files — A20's first half holds. A full playthrough is still needed to
cover every track/mode, and Phase 4 should repeat this check by hashing at
`sceGxmShaderPatcherRegisterProgram`.

Related: [asset-inventory.md](asset-inventory.md) (census numbers),
[psarc-format.md](psarc-format.md) (how the files are obtained).
