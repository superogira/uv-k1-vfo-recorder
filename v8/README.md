# Rx Recorder developer notes

The current app version is **0.2.6**. It targets **F4HWN Fusion v8.0.0** on UV-K1 using ABI major 1, API 5 and FAP1 header version 2.

[User guide and installation](../README.md)

## Source layout

| Path | Purpose |
|---|---|
| `paged/root.c` | App entry, stack check, leaf dispatch and key-release handling |
| `paged/recorder_paged.h` | Shared state, audio buffer and display/format helpers |
| `paged/leaf_*.c` | Menus, capture, storage, verification, playback and clearing |
| `paged/app.ld` | Root/BSS and mutually exclusive leaf placement |
| `paged/build.py` | ARM compilation, section extraction, packaging and native test build |
| `src/recorder_v8_flash.c` | Cache-bypass `flash_ctl` adapter with address restrictions |
| `src/recorder_v8_guard.c` | Marker, header, CRC and recording ownership checks |
| `src/recorder_burst_format.h` | VRM3 geometry |
| `tests/` | Native and exact-Thumb tests, ABI offsets and package checks |
| `sdk/` | Pinned upstream SDK, packer, license and notices |
| `../src/adpcm.c` and `../src/adpcm.h` | Shared IMA ADPCM codec |

## Build

Requirements include GNU Make, Python 3, ARM GNU GCC/binutils and a native C compiler. Python Unicorn is required for exact-Thumb execution.

```sh
make BUILD=build-rx-recorder v8-paged
make BUILD=build-rx-recorder v8-paged-test
make BUILD=build-rx-recorder v8-paged-thumb
```

The package is written to `build-rx-recorder/paged/RecorderV8.app`. The installed name is `Rx Recorder`, and its package version is `0.2.6`. Firmware compatibility is documented separately.

## Memory and paging

| Overlay component | Bytes |
|---|---:|
| Root code and constants | 456 |
| Root state including the 2 KiB audio buffer | 2,100 |
| Space before the leaf window | 132 |
| Leaf window | 1,408 |
| Total | 4,096 |

The root invokes `leaf_load()` before each dispatch. State and audio remain in root BSS while eleven leaves share the window at `0x20000D00`. The linker enforces root/state bounds, leaf-window size and cross-leaf restrictions. The package occupies four 4 KiB app-pool pages including its header.

The entry stack requirement is 1,280 bytes. Exact-Thumb tests observed up to 688 bytes of app stack, excluding firmware callback and interrupt frames. Audio hardware is restored before loading the next leaf. Display and RSSI callbacks run outside paced audio loops.

## Storage and tests

Record uses VRM3 in S1–S4, with 48 independently committed chunks per slot. Each chunk contains 4,096 samples in 2 KiB of ADPCM. Supported rates are 4,000, 6,000 and 8,000 samples per second, stored in both manifest and metadata. The rate must agree throughout a slot.

The Flash adapter restricts mutations to sectors 1–31 of S1–S4 and uses the resident API 5 cache-bypass service. Readback, CRC, header, marker, ownership and sector-flag checks remain in the app. Native tests use a pointer-adapted SDK header. ARM builds compile the original SDK layout assertions, and Thumb tests construct the API table from target-generated offsets.

The SDK and linker references are recorded in the provenance file. The Flash-map note distinguishes pinned firmware definitions from the online visualization.

[SDK provenance](sdk/UPSTREAM.md) · [External Flash map](../PROJECT_FLASH_MAP.md)
