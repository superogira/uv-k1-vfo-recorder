# Rx Recorder developer notes

The current app version is **0.2.7**. It targets **F4HWN Fusion v8.0.0** on UV-K1 using ABI major 1, API 5 and FAP1 header version 2.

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
| `src/recorder_burst_format.h` | VRM3/VRM4 geometry and metadata fields |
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

The package is written to `build-rx-recorder/paged/RecorderV8.app`. The installed name is `Rx Recorder`, and its package version is `0.2.7`. Firmware compatibility is documented separately.

## Memory and paging

| Overlay component | Bytes |
|---|---:|
| Root code and constants | 456 |
| Root state including the 2 KiB audio buffer | 2,100 |
| Space before the leaf window | 132 |
| Leaf window | 1,408 |
| Total | 4,096 |

The root invokes `leaf_load()` before each dispatch. State and audio remain in root BSS while eleven leaves share the window at `0x20000D00`. The linker enforces root/state bounds, leaf-window size and cross-leaf restrictions. The package occupies four 4 KiB app-pool pages including its header.

The entry stack requirement is 1,280 bytes. Exact-Thumb tests observed up to 696 bytes of app stack, excluding firmware callback and interrupt frames. Audio hardware is restored before loading the next leaf. Display and RSSI callbacks run outside paced audio loops.

Capture fills the shared ADPCM buffer, stops acquisition, then validates and writes Flash before loading and preparing the next capture leaf. Samples arriving during saving and setup are lost. Playback also has load/setup gaps. The current single-buffer, paged design therefore produces discontinuities in FM and AM recordings. Continuous acquisition would need buffering across storage work and hardware qualification of latency and overruns. [User-facing explanation of recording gaps](../README.md#why-recordings-can-stutter-or-sound-discontinuous)

## Storage and tests

Record writes VRM4/VRC4 in S1–S4, with 48 independently committed chunks per slot. Each chunk contains 4,096 samples in 2 KiB of ADPCM. Supported rates are 4,000, 6,000 and 8,000 samples per second, stored in both manifest and metadata. The rate and format version must agree throughout a slot. Each chunk stores FM (0) or AM (1) modulation. Readers also accept VRM3/VRC3 with implicit FM.

The manifest occupies 36 bytes with its CRC at offset 32. VRC4 metadata retains the VRC3 fields through offset 31, then adds modulation at offset 32 and a CRC over the first 36 bytes at offset 36. The erased metadata tail starts at offset 40. VRC3 metadata uses a CRC at offset 32 and erased tail from offset 36. Commit pages, payload geometry and captured-audio capacity are shared.

Capture accepts the VFO's FM/AM configuration and checks frequency and modulation before capture, after capture and before writing. Fusion v8.0.0's `RADIO_SetModulation()` enables UV-K1 AM through demodulator registers and selects `BK4819_AF_FM` for both modes. The recorder uses that same AF selector with the existing PA4 capture service. A user has tested version 0.2.7 on UV-K1 and confirmed that AM recording works. Calibrated audio measurements and detailed squelch validation remain pending. [Pinned modulation implementation](https://github.com/armel/uv-k1-k5v3-firmware-custom/blob/11dae87efcb748a23c468ea14e0f73c09c5c9395/App/radio.c#L1128)

The Flash adapter restricts mutations to sectors 1–31 of S1–S4 and uses the resident API 5 cache-bypass service. Readback, CRC, header, marker, ownership and sector-flag checks remain in the app. Native tests use a pointer-adapted SDK header. ARM builds compile the original SDK layout assertions, and Thumb tests construct the API table from target-generated offsets.

The SDK and linker references are recorded in the provenance file. The Flash-map note distinguishes pinned firmware definitions from the online visualization.

[SDK provenance](sdk/UPSTREAM.md) · [External Flash map](../PROJECT_FLASH_MAP.md)
