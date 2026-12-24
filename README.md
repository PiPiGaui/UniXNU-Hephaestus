# UniXNU-Hephaestus

**联想拯救者 Y700 五代的 macOS 移植** · Lenovo Legion Tab Y700 Gen 5 · TB323FU · SM8850P · Adreno 840

[适配待办清单](devices/baldur/TODO.md) · [R38 至 R45 实测和开发记录](devices/baldur/records/2026-12-24-r38-r39.md) · [适配进度与构建方法](devices/baldur/README.md) · [设备源码](devices/baldur/) · [实机验证记录](devices/baldur/porting.toml) · [独立设备分支](https://github.com/PiPiGaui/UniXNU-Hephaestus/tree/device/baldur) · [UniXNU 框架说明](README.upstream.md)

Hephaestus 取名自希腊神话的锻造之神赫淮斯托斯。项目由 [PiPiGaui](https://github.com/PiPiGaui) 维护。设备配置、固件路径和驱动沿用板名 `baldur`。

## 当前可以做什么

在 16 GiB + 512 GB 测试机上，macOS 27.3 开发版已能进入 3040 × 1904 横屏桌面。系统使用原生多点触屏，支持双指滚动、缩放和三指手势。两个 USB-C 口均已通过同一扩展坞的键鼠和换口测试。

- **显示**　Adreno 840 参与桌面旋转，已在双路 DSI 上验证独立硬件图层的叠加和撤下。R38 开机自动双层试验出现黑屏，R39 调回单层启动后桌面可用。内屏自动分层、独立扫描缓冲和 UBWC 压缩直出仍待验证。
- **外接显示器**　长边口能自动识别 USB-C 直连显示器和扩展坞后的 HDMI 显示器。HDMI 拔插前后 5 个 USB 设备保持在线。R45 日志项的 5 次镜像请求中，1 次在 PG27UCDM 上显示了 60 秒桌面，短边的 5 个 USB 设备保持在线。实际信号为 1080p60。已读到 4K 240 Hz 时序，尚未高刷出图。首次视频同步、扩展桌面和 HDMI 实际出图仍待验证。
- **电源**　电池读数可用。[Hephaestus Thermal](devices/baldur/scripts/HephaestusThermal.mm) 提供 CPU 和 GPU 独立降频起点与开机恢复。内核自带默认策略，已实测 CLI 保存、重启恢复和重置。GPU 策略暂用 CPU 温度源。

## 代码布局

`main` 从 [UniXNU 官方主仓库](https://github.com/UniXNU/UniXNU) 派生，在 `devices/baldur` 内包含完整设备源码。单独使用设备配置时可检出 `device/baldur` 分支。板级代码继承 [buhuisi/UniXNU-baldur](https://github.com/buhuisi/UniXNU-baldur) 的提交历史，感谢上游开发者及 UniXNU 社区。

从本仓库根目录检查设备配置和所选系统版本。

```sh
git submodule update --init --recursive
python3 scripts/porting-record.py check --device devices/baldur
python3 unixnu status --json --os macos-27.3-26C5035r -D devices/baldur
```

**开发中，请先阅读[板级说明](devices/baldur/README.md)。** 测试机的 macOS 布局占用 Android 的 `userdata` 分区。写入可能造成原系统数据丢失。不同固件与机型的布局需要分别确认。此仓库不提供可直接刷入的 macOS 镜像或厂商固件。
