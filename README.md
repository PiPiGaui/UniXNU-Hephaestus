# UniXNU-baldur · 联想拯救者 Y700 五代

[PiPiGaui](https://github.com/PiPiGaui) 在 [buhuisi/UniXNU-baldur](https://github.com/buhuisi/UniXNU-baldur) 的基础上维护这个设备移植分支，当前重点是让 **macOS 27.3（26C5035r）** 在 TB323FU 上通过 UEFI 启动，并支持触控和 USB 鼠标。

[适配记录](porting.toml) · [主机验证](records/2026-12-23-host.md) · [板级配置](board.toml) · [UniXNU 移植指南](https://unixnu.com/zh/porting/)

> **开发中，暂不适合日常使用。** 早期本地镜像曾显示 macOS 桌面，触控和外接鼠标仍无响应。后续调试版在启动时发生内核崩溃。这些测试使用了本地改动，仍需用公开提交复现桌面。

## 实机进度

测试设备为国行 TB323FU（代号 `baldur`），搭载 SM8850P、Adreno 840v2、16 GiB 内存、512 GB UFS 和 1904 × 3040 双 DSI 屏幕。这台设备的 Android 系统版本为 **ZUXOS 2.0.12.043**。上游[硬件记录](device/host-probe-20261220.txt)和 [GPU 固件哈希](proprietary-files.txt)来自 **2.0.12.088**。

以下为 2026 年 12 月 23 日的实机观察，按启动镜像的 SHA-256 前缀区分版本。

| 本地镜像 | 已观察到的结果 | 仍需定位 |
| --- | --- | --- |
| `b1051d1ff14ed438` | `dpu-scanout=1` 下显示 macOS 桌面，亮灭屏和音量键有响应 | 触摸屏不响应，两个 USB-C 口分别经扩展坞接鼠标均无指针响应 |
| `4be16839ccac55da` | 日志显示 APFS 挂载、`launchd` 启动、SPI19 DMA 初始化、`NT36536 probe rc=0` 和 `DWC3 ready` | 随后发生 panic，`ESR=0x96000010`。当时未记录故障指令地址，无法确定触发源 |
| `9103401debbc2dad` | 回读校验通过，重启后返回 Fastboot，未出现 UniXNU 菜单 | 本轮未进入 XNU，无法据此评估触控和 USB 修改 |

[公开配置](board.toml) 中 macOS 的默认值仍为 `dpu-scanout=2`，该路径的黑屏问题尚未确认修复。桌面画面只能说明显示链路曾经工作。Metal 硬件加速、高刷新率、Wi-Fi、蓝牙、扬声器、麦克风、外接显示和摄像头都需要分别验证。

## 本分支的改动

- [板级驱动接入](https://github.com/PiPiGaui/UniXNU-baldur/commit/b71012ebd61c37d659c229a21488b032869128dc) 将显示、输入、USB 和其他外设模块接入 macOS 构建。各模块的实机状态见 [porting.toml](porting.toml)。
- [XNU 补丁适配](https://github.com/PiPiGaui/UniXNU-baldur/commit/209b400f43464942946276799176976852743a4c) 更新了补丁 0013 在 `kern_exec.c` 中的上下文，以匹配 macOS 补丁顺序。
- [构建与存储调整](https://github.com/PiPiGaui/UniXNU-baldur/commit/4d5d1c84eede23c2b9b778871a1766c41430d6fb) 将 macOS 的目标分区和内核参数统一到 `userdata`，并让内核符号扫描跳过用户态归档。

## 正在排查

| 方向 | 下一步验证 | 代码入口 |
| --- | --- | --- |
| 启动回归 | 固定显示参数，单独切换 USB 主机线程。若再次崩溃，记录 PC、LR、ESR 和 FAR，结合对应内核定位 | [早期控制台](package/BaldurEarlyConsole/) · [XNU 补丁顺序](patches/xnu/core/series) |
| 触控 | 取得 NT36536 原始触点，再跟踪一次点击和拖动是否经 HID 到达桌面 | [SPI19 与触控](package/BaldurTouch/BaldurTouch.cpp) · [HID](package/BaldurTouch/BaldurHidInput.cpp) |
| USB 主机 | 分别检查两个接口的角色切换、供电、设备枚举及鼠标事件 | [DWC3 与 Type-C](package/BaldurUsbDp/BaldurUsb.cpp) · [电源控制](package/BaldurPlatformIpc/BaldurPowerMgr.cpp) |
| 显示与 GPU | 对比两种扫描输出路径，分开验证帧缓冲显示、GPU 命令完成和实际画面呈现 | [GOP](package/BaldurGopDisplay/) · [DPU](package/BaldurDpuDisplay/) · [Adreno 840](package/BaldurA840/) |

## 配置与构建

本仓库使用 UniXNU Format 2。同一份 [board.toml](board.toml) 保留两个系统配置，均基于 [XNU 12377.121.6](unixnu.lock)，CPU 页大小为 4 KiB。

| 系统 | 配置 | 内核配置 | 目标分区 |
| --- | --- | --- | --- |
| macOS 27.3，当前开发重点 | `macos-27.3-26C5035r` | [baldur_macos_defconfig](configs/baldur_macos_defconfig) | `userdata`，单系统布局 |
| iPadOS 27.0.1，仓库默认，未验证实机启动 | `ipados-27.0.1-24A446` | [baldur_ipados27_defconfig](configs/baldur_ipados27_defconfig) | `unixnu`，独立分区 |

**两种布局不能混用。** macOS 目标与 Android 用户数据分区重叠，写入会破坏原数据。分区范围只对应这台测试机的布局，操作前需核对 GPT 并保留完整备份。仓库不分发系统镜像、厂商固件、设备标识或密钥。

### 检查配置

将本仓库与 [UniXNU 框架](https://github.com/UniXNU/UniXNU) 并排检出，框架需包含子模块。以下命令从本仓库根目录运行，使用 Python 3.11 或更新版本。

```sh
python3 tools/ci_audit.py
python3 ../UniXNU/scripts/porting-record.py check --device .
python3 ../UniXNU/unixnu status --json --os macos-27.3-26C5035r -D .
bash scripts/package.sh --dry-run --os macos --gpu-backend m2v --unixnu ../UniXNU --uefi ../uefi-baldur
```

`--dry-run` 只预览命令。通用脚本对 macOS 27 和 iPadOS 27 显示默认标签 `16k`，本板的两个基础 defconfig 均关闭了 `CONFIG_XNU_ARM64_16K_PAGES`，请同时核对解析结果与最终内核配置。

### macOS 打包入口

按 [构建指南](https://unixnu.com/zh/building) 准备工具链、匹配的系统输入和本地平台参数。将 [Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium/tree/08e225dcf92bf954fae48ac6eda3d2d572191d12) 及子模块放在 `../uefi-baldur`。GPU 固件清单见 [proprietary-files.txt](proprietary-files.txt)，触控和音频还需要[本地固件工具](scripts/inject-baldur-firmware.py)列出的输入。固件文件放在 `.cache/firmware/`。

```sh
python3 scripts/stage-baldur-a840-mesa.py --unixnu ../UniXNU
bash scripts/package.sh --os macos --gpu-backend m2v --unixnu ../UniXNU --uefi ../uefi-baldur
```

完整参数、Data 初始化和依赖安装见 [package 工作流](.github/workflows/package.yml)。以上是开发用构建入口，完整打包和真机复现仍需用同一提交重新验证。

### 板级限制

- 不同版本的固件文件、内存映射和分区布局需要单独核对。不能直接用 2.0.12.088 的哈希为 2.0.12.043 的固件文件做验证。
- TLMM 实测基址为 `0x0F100000`。访问厂商设备树中的 `0x0F000000` 可能导致复位。显示时钟开启前不要读取 MDSS `0x09800000`。
- 保留开源 [UEFI 覆盖层](firmware/)，避免引入会关闭屏幕扫描时钟的原厂 DXE。帧缓冲区采用 write-combine 映射。

## 协作与来源

复现问题时，请注明设备型号、固件版本、框架和设备仓库的提交、启动镜像哈希、启动参数及最后一段日志。提交板级改动时，按[设备适配记录规范](https://unixnu.com/zh/porting/records)同步更新对应区域，区分源码实现、主机检查和实机结果。

感谢 [UniXNU](https://github.com/UniXNU/UniXNU) 提供通用框架，也感谢 [buhuisi](https://github.com/buhuisi/UniXNU-baldur) 的 Y700 五代设备仓库和早期移植工作。部分 SM8850 平台与外设代码源自 UniXNU-wuji，沿用原有许可和署名。早期的 [M2](docs/M2-CONTRACT.md)、[M3](docs/M3-CONTRACT.md) 和 [M4](docs/M4-CONTRACT.md) 文档记录了移植各阶段的设计。
