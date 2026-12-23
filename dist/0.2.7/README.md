# Rx Recorder

**Rx Recorder 0.2.7** records FM and AM receiver audio, including AM airband voice, on a Quansheng UV-K1 running **F4HWN Fusion v8.0.0**. One installed app provides **Record**, **Library** and **Clear** from a shared menu.

[Download the installation ZIP](https://github.com/superogira/uv-k1-vfo-recorder/blob/v0.2.7/dist/0.2.7/RxRecorder-install.zip) · [Download the app](https://github.com/superogira/uv-k1-vfo-recorder/blob/v0.2.7/dist/0.2.7/RecorderV8.app) · [SHA256 checksums](https://github.com/superogira/uv-k1-vfo-recorder/blob/v0.2.7/dist/0.2.7/SHA256SUMS)

## Compatibility

- Required firmware is **F4HWN Fusion v8.0.0**, running from **Main / SLOT M**.
- Hardware testing has been performed only on **UV-K1**. UV-K5 V3 and other models remain untested because the developer has no devices available for testing them.
- FM recording, playback and clearing have user-confirmed UV-K1 hardware results. A user has also tested version 0.2.7 on UV-K1 and confirmed that AM recording works. Native and Thumb tests cover both modes at 4/6/8 kHz. Calibrated audio-level, frequency-response and timing measurements remain pending.
- The app uses the firmware's API 5 Flash service, header version 2 and paged-app loader.

[F4HWN Fusion v8.0.0](https://github.com/armel/uv-k1-k5v3-firmware-custom/releases/tag/v8.0.0)

## Before using the recorder

**Record replaces the recording data in every selected firmware slot after confirmation.** Choose slots whose contents you are prepared to erase. The selected S1–S4 slots serve as audio storage while used by Rx Recorder.

Back up the radio's channels, settings, calibration and external Flash. Check **SysInf → SLOT M** before recording or clearing. Installing, restoring or erasing firmware in a recording slot can destroy the saved audio. Firmware tools may display a recorder slot as empty because its native firmware header remains blank.

Recording and clearing consume NOR Flash program/erase cycles and may shorten the Flash device's service life. Keep power stable during `CLEARING` and `SAVING`.

## Installation

1. Use UV Studio compatible with Fusion v8.0.0 and complete the firmware's required asset installation.
2. Extract `RxRecorder-install.zip` and install `RecorderV8.app` through **UV Studio → Apps**.
3. Disconnect USB, tune the main VFO to the desired frequency, select **FM** or **AM** in the radio, and enable carrier squelch. Select AM for airband voice.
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

Recording follows the VFO's **FM** or **AM** modulation, including AM voice in the airband. Set the mode in the radio before opening the app. Each chunk stores its frequency and modulation, and a change to either during capture or before saving causes refusal of that chunk. Other modulation modes display `FM/AM ONLY`. RSSI updates while waiting between chunks. During capture the screen holds the latest reading to preserve sampling timing.

### Library

Opening Library or changing slots with **UP/DOWN** triggers a read-only validation scan. `READING SLOT` is followed by the verified count, rate and first chunk's frequency. For example, `S4 0/12` means zero chunks played out of twelve verified chunks.

- **MENU** revalidates and plays the slot from the beginning.
- **F** cycles gain through 1×, 2×, 4× and LOUD.
- Between chunks, a new **MENU** press stops playback and F changes gain.
- **EXIT** returns to the app menu.

Playback shows the saved frequency, AM/FM modulation, sample rate, gain and chunk position. Library displays the first chunk's modulation after browsing and follows each chunk during playback. Existing VRM3 recordings are identified as FM. A blank slot displays `NO CLIP`. Invalid recorder contents display `INVALID DATA`. Start with a low speaker volume when using LOUD.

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

### Why recordings can stutter or sound discontinuous

**This version records in separate chunks and can lose incoming audio between chunks.** This applies to both FM and AM, even while the received signal stays strong and squelch remains open.

The app repeats the following sequence for each chunk.

1. Capture 4,096 samples into the shared 2 KiB ADPCM buffer in RAM. This takes 1.024 seconds at 4 kHz, about 0.683 seconds at 6 kHz, or 0.512 seconds at 8 kHz.
2. Stop acquisition and restore the audio hardware, then check the destination and write the audio, metadata and commit to Flash with readback verification.
3. Load the next required code leaf and prepare the capture hardware for the next chunk.

During steps 2 and 3, incoming audio is lost because acquisition is stopped. A word or syllable that crosses a boundary can be shortened or missing when the recording is played, producing a chopped or stuttering sound. Library playback also pauses to load and prepare each next chunk, which can add audible interruptions.

The app's 4 KiB overlay holds resident state, a shared 2 KiB audio buffer and a window for paged code. The current implementation alternates capture, saving and code loading within that budget. Continuous recording would require acquisition that keeps running during storage work, additional buffering and verification of Flash latency and buffer overruns on hardware. Gap duration has not been measured on the radio.

Selecting 6 or 8 kHz changes audio detail, chunk duration and capacity. Every rate uses this chunked workflow. Squelch is checked before each chunk, and an already-started chunk completes before the next carrier check. The capacity table gives captured-audio time, while elapsed time also includes waiting and saving.

## Storage

Audio uses **firmware slots S1–S4**. New recordings use **VRM4/VRC4**, which stores AM/FM modulation in each chunk's CRC-protected metadata. Library and Clear also accept existing **VRM3/VRC3** FM recordings. Apps from version 0.2.6 and earlier require an update to read or clear VRM4 data.

| Slot | Physical range | Size |
|---|---|---:|
| S1 | `0x040000–0x05FFFF` | 128 KiB |
| S2 | `0x060000–0x07FFFF` | 128 KiB |
| S3 | `0x080000–0x09FFFF` | 128 KiB |
| S4 | `0x0A0000–0x0BFFFF` | 128 KiB |

Each slot contains a 4 KiB native-header sector, a 4 KiB recorder-control sector, and thirty 4 KiB data sectors. A data extent contains 2,048 bytes of audio, a 256-byte metadata page and a separate 256-byte commit page. Manifest and chunk metadata store the sample rate and CRCs.

Program and erase operations are restricted to sectors 1–31 of S1–S4. The native firmware header at sector 0 is preserved. Clear erases and verifies sectors 2–31, then metadata sector 1 last. Marker checks require Main as the active firmware and veto references to a selected slot. Sector flags and native headers are checked before mutation.

The installed app occupies four app-pool pages, totaling **16 KiB**. Audio storage remains in the selected firmware slots. Settings, calibration, Main backup, app-pool data, firmware assets, shared logs and Sonic reserve are outside the recorder's mutation whitelist.

[External Flash map and ownership notes](https://github.com/superogira/uv-k1-vfo-recorder/blob/v0.2.7/PROJECT_FLASH_MAP.md)

## Troubleshooting

| Message | Meaning |
|---|---|
| `LOW RAM` | Available stack is below the requirement displayed on screen. |
| `LEAF LOAD FAILED` | A paged code leaf could not be loaded or validated. |
| `FM/AM ONLY` | Select an FM or AM VFO with a valid receive frequency before recording. |
| `ADC CLOCK`, `ADC MODE`, `ADC BUSY`, `DAC BUSY`, `AF OPEN` | Capture prerequisites or audio ownership checks failed. |
| `ADC SAMPLE`, `CAP TIME`, `VFO CHANGED` | Capture failed or the tuned frequency/modulation changed. |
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

Native tests cover FM/AM capture, playback and clearing at 4/6/8 kHz, legacy VRM3 playback/clearing, per-chunk modulation display, mode/version/CRC validation, VFO changes, automatic Library counts, pixel-row clearing, full two-slot rollover, protected areas and Flash errors. Thumb tests execute the actual packaged root and leaf bytes through both modulations and all three sample rates, legacy browsing, held EXIT, low-memory and leaf-load failure cases. Observed app stack use is 696 bytes in the tested paths, excluding resident callbacks and interrupt frames. User testing confirms basic FM and AM operation on UV-K1. Calibrated hardware timing, stack margin, audio-level and frequency-response measurements, detailed squelch testing and power-loss recovery validation remain pending.

[Developer build notes](https://github.com/superogira/uv-k1-vfo-recorder/blob/v0.2.7/v8/README.md)

## Credits and thanks

- **Armel / F4HWN and firmware contributors** provide Fusion, the app ABI, SDK and packaging tools. The bundled SDK is pinned to Fusion v8.0.0 commit `11dae87efcb748a23c468ea14e0f73c09c5c9395`, and retains its license and notices. [Firmware source](https://github.com/armel/uv-k1-k5v3-firmware-custom) · [SDK provenance](https://github.com/superogira/uv-k1-vfo-recorder/blob/v0.2.7/v8/sdk/UPSTREAM.md) · [Upstream notice](https://github.com/superogira/uv-k1-vfo-recorder/blob/v0.2.7/v8/sdk/NOTICE)
- **F4HWN's APRS paged-app example** supplied the reference arrangement for root BSS, a leaf window and `OVERLAY ... NOCROSSREFS` linking. [Paged linker example](https://github.com/armel/uv-k1-k5v3-firmware-custom/blob/v8.0.0/App/apps/aprs/app.ld)
- **dobrishinov / uvk1-kscope** is acknowledged as a conceptual reference for receive-side audio and radio recording workflows. The attribution covers the concept and public reference material. Thanks for sharing this work. [uvk1-kscope](https://github.com/dobrishinov/uvk1-kscope)

## License

This project is licensed under Apache-2.0. The bundled SDK retains its upstream copyright, license and notice files.

[Project license](https://github.com/superogira/uv-k1-vfo-recorder/blob/v0.2.7/LICENSE) · [SDK license](https://github.com/superogira/uv-k1-vfo-recorder/blob/v0.2.7/v8/sdk/LICENSE) · [SDK notice](https://github.com/superogira/uv-k1-vfo-recorder/blob/v0.2.7/v8/sdk/NOTICE)
