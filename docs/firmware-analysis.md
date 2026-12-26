# Houji firmware / ABL analysis

## ABL generations

| Version | Date | ABL size | ABL SHA-256 (prefix) | PE MD5 | UTF-16 `vbmeta_a`/`vbmeta` | ARB | Status |
| --- | --- | ---: | --- | --- | --- | ---: | --- |
| FACTORY-HOUJI-23.12.22 | 2023-12-22 | 241464 | `d1eae17386be957c` | `c5859afb34287731cb915cc3f1caf838` | yes | 1 | vulnerable |
| OS1.0.11.0.UNCCNXM | 2023-10-31 | 241664 | `550a7a5972f0815e` | `5ef45858fff0b6ba30c8b9f0fe3a11a7` | yes | 1 | vulnerable |
| OS1.0.47.0.UNCCNXM | 2024-10-22 | 241664 | `a65e75329dc41bc8` | `2b0696436ff9a48d142e8b3fe22e5462` | yes | 1 | vulnerable |
| OS2.0.6.0.VNCCNXM | 2024-11-19 | 299008 | `6946e3aabf4a71d0` | `faf70542d5057ebeee972f109caccbe1` | yes | 1 | vulnerable |
| OS2.0.215.0.VNCCNXM | 2025-10-27 | 299008 | `b10540fdfc16066f` | `7fab0a6998cead47ab5ae0f76913e49d` | yes | 1 | vulnerable |
| OS3.0.4.0.WNCCNXM | 2025-11-27 | 307200 | `bdb4359b3fcf3a70` | `7000b2345c9d629a589e71285dd0e23b` | yes | 1 | vulnerable |
| **OS3.0.7.0.WNCCNXM** | 2026-03-02 | 307200 | **`43a2450887b0327f`** | `c98e6be669425494c7600902aad61614` | **yes** | 1 | **pinned Stage 1** |
| OS3.0.302.0.WNCCNXM | 2026-04-20 | 307200 | `d93ebbc70a09fc9d` | `f3722cbac55593c81f54379e7586bc8f` | no | 1 | patched |
| OS3.0.303.0.WNCCNXM | 2026-06-26 | 307200 | `f2381989b971dd88` | `27344e6de1f3d70f1aa517d4122286ae` | no | 1 | patched |
| OS3.0.305.0.WNCCNXM | 2026-08-24 | 307200 | `24b7bd0f50f6818e` | `72ed2473eecac6e904f390f12f297127` | no | 1 | patched |
| OS3.0.307.0.WNCCNXM | 2026-09-21 | 307000 | `b0881689d2aade20` | `efa624a00f328b1a9c6aae3b81f0d0db` | no | 1 | patched |
| OS4.0.2.0.XNCCNXM | 2026-12-04 | 307200 | **`24ed45953435e01f`** | `1f06f3c779df837343d25f6f025017e5` | no | 1 | patched (virtualized view) |

## Secure metadata

- OS3.0.7 and OS3.0.307/OS4.0.2 ABL all share ARB=1, OEM metadata v3.0,
  SW ID `0x1c`, OEM ID `0x72`, flags `0x155656`, and an identical 3360-byte
  OEM certificate chain; only image hash and signature differ.
- LUN4 GPT has `vbmeta_a` / `vbmeta_b` (no `pvmfw_a`/`pvmfw_b`). Renaming only
  `vbmeta_a` -> `xbmeta_a` triggers Stage 1 `NO_AVB` while preserving `vbmeta_b`.
- `vbmeta` / `vbmeta_system` OEM AVB0 public key: 520 bytes, SHA-256
  `c5d3c71bc70d58e3e0409ca9d9b34c0dbac1d2f09a5de948a4b8f090f1926965`.
- ROT digest = `SHA256(public_key || 0x00)`:
  `9167031d9048f8730db1a60d73e36d3814d77f57db3d7d2a648b17ce28c04297`.

## Filesystem note (`userdata`)

- Official OS4.0.2 GKI (`6.1.157-android14-11-g14047afecd8b-ab16012876`) builds
  only `CONFIG_F2FS_FS=y` (no `mifs` driver or `.ko`).
- Official `OS3.0.307` `userdata.img` uses standard F2FS 1.16 (`0xf2f52010`,
  feature bits `0x00003499`, zero unknown bits).
