# pipa AOSP 17 `drm_hwcomposer` (`composer3-V5`) — Hardware Writeback & UBWC Fix

This directory provides the source patch and prebuilt binaries for `android.hardware.composer.hwc3-service.drm` (V5) tailored for **Xiaomi Pad 6 (`pipa`, SM8250)** running **Linux 6.18 (`android17-6.18-lts`)**.

## Key Fixes Included in `pipa_drm_hwcomposer_aosp17_wb.patch`
1. **QTI UBWC Support (`BufferInfoMapperMetadata.cpp`)**:
   - Detects QTI UBWC-aligned buffers (`kQtiUbwcAligned = 0x08000000`), sets `DRM_FORMAT_MOD_QCOM_COMPRESSED`, and resets single-plane `offsets[0] = 0` for mainline MSM DPU compatibility (fixes striped display output).
   - Maps `HAL_PIXEL_FORMAT_NV12_ENCODEABLE` (`258` / `0x102`) to `DRM_FORMAT_NV12` when `qdgralloc` returns `fourcc = 0` (fixes `drmModeAddFB2WithModifiers` `-EINVAL` on screen recording writeback buffers).
2. **Multi-Plane Hardware DPU Overlay (`GenericCompositionPlanner.cpp`)**:
   - Multi-plane `DEVICE` overlay composition is enabled (the earlier `layers.size() > 1` forced-CLIENT workaround is removed in `pipa_drm_hwcomposer_aosp17_hdr.patch` now that `dpu_kms` exposes 8 virtual overlay planes and UBWC `offsets[0]` is zeroed), eliminating SurfaceFlinger `RenderEngine` GPU composition during normal UI/scrolling.
3. **Hardware DRM Writeback Virtual Display (`HwcDisplay.cpp`, `DrmAtomicStateManager.cpp`)**:
   - Guards `vsync_worker_`, `flatcon_`, `pipeline_->planner`, and `pipeline_->atomic_commit_sink` for virtual displays.
   - Defers `VIRTUAL-MODE` + `PowerMode::kOn` modeset to the first virtual display frame carrying `WRITEBACK_FB_ID` so MSM DPU accepts `ACTIVE=1` + `MODE_ID` + `WRITEBACK_FB_ID` in a single atomic commit.
   - Keeps `WRITEBACK_OUT_FENCE` asynchronous (no 500ms blocking wait on SurfaceFlinger's main thread), enabling smooth, zero-lag hardware Writeback screen recording.

## Prebuilt Files (`prebuilt/`)
- `vendor.qti.hardware.display.composer-service` -> `/vendor/bin/hw/vendor.qti.hardware.display.composer-service` (SHA-256: `954e7251a9c90535103872514407e665bc7160797daed3b9dc67884012758225`, built standalone from AOSP `android17-release` `87daba89b05f` + `pipa_drm_hwcomposer_aosp17_wb.patch` + `pipa_drm_hwcomposer_aosp17_hdr.patch` using NDK r29 with `-fno-rtti -fno-exceptions`, `_LIBCPP_ABI_NAMESPACE=__1`, and `DT_RUNPATH=/vendor/lib64/hwc3`)
- `android.hardware.graphics.composer3-V5-ndk.so` -> `/vendor/lib64/android.hardware.graphics.composer3-V5-ndk.so`
- `drm_hwcomposer_atom_reporter.so` -> `/vendor/lib64/drm_hwcomposer_atom_reporter.so`

> Note: Ensure your `/vendor/etc/vintf/manifest` declares `android.hardware.graphics.composer3` version `5`.

## Native HDR / No-PQ Patch (`pipa_drm_hwcomposer_aosp17_hdr.patch`)
Apply on top of AOSP `android17-release` (`87daba89b05f`) **after**
`pipa_drm_hwcomposer_aosp17_wb.patch`:
- `vendor.hwc.drm.force_hdr_caps=1`: report `HDR10` + `HLG` input caps
  (`420 / 420 / 0.323` nits) on internal panels without CTA-861 EDID or
  `HDR_OUTPUT_METADATA`.
- `vendor.hwc.drm.disable_hdr_output=1`: keep display output strictly SDR
  (omits `BT2100_PQ`/`HLG` `OutputType::kSystem`), replacing the
  `composer-nopq.elf` binary patch.
- Allow `vendor.hwc.drm.force_p3_support=1` independently of
  `vendor.hwc.drm.enable_color_pipeline`.
- Do not reject non-cursor planes lacking `COLOR_PIPELINE` when
  `enable_color_pipeline=1`.

The compiled binary in `prebuilt/vendor.qti.hardware.display.composer-service`
already includes this patch (with `enable_color_pipeline=0`,
`force_p3_support=1`, `force_hdr_caps=1`, and `disable_hdr_output=1` ready to
enable via props). Once verified on-device, the remaining fake HDR kernel shims
(`9a766c9972d2`, `b82cc0c0f5e8`, `fc29a046f3dc`, and `add354c16d1f` hunk A) can
be dropped.
