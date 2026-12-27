# pipa AOSP 17 `drm_hwcomposer` (`composer3-V5`) — Hardware Writeback & UBWC Fix

This directory provides the source patch and prebuilt binaries for `android.hardware.composer.hwc3-service.drm` (V5) tailored for **Xiaomi Pad 6 (`pipa`, SM8250)** running **Linux 6.18 (`android17-6.18-lts`)**.

## Key Fixes Included in `pipa_drm_hwcomposer_aosp17_wb.patch`
1. **QTI UBWC Support (`BufferInfoMapperMetadata.cpp`)**:
   - Detects QTI UBWC-aligned buffers (`kQtiUbwcAligned = 0x08000000`), sets `DRM_FORMAT_MOD_QCOM_COMPRESSED`, and resets single-plane `offsets[0] = 0` for mainline MSM DPU compatibility (fixes striped display output).
   - Maps `HAL_PIXEL_FORMAT_NV12_ENCODEABLE` (`258` / `0x102`) to `DRM_FORMAT_NV12` when `qdgralloc` returns `fourcc = 0` (fixes `drmModeAddFB2WithModifiers` `-EINVAL` on screen recording writeback buffers).
2. **Multi-Plane UBWC Ghosting Fix (`GenericCompositionPlanner.cpp`)**:
   - Falls back to client composition when `layers.size() > 1` to avoid multi-plane UBWC overlay ghosting/flicker.
3. **Hardware DRM Writeback Virtual Display (`HwcDisplay.cpp`, `DrmAtomicStateManager.cpp`)**:
   - Guards `vsync_worker_`, `flatcon_`, `pipeline_->planner`, and `pipeline_->atomic_commit_sink` for virtual displays.
   - Defers `VIRTUAL-MODE` + `PowerMode::kOn` modeset to the first virtual display frame carrying `WRITEBACK_FB_ID` so MSM DPU accepts `ACTIVE=1` + `MODE_ID` + `WRITEBACK_FB_ID` in a single atomic commit.
   - Keeps `WRITEBACK_OUT_FENCE` asynchronous (no 500ms blocking wait on SurfaceFlinger's main thread), enabling smooth, zero-lag hardware Writeback screen recording.

## Prebuilt Files (`prebuilt/`)
- `vendor.qti.hardware.display.composer-service` -> `/vendor/bin/hw/vendor.qti.hardware.display.composer-service` (SHA-256: `fe3739292e82d46b6132a927df5cc8b470574da43041c523b887b79fcf4837f3`)
- `android.hardware.graphics.composer3-V5-ndk.so` -> `/vendor/lib64/android.hardware.graphics.composer3-V5-ndk.so`
- `drm_hwcomposer_atom_reporter.so` -> `/vendor/lib64/drm_hwcomposer_atom_reporter.so`

> Note: Ensure your `/vendor/etc/vintf/manifest` declares `android.hardware.graphics.composer3` version `5`.
