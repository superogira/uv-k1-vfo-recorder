# F4HWN Fusion v8 SDK provenance

These files are copied from the `v8.0.0` release of `armel/uv-k1-k5v3-firmware-custom`, commit `11dae87efcb748a23c468ea14e0f73c09c5c9395`.

| Local file | Upstream file at the pinned commit |
|---|---|
| `app_api.h` | `App/apps/app_api.h` |
| `app_overlay.h` | `App/apps/app_overlay.h` |
| `pack_app.py` | `App/apps/pack_app.py` |
| `app.ld` | `App/apps/fm/app.ld` |
| `mb_flash.h` | `App/driver/mb_flash.h` |
| `LICENSE` | `LICENSE` |
| `NOTICE` | `NOTICE` |

The upstream files retain their copyright and license notices. The linker file comes from the flat Broadcast FM app. Build targets pass the UV-K1 overlay VMA of `0x20000280`. The firmware ABI assertions are compiled by the ARM build. Native tests use a generated copy of `app_api.h` that omits only pointer-size-dependent assertions, with the transformation in `v8/tests/host_sdk.py`.

The SHA256 file in this directory records the copied upstream bytes.

[Upstream v8.0.0 source](https://github.com/armel/uv-k1-k5v3-firmware-custom/tree/11dae87efcb748a23c468ea14e0f73c09c5c9395)
