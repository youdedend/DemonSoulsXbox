# HD texture packs (DES_TEXPACK)

A pack replaces guest textures with DDS files. It is off unless the folder has files in it.

## Where files go

- `DES_TEXPACK_DIR`. On Xbox this defaults to `<LocalState>\textures` (set in `xbox/XboxShell.cpp`).
- One file per guest texture: `<hash16>.dds`, where `hash16` is 16 lowercase hex digits.
- The folder is scanned once at backend init. Files added while the game runs are not seen until the next launch.

## Finding the hash

Run with `DES_TEXDUMP=1` and `DES_TEXPACK_DIR` set. Each guest texture the game binds is written once as `<hash16>.dds`, next to the other packs. The console prints `[TEXDUMP] <hash16> WxH fmt=0x.. written`.

- Dumped: BC1, BC2, BC3 (copied as they are) and RGBA8 (decoded, written as RGBA8 DDS).
- Not dumped: other uncompressed formats. The console says "not written".
- The hash covers the level-0 bytes plus width, height and format. A texture with the same bytes but a different shape gets a different name.

## Accepted DDS files

| Format | Notes |
| --- | --- |
| DXT1 / DXT3 / DXT5 | legacy FourCC, or DX10 BC1 / BC2 / BC3 |
| DX10 BC7_UNORM, BC7_UNORM_SRGB | sRGB is ignored: the texture loads as BC7_UNORM so brightness matches the guest |
| DX10 R8G8B8A8_UNORM, B8G8R8A8_UNORM | also legacy 32-bit RGBA / BGRA masks |

Limits: each side at most 8192 pixels, a 2D texture (not an array or cube), and the whole mip chain must be in the file. Mips are not uploaded: the game binds single-level textures, so only level 0 is used. Files that fail validation are logged as `[TEXPACK] rejected` and the guest texture is used.

## Settings

| Variable | Default | Meaning |
| --- | --- | --- |
| `DES_TEXPACK` | on | `0` turns packs and dumping off |
| `DES_TEXPACK_DIR` | unset (Xbox: `LocalState\textures`) | folder with `<hash16>.dds` |
| `DES_TEXPACK_MB` | 1024 | VRAM cap for replacement textures. `0` loads none. Over budget: the guest texture is used and logged once |
| `DES_TEXDUMP` | 0 | `1` writes `<hash16>.dds` for each guest texture |

## Cost when unused

With no `.dds` files and `DES_TEXDUMP` off, the bind path takes one branch on the indexed count. It does not hash, read files, or change the guest path.

## Status

Host-tested: DDS parsing, hash names, index, budget (`ps3recomp/tests/vp_index/dds_pack_harness.c`). Not yet run on Xbox hardware: the D3D12 upload of replacements. Test on hardware before relying on it.
