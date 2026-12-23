# Rx Recorder

**Rx Recorder 0.2.6** records FM receiver audio on a Quansheng UV-K1 running **F4HWN Fusion v8.0.0**. One installed app provides **Record**, **Library** and **Clear** from a shared menu.

[Download the installation ZIP](https://github.com/superogira/uv-k1-vfo-recorder/blob/main/dist/0.2.6/RxRecorder-install.zip) · [Download the app](https://github.com/superogira/uv-k1-vfo-recorder/blob/main/dist/0.2.6/RecorderV8.app) · [SHA256 checksums](https://github.com/superogira/uv-k1-vfo-recorder/blob/main/dist/0.2.6/SHA256SUMS)

## Compatibility

- Required firmware is **F4HWN Fusion v8.0.0**, running from **Main / SLOT M**.
- Hardware testing has been performed only on **UV-K1**. UV-K5 V3 and other models remain untested because the developer has no devices available for testing them.
- Recording, playback and clearing have user-confirmed UV-K1 hardware results. The latest name, menu separator and RSSI placement have passed simulation and await physical-screen confirmation.
- The app uses the firmware's API 5 Flash service, header version 2 and paged-app loader.

[F4HWN Fusion v8.0.0](https://github.com/armel/uv-k1-k5v3-firmware-custom/releases/tag/v8.0.0)

## Before using the recorder

**Record replaces the recording data in every selected firmware slot after confirmation.** Choose slots whose contents you are prepared to erase. The selected S1–S4 slots serve as audio storage while used by Rx Recorder.

Back up the radio's channels, settings, calibration and external Flash. Check **SysInf → SLOT M** before recording or clearing. Installing, restoring or erasing firmware in a recording slot can destroy the saved audio. Firmware tools may display a recorder slot as empty because its native firmware header remains blank.

Recording and clearing consume NOR Flash program/erase cycles and may shorten the Flash device's service life. Keep power stable during `CLEARING` and `SAVING`.

## Installation

1. Use UV Studio compatible with Fusion v8.0.0 and complete the firmware's required asset installation.
2. Extract `RxRecorder-install.zip` and install `RecorderV8.app` through **UV Studio → Apps**.
3. Disconnect USB and tune the main VFO to an FM signal with carrier squelch enabled.
4. Open **Rx Recorder** from the firmware Apps list.

Use the app's three modes together to record, check and play saved audio, then clear slots for reuse.

[UV Studio](https://armel.github.io/uvstudio/)

## Controls

### Main menu

**UP/DOWN** selects Record, Library or Clear. **MENU** opens the selected mode. **EXIT** returns from a mode to the Rx Recorder menu, and a new EXIT press from that menu returns to the firmware Apps list. The app waits for key release between menus.

### Record

1. At `SELECT FW. SLOT`, use **UP/DOWN** to select a single slot or contiguous range.
2. Use **F** to cycle **4 → 6 → 8 kHz**. The default at app launch is 4 kHz.
3. Press **MENU**, release it, inspect `ERASE RANGE?`, and press **MENU** again to confirm. The app checks the complete range, erases its recording areas and reserves the first slot. **F** cancels the confirmation back to selection.
4. At `PAUSED`, press **F** to arm. Carrier starts recording. F toggles arm/pause after preparation.
5. A full slot rolls into the next slot in the range. When the last slot fills, the app displays `FULL`.

The ten selections are S1–S1, S1–S2, S1–S3, S1–S4, S2–S2, S2–S3, S2–S4, S3–S3, S3–S4 and S4–S4. One sample rate applies to the entire selected range.

Record shows the large frequency, modulation, selected range, active slot, chunk count and rate. RSSI appears in the top-right corner above modulation, for example `-93dBm` above `FM`. States include `PAUSED`, `ARM / WAIT`, `RECORDING`, `SAVING` and `FULL`.

Recording supports **FM**. The screen also identifies a tuned AM/USB VFO, and recording preflight requires FM. RSSI updates while waiting between chunks. During capture the screen holds the latest reading to preserve sampling timing.

### Library

Opening Library or changing slots with **UP/DOWN** triggers a read-only validation scan. `READING SLOT` is followed by the verified count, rate and first chunk's frequency. For example, `S4 0/12` means zero chunks played out of twelve verified chunks.

- **MENU** revalidates and plays the slot from the beginning.
- **F** cycles gain through 1×, 2×, 4× and LOUD.
- Between chunks, a new **MENU** press stops playback and F changes gain.
- **EXIT** returns to the app menu.

Playback shows the saved frequency, FM, sample rate, gain and chunk position. A blank slot displays `NO CLIP`. Invalid recorder contents display `INVALID DATA`. Start with a low speaker volume when using LOUD.

### Clear

1. Use **UP/DOWN** at `SELECT FW. SLOT` to select the recording slot.
2. Press **STAR**, release it, then press **MENU** at `ERASE SLOT?`.
3. Wait for `CLEARED`, which indicates verified erasure.

**EXIT** cancels the confirmation. Clear checks the native header, firmware markers, sector flags, recorder manifest, commits, CRCs and unused space. Interrupted or malformed recordings are refused with `BLOCKED`.

## Sample rates and capacity

The setting selects the sample rate. The ADC supplies 12-bit samples, which are stored as 4-bit IMA ADPCM. Each independent chunk uses a 2 KiB audio buffer and contains 4,096 samples. A slot holds 48 chunks.

| Sample rate | Audio per chunk | Audio per slot | Audio across four slots |
|---|---:|---:|---:|
| 4 kHz | 1.024 s | 49.152 s | 196.608 s |
| 6 kHz | about 0.683 s | 32.768 s | 131.072 s |
| 8 kHz | 0.512 s | 24.576 s | 98.304 s |

Higher rates can retain more high-frequency detail and fill the audio capacity faster. Analogue filtering and subjective quality at 6/8 kHz still require measurement on hardware.

### Recording gaps

Capture runs into RAM, then stops while the app validates the destination, writes Flash and loads the next leaf. Audio can be missed at these boundaries. Playback also loads and prepares audio between chunks. The stored audio therefore has gaps and may sound discontinuous.

Squelch is checked before each chunk. An already-started chunk completes before the next carrier check. The table gives captured-audio capacity, and elapsed time also includes waiting and saving.

## Storage

Audio uses **firmware slots S1–S4** in the VRM3 format.

| Slot | Physical range | Size |
|---|---|---:|
| S1 | `0x040000–0x05FFFF` | 128 KiB |
| S2 | `0x060000–0x07FFFF` | 128 KiB |
| S3 | `0x080000–0x09FFFF` | 128 KiB |
| S4 | `0x0A0000–0x0BFFFF` | 128 KiB |

Each slot contains a 4 KiB native-header sector, a 4 KiB recorder-control sector, and thirty 4 KiB data sectors. A data extent contains 2,048 bytes of audio, a 256-byte metadata page and a separate 256-byte commit page. Manifest and chunk metadata store the sample rate and CRCs.

Program and erase operations are restricted to sectors 1–31 of S1–S4. The native firmware header at sector 0 is preserved. Clear erases and verifies sectors 2–31, then metadata sector 1 last. Marker checks require Main as the active firmware and veto references to a selected slot. Sector flags and native headers are checked before mutation.

The installed app occupies four app-pool pages, totaling **16 KiB**. Audio storage remains in the selected firmware slots. Settings, calibration, Main backup, app-pool data, firmware assets, shared logs and Sonic reserve are outside the recorder's mutation whitelist.

[External Flash map and ownership notes](https://github.com/superogira/uv-k1-vfo-recorder/blob/main/PROJECT_FLASH_MAP.md)

## Troubleshooting

| Message | Meaning |
|---|---|
| `LOW RAM` | Available stack is below the requirement displayed on screen. |
| `LEAF LOAD FAILED` | A paged code leaf could not be loaded or validated. |
| `FM ONLY` | Select an FM VFO before recording. |
| `ADC CLOCK`, `ADC MODE`, `ADC BUSY`, `DAC BUSY`, `AF OPEN` | Capture prerequisites or audio ownership checks failed. |
| `ADC SAMPLE`, `CAP TIME`, `FREQ CHANGED` | Capture failed or the tuned frequency changed. |
| `SLOT CHECK`, `WRITE CHECK`, `ERASE CHECK` | Storage checks refused an operation or its validation failed. |
| `INVALID DATA`, `BLOCKED` | Saved data failed validation for playback or clearing. |
| `FLASH! REBOOT` | A Flash mutation or readback failed, and the app deliberately halted. |

Capture/storage error screens show a numeric detail beneath the message. Report both lines or provide a photograph when reporting a fault.

For `FLASH! REBOOT` or an unresponsive app, power off, then hold **EXIT alone** while switching on to bypass app auto-resume. Preserve the affected slot and error details for diagnosis.

## Build and verification

Requirements include GNU Make, Python 3, ARM GNU GCC/binutils and a native C compiler. Exact Cortex-M0 Thumb tests additionally require Python Unicorn.

```sh
make BUILD=build-rx-recorder v8-paged
make BUILD=build-rx-recorder v8-paged-test
make BUILD=build-rx-recorder v8-paged-thumb
```

The app is produced at `build-rx-recorder/paged/RecorderV8.app`. Running `make` also builds the current paged app.

The app uses a persistent root and eleven mutually exclusive leaves within a 4 KiB overlay. The root owns the shared audio buffer. Each leaf is checked before execution. The build checks root/BSS/window boundaries, cross-leaf references, package and leaf CRCs, ABI requirements and unresolved symbols.

Native tests cover 4/6/8 kHz capture/playback/clear timing, automatic Library counts, pixel-row clearing, CRC/rate consistency, full two-slot rollover, protected areas and Flash errors. Thumb tests execute the actual packaged root and leaf bytes through all three sample rates, browsing, held EXIT, low-memory and leaf-load failure cases. Observed app stack use is 688 bytes in the tested paths, excluding resident callbacks and interrupt frames. Hardware timing, stack margin, analogue filtering and power-loss recovery still require physical validation.

[Developer build notes](https://github.com/superogira/uv-k1-vfo-recorder/blob/main/v8/README.md)

## Credits and thanks

- **Armel / F4HWN and firmware contributors** provide Fusion, the app ABI, SDK and packaging tools. The bundled SDK is pinned to Fusion v8.0.0 commit `11dae87efcb748a23c468ea14e0f73c09c5c9395`, and retains its license and notices. [Firmware source](https://github.com/armel/uv-k1-k5v3-firmware-custom) · [SDK provenance](https://github.com/superogira/uv-k1-vfo-recorder/blob/main/v8/sdk/UPSTREAM.md) · [Upstream notice](https://github.com/superogira/uv-k1-vfo-recorder/blob/main/v8/sdk/NOTICE)
- **F4HWN's APRS paged-app example** supplied the reference arrangement for root BSS, a leaf window and `OVERLAY ... NOCROSSREFS` linking. [Paged linker example](https://github.com/armel/uv-k1-k5v3-firmware-custom/blob/v8.0.0/App/apps/aprs/app.ld)
- **dobrishinov / uvk1-kscope** is acknowledged as a conceptual reference for receive-side audio and radio recording workflows. The attribution covers the concept and public reference material. Thanks for sharing this work. [uvk1-kscope](https://github.com/dobrishinov/uvk1-kscope)

## License

This project is licensed under Apache-2.0. The bundled SDK retains its upstream copyright, license and notice files.

[Project license](https://github.com/superogira/uv-k1-vfo-recorder/blob/main/LICENSE) · [SDK license](https://github.com/superogira/uv-k1-vfo-recorder/blob/main/v8/sdk/LICENSE) · [SDK notice](https://github.com/superogira/uv-k1-vfo-recorder/blob/main/v8/sdk/NOTICE)
