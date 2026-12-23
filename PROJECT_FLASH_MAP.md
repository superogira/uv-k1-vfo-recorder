# External Flash Map and App-Pool Recorder Notes

Source of the firmware map

- F4HWN firmware source `App/driver/mb_flash.h`
- F4HWN overlay source `App/apps/app_overlay.h`
- Repository https://github.com/armel/uv-k1-k5v3-firmware-custom

The detailed map below is for **F4HWN v8.0.0**, pinned to commit `11dae87efcb748a23c468ea14e0f73c09c5c9395`. Earlier exploration read the moving `main` branch while the radio was still on v7. This version distinction corrects that earlier description.

The v7 SDK bundled under `sdk/` defines 64 fixed app slots of 8 KiB at `0x102000–0x181FFF`, header version 1. The v8 SDK under `v8/sdk/` defines 96 app header slots and a 192-page allocator, header version 2. The 64-slot limit observed on v7 matches its firmware.

## External PY25Q16 map

- `0x000000-0x00FFFF` config bank 0, 64 KiB
- `0x010000` calibration record, 512 B
- `0x011000-0x011FFF` boot logo
- `0x012000-0x016FFF` unnamed gap in the upstream map
- `0x017000-0x017FFF` AirCopy transaction workspace
- `0x018000-0x01FFFF` RX/TX log
- `0x020000-0x03FFFF` firmware Slot 0 backup, 128 KiB
- `0x040000-0x05FFFF` firmware Slot 1 / S1
- `0x060000-0x07FFFF` firmware Slot 2 / S2
- `0x080000-0x09FFFF` firmware Slot 3 / S3
- `0x0A0000-0x0BFFFF` firmware Slot 4 / S4
- `0x0C0000-0x0FFFFF` config banks 1-4, 64 KiB each
- `0x100000-0x100FFF` multiboot state A
- `0x101000-0x101FFF` multiboot state B
- `0x102000-0x181FFF` app-pool low region, pages 0-127
- `0x182000-0x187FFF` explicitly free 24 KiB
- `0x188000-0x189FFF` APRS RX log, 8 KiB
- `0x18A000-0x1C9FFF` app-pool high region, pages 128-191
- `0x1CA000-0x1DDFFF` firmware assets, five 16 KiB zones (80 KiB total)
- `0x1DA000-0x1DDFFF` is the fifth asset zone, belonging to firmware S4
- `0x1DE000-0x1FFFFF` Sonic 4K interoperability reserve, 136 KiB

## App pool

The upstream source defines 192 app-pool pages of 4 KiB, or 768 KiB total. App header slots are pages 0-95, so the source-defined maximum is 96 app entries. The low region has pages 0-127. The high region has pages 128-191 and is also part of the pooled app page map. App code, assets, and log pages can be assigned by UV Studio or host tooling from the pool. The high region is not a dedicated empty recorder area.

The currently installed app count shown by a particular UV Studio build may be lower than the firmware source limit. That would be a host/UI limit or build-specific behavior, not evidence that the high region is unused.

## Recorder decision

Do not make the current Record app write directly to `0x18A000-0x1C9FFF`. It could overwrite another app's code, assets, log, or a page assigned by a later install. A running app can also damage its own stored app pages, causing a failure on the next launch.

For v8, installation can allocate an app's own writable log using `--log-sectors` and API 5 `rec_log`. Logs are per-app, up to 15 sectors, and erased on reinstall. A shared high-region recorder needs ownership integrated with the allocator and access rules shared by Record, Library and Clear. `flash_ctl` supplies physical access and sector flags but does not reserve pages against future app installations. The first v8 port therefore uses VRM3 in S1–S4 through `flash_ctl`; the v7 line retains its original transport.

The explicitly free `0x182000-0x187FFF` area is 24 KiB. The v8.0.0 source additionally leaves `0x012000-0x016FFF` (20 KiB) without a named owner in this map. These two disjoint ranges total 44 KiB. Any use needs a version-pinned storage contract and new geometry. The area `0x017000-0x017FFF` is the AirCopy scratch sector and is marked PRESERVE by v8 flash_ctl. The area `0x1DA000-0x1DDFFF` is the S4 firmware asset zone.

## Linked flash-map reference checked 2026-12-23

The user supplied `armel/armel.github.io`, branch `feature_update_k10pro`, directory `flash-map`. The `flash-map.js` revision examined is `d30bbfc0cbabd1757f7f1606a546079349db76b0`. It is an allocation visualization built from constants, with separate K1/K5 and K10 maps. It does not measure installed apps or free pages on a connected radio.

The web map labels `0x012000-0x017FFF` and `0x182000-0x187FFF` as two unallocated 24 KiB areas, 48 KiB total. This conflicts with pinned firmware v8.0.0 at `0x017000`, explicitly the preserved AirCopy workspace. Use the installed firmware's pinned definitions and flags when deciding writable bounds. The map also calls its K1 layout v7 while showing pooled apps and APRS storage. The local v7 header has fixed app slots, so do not infer version compatibility from that label.

Its firmware-asset rows resolve an earlier arithmetic error in this note. Five 16 KiB zones beginning at `0x1CA000` end at `0x1DDFFF`, not `0x1D9FFF`. The final zone is S4 assets.

The unified Recorder app can use installer-allocated `rec_log` storage through API 5. This is a better candidate than hard-coded high-pool addresses for a future S1-S4-independent mode. v8 allows 1-15 log sectors (up to 60 KiB raw), with records up to 252 bytes plus per-record and per-sector overhead. It is a circular log and is erased by app reinstall/update. Audio needs fragmentation, sequencing and recovery logic, and full/wrap behavior must be explicit. The current paged app occupies four pool pages. Adding 15 log pages would occupy 19 pages, 76 KiB total, within the 64 mapped-page limit. `flash_ctl` protects the running app's allocated pages against raw writes, so app-owned logs must use `rec_log`.

References

- https://github.com/armel/armel.github.io/blob/d30bbfc0cbabd1757f7f1606a546079349db76b0/flash-map/flash-map.js
- https://github.com/armel/uv-k1-k5v3-firmware-custom/blob/v8.0.0/App/driver/mb_flash.h
- https://github.com/armel/uv-k1-k5v3-firmware-custom/blob/v8.0.0/App/apps/app_api.h
- https://github.com/armel/uv-k1-k5v3-firmware-custom/blob/v8.0.0/App/apps/app_overlay.c
