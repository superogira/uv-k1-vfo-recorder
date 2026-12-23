# VFO Recorder

Experimental RX audio recorder for Quansheng **UV-K1 / UV-K5 V3** running [F4HWN Fusion v7.0.0](https://github.com/armel/uv-k1-k5v3-firmware-custom/releases/tag/v7.0.0).

> **Record beta.1 and beta.2 withdrawn. Do not install or retry either pair.** A physical radio froze on `SAVE` immediately after reservation confirmation. Whether any reservation bytes were programmed is unknown. The original package is retained for investigation only. [VFO S3 LOUD](dist/0.1.1-loud.1/VfoRecorder-loud.app) remains the previously radio-tested player for the legacy S3 clip.
>
> **v0.1.0 is withdrawn. Do not install or launch it.** It can hard-fault before the first screen and cause the firmware to resume the faulty app at boot. Its source and artifacts are retained for investigation only.

## S3 LOUD player: read-only delivery

**VFO S3 LOUD** is a read-only player for the existing validated Slot 3 clip on stock **F4HWN Fusion v7.0.0**. Get the [`.app`](dist/0.1.1-loud.1/VfoRecorder-loud.app), [install ZIP](dist/0.1.1-loud.1/VfoRecorder-loud-install.zip), or [checksums](dist/0.1.1-loud.1/SHA256SUMS). The player leaves the saved bytes unchanged and does not access S4. It is not the continuous recorder or the full multi-clip Library beta. App installation and the firmware's normal launch/exit journal are separate from the player's read-only storage access.

Install the `.app` through UV Studio **Apps** management, not the firmware flasher. Disconnect USB, open **VFO S3 LOUD**, and start with the radio volume low. The app validates the existing S3 record, shows its frequency, and starts at 1×. Press **MENU** to play the 0.512-second clip. Press **F** to cycle `1× → 2× → 4× → LOUD → 1×`; press **MENU** again to replay. **EXIT** returns to the main VFO. There is no 60-second diagnostic timeout and no mid-clip pause. LOUD boosts quiet samples by up to 8× and compresses peaks. It can also raise noise or change the sound, and actual speaker loudness depends on the radio's analogue path. There is no need to erase or re-record the clip.

The exact packaged Thumb suite passed 20 cases, including all four gain modes, malformed/incompatible APIs, missing or corrupt S3 data, frozen-clock abort, forbidden MMIO/write checks and DAC restoration; maximum measured app stack depth was 2,728 B. Native storage/library/control/capture models and the package checker also passed. The user subsequently confirmed that LOUD (`8×`) made the existing S3 clip noticeably louder on their radio. This is a listening result on that radio, not a calibrated acoustic measurement.

## T4A: recognize existing recorder data (read-only)

T5A and T5B passed on the user's radio: `SAVE OK`, T4 showed Slot 3 as `DIRTY 01/32` with Slots 1, 2 and 4 still `BLANK 00/32`, and the saved clip replayed both immediately and after power-off/on. The gain selection made playback louder. T4A then displayed `S3 REC 01/32` on the user's radio without modifying the clip. This verifies one manually saved FM clip and read-only recognition; it does not verify continuous recording, erase or multi-clip management.

T4A adds a **`REC`** label for the existing Slot 3 record without writing or modifying slot data. Install [VfoRecorder-test4a.app](dist/0.1.1-test.4a/VfoRecorder-test4a.app) through UV Studio Apps, disconnect USB, then open **VFO Rec T4A**. With the existing clip, the user confirmed `S3 REC 01/32`; the other slot rows remained unchanged. MENU rescans and EXIT returns to the main VFO. The diagnostic retains the roughly 60-second exit timeout. No new recording or erase is required. Reopen T5B to confirm the same clip still plays. The resident firmware's normal app journal is unchanged.

T4A first performs the same full survey as T4. Only Slot 3 with `DIRTY 01/32` is a candidate for recording recognition. It requires sufficient stack headroom and uses T5B's unchanged record validator: strict FMP3 marker checks, metadata and payload CRCs, exact commit marker, erased regions outside the record, and the same frequency range as T5B. Otherwise it retains `DIRTY`. The valid-record check makes 554–555 additional aligned 256-byte reads, including the two state-marker sectors. The result is a read-only snapshot, not proof of flash health or authorization to write.

**REC is not a reservation in the firmware.** The existing audio header is `VR51` at `0x081000`, not a firmware header. Stock Flash Map and UV Studio may still show Slot 3 as EMPTY because `0x080000–0x080FFF` remains untouched. Do not install, erase, or restore firmware in Slot 3 while keeping recordings. T4A does not add or fake an FMB1 header.

## T5A: first on-radio save test (one clip, no erase)

T5A is experimental; the first one-clip save succeeded on the user's physical radio. It is for stock **Fusion v7.0.0**, a radio running from **Slot M**, and the **Puya PY25Q16HB (`85 20 15`)** with zero status/configuration bytes as observed during preflight. Back up the radio first. Treat **firmware Slot 3 as reserved for this test**; the app cannot reserve it in UV Studio. If you do not want to use Slot 3, do not confirm the save.

1. In native **SysInf** verify **`SLOT M`** (not `CFG`); in **VFO Rec T4** verify **`S3 BLANK 00/32`**. Stop if either differs. Do not erase a slot just to pass this check.
2. Install [VfoRecorder-test5a.app](dist/0.1.1-test.5a/VfoRecorder-test5a.app) and [VfoRecorder-test5b.app](dist/0.1.1-test.5b/VfoRecorder-test5b.app) via **Apps** in UV Studio, not the firmware flasher. Disconnect USB and do not install, update, erase, or restore firmware in Slot 3 during the experiment or while keeping the clip.
3. Tune to a known FM signal. Open **VFO Rec T5A** and press **F** with audio present. This captures 0.512 seconds into RAM; it does not program the slot. At **`MENU: SAVE TO S3`**, release the key, then press **MENU** once if you want to write the clip. **EXIT** before confirmation cancels. After confirmation, do not switch off during **`CHECKING SLOT 3`**; this screen covers both the checks and the write.
4. After **`SAVE OK`**, EXIT and use T4. Only Slot 3 should change, to **`DIRTY 01/32`**. Flash Map or UV Studio may still show the firmware slot as EMPTY because its firmware header is untouched. Open **VFO Rec T5B**, press **MENU** at **`CLIP READY`**, and start with low speaker volume. **F** changes the gain ceiling. Exit, power-cycle normally, and verify playback again. Report the result of T5A, T4 and T5B.
5. If **`SLOT 3 BLOCKED`** or **`SAVE FAILED`** appears, stop and report the exact text; do not retry or erase the slot. A failure after program started may leave a partial record. If **`CHECKING SLOT 3`** remains for more than 10 seconds, turn off the radio and hold **EXIT alone** while switching it on to skip auto-resume. The program deliberately halts without further firmware calls if it cannot establish an idle bus/flash; it never retries a failed Page Program.

The fresh check requires supported JEDEC/status, strict FMP3 history with the newest marker pointing to M, and a fully erased Slot 3. Resident and polled reads are compared for both marker sectors and all 128 KiB of Slot 3. The native live slot is a separate operator check: the stock overlay API has no live-slot getter. The app uses bounded raw SPI2 rather than the firmware's sector-cache writer. It programs eight payload pages, 64 bytes of metadata and a separate commit byte, in that order; each page is verified before advancing. It has no erase, status write, or configuration staging path. T5A permits only one save attempt per launch and refuses any non-erased Slot 3 on a later launch. App installation and the resident loader's normal journal behavior are separate from these slot operations.

## T5 read-only diagnostics: Preflight and T5B

T1–T4 passed on the user's radio. T2 and T3 were tested in FM only. T3 playback was intelligible but quiet. T4 reported all four firmware slots `BLANK 00/32`, then Slot 2 `FW-HDR 22/32` after the user installed firmware there, and `BLANK 00/32` after they removed it using the normal firmware tools.

**T5 Preflight does not save clips.** The user's radio reported `ID: 85 20 15`, `SR: 00 00 00`, `MARK: SLOT M`, `S3: BLANK`, `READ: MATCH`, and `PROTECTION: CLEAR`. They independently confirmed **SysInf → SLOT M** and that slots 1–4 appeared empty. The ID matches Puya's PY25Q16HB datasheet. These observations describe the radio at the time of the test; T5A checks the chip, status, markers and slot again before writing. The firmware's driver name `py25q16` does not identify the installed chip by itself. The two candidate datasheets distinguish the IDs:

| Part | ID | Maximum page-program time |
|---|---|---|
| [PY25Q16HB V1.6](https://www.puyasemi.com/download_path/%E6%95%B0%E6%8D%AE%E6%89%8B%E5%86%8C/Flash/PY25Q16HB_Datasheet_V1.6.pdf) | `85 20 15` | 2.4 ms |
| [PY25Q16LB V1.1](https://www.puyasemi.com/download_path/%E6%95%B0%E6%8D%AE%E6%89%8B%E5%86%8C/Flash/PY25Q16LB_Datasheet_V1.1.pdf) | `85 65 15` | 2.4 ms |

T5 inherits the stock SPI2 configuration, rejects unexpected peripheral/DMA state, and issues only read commands (`05`, `9F`, `35`, `15`, `03`). The SPI clock/mode, DMA configuration and flash protection are never changed. Read frames use bounded polling, short interrupt-masked transactions, CS high on completion, and the stock byte-write/word-read data-register convention. The binary has no erase, program, write-enable, status-write or reset command path. It compares resident reads with direct polled reads of both 4 KiB state-marker sectors and the entire 128 KiB candidate Slot 3. These are two different transport implementations using the same bus and chip, not independently authenticated data sources.

### Install and test T5

1. Back up the radio. Before any programming experiment, check the radio's native **SysInf** menu and note its `SLOT` value (`M`, 1–4); this is distinct from `CFG` and independently reflects the resident running slot. The candidate storage slot must not be the running Slot 3. Do not install or erase any firmware slot for this read-only test.
2. Install `dist/0.1.1-test.5/VfoRecorder-test5.app` via UV Studio Apps management. Disconnect USB. Open **VFO Rec T5**. This is not a firmware flasher or a recorder.
3. Wait for the `SPI READ TEST / NO WRITES` screen to finish. Photograph or copy **all** displayed lines:
   - `ID:` three JEDEC identification bytes.
   - `SR:` values of `05`, `35` and `15` respectively. For an unknown ID, the last two are not sampled and remain `FF` placeholders.
   - `MARK: SLOT ...` or `MARK: BLOCKED`: both FMP3 records are evaluated strictly. Accept either adjacent CRC-valid generations (neither may name Slot 3), or first-generation A (0) with an entirely erased B sector. The marker is persistent metadata, not a substitute for native SysInf.
   - `S3: BLANK` or `S3: NONBLANK`: complete 128 KiB erased observation.
   - `READ: MATCH` or `READ: FAIL`: comparison of the two read paths. `MATCH` is not proof of ownership or write authorization.
   - `PROTECTION: CLEAR` or `PROTECTION: CHECK`: conservative inspection of known-chip status bits. No status bits are modified. `SPI GUARD` or `UNKNOWN FLASH` is a refusal, not permission to force configuration.
4. Press EXIT to return. The display also exits after about 60 seconds once the survey finishes. If the screen remains on `SPI READ TEST` for more than 10 seconds, switch the radio off; hold EXIT alone while powering on, then release at `Release Keys` to skip auto-resume. This also covers the deliberate stop on an unresolved SPI/flash-ready fault: such a path avoids further resident flash calls, including the exit journal. Do not retry repeatedly or restore/erase anything just to pass the check.
5. Report the screen and native SysInf `SLOT` value. Even if all checks pass, this test **never writes audio**. Use the separate T5A instructions above if you explicitly choose to test a save.

### T5B: read-only clip player

`dist/0.1.1-test.5b/VfoRecorder-test5b.app` (**VFO Rec T5B** in Apps) is the playback half of the one-clip experiment. On a blank Slot 3 the expected result is `NO VALID CLIP`; there is no audio to play. Do not populate Slot 3 manually to test it. Once a validated T5A clip exists, MENU plays the 0.512-second clip and F cycles the requested gain through 1×, 2× and 4×. The player limits gain to fit the DAC range based on the peak of the decoded clip; it does not change the payload. Start playback at low volume. EXIT returns to the main VFO; the diagnostic also exits after about 60 seconds of its key loop.

T5B reads storage only through the resident API. It does not link a raw SPI driver, program or erase flash, or stage config. During playback it temporarily uses guarded PA4/DAC control, as in T3. The app's read-only description does not change the resident loader's normal journal behavior.

The shared validator (`src/t5_record.c`) checks the fixed record without touching the firmware header sector `0x080000–0x080FFF`. The layout is metadata at `0x081000–0x08103F`, a 2 KiB payload at `0x081100–0x0818FF`, and an exact final commit byte at `0x081900`. It checks CRCs, metadata bounds, erased regions outside the record and strict markers. It cannot establish ownership or detect every electrical/read fault. Audio playback paths were tested using synthetic records in simulation, and the user confirmed that the saved clip replayed on the radio after a power cycle.

## Earlier test: v0.1.1-test.4

T3 intentionally returns after about 60 seconds from entering its main loop; that is not a recording failure. Gain adjustment remains deferred until it can be tested separately for clipping.

T4 is a **read-only firmware-slot survey**. It scans every byte of firmware slots 1–4, including their header sectors, using the resident `sys_storage_read` service in aligned 256-byte reads. It does not access Slot 0 or the separate configuration, asset, calibration or app regions for surveying. It never erases, programs, reserves or stages configuration, and contains no audio control, ADC/DAC/DMA configuration, raw SPI, TX or code loader. The resident read service itself uses DMA for these reads.

| Firmware slot | Survey addresses (inclusive) | Size |
|---|---|---:|
| 1 | `0x040000–0x05FFFF` | 128 KiB |
| 2 | `0x060000–0x07FFFF` | 128 KiB |
| 3 | `0x080000–0x09FFFF` | 128 KiB |
| 4 | `0x0A0000–0x0BFFFF` | 128 KiB |

A complete survey makes 2,048 reads covering 512 KiB. Each slot has 32 sectors of 4 KiB. The display counts sectors containing at least one non-`0xFF` byte, not the number of files or the amount of space used in bytes.

| Screen label | Meaning |
|---|---|
| `BLANK 00/32` | All bytes were observed as `0xFF` throughout the slot. |
| `DIRTY nn/32` | Header magic looks empty (`0xFFFFFFFF` or `0`), but some bytes in the slot are not erased. |
| `FW-HDR nn/32` | A structurally valid, committed FMB1 version 1 firmware header exists. The image CRC is **not** checked. |
| `INVALID nn/32` | Other nonblank or invalid headers. |

The stock Flash Map app checks header information, while T4 also checks the complete slot. In particular, a partial firmware upload or other unknown data can remain behind an empty-looking header. **An observed blank slot is not owned by the recorder and is not permission to write.** `sys_storage_read` has no returned error code or timeout contract. Zero-prefilling the buffer makes missing/partial copies conservative, but cannot rule out all possible SPI or flash faults (e.g. an erroneous all-FF response).

### Install and test T4

1. Back up the radio's configuration. Use stock F4HWN Fusion v7.0.0 with matching assets. If the withdrawn v0.1.0 overlay is still installed, remove it through UV Studio Apps management, not the firmware flasher or firmware-slot erase.
2. Install `dist/0.1.1-test.4/VfoRecorder-test4.app`, or extract it from its install ZIP. In [UV Studio](https://armel.github.io/uvstudio/), use **Apps → Community → Install a .app** into a free **app** slot. T1–T3 can remain installed.
3. Disconnect USB/UV Studio. Open Flash Map first and note slots 0–4. Then open Apps (F, then 7), select **VFO Rec T4**, and press MENU.
4. Wait for `SCANNING 1-4` to finish. The app shows each row as its complete slot has been scanned; the final title is `NON-FF SECTORS`. No keys are polled mid-survey; a survey assumes resident flash reads return. Do not install or change firmware during the scan.
5. Photograph or record all four rows. Compare them with Flash Map. If Flash Map reports EMPTY but T4 reports DIRTY, do not erase the slot; this is the discrepancy the test is designed to detect.
6. Press MENU once to rescan (release before the next press). The readings should remain consistent when nothing else has changed. EXIT returns to the main VFO. The app normally exits after about 60 seconds from completion of the first survey; a rescan does not reset the deadline.
7. Reopen Flash Map and verify normal radio operation. Report all four slot labels/counts and whether exit and rescan worked. Do not erase or program any firmware slot as part of this test.

The firmware itself handles installation, tuning/restoration, and its normal launch/exit journal in external flash. T4 is read-only with respect to survey operations; this does not guarantee that the resident firmware never writes anything.

### If the radio hangs

Stop the test. With the radio switched off, hold **EXIT alone** before switching it on, then release at `Release Keys`. Fusion v7.0.0 skips app auto-resume when a key is held at startup. Do not use PTT or MENU boot chords. Once normal boot returns, remove only the faulty overlay through UV Studio. If this boot also hangs, stop and report the symptom; do not repeatedly restore or erase flash as a first step. A firmware recovery is not necessarily needed for an overlay fault.

## Previous diagnostics

- **T1:** `dist/0.1.1-test.1/VfoRecorder-test1.app`, menu `VFO Rec T1`. Displays VFO metadata and key code, EXIT returns to the main VFO. Passed on the user's radio.
- **T2:** `dist/0.1.1-test.2/VfoRecorder-test2.app`, menu `VFO Rec T2`. Displays RSSI in dBm, carrier SQL and speaker state. F enables/disables listening; 400 ms tail after SQL closes; EXIT restores audio state. Passed in FM on the user's radio. AM/USB are implemented but not physically verified. Use SQL ≥1, RX CTCSS/DCS off, and low volume. SQL0 can produce continuous noise when enabled.
- **T3:** `dist/0.1.1-test.3/VfoRecorder-test3.app`, menu `VFO Rec T3`. Manual 0.512-second FM capture into a 2 KiB RAM buffer, 8 kHz IMA-ADPCM, F to record and MENU to replay. Capture uses resident sampling; playback uses guarded, paced DAC1 writes, no DMA. P-P shows the ADC peak-to-peak span, not dBm. It checks at least 3,456 bytes of free stack before entering the buffer-owning worker and refuses unexpected ADC/DAC/DMA/timer ownership. Passed in FM, with quiet but intelligible replay. Audio disappears after leaving the app; the 60-second timeout is intentional.

## Build and verification

Requirements: GNU Make, Python 3, ARM GNU GCC/binutils, native C compiler. For CPU-level tests, install Python Unicorn v2. SDK files are pinned to F4HWN v7.0.0, commit `f6f34cbc3e10dd688f8348cc7f4300a859064621`.

```sh
make test
make test-arm
make BUILD=build-test5-repeat test
cmp build-test5/VfoRecorder-test5.app build-test5-repeat/VfoRecorder-test5.app
make STAGE=5a test-arm
make STAGE=5a BUILD=build-test5a-repeat test
cmp build-test5a/VfoRecorder-test5a.app build-test5a-repeat/VfoRecorder-test5a.app
make STAGE=5b test-arm
make STAGE=5b BUILD=build-test5b-repeat test
cmp build-test5b/VfoRecorder-test5b.app build-test5b-repeat/VfoRecorder-test5b.app
make STAGE=1 test-arm
make STAGE=2 test-arm
make STAGE=3 test-arm
make STAGE=4 test-arm
make STAGE=4a test-arm
make STAGE=4a BUILD=build-test4a-repeat test
cmp build-test4a/VfoRecorder-test4a.app build-test4a-repeat/VfoRecorder-test4a.app
make STAGE=loud test-arm
make STAGE=loud BUILD=build-testloud-repeat test
cmp build-testloud/VfoRecorder-loud.app build-testloud-repeat/VfoRecorder-loud.app
make STAGE=loud test-recorder-models
make STAGE=loud test-library-draft-arm  # raw CPU fixture only; no installable app
```

The default Makefile builds the read-only T5 preflight. `STAGE=4a` adds read-only record recognition to the T4 survey. `STAGE=5a` explicitly enables the program-only writer and requires BEAM2 and SYSINFO; the tested build uses ARM GNU GCC 13.2.1. `STAGE=5b` builds the historical player from `src/diagnostic_replay.c`, `src/t5_record.c` and the reachable ADPCM decoder. `STAGE=loud` builds the packaged S3-only LOUD player from `src/recorder_library.c`, `src/t5_record.c` and `src/adpcm.c`; it has no NOR writer or S4 store access and requires SYSINFO only. These builds use VMA `0x20000280`, ABI 1/API minimum 3, EXIT_TO_MAIN and no assets/screen saver. `STAGE=1` through `STAGE=4` build the earlier diagnostics unchanged. The withdrawn recorder and its flash driver are not linked.

Native tests exercise actual entry functions with mock services. CPU tests execute packaged Thumb instructions in a Cortex-M0 model with an API table generated from pinned SDK offsets. T4 tests model flash contents and reads, not actual SPI hardware. T3 tests model audio-related registers and synthetic time/ADC/DAC values, not analogue sound quality.

| Diagnostic | Overlay | Assets | Package | ARM mock cases | App stack depth | Physical-radio test |
|---|---:|---:|---:|---:|---:|---|
| T1 | 764 B | 0 B | 828 B | 13 | 144 B | Passed (user report) |
| T2 | 1,060 B | 0 B | 1,124 B | 22 | 144 B | FM passed; AM/USB untested |
| T3 | 2,280 B | 0 B | 2,344 B | 60 | 2,304 B | FM passed; quiet replay |
| T4 | 820 B | 0 B | 884 B | 21 | 392 B | Passed; detected Slot 2 install and erase |
| T4A | 2,004 B | 0 B | 2,068 B | 59 | 2,752 B | `S3 REC 01/32` confirmed on the user's radio |
| T5 preflight | 2,988 B | 0 B | 3,052 B | 60 | 536 B | ID, status, reads and native `SLOT M` confirmed |
| T5A writer | 4,088 B | 0 B | 4,152 B | 3 | 2,644 B | One FM clip saved on the user's radio |
| T5B player | 2,892 B | 0 B | 2,956 B | 81 | 2,736 B | Replay after power cycle and gain increase confirmed |
| S3 LOUD player | 3,056 B | 0 B | 3,120 B | 20 | 2,728 B | User confirmed noticeably louder playback with LOUD |

Stack depths exclude resident callback frames. Earlier independent builds match byte-for-byte. The LOUD package has no assets and requires SYSINFO only.

## Buffered 4 kHz slot-range recording — 0.1.4-beta.8

Download the [three-app ZIP](dist/0.1.4-beta.8/VfoRecorder4k-install.zip) or [checksums](dist/0.1.4-beta.8/SHA256SUMS). Install **Record**, **Rec. Library**, and **Rec. Clear** together through **UV Studio → Apps** on stock Fusion v7.0.0. These three apps are one workflow. Record creates clips, Rec. Library verifies and plays them, and Rec. Clear removes recorder-owned data so the slots can be reused. Disconnect USB before opening an app, check native **SysInf → SLOT M**, and select the contiguous slot range to replace. Record shows `S1-S1` through `S4-S4` and the ten ranges from `S1-S2` through `S3-S4`. Press **MENU**, release, and press **MENU** at `M OK` to confirm. The confirmed range is erased before recording, sector 0 of every selected slot is preserved, and existing recorder data in the selected range is intentionally replaced.

The 4 kHz trial uses the VRM3 format and packs 48 independently committed chunks into each selected S1–S4 slot. Each chunk stores 4,096 samples in 2 KiB of IMA ADPCM, or **1.024 seconds**. A full slot contains **49.152 seconds of captured audio**. A range records in order from its first slot to its last slot, for example S1–S2 provides up to **98.304 seconds** of captured audio and S1–S4 provides up to **196.608 seconds**. Recording pauses for Flash programming and hardware setup between chunks, so total elapsed recording time is longer and some source audio is lost at each boundary.

Record waits for the first carrier after arming, then captures and saves a 1.024-second chunk. The current RX frequency is shown in the large frequency display and is stored in each chunk. It checks squelch again before each following chunk: when squelch closes, capture pauses, then resumes on the next open carrier while still armed. When a slot reaches 48 chunks, Record reserves the next slot in the selected range and continues. After the final slot is full, it shows `FULL`. Flash-write gaps can lose source audio, so the saved stream is not gapless. Press **UP/DOWN** to choose a range, **MENU** to confirm, **F** to arm or pause, and **EXIT** to return to VFO. Rec. Library uses **UP/DOWN** to select a slot, **MENU** to play, **F** to change gain, and **EXIT** to return. Rec. Clear uses **UP/DOWN** to select a slot, **STAR** to enter clear confirmation, **MENU** to erase after the key is released, and **EXIT** to cancel.

**Rec. Library** selects a slot with **UP/DOWN**. **MENU** plays its committed chunks in order from the beginning; each chunk is loaded and CRC-checked before playback. **F** cycles gain through 1×/2×/4×/LOUD. Between chunks, **MENU** stops and **EXIT** returns to VFO. The Library resets the ADPCM predictor for each independently recorded chunk. The 4 kHz input's anti-alias response and its sound quality have not been measured on hardware.

The new **Rec. Clear** build recognizes both beta.3 VRM1 and new VRM3 slots. Select a slot, press **STAR**, release it, and press **MENU** at the confirmation to erase all recorder data in that slot, or **EXIT** to cancel. Confirm native **SysInf → SLOT M** before clearing. Clearing is a separate installed app because the combined playback and erase build exceeds the stock overlay limit. The VRM3 Record and Library do not read old beta.3 audio; clear a chosen old recorder slot explicitly before reserving it for the new format. This does not migrate recordings.

The beta.8 package passes FAP1/CRC/entry/capability checks for all three apps. The Record image is **4,080 B**, Library **3,736 B**, and Clear **3,488 B**. Record shows the live RX frequency using the large firmware frequency renderer. Record is near the 4,096-byte overlay limit, so its detailed button help remains in this README. Library and Clear show their app names and compact button hints on entry. The focused Record emulator cases for S1, S2, S3 and S4 reservation/erase/first-chunk flows passed. The full 48-chunk emulator run was stopped because it is unusually slow in this environment. The user reported that recording, playback, and clearing work on a physical UV-K1. Multi-slot range rollover was not separately qualified on hardware.

Do not power off during `SAVE` or `CLEARING`. `STOP`/`FAILED` means the operation was refused or failed; exit without automatically retrying. For `SPI!`, `CS!`, `RST!`/`RESET`, or a stuck screen, power off and hold **EXIT alone** while powering on to bypass auto-resume, then report the exact message. No format operation erases the firmware header or another slot.

Physical validation for this project was performed only on a Quansheng UV-K1. UV-K5 V3 and other models have not been tested because no such hardware was available. The firmware family and app API may differ between models even when the app loader appears similar. Treat every other model as unqualified until someone tests it safely.

Record and Rec. Clear perform NOR Flash page-program and sector-erase operations. Repeated recording, replacing a slot range, and clearing slots consume Flash program/erase cycles and may reduce the remaining endurance or service life of the Flash device. Back up the radio before use, avoid unnecessary repeated erase cycles, and never interrupt `SAVE`, `CLEARING`, or a slot-range replacement. Do not use native firmware install, restore, or erase tools on slots containing recordings you want to keep.

The current beta.8 range rollover was not physically qualified. The emulator and package checks cover the binary format and safety boundaries, but they do not replace a radio test. Start with one short recording on an expendable selected slot, then verify it in Rec. Library before testing a multi-slot range.

## Credits and references

This project is built as an app for F4HWN Fusion v7.0.0 and retains the bundled SDK license and notice files. The SDK revision used here is pinned in the build documentation. Thanks to Armel/F4HWN and the contributors credited in [`sdk/NOTICE`](sdk/NOTICE) for the firmware, app ABI, SDK, and tooling that make these overlays possible.

We also thank [dobrishinov/uvk1-kscope](https://github.com/dobrishinov/uvk1-kscope) for useful public work on receive-side audio, browser audio recording, and signal-monitoring workflows for the UV-K1/UV-K5 V3 family. This repository does not claim copied source code or reused components from KScope. The reference was conceptual and helped frame the receive/audio use case. KScope has its own Apache-2.0 license and attribution files.

## License

Apache-2.0; see [LICENSE](LICENSE). The bundled upstream SDK retains its [license](sdk/LICENSE) and [notice](sdk/NOTICE).


The [two-app ZIP](dist/0.1.2-beta.3/VfoRecorder-beta-install.zip) contains Record and Library for stock Fusion v7.0.0. Install the `.app` files through **UV Studio → Apps** and disconnect USB before opening Record.

Verify **SysInf → SLOT M**. At `SEL`, use **UP/DOWN** to choose a surveyed blank slot such as S4. Press **MENU**, verify the destination shown at `M OK`, release the key, and press **MENU** again to confirm. Confirmation can program two reservation pages. At `IDLE`, press **F** to enter `ARM`. Record captures one 0.512-second FM clip per observed carrier. Let squelch close between clips. In Library, **UP/DOWN** selects clips, **MENU** plays, **F** changes gain, and **EXIT** returns to VFO.

- `STOP` indicates Record refused the operation or could not complete it. Press **EXIT**.
- `CS!` indicates the chip-select pin failed to settle. `SPI!` indicates the SPI configuration or idle-state checks failed. `RST!` on Record and `RESET` on Library indicate an unverified NOR state. For these messages or a persistent `SAVE`, power off and hold **EXIT alone** while powering on to skip auto-resume. Report the exact message and preserve the selected slot.

Both apps wait for up to 24 reads of CS input and output agreement on each transition. A delayed CS input reproduced the `SPI!` refusal in the archived beta.2 binary. Beta.3 passed the same case. Exact Thumb tests passed **38 Record / 42 Library cases**. Record and Library use **4,092 B / 3,524 B** of the stock overlay. The user confirmed on a physical radio that Record filled S4 and then S3, and Library played recordings from both slots.

## Continuous FM at 4 kHz

The next recording format, VRM2, assigns one clip per slot. It reserves 4 KiB each for the firmware header and recorder metadata. The remaining 120 KiB fits 245,760 IMA ADPCM samples at 4 kHz, or **61.44 seconds**. The virtual ADC DMA and NOR fixture verified all 480 pages and checked that detected sample gaps prevented commit.

The stock Fusion linker rejects continuous Record at **5,872 B** and the combined playback and erase Library at **5,220 B**, against **4,096 B** per app. Capture timing, peripheral restoration, and the anti-alias response of the 4 kHz input path still need measurements on a radio. The continuous variants remain source builds. Use `make STAGE=loud test-long-record-model test-long-library-model` to reproduce the native tests. `check-long-record-size` and `check-long-library-size` reproduce the stock linker checks.

### VFO Clear 0.1.3-clear.1

The [VFO Clear installer](dist/0.1.3-clear.1/VfoClear-install.zip) adds slot clearing alongside the existing beta.3 Record and Library apps. It clears an entire selected recorder slot, including all seven clips in a full beta.3 slot. The erase range starts after the firmware header sector. The app verifies recorder ownership, the firmware markers, and each erased sector, and erases the recorder metadata sector last.

Install `VfoClear.app` through **UV Studio → Apps** on stock Fusion v7.0.0. Disconnect USB and verify **SysInf → SLOT M**. In **VFO Clear**, select a slot with **UP/DOWN**. Press **\*** and verify the slot shown with `SLOT M? CLEAR`. Release **\***, then press **MENU** to confirm or **EXIT** to cancel. `CLEARED` means the slot is ready for reuse. Keep power connected during `CLEARING`. If clearing is interrupted, check the slot before attempting further writes.

The 3,552 B stock-linked payload passed 36 Thumb emulator cases, including full beta.3 S3/S4 slots, neighboring-slot checks, timeout, and simulated power loss. Physical radio testing of Clear is pending. Run `make STAGE=loud test-long-clear-arm` to reproduce the emulator verification.

## Buffered FM trial 0.1.2-beta.2 (withdrawn)

The user reported `SPI!` when selecting every firmware slot S1–S4. The exact binary uses this message for both the inherited SPI/GPIO/DMA guard and the CS assertion, CS release, or final idle check. The user subsequently confirmed that T5A could still capture and save a clip on that radio, while beta.2 still reported `SPI!` after S3 was cleared. Delayed CS-pad readback reproduces the same `SPI!` refusal in the archived image. The physical failure remains unconfirmed. The original package and checksums are preserved in `withdrawn/0.1.2-beta.2/`. The operating instructions below describe the withdrawn version for audit only.

Verify native **SysInf → SLOT M**. Tune to an FM signal with carrier squelch enabled. In **VFO Record**, select a previously surveyed blank slot with **UP/DOWN**, press **MENU**, and check the displayed slot at `M OK?` before releasing and pressing **MENU** again. Confirmation can program two reservation pages even before recording. At `PAUSE`, press **F** to arm. Record captures one 0.512-second clip per observed carrier, with no capture during saving. Let the squelch close between clips. In **VFO Library**, use **UP/DOWN** to select, **MENU** to play, **F** to change gain, and **EXIT** to return to VFO. Use the separate S3 LOUD for any legacy S3 clip.

- `STOP`: operation refused or failed. Press **EXIT**; do not retry or erase a slot to clear the error.
- `SPI!`: the SPI controller or chip-select state could not be verified. `RESET`: the NOR state could not be verified. In either case the app shows the message through the LCD-only path and deliberately does not return to the firmware's flash journal. Power off, reboot holding **EXIT alone** to skip auto-resume, and report the exact screen. If `SAVE` remains stuck, use the same recovery and do not retry. Avoid powering off during a normal save.

The firmware's slot indicators may still show `EMPTY` for a recorder-owned slot. Do not use firmware install, erase, or restore operations on a slot with recordings you want to keep.

The revision guards the flash clock samples against the SysTick interrupt race and keeps each SPI edge and frame bounded, without the previous aggregate polling cutoff. Exact-binary Thumb tests passed **35 Record / 36 Library cases**, including injected backward clock samples, delayed RXNE, refusal to write on invalid storage and visible fail-stop states. Record and Library are **4,092 B / 3,464 B** respectively and fit the stock overlay. Physical testing reproduced the refusal on every selectable slot. No subsequent writer release has been qualified.

## Buffered FM trial 0.1.2-beta.1 (withdrawn)

Do not install or retry this pair. On the physical radio, Record repeatedly stopped responding at `SAVE` after the confirming MENU press at `M OK?`, including when the user selected different slots. The user subsequently reported that the slot survey still showed all slots blank except S3, which held the previously saved test clip. No new reservation was observed in the survey; this does not identify which check or operation stopped on the hardware. `SAVE` is drawn before the flash survey or either reservation page program. No audio capture is scheduled before the later arming step.

**Recovery:** if the radio tries to resume Record at boot, power on holding **EXIT alone** and release at `Release Keys`. After a normal boot, use **UV Studio → Apps** to remove **VFO Record** (not the firmware-slot tools). Leave the selected firmware slot alone. The existing **T4/T4A** can survey it without programming or erasing it; `EMPTY` in Flash Map is not equivalent to `BLANK 00/32` in T4. A nonblank result does not identify the bytes or authorize erasing them.

Stock overlay sizes: **Record 4,092 B**, **Library 3,456 B**. The exact Thumb payloads passed **32 Record / 30 Library cases** with the earlier mocks. A targeted replay of the archived Record binary subsequently reproduced a permanent `SAVE` screen without any program operation by injecting a stale cycle-clock reading. An active SPI DMA guard likewise reaches a deliberate fail-stop before any write. These are reproduced paths, not a diagnosis of the physical radio. The release contains no fault indicator to distinguish them from a later stop or a hard fault. Both install files rebuilt byte-for-byte. The test target below is for investigation, not installation.

```sh
make STAGE=loud test-short-apps
```

## Earlier stages and continuous prototypes

- T1: Entry, LCD, VFO metadata, keypad, EXIT — passed.
- T2: Squelch, RSSI and live RX audio without recorder flash writes — FM passed.
- T3: Short RAM-only audio capture and playback — FM passed, gain refinement needed.
- T4: Read-only complete slot survey — passed on the user's radio.
- T5 preflight: NOR ID, status, direct/resident read agreement and native **SysInf → SLOT M** confirmed on the user's radio.
- T4A: Read-only recognition of the existing Slot 3 recording — `S3 REC 01/32` confirmed on the user's radio.
- T5A: Manual, program-only save — one FM clip saved successfully on the user's radio.
- T5B: Read-only validation and playback, including selectable gain — the original clip played after a power cycle and the user confirmed it remained available.
- S3 LOUD player: packaged read-only playback with 1×/2×/4×/LOUD shaping — host/emulator checks passed, and the user confirmed LOUD made the original clip noticeably louder on their radio.
- Full Library draft: **not released**. The stock linker accepts its 4,088 B image, and 16 raw Thumb tests pass, including exact PCM for a synthetic four-second S4 clip. The observed 3,216 B of app stack excludes resident calls and interrupts. The resident DMA flash-read callback has no timeout, and the overlay does not poll keys during full validation or within each 512 ms audio segment. Playback has muted gaps between segments. There is no demonstrated physical timing or combined stack bound for this draft, and no installable app is built.
- Continuous Record: **not released on stock Fusion v7.0.0**. An internal Cortex-M0+ size-only link of the software-paced reference controller, capture, NOR transport, store and codec reached **9,176 B**; the stock 4,096 B linker rejected it. The measurement retained otherwise unreachable code and did not enable the writer or produce an `.app`. A separate host-modeled TIM3/ADC DMA design avoids pausing sampling during a flash page operation, but its capture and NOR sizing objects are already 3,586 B and 1,422 B of text respectively, including refusal stubs, before adding the codec, storage policy or UI. These separate measurements are not an integrated DMA link. The DMA path still lacks a qualified target clock, timing and ownership under real IRQ/DMA load, and hardware verification of recovery. The existing read-only S3 LOUD release remains the supported playback deliverable. No new S4 app was distributed; no firmware or recording data was changed.

The original recording prototype is not a supported build. Its v0.1.0 artifacts are under `withdrawn/0.1.0/` for audit, not installation.
