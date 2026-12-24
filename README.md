# UniXNU-Hephaestus

**联想拯救者 Y700 五代的 macOS 移植** · Lenovo Legion Tab Y700 Gen 5 · TB323FU · SM8850P · Adreno 840

[适配进度与构建方法](devices/baldur/README.md) · [设备源码](devices/baldur/) · [实机验证记录](devices/baldur/porting.toml) · [独立设备分支](https://github.com/PiPiGaui/UniXNU-Hephaestus/tree/device/baldur) · [UniXNU 框架说明](README.upstream.md)

Hephaestus 取名自希腊神话的锻造之神赫淮斯托斯。项目由 [PiPiGaui](https://github.com/PiPiGaui) 维护。设备配置、固件路径和驱动沿用板名 `baldur`。

## 当前可以做什么

在 16 GiB + 512 GB 测试机上，macOS 27.3 开发版已能进入 3040 × 1904 横屏桌面。系统使用原生多点触屏，支持双指滚动、缩放和三指手势。两个 USB-C 口均已通过同一扩展坞的键鼠和换口测试。

- **显示**　Adreno 840 参与桌面旋转，已在双路 DSI 上验证独立硬件图层的叠加和撤下。仍需验证系统自动分层、独立扫描缓冲和 UBWC 压缩直出。
- **外接显示器**　长边口已能读取测试显示器的 EDID，仍在调试链路训练。尚无可用的外接桌面。
- **电源**　电池读数可用。[Hephaestus Thermal](devices/baldur/scripts/HephaestusThermal.mm) 提供 CPU 和 GPU 独立降频起点与开机恢复。内核自带默认策略，GPU 独立传感器仍待核对。

## 代码布局

`main` 从 [UniXNU 官方主仓库](https://github.com/UniXNU/UniXNU) 派生，在 `devices/baldur` 内包含完整设备源码。单独使用设备配置时可检出 `device/baldur` 分支。板级代码继承 [buhuisi/UniXNU-baldur](https://github.com/buhuisi/UniXNU-baldur) 的提交历史，感谢上游开发者及 UniXNU 社区。

从本仓库根目录检查设备配置和所选系统版本。

```sh
git submodule update --init --recursive
python3 scripts/porting-record.py check --device devices/baldur
python3 unixnu status --json --os macos-27.3-26C5035r -D devices/baldur
```

**开发中，请先阅读[板级说明](devices/baldur/README.md)。** 测试机的 macOS 布局占用 Android 的 `userdata` 分区。写入可能造成原系统数据丢失。不同固件与机型的布局需要分别确认。此仓库不提供可直接刷入的 macOS 镜像或厂商固件。
