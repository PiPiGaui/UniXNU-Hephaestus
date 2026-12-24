# Hephaestus · 联想拯救者 Y700 五代

[PiPiGaui](https://github.com/PiPiGaui) 维护的 **macOS 27.3（26C5035r）** 实验移植，面向 Lenovo Legion Tab Y700 Gen 5（TB323FU、SM8850P、Adreno 840）。项目名取自希腊神话中的锻造之神。设备树、驱动和构建配置继续使用板名 `baldur`。

[项目首页](https://github.com/PiPiGaui/UniXNU-Hephaestus) · [独立设备分支](https://github.com/PiPiGaui/UniXNU-Hephaestus/tree/device/baldur) · [适配记录](porting.toml) · [板级配置](board.toml) · [实测方法](scripts/baldur-metal-check.mm)

## 实机进度

[查看适配待办和实测数据](TODO.md) · 包括 CPU 调度、GPU、DPU 分层、外屏模式与逐项验收。

[R67 独立测温与供电](records/2026-12-24-r67.md)。Adreno 840 的 11 路传感器已实测。温控面板区分限温时间和实际需求受限时间。独立调节仍在试验。

[R66b 分簇温度与性能回归](records/2026-12-24-r66.md)。八线程 CoreMark 回升到 179930 次/秒，仍低于 R64。实测两路内屏扫描约 120 Hz，软件回调 165 次/秒。

[R65b 双簇调度实测](records/2026-12-24-r65.md)。高优先级单线程固定整数负载约快 20%，默认八线程 CoreMark 中位数下降 6.22%。已恢复 12.98 GiB 可用内存窗口，继续核对多线程回退。

[R64 浏览器修复与开源性能实测](records/2026-12-24-r64.md)。A840 修正分支栈上限后，Safari 的横条测试页恢复。CoreMark 三轮中位数为单线程 31,788、八线程 186,198 次/秒。Metal 负载及交叉校验见记录。尚缺同机 Android 对照。

[R63 索引绘制与横条定位](records/2026-12-24-r63.md)。[Geekbench 7](records/2026-12-24-geekbench7.md) 保留历史记录，已停用。

[R62 原生绘制与提交耗时](records/2026-12-24-r62.md) 修复了测试中遮罩漏绘，系统插件连续 108 帧逐像素检查通过，桌面日历和天气文字恢复完整。Safari、登录画面和连续索引绘制仍需修复。原生路径继续保留为试验项。

[R61 拖窗复现与应用验收](records/2026-12-24-r61.md) 已在实机启动。新增内屏交换、外屏锁存、CPU 均频、GPU 忙时和 HUD。R60 外屏快速移窗约 68–69 次换址/秒，仍需优化。R61 的 Safari 和 Preview 测试图正常，桌面小组件有局部文字异常。

[R60 纯 NativeMetal 与 4K120 扩展桌面](records/2026-12-24-r60.md) 已在真机试验会话验证。仅外屏跑动画时，两轮测到 **119.99 / 119.92 次换址/秒**。内外屏同时跑动画时，外屏为 **108.10 / 108.36 次/秒**。用户确认本轮两屏正常。原生插件仍在试验项，日常默认保留旧驱动。

[R58 和 R59 的原生 Metal 与显示同步](records/2026-12-24-r58-r59.md) 记录系统进程实际加载的插件、内屏旋转、外屏逐帧等待和离屏计时。日常启动仍保留已验证的原驱动。

[R56 和 R57 的日常启动与更新](records/2026-12-24-r56-r57.md) 将多点触控保留在日常桌面。接上显示器后系统自动检测，拔下时移除外屏。USB 线可用于进入原厂 Fastboot，启动镜像通过受限的 Wi-Fi 通道更新。原生 Metal 为独立试验项，参见 [同机离屏读回和计时](records/2026-12-24-r55.md)。

[R54 的外屏扩展测试](records/2026-12-24-r54.md) 已确认 3840 × 2160、120 Hz 的 2× HiDPI。在该模式下测到约 94–96 次换址/秒，输入频率和实际画面更新速度仍有差距。

### 历史验证

[R47 外屏与 USB 联调](records/2026-12-24-r47.md) 保留两项菜单和单层启动。正常项已实测跨双路 DSI 的第二层交替换址，首次锁存和 9 次换址均成功。日志项已实测 1080p60、1440p60 和 1080p120 桌面镜像。显示器确认 120 Hz，动态内容尚未持续跑满 120 帧/秒。该版每轮需手动触发，限时 60 秒。重连后有一次等待消隐超时，重试成功。

[R46 开发与验证](records/2026-12-24-r46.md) 包括外屏交接、1080p120 和 1440p60 试验、GPU 缩放、双路分层与调频。R45 上的 Adreno 840 已通过新客户端离屏像素检查。R46 在 PG27UCDM 上依次输出 1440p60 和 1080p120 棋盘，均能保持接收端同步。三档共 7 次切至 DPU 均未等到同步。桌面镜像最近成功于 R45。短边先接好键鼠再接显示器，反序接入仍有选口问题。

[R38 至 R45 实测与开发记录](records/2026-12-24-r38-r39.md) 包括两版启动镜像的校验值、温控保存与恢复、内屏黑屏对照、长帧和 HDMI 热插拔。

测试机为国行 16 GiB + 512 GB 版本，出厂系统记录为 ZUXOS 2.0.12.043。上游[硬件记录](device/host-probe-20261220.txt)和 [GPU 固件哈希](proprietary-files.txt)来自 2.0.12.088。以下结果来自开发机本地构建，不保证直接使用公开仓库和其他固件版本可以复现。

| 部分 | 已经验证 | 仍需处理 |
| --- | --- | --- |
| 桌面和输入 | R35 横屏 3040 × 1904，2× 缩放，原生多点触屏，双指缩放、滚动、三指手势 | 继续测更多应用的触控行为 |
| 图形与显示 | R34 双路 DSI 上的独立 DMA 层跨中线叠加与撤层均成功两次。R35 两段各 600 次交换均用时 5 秒 | 应用自动拆层尚未观测到。横屏仍需 GPU 旋转。压缩直出尚未验证 |
| GPU 同步 | 13500 次提交收到 13499 份写入清单，其中 13479 份通过完整性检查 | 留有 WindowServer 长帧，写入采样只用于观测 |
| 接口与电源 | 两个 USB-C 口分别通过扩展坞键鼠及换口测试。Wi-Fi、亮度和电池读数可用。R47 在 PG27UCDM 上确认 1440p60 桌面和 1080p120 输入，5 个 USB 设备保持在线 | 首次出图不稳定，常用项仅探测显示器。蓝牙仍有通信超时 |
| 内存与存储 | macOS 报告约 13 GiB，测试机 Data 卷 430 GiB | 固件和设备保留区不能分配给应用。分区边界因设备而异 |

### USB-C 与外屏

R57 日常桌面和日志项共用 `usb=2 dp=2 tb-tpg=2 dpu-overlay=1`，仅在长边口检测到 DP 连接后开启外屏。USB 2.0 主机负责键鼠。收到有效的 HPD 后，驱动核对 PHY 状态，再读取显示器的 EDID 和接收端能力。带 HDMI 的扩展坞可以同时提供 USB 设备和视频转接，拔掉 HDMI 时只清理显示器信息。R38 在长边口同时识别了 PD2706 的 USB 2.0 Hub 和 4K60 模式，断开后已清除 EDID。R39 通过同一只扩展坞读取了 HDMI 显示器的 1440 × 900 模式，插入 HDMI 后键鼠仍可操作，拔出后 5 个 USB 设备的编号不变。两个物理口同时传输 USB 数据仍待验证。

在 macOS 中核对热插拔代次和显示器状态。

```sh
ioreg -r -n IOResources -d 1 -l | grep -E 'BaldurDP(State|Generation|BaseEDID)|BaldurSoCCPPan'
```

`edid-valid` 只表示读到了显示器信息。R40 日志项按引脚和接收端能力选择两通道或四通道 HBR2，在确认支持 1080p60 后尝试发送 30 秒棋盘图。R40 至 R43 的日志项停用 USB 键鼠。R44 的共存实验仅在日志项使用 `usb=2 dp=2 tb-tpg=2`。

R40 直连实测中，两台显示器在正反两个方向都能锁住前两条通道。PG27UCDM 的第 3 条没有锁定，PD2706 两次首轮都短暂锁住四条，发图约 0.2 秒后全部失锁，重训时只有前两条锁住。两台都没有可见图案。R41 测试项对具备四通道 HBR2 能力的直连屏按 HBR2 ×4、HBR ×4、HBR2 ×2 的顺序尝试，传送的测试图保持 1920 × 1080、60 Hz。扩展坞保持两通道。仅在该日志项内，连接保持且上轮结束后，可对现有的 `baldur-metal-check` 诊断程序传入 `dp-pattern` 重新触发，无需重新插线。退出码 0 只代表工作线程已接收请求。

**R41 在 PD2706 和 PG27UCDM 上都显示了棋盘图。** HBR2 双通道下，两台显示器各测 30 秒，共 18 次接收端采样全部锁定。图案由 DP 控制器生成。R42 日志项优先使用这个档位，增加 `dp-scanout` 选项来验证 DPU 能否交替显示两张写入内存的 Y700 色卡。常用项继续保留键鼠和显示器识别。详见[测试步骤及观测条件](records/2026-12-24-r38-r39.md#r42-独立的外屏扫描实验)。

R42 在 PG27UCDM 上显示了独立 DPU 色卡，9 次换址成功，关闭外屏时最后一次刷新仍未完成。R43 日志项第二次尝试时，PG27UCDM 显示了锁屏镜像，60 秒内完成 934 次换帧，两次退出都已完成刷新并还原。该接口能读出 4K 240 Hz 时序，实测信号为 1080p60。R44 日志项同时保留了短边的 5 个 USB 设备和长边的外屏测试图。旧版缓冲区检查拒绝切至镜像，R45 修改后，五次镜像尝试有一次显示了解锁后的桌面，持续 60 秒完成 1647 次翻页。稳定接入和持续出图仍待解决。显示器模式表、带宽估算和实测出图分开记录。详见[适配待办](TODO.md)。

### 显示诊断

**R38 的 `dpu-overlay=3` 试验曾两次出现内屏黑屏，包含一次未接外设的启动。R39 将常用项调回 `dpu-overlay=2`，默认单层。** 模式 3 仅供排查。在显示服务注册前，驱动先试挂并撤下跨双路 DSI 的透明图层，确认硬件状态恢复后才公布双层能力。只有观测到真实的独立提交，才能确认系统使用了第二层。日志项保留单层。参考 [iDroid 的独立光标更新处理](https://github.com/tiann/iDroid/commit/67c0fa516d5b725977e644e70aba8aec89af78bb) 和 [Linux DPU13 的当前扫描地址定义](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/msm/disp/dpu1/dpu_hw_sspp_v13.c#L57-L67)。

在 GPU 日志中，`source_offer/writer/tail` 记录首次观测到的旋转请求编号、最近的候选写入序号和当时的队尾。三处物理页采样只用于关联事件，不能证明两个缓冲区完全独立。频率字段是请求值。

### Hephaestus Thermal

新内核提供独立的 CPU、GPU 第一档温度设置，范围 55–73 °C。没有安装客户端或保存过策略时，内核使用 70、76、82 °C 三档，降温 3 °C 解除对应档位。后两档和硬件保护常驻。日常默认按 CPU 最高温调节 GPU 上限。R67 可临时观察 GPU 热点或试验独立温控。面板 1.1 只读已有缓存，会标明温度来源。

在构建 Mac 上执行下列命令，将生成的应用拷贝到平板 `/Applications/Hephaestus Thermal.app`。需要带温控接口的内核，R35 及更早版本无法使用此控制面板。

```sh
sh scripts/build-hephaestus-thermal.sh "$PWD/out"
```

R38 已实测命令行保存 68/69 °C，重启后两值自动恢复，重置后回到 70/70 °C。实测时 GPU 策略参考 CPU 最高温。

在应用中调节两条滑杆并点「保存」。首次或再次保存时 macOS 会要求管理员授权。应用立即回读两项生效值，把启动参数写入 `/Library/LaunchDaemons/io.github.pipigaui.hephaestus.thermal.plist`。开机时只运行一次恢复命令。退出窗口不影响控制，移动或删除应用前请点「恢复默认」移除开机配置。命令行也可操作。

```sh
tool="/Applications/Hephaestus Thermal.app/Contents/MacOS/HephaestusThermal"
"$tool" status
sudo "$tool" set 68 70
sudo "$tool" reset
```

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
