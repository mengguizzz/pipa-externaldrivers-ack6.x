# pipa-externaldrivers-ack6.x (`ack6.18`)

Xiaomi Pad 6 (`pipa`, SM8250) 配套 `android17-6.18-lts` 主线化内核的外部驱动与用户态 HAL 组件仓库。

---

## 包含的驱动与组件

| 目录 | 说明 |
| :--- | :--- |
| **`composer/`** | AOSP 17 `external/drm_hwcomposer`（`composer3-V5`）补丁与预编译二进制：适配主线 MSM DPU DRM、支持硬件 Writeback 录屏与同分辨率刷新率 `configGroup` 归组 |
| **`camera/`** | 高通树外相机内核驱动（`camera.ko`，编译需带 `CONFIG_ARCH_KONA=y`） |
| **`v4l2_codec2/`** | 适配主线 `venus` 的 V4L2 Codec2 硬件视频编解码组件（含上游 HDR10 WIP 代码） |
| **`tcp_elastic_fec/`** | 树外 Linux TCP 拥塞控制与单端时间分集 Repetition-FEC 模块（`tcp_elastic_fec.ko`，原作者：`阿菌•未霜 / Mandi-Sa`） |

---

## 已知未解决 Issues

1. **动态切换刷新率闪屏（Seamless Commit 回退 Full Modeset）**
   - 在 60 / 90 / 120 / 144Hz 之间动态切换时，`drm_hwcomposer` 的无感提交（seamless atomic commit）被内核返回 `-EINVAL`，被迫回退为 full modeset，导致切刷新率以及开机动画阶段出现多次黑屏闪烁。
2. **硬件 Writeback 录屏闪烁**
   - 虚拟屏硬件 Writeback 录屏已可正常录制且不再触发软重启，但在切换应用/动画过渡时仍存在画面闪烁问题。
3. **`v4l2_codec2` HDR10 支持（WIP）**
   - 上游 HDR10 分支在实机测试中 `c2.v4l2.hevc.decoder` 的 `createInterface` 阶段失败，目前 `vendor` 中暂使用稳定版 4K HEVC 10-bit 解码库。
