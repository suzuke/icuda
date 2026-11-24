# GA102 booter: 570.144 versus 610.43.03

Checked on 2026-11-23 against macuda's locally fetched, hash-pinned NVIDIA assets. The normal
`booter_load-570.144.bin` is pinned to SHA-256
`4497e3eff7e95c774b8a569d17b27c08c9650158d10b229d2be81cdcad9a085b`.
The former unlock bundle `booter_load_v67-610.43.03.btl1` is pinned to
`056cbc064a888f80717726c54d7f64fcd68044d123870c95a74f37f4975dcaa4`.

| Component | 570.144 container | 610.43.03 BTL1 | Result |
| --- | ---: | ---: | --- |
| GA102 image | offset 888, 60,416 bytes | offset 72, 60,416 bytes | Identical; SHA-256 `6803188fef6bd352f7ab47b2cf13e18175ac3f12243fa6afae7c4e2872f246f0` |
| Production signatures | offset 60, 768 bytes | offset 60,488, 768 bytes | Identical; SHA-256 `4db5a10949e475df7ecc011e34229895b296653cd401f6d88396ae00412cf0ea` |
| SEC2 geometry | code `256+35072`, data `35328+25088`, signature patch `35344` | Same | Same DMA layout and 16-byte DMEM signature offset |

The GPU receives the staged image and signature; it does not execute either file's outer container.
`flcn_init_sw` already parses, patches and stages the hash-pinned 570.144 image before tensor unlock runs.
The unlock path therefore reuses that image and its identical signature table. It selects the fuse-indexed
signature as macuda did, with VRAM readback before SEC2 starts. On the recorded GA106, the fuse value was `1`,
so the selected index was `0`, matching the normally staged signature. This removes a second firmware download,
parser and image allocation. It also keeps the normal GSP firmware at 570.144. The byte comparison supports
equivalence of these particular pinned GA102 assets; it does not establish that arbitrary 570 or 610 releases work.

The source comparison can be reproduced by extracting the image and signature ranges above from both pinned
files and comparing their SHA-256 digests and bytes. `macuda/tools/fetch_610_booter.py` documents the BTL1
construction and NVIDIA source archive hash; the 570.144 hash is pinned in `libicuda/src/bringup/flcn.c`.
