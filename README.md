# UniXNU-baldur

**Lenovo Legion Tab Y700 Gen 5** · TB323FU · `baldur` · macOS 27.3

[简体中文](#简体中文) · [English](#english) · [设备指南](devices/baldur/README.md) · [开发清单](devices/baldur/TODO.md) · [实测记录](devices/baldur/records/) · [硬件档案](devices/baldur/porting.toml)

## 简体中文

UniXNU-baldur 是联想拯救者 Y700 五代的 macOS 实验性移植项目，由 [PiPiGaui](https://github.com/PiPiGaui) 基于 [UniXNU](https://github.com/UniXNU/UniXNU) 开发和维护。设备树、内核配置和驱动使用板名 `baldur`。

当前版本支持横屏桌面、原生多点触控与 USB-C 外接显示。默认启动项支持显示器热插拔，长边接口输出 DisplayPort 信号时，短边接口可同时连接 USB 键盘和鼠标。

> [!IMPORTANT]
> 目前是开发版。下文实测来自一台 **16 GB + 512 GB 的 TB323FU**。这台机器使用单系统布局，macOS 占用 Android 的 `userdata` 分区，写入会清除原有用户数据。仓库只提供源码和构建配置，不分发系统镜像、密钥或厂商固件。

### 硬件与系统配置

| 部件 | 规格与运行配置 |
| --- | --- |
| 平台 | Snapdragon 8 Elite Gen 5 · SM8850P · 6 个 Oryon 核心 + 2 个 Prime 核心 |
| 图形与显示 | Adreno 840 · DPU 13 · 双路 DSI · 横屏 3040 × 1904 |
| 内存与存储 | 16 GB RAM，系统可见约 13 GiB · 512 GB UFS，实测 APFS Data 卷 430 GiB |
| 系统 | macOS 27.3 `26C5035r` · XNU `12377.121.6` · 16 KiB 逻辑页 / 4 KiB 硬件页（`VM16K`） |
| 无线与输入 | WCN7860 · 联咏 NT36536 多点触控 · 双 USB-C |

### 主要适配进展

**最近一次真机验证**　[R164](devices/baldur/records/2026-12-26-r164.md) 已通过全部 8 套主机 ASan/UBSan 校验并经在线双回读 `boot_b` 部署至 Y700（内层 UUID `30ADEF77-07ED-327E-95E2-58870675E572`，VM16K，**NativeMetal V2 + Adreno 840 18 MiB GMEM 全系统上线**，**Iris VPU 4.0 macOS 27.3 `VideoToolbox` 多格式零拷贝硬解全通**）：① `BaldurNativeMetal.bundle`（`11502e95`）开启片上 **18 MiB GMEM**，同机 ABBA 12 模式 0 失配，`rt-panel 3040×1904` **`1.47×` 主机 / `1.52×` GPU**、`4K` **`1.54×/1.59×`**、`textures12-100` **`1.94×` GPU**；② **Iris VPU 4.0 `VideoToolbox` 硬件解码打通**，`video-probe --require-hardware` 连续 4 会话 **240/240 帧 0 错误 0 丢帧**覆盖 **H.264 1080p（`420v`）、HEVC 8-bit 1080p（`420v`）、HEVC 10-bit P010 1080p（`x420`）与 H.264 复测**；③ 补齐 R11 Wi-Fi RX BPF（`tcpdump -Q in` 4/4 ICMP 0 丢包）、R08–R16 蓝牙/音频/相机/DP-DSC 加固，并将黑匣子迁至 `0xAF000000`（`DBI_Dump` NoHob）。

- **Adreno 840 18 MiB GMEM 全系统启用与 Iris VPU 4.0 `VideoToolbox` 零拷贝硬解（240/240 帧，真机全验）**　[R164](devices/baldur/records/2026-12-26-r164.md)（UUID `30ADEF77`, `5b61a14e`）：全系统上线 18 MiB GMEM（`rt-panel 1.47×/1.52×`、`4K 1.54×/1.59×`、`textures12-100 1.94×`，`BALDUR_A840_DISABLE_GMEM` 回退）；打通 macOS 27.3 `kern.vt_paravirt=2` 至 Iris VPU 4.0 HFI Gen2 硬件解码，修复 HEVC `PERSIST`/`H265D_MAX_SLICE`/`codecAlign`，实测 H.264 + HEVC 8-bit + HEVC 10-bit P010 连续 4 会话 **`240/240` 帧 0 错误**；补齐 Wi-Fi RX BPF 并迁移黑匣子至 `0xAF000000`。
- **120 °C 安全温控墙、独立 GPUSS 测温、IPv4 网关 ARP 不断流与电源模式桥接（真机全验）**　[R163](devices/baldur/records/2026-12-26-r163.md)（UUID `677C55F4`, `b340bf6d`）：开放 `55..120 °C` 温控墙与新版 `Hephaestus Thermal.app`，默认开启 `hw.baldur_gpuss_mode=2` 彻底根治 CPU 尖峰误杀 GPU；`CoreMark 8T` 创 **`222,779.17`（`+19.4%`）** 新高，3 轮热压零重启；修复小米路由器 ARP 断流/双 BPF/`en0 Ipkts`/USB 2.5 s 切口风暴；打通 `kern.unixnu_power_mode` 与 `baldur-rotate` `pri=48`，`qos8=initiated` 达 **`5,012.5 / 5,026.7`**。
- **DPU 13 硬件光标（`CursorPlane=1`）零闪烁上线、Edge `qos8=initiated` 反超与物理拔线电池调度验收（真机全验）**　[R162](devices/baldur/records/2026-12-26-r162.md)（UUID `19B0FC3E`, `14a65167`）：发布 `CursorPlane=1`、显式 `dc cvac` PoC 清理、64 跳 `TAILQ_REMOVE` / 64 槽无锁 CAS、`tbPlaneBgOnly` 空操作与 `(0,0)` 自检槽隔离，实机跑通 Layer 1 硬件光标（`presents=592 / latches=592`，跨中缝双 DMA0+DMA1，`l0-partial-rej=0`）；`qos8=initiated` 提至 `5,002.0 / 4,906.6`；实机物理拔线零假冷却秒切离电并稳守 `120 Hz`。
- **电源感知双档调度（插电/PD 旁路 2+6 激进 vs 离电大核保交互 + 小核封顶/保帧率解锁，真机全验）**　[R161](devices/baldur/records/2026-12-26-r161.md)（UUID `4FA132DD`, `f61da6da`）：新增 `BaldurBattery` 电源/旁路导出、动态 Edge 矩阵与 `P→E` `dst_load==0` 保护守卫（`sched_edge_config_verify()` 实机通过）、小核 `65%` 封顶与 FPS-first 自动解锁。插电/旁路与离电双档 `interactive`/`initiated` 均 **`300/300` 稳驻 Prime 大核**，离电纯后台封顶 `2362 MHz`、重载自动解锁 `3629/4608 MHz`、`panel-rate 120.00 Hz` 零掉帧。

- **Iris VPU 4.0 逐比特精确硬解、DPU 13 四层硬翻页、前摄 `GC08A8` 读回与 NativeMetal V2 默认桌面（真机全验）**　[R160](devices/baldur/records/2026-12-26-r160.md) 通过全部 8 套主机消毒器门控并在线双回读部署至 Y700（内层 UUID `2E91570A-B77E-3090-8000-EC4614727D81`）：达成 **Iris VPU 4.0 冷/热双会话逐比特精确 H.264 硬件解码**（`READY+DEC_EXACT`, `crc=1`, 0 故障）；通过 **DPU 13 10 帧 4 层透明硬翻页自检**并彻底消除 R160b 光标闪烁/冻结（`119.96–120.07 Hz`, 200 步光标扫屏零异常）；隔离三轨 **6/6 读回前摄 `GC08A8`（`0x08a8`）**；**NativeMetal V2 + 自适应 GPU IRQ（`mode=2`）** 成为默认桌面，4K 合成器达 **`592.55–599.92 gpu_fps`**（**3.25–3.29×**）、峰值 **`1,705.20 FP32 / 1,690.83 FP16 GFLOPS / 63.06 GB/s`**；默认 **8 核全速调度（`< 95 °C`）** 达 **`4,492.5–4,992.3 Msteps/s`**，消除单核瓶颈；音频、蓝牙 BLE 扫描、Wi-Fi、FairPlay、显示休眠唤醒全通。
- **Apple ID/FairPlay 身份修复、NativeMetal V2 UBWC 6.0 加速与蓝牙协议加固（真机已验）**　[R159](devices/baldur/records/2026-12-26-r159.md)（R159a `33ED66D2` / R159b `8DAB0A95`）新增 `BaldurFairPlayIdentity` 与 `PE_builtin_boot_args` 并获用户实机完成 **Apple ID 登录**（`vmm_hide_hits=1459, fairplay_0x89c_uses=2, aks_refkey=1`），合入 A840 私有 UBWC 6.0 / 直通 `IOSurface` 批量清理、DSC v1.2/FEC 解析与蓝牙协议主机测试 `check-baldur-bt.py`，并完成 PG27UCDM 4K120 零拷贝验证（`flush=453 µs / copy=126 µs / over=0`）与前摄/VPU 4.0 Phase-1 根因定位。
- **Iris VPU 4.0 首次点亮、外屏零拷贝无闪根治、息屏温复位修复与 DP 直切/镜像（真机全验）**　[R158](devices/baldur/records/2026-12-25-r158.md) 通过 8 套主机消毒器与门控并在线双回读部署至 Y700（内层 UUID `F5F75B8B-EDBE-3415-A6FC-D6029C517CCE`）：原地只读 `super/vendor_a` 点亮 **Iris VPU 4.0**（`128 ms` `HFI READY`、`cb=76` 与外屏 `cb=75` 共存）；**外屏 4K120 零拷贝 `mode=2`** 获用户确认彻底无闪烁（`1,492` 翻页 `copy=76 µs`、`dc cvac 290 µs`、0 故障 0 欠载）；息屏 3 轮 `check151 bench` 零重启与 5 轮休眠唤醒全通（唤醒 `1290.34 GFLOPS / 52.01 GB/s / 745.20 4K fps`）；`4K120 ↔ 4K60` 直切、系统镜像、双麦停启与摄像头只读普查全通。
- **WCD9395 双模拟麦克风全双工录音与 ADSP/Wi-Fi 串行化（真机已验）**　[R157](devices/baldur/records/2026-12-25-r157.md) 通过 7 套主机验证并在线双回读部署至 Y700（内层 UUID `397EB112-4637-3A4B-8AB2-404103804B9C`）：首启一次打通 `AMIC1+AMIC4` 双模拟麦（`48,000.0 Hz`、1 kHz 声学回采 `+70.50 dB`、用户确认可用）与 ADSP/Wi-Fi/蓝牙零抢跑冷启（`896 ms`、`acf=74/74`）；外屏 `mode=2` 累计 `5,044` 次零拷贝翻页 `0` 故障 `0` 欠载，但仍存偶发闪帧，保持无闪烁 `mode=1` 转入 R158。
- **16 KiB 逻辑页（`VM16K`）主线、`AW88461` 校准与零拷贝延后回收（真机已验）**　[R156](devices/baldur/records/2026-12-25-r156.md) 通过 7 套主机验证并在线双回读部署至 Y700（内层 UUID `E7F167E1-4641-303B-A182-55002CF953C7`）：落地 `hw.pagesize=16384` 与 13 GiB 内存采纳、CoreMark 8T **`186,599.80`（`+11.4%`）** / 1T **`31,809.15`** 新高、`AW88461` `acf=74/74` 根治音量抽吸，以及外屏 4K120 零拷贝 `latch_us −75%`（`mode=2` 残余极短暂下半屏闪烁与第 1 启偶发 ADSP/WCN 抢跑转入 R157 根治）。
- **DPU 13 `SID 0x0800` 运行时接管与 4K120 硬件零拷贝（真机已验）**　[R155](devices/baldur/records/2026-12-25-r155.md) 通过 6 套主机消毒器（含 TSan）并在线双回读部署至 Y700（内层 UUID `5C77A22E-7057-37A4-9CF3-67371798175E`）：实证运行时 `CB76←CB2` 接管/回滚零故障、`CoreMark 1T 31,796.50` 新高、`5,160` 次 4K120 零拷贝直扫（`copyUs −78.4%`、`120.04 Hz`、`dp_under=0`），并定位 `mode=2` 提前 `relbuf` 闪烁与 `AW88461` `acf=0/0` 音量波动转入 R156 随 16 KiB 逻辑页一并修复。
- **39-bit GPU VA、95 °C 全速温控与 R150 NativeMetal V2 桌面实测（真机已验）**　[R154](devices/baldur/records/2026-12-25-r154.md) 通过 6 套主机消毒器（含 TSan）并在线双回读部署至 Y700（内层 UUID `4DF4E5AF-9E8B-37E2-B949-5B9162A42ED2`）：实证 39-bit GPU VA 单进程 `2.0–3.0 GiB` 零错字零泄漏、`95 °C` 全速温控（`hw.baldur_thermal_limit_c` 运行时 `95→70→95` 可调）、DPU 13 `SID 0x0800` 实时普查与 R150 `full150` NativeMetal V2 桌面（`1507.51 FP32 GFLOPS / 51.68 GB/s`、PG27UCDM 4K120 `120.00 Hz` 零欠载、B 站 `WindowServer 17.3% / WebKit.GPU 2.2%` 零报错）。
- **GPU 按页显存回退、ADSP 错峰与联合调度默认化（真机已验）**　[R153](devices/baldur/records/2026-12-25-r153.md) 通过 6 套主机消毒器（含 TSan）并在线双回读部署至 Y700（内层 UUID `E88F7142-A388-3FD8-9FCC-B8802237E2B9`）：实证 `1.7–1.91 GiB` GPU 显存无错字零泄漏、`check151 bench` `1256.49 FP32 GFLOPS / 49.17 GB/s`、ADSP `wq=0` 与 `vol=86% / att=109`、外屏 4K120 `latch_us` −358 至 −831 µs 及重型网页恢复正常显示；同时定位兼容桌面 `WindowServer` 占 `85–94%` CPU 与默认 `70 °C` 温控墙将 GPU 压在 `1000 MHz`，转入 R154 推进 DPU13 硬件翻页与 NativeMetal 桌面验证。
- **DP AUX / 音频修复与双屏 4K120 实测（真机已验）**　[R152](devices/baldur/records/2026-12-25-r152.md) 修复 SM8850P `DP_AUX_TRANS_CTRL` `GO` 位不自清零导致的 300–550 ms/次卡顿与音频音量双重衰减（`40% → 88%`），明确 TB323FU 3 属性 AVB2 签名约束；实机完成 8 轮双屏 4K120 ABBA/BAAB（TSENS5 ch11 DDR 传感 `65.8–67.7 °C`）、蓝牙首会话、Wi-Fi 0 丢包与 DPU13 Phase-0 寄存器普查，并捕获 `1024 MiB` GPU 显存池耗尽瓶颈。
- **内核稳定性与全外设上机（真机已验）**　[R151](devices/baldur/records/2026-12-25-r151.md) 在 Y700 实机验证 `BaldurBootResetReason` 发布、蓝牙第 1 会话零超时、ADSP AudioReach + 双 AW882xx 外放音乐出声、TSENS5 DDR 传感与触控/手写笔 `displayUUID` 配对；暴露的 DP AUX 与音量问题已由 R152 修正。
- **原生图形独立实测（真机独立进程已验，未替换桌面）**　[R150](devices/baldur/records/2026-12-25-r150.md) 在 Y700 完成 60 进程 ABBA+BAAB 与 `rotate-ab` 实测（全部 0 像素失配、`7,471` 次提交 `issued==retired`）：`shared-rw` **−19.62%**、`layers` **−2.29%**、`rt-private` **−1.50%**（`workerToSchedule −38.1%`）、`nocopy-rw` 退休后直通 IOSurface `dc civac 30 MiB (60/60)`，`textures12`（+1.11%）与 `buffers`（+3.44%）轻微回退如实保留。
- **双屏高负载**　[R148](devices/baldur/records/2026-12-25-r148.md) 两屏均以每秒 120 次为目标移窗。串行与分担缓存维护及复制分别为每秒 85.21 和 85.09 次外屏确认，保留串行。
- **换帧前的负载**　[R147](devices/baldur/records/2026-12-25-r147.md) 在 R145 上完成 12 轮独立测量。双屏高负载下，GPU 请求在上限内和超过上限时都出现了长间隔。
- **分段数据校验**　[R146](devices/baldur/records/2026-12-25-r146.md) 已核对 R145 真机 30 个完整批次的 3,598 个有效间隔。
- **等待下一帧的时间**　[R145](devices/baldur/records/2026-12-25-r145.md) 两屏分别以每秒 60 和 120 次的目标移窗时，系统完成回调平均占 0.020 毫秒，返回后至下一帧校验通过平均 5.53 毫秒。
- **外屏计时校对**　[R144](devices/baldur/records/2026-12-25-r144.md) 用 14 个硬件确认时间点校对复制和释放日志。初始画面也占一次确认，不能按同一编号直接配对。
- **拖窗掉帧定位**　[R143](devices/baldur/records/2026-12-25-r143.md) 在 4K120 八轮测试中，77 个至少跨 2.5 个刷新周期的确认间隔，只有 2 个与记录到的慢移窗通知重合。
- **外屏换帧间隔**　[R142](devices/baldur/records/2026-12-25-r142.md) 在 4K120 两窗同时移动测试中，约 36.7% 的相邻确认间隔达到 12.5 毫秒，掉帧仍待解决。
- **窗口移动计时**　[R141](devices/baldur/records/2026-12-25-r141.md) 在 R140 上配对了 227 次移动通知的经过时间与线程 CPU 时间，尚未复现启动时的长帧。
- **外屏复制协作**　[R140](devices/baldur/records/2026-12-25-r140.md) 双屏同时移窗时，外屏从每秒 85.34 次锁存变为 86.96 次。反序测试差异很小，保留串行默认值。
- **纹理回收测试**　[R139](devices/baldur/records/2026-12-25-r139.md) 构建机按 A840 和 A740 的实际布局分别校验回收与恢复，36 组通过。未修改平板驱动。
- **外屏复查期限**　[R138](devices/baldur/records/2026-12-25-r138.md) 提前到来的锁存和同步通知不再推迟同一帧的 GPU 复查。实测缩短复查间隔没有稳定收益，保留默认值。
- **直接缓冲视图**　[R137](devices/baldur/records/2026-12-25-r137.md) 独立原生测试下，共享视图的编码和总耗时在 12 对中均缩短，6,048 帧像素检查通过。尚未用于系统合成。
- **原生纹理对照**　[R136](devices/baldur/records/2026-12-25-r136.md) 两种原生插件独立测试 6,048 帧，像素一致。共享视图编码有改善，普通纹理出现回退，保留实验开关。
- **双屏实时采样**　[R135](devices/baldur/records/2026-12-25-r135.md) 在 R133 兼容会话连续记录 145 秒。网页测试窗单独运动时外屏每秒锁存 112.08 次，双屏同时运动时为 91.18 次。
- **长边通道恢复**　[R134](devices/baldur/records/2026-12-25-r134.md) 记录 R133 重启后长边与电池的恢复过程。新内核仅在打开通道且未读队列停滞时补发通知。已随 R138 上机，这次正常打开，未触发重试。两次非预期重启仍在排查。
- **双屏送帧**　[R133](devices/baldur/records/2026-12-25-r133.md) 复验 4K120，内屏窗口叠放影响外屏合成。另一次重启后通信通道未就绪，正在排查。
- **网页窗口并发**　[R132](devices/baldur/records/2026-12-25-r132.md) 同尺寸 WebKit 窗口在内屏并发移窗时，外屏每秒锁存从约 111 次降至 98 次。
- **外屏拖动**　[R131](devices/baldur/records/2026-12-25-r131.md) 在 4K120 下实测 Safari 拖窗平均每秒锁存约 81 次，无欠载，仍有明显卡顿。
- **真机验证**　[R130](devices/baldur/records/2026-12-25-r130.md) 独立进程的共享视图单帧中位耗时从 7.19 降至 4.51 毫秒。内屏两路扫描约 120 Hz，八轮快速移窗时整屏换址每秒约 102 至 115 次。
- **主机测试校准**　[R129](devices/baldur/records/2026-12-25-r129.md) R121 的新版对照从创建时就选择 A840。两种负载的 16 帧指令均一致。
- **分层测试**　[R128](devices/baldur/records/2026-12-25-r128.md) 结束采样后单独核对每层未完成的命令，等待时间不计入帧率。独立工具已签名，待真机复测。
- **内屏中断**　[R127](devices/baldur/records/2026-12-25-r127.md) 新周期不沿用旧时间戳，避免把休眠或未监听的间隔计作一帧。仅完成编译和模拟回放。
- **联合候选**　[R126](devices/baldur/records/2026-12-25-r126.md) R125 内核和 R121 插件已完成签名与六版对照。部署结果见 R130。
- **外屏重接**　[R125](devices/baldur/records/2026-12-25-r125.md) 区分同一连接换档与重新接屏，阻止旧帧转入新连接。内核已编译，尚未部署。
- **外屏清队**　[R124](devices/baldur/records/2026-12-25-r124.md) 系统取消待处理帧时同步清理本地状态。128 组同址复用回放通过，待真机验证。
- **联合候选**　[R123](devices/baldur/records/2026-12-25-r123.md) R122 内核和 R121 原生插件已合包。五版共 1,280 块比对通过，尚未部署。
- **双簇频率**　[R122](devices/baldur/records/2026-12-25-r122.md) 修正提前唤醒时的计时，按簇对照固件读回和上次请求。模拟调频决策保持一致，未部署。
- **共享纹理视图**　[R121](devices/baldur/records/2026-12-25-r121.md) 构建机模拟 A840 的共享视图编码用时缩短，8 帧 GPU 命令一致。独立纹理约持平，Y700 尚未实测。
- **分级复制**　[R120](devices/baldur/records/2026-12-25-r120.md) 修正压缩纹理复制第 0 级时同时覆盖后续级别的问题。命令和读回分开验证，尚未部署。
- **零拷贝纹理**　[R119](devices/baldur/records/2026-12-25-r119.md) 修复直接导入的可写纹理在用途未指定时丢失局部写入。构建机回归通过，待真机验证。
- **内屏唤醒**　[R118](devices/baldur/records/2026-12-25-r118.md) 修正扫描等待在唤醒后仍保持停用的问题。内核已编译，尚未部署。
- **纹理复制**　[R117](devices/baldur/records/2026-12-25-r117.md) 新增 BC7 上传、局部复制与下载校验。构建机整块测试通过，A840 非对齐数据待实测。
- **本地候选**　[R116](devices/baldur/records/2026-12-25-r116.md) 采用 R114 内核，保留 R109 的原生插件、启动菜单与回退入口。四版逐块核验通过，尚未部署。

- **桌面**　[原生 Metal 试验](devices/baldur/records/2026-12-24-r60.md)中，WindowServer 和横屏旋转进程都加载了 Adreno 840 的 NativeMetal 插件。日常启动保留旧驱动，便于复测和回退。[R64](devices/baldur/records/2026-12-24-r64.md) 修复了 Safari 测试页上的横条。
- **外屏**　进入桌面后接上 USB-C 显示器，在「系统设置 → 显示器」中调整排列、缩放和刷新率。驱动按 EDID 和当前链路选择可用档位。[4K 120 Hz](devices/baldur/records/2026-12-24-r54.md) 下可用 1920 × 1080 点的 2× HiDPI，实际输出仍为 3840 × 2160。
- **调度**　[R65b](devices/baldur/records/2026-12-24-r65.md) 启用 XNU Edge，交互任务优先调度至两颗 Prime 核心，繁忙时可转至六核簇。高优先级单线程整数测试的吞吐量较 R64 提高约 20%，[R66b 八线程 CoreMark 中位数](devices/baldur/records/2026-12-24-r66.md)仍低于 R64。
- **供电**　[R68b](devices/baldur/records/2026-12-24-r68.md) 加入 PD 快充自动旁路。用 Hephaestus Thermal 1.2 开启后，原装 PPS 充电器实测电池充入电流降到约 0.1 A。拔插和接电重启均能自动恢复。关闭该选项可恢复原充电策略。

<details>
<summary>R69 至 R115 的测试结果和已知限制</summary>

- **原生图形诊断**　[R115](devices/baldur/records/2026-12-25-r115.md) 可单独检查设备发现和名称读取，启动日志可分开保存。已在构建机验证，待平板复测。
- **通用外屏时序**　[R114](devices/baldur/records/2026-12-25-r114.md) 保留原先可用的方案，按通道能力重算传输单元。历史显示器样本的档数未变。内核已编译，未部署。
- **外屏恢复**　[R113](devices/baldur/records/2026-12-25-r113.md) 系统切换超时后仅恢复一次原档，撤销过期请求。24 个场景回放通过，待实机验证。
- **外屏切换**　[R112](devices/baldur/records/2026-12-25-r112.md) 按实际行周期计算高刷双路桌面的重试窗口。内核和模拟回放通过，待实机重复直切。
- **外屏选档**　[R111](devices/baldur/records/2026-12-25-r111.md) 保留实际接通的时序，首档需要四通道时重新初始化。内核已编译，待实测。
- **远程测试**　[R110](devices/baldur/records/2026-12-25-r110.md) 支持检查亮屏与登录状态，按需临时保持唤醒。平板待测。
- **本地候选**　[R109](devices/baldur/records/2026-12-25-r109.md) 组合 R105 内核与 R108 原生插件。已完成签名和载荷对照，尚未在平板上启动。

- **函数缓存**　[R108](devices/baldur/records/2026-12-25-r108.md) 修复着色器副本丢失编译信息。两种编译配置的缓存测试通过。
- **私有纹理布局**　[R107](devices/baldur/records/2026-12-25-r107.md) 分开验证私有渲染目标与共享读回，保留原系统配置。
- **旋转进程退出**　[R106](devices/baldur/records/2026-12-25-r106.md) 增加资源释放和提前退出诊断。构建机回放通过，平板待测。
- **内屏双路扫描**　[R105](devices/baldur/records/2026-12-25-r105.md) 可短时核对两侧地址。未切换主层缓冲，待实测。
- **稀疏任务调频**　[R104](devices/baldur/records/2026-12-25-r104.md) 增加按需复查开关。已编译，尚未实测功耗与帧间隔。
- **拖窗调频测量**　[R103](devices/baldur/records/2026-12-25-r103.md) 复用运动区间首尾读数，分开统计两簇 CPU 读回与 GPU 请求。
- **连续裁剪**　[R102](devices/baldur/records/2026-12-25-r102.md) 仅更新变化的裁剪框。已完成主机命令对照，尚未上机。
- **桌面提交测量**　[R101](devices/baldur/records/2026-12-25-r101.md) 按完成序号关联捕获等待与已生成的命令。已编译，待上机。
- **绘制命令**　[R100](devices/baldur/records/2026-12-25-r100.md) 合并重复的寄存器检查。连续裁剪的构建机测试耗时下降，未部署。
- **外屏重试**　[R99](devices/baldur/records/2026-12-25-r99.md) 核对等待前后的图像来源。候选镜像已签名，尚未上机。
- **原生 GPU 命令生成**　[R98](devices/baldur/records/2026-12-25-r98.md) 按需建立资源引用索引，构建机 240 组输出相同。平板尚未部署。
- **外屏缓存维护**　[R97](devices/baldur/records/2026-12-25-r97.md) 已编译按物理段维护的可选路径，保留默认方式，实际锁存收益待测。
- **图形缓冲区导入**　[R96](devices/baldur/records/2026-12-25-r96.md) 合并连续物理页查询，减少一次页数组分配和复制。内屏末页和碎片化内存已回放，尚未上机。
- **CPU 热点采样**　[R95](devices/baldur/records/2026-12-25-r95.md) 修正热点通道漏读时提前解除限温的问题。两个簇的正常读数决策对照通过，内核尚未部署。
- **主线程与内屏排队**　[R94](devices/baldur/records/2026-12-25-r94.md) 可选诊断能区分捕获等待、提交和合成收尾的重叠时间。仅通过离线验证。
- **内屏等待**　[R93](devices/baldur/records/2026-12-25-r93.md) 日常双屏配置可独立测试中断等待。默认仍轮询，已通过主机回放，未部署。
- **窗口移动**　[R92](devices/baldur/records/2026-12-25-r92.md) 重新分析 4,004 次内屏交换。系统设置在前台时，下次排队前的间隔显著延长。新增分配测量工具尚未部署。
- **着色器编译**　[R91](devices/baldur/records/2026-12-25-r91.md) A840 减少满占用时无法获选的重试。循环与间接参数组编译加快，界面与旋转组没有稳定收益。未部署。
- **GPU 内存分配**　[R90](devices/baldur/records/2026-12-25-r90.md) 常驻池大块清零与其他队列可并行。并发分配与异常回收回放通过，尚未部署。
- **光标分层**　[R89](devices/baldur/records/2026-12-25-r89.md) 修正光标探测后部分副层请求误触主屏状态的问题。离线回放通过，未部署。
- **着色器编译**　[R88](devices/baldur/records/2026-12-25-r88.md) 减少 A840 的重复编译。228 组构建机输出一致，已编译，未部署。
- **启动长帧**　[R87](devices/baldur/records/2026-12-25-r87.md) 可选记录旋转启动的六段耗时。旧真机记录回放与构建机像素验证通过，未部署。
- **内屏时序**　[R86](devices/baldur/records/2026-12-25-r86.md) 修正内屏 120 Hz 对照档的像素时钟描述。构建机回放通过，默认调度和外屏保持原状。
- **内屏扫描**　[R85](devices/baldur/records/2026-12-25-r85.md) 增加双路计数复核，性能工具分别报告扫描率和交换率。已编译并完成构建机回放，未部署。
- **旋转输出诊断**　[R84](devices/baldur/records/2026-12-25-r84.md) 增加测试窗口位置与 Metal 启动阶段检测，已通过构建机验证。真机在原版测试预热期间失去远程响应，原因待查。
- **移窗计时**　[R83](devices/baldur/records/2026-12-25-r83.md) 对齐了应用与内屏回调。35 个完整覆盖的长间隔各有 3 次完成回调，尚不能证明窗口位置同步更新。
- **桌面回归**　[R82](devices/baldur/records/2026-12-25-r82.md) 在七个进程中确认加载 R81 原生插件。Core Image 和 Safari 本地页面回读通过。内屏共享时，系统设置前台仍有移窗长帧，Finder 也出现一次集中降速。
- **原生驱动诊断**　[R81](devices/baldur/records/2026-12-25-r81.md) 在 A840 构建中关闭了会引发队列停顿的硬件分段采样。旧桌面经正常重启恢复，新插件已通过独立进程回归。
- **内屏交换**　[R80](devices/baldur/records/2026-12-25-r80.md) 追踪 2,810 次交换。屏幕共享期间，完成至下一次提交平均间隔为设置 11.83 ms、Finder 4.46 ms。单独启用 GPU 硬件分段计时曾导致卡死，暂勿使用。
- **图形资源复用**　[R79](devices/baldur/records/2026-12-25-r79.md) 在独立进程中将 12 纹理测试的单帧总耗时中位数降低 7.54%。两个较轻场景 P99 略升，该轮桌面使用 R77。
- **移窗长帧**　[R78](devices/baldur/records/2026-12-25-r78.md) 对齐应用事件和旋转时间。屏幕共享时，两轮设置前台测试的 60 次长间隔内均有多次软件交还。窗口移动事件处理仍有延迟，实际显示帧数待测。
- **原生图形性能**　[R77](devices/baldur/records/2026-12-25-r77.md) 已在 WindowServer 和旋转服务启用。对比 R69，两项离屏测试的总耗时中位数缩短 6.3% 和 11.4%。屏幕共享时，系统设置在前台仍会出现移窗长帧。R76 的一次意外重启原因待查。
- **GPU 完成中断**　[R75](devices/baldur/records/2026-12-25-r75.md) 已在 Adreno 840 上验证中断唤醒和切回轮询。离屏旋转耗时下降，复杂桌面移窗仍有长帧。默认保留轮询。
- **桌面合成**　[R74](devices/baldur/records/2026-12-25-r74.md) 用相同轨迹比较不同背景下的内屏移窗。原桌面平均每秒交换 102.86 次，遮住背景窗口后为 119.75 次。复杂桌面仍有掉帧。
- **内屏移窗**　[R72](devices/baldur/records/2026-12-25-r72.md) 在 Adreno 840 原生 Metal 会话中按画面更新节奏调整旋转线程优先级。四轮各 36 秒，内屏平均交换率由 90.33 提高至 92.61 次/秒。HUD 新增旋转耗时均值和 P95。
- **内屏调度**　[R71](devices/baldur/records/2026-12-24-r71.md) 在系统设置前台移窗时，单独提高旋转线程的调度优先级。R71b 由系统服务启动，四轮各 36 秒，内屏交换率均值从 93.39 提高到 96.54 次/秒。该轮保留原调度策略。
- **旋转与缓存**　[R70](devices/baldur/records/2026-12-24-r70.md) 在独立进程中将离屏旋转耗时降低约 9.6%。前台移窗的交换速率尚未显示稳定提升。该轮保留 R69 系统插件。
- **命令编码**　[R69](devices/baldur/records/2026-12-24-r69.md) 将 A840 的寄存器范围检查改为编译期生成的位图索引。270338 项对照结果一致。在设置窗口可见的移窗测试中，每帧后台命令提交阶段的耗时从约 3.8–4.0 ms 降至 1.7–1.9 ms。
</details>

### 高刷新率与窗口移动实测

下表记录外屏锁存或内屏缓冲交换的实测速率。显示器输入刷新率为链路参数，应用渲染帧率需单独测量。跨版本数据仅用于说明各项测试的表现。

| 测试场景 | 实机读数 | 计数方式 |
| --- | ---: | --- |
| [R60](devices/baldur/records/2026-12-24-r60.md) · 4K120 扩展，仅外屏播放测试动画 | 119.99 / 119.92 次/秒 | 外屏锁存，两轮 |
| [R60](devices/baldur/records/2026-12-24-r60.md) · 内外屏同时播放动画 | 108.10 / 108.36 次/秒 | 同上，仅计外屏 |
| [R61 记录](devices/baldur/records/2026-12-24-r61.md) · R60 外屏快速移窗 | 69.40 次/秒 | 外屏锁存，首轮开启窗口阴影 |
| [R68b](devices/baldur/records/2026-12-24-r68.md) · CPU 并发负载，隐藏「登录项」设置窗口 | 118.33 次/秒 | 内屏缓冲交换，小电流维持，GPU 独立温控试验 |
| [R68b](devices/baldur/records/2026-12-24-r68.md) · 再次显示同一设置窗口 | 73.32 次/秒 | 同上，移窗调用 P95 达 10.30 ms |

[R69 同场景对照](devices/baldur/records/2026-12-24-r69.md)采用相同的 CPU 代理温控策略，保持「系统设置 → 通用 → 登录项」可见。单独移窗时，内屏由 R68b 的 78.00 次交换/秒提高到 88.84–89.67 次/秒。并发运行两个 CPU 任务时，由 75.09 提高到 84.50–85.17 次/秒。开机初期仍有长帧，外屏性能尚未复测。

### 硬件支持

| 子系统 | 状态 | 已验证的范围与限制 |
| --- | --- | --- |
| 启动与存储 | 可用 | UFS 上的 APFS 系统可进入桌面。带屏冷启动曾发生 I/O 超时，建议进桌面后再接屏 |
| 内屏与背光 | 可用 | 横屏、GPU 旋转、系统亮度调节。双路扫描计数约 120 Hz，仍需对齐 165 Hz 软件回调 |
| 触控 | 可用 | 实测五指并发，支持滚动、缩放和三指手势。十指和手写笔待测 |
| USB 与 Wi-Fi | 可用 | 两个口分别通过键鼠换口测试，长边 DP 与短边键鼠可共存。Wi-Fi 已用于 SSH 和无线更新 |
| DisplayPort | 可用 | 已验证直连扩展（1440p120、4K60、4K120 2× HiDPI）、`4K120 ↔ 4K60` 无回退直切、macOS 系统镜像与零闪烁 4K120 零拷贝 `mode=2`；16B DSC v1.2/FEC 能力已解析，8-bpc DSC 输出待启 |
| DPU 分层 | 可用（硬件光标+4 层基座） | [R162](devices/baldur/records/2026-12-26-r162.md) 正式发布 `CursorPlane=1` 跑通桌面真实 Layer 1 硬件光标（`presents=592/latches=592`、96.7% 独立快路径、跨中缝双 DMA0+DMA1、零闪烁零拒绝）；[R160](devices/baldur/records/2026-12-26-r160.md) 通过 10 帧 4 层透明硬翻页自检；多应用自动拆层与外屏 4K120 共存待复验 |
| NativeMetal | 可用（默认 + 18 MiB GMEM） | [R164](devices/baldur/records/2026-12-26-r164.md) 全系统上线 Adreno 840 片上 **18 MiB GMEM**（UBWC 6.0 / FastSync / 自适应 GPU 中断 `mode=2`，`rt-panel 1.47×/1.52×`、`4K 1.54×/1.59×`、`textures12-100 1.94×`），4K 合成器 `580–600 fps`、冷机峰值 `1705 FP32 GFLOPS / 63.1 GB/s`，保留 `m2v` 兼容回退 |
| CPU 与温控 | 可用 | **电源感知 6 小 + 2 大双档调度 + 120 °C 硅片安全温控墙 + 独立 GPUSS 测温**（[R161](devices/baldur/records/2026-12-26-r161.md)–[R163](devices/baldur/records/2026-12-26-r163.md)）：`55..120 °C` 运行时可调（默认 `110 °C`），`CoreMark 8T 222,779.17`、`qos8=initiated 5,012.5 / 5,026.7`，打通 `kern.unixnu_power_mode`；离电大核保交互 + 小核封顶 `65%` 且活跃帧自动解锁 `100%`（`120 Hz` `over16_7ms=0`） |
| 电池与 PD | 部分可用 | 可读电量、温度和电流。自动旁路默认关闭，原装 PPS 实测稳定约 0.1 A；电池物理隔离与其他充电器待验 |
| 蓝牙与音频 | 可用 | 蓝牙首会话零超时上线并稳定发现 BLE 设备（R164 按句柄独立记账，外设配对重连待测）；ADSP AudioReach + 双 `AW88461` 扬声器（`acf=74/74`）+ `WCD9395` 双模拟麦（`AMIC1+AMIC4`）全双工与空闲停启已实机验收 |
| 视频、相机与睡眠 | 可用（VPU 硬解已通） | **[R164](devices/baldur/records/2026-12-26-r164.md) Iris VPU 4.0 macOS 27.3 `VideoToolbox` 零拷贝硬解全通（H.264 / HEVC 8-bit / HEVC 10-bit P010 240/240 帧 0 错误）**、前摄 `GC08A8` 隔离轨 6/6 读回（`0x08a8`）、连续显示休眠唤醒与 Apple ID 登录均已实机通过；浏览器长测/VP9/AV1、相机出图与整机深度睡眠待推 |

### 源码导航

| 模块 | 源码与文档 |
| --- | --- |
| 板级配置与固件 | [board.toml](devices/baldur/board.toml) · [内核配置](devices/baldur/configs/) · [固件清单](devices/baldur/proprietary-files.txt) |
| CPU、内屏与外设 | [CPU](devices/baldur/package/BaldurArmCpu/) · [DPU](devices/baldur/package/BaldurDpuDisplay/) · [USB-C、DP 与电池](devices/baldur/package/BaldurUsbDp/) |
| 原生图形与性能 | [NativeMetal 构建](devices/baldur/scripts/build-baldur-native-metal.py) · [Metal 与移窗测试](devices/baldur/scripts/baldur-metal-check.mm) · [温控面板](devices/baldur/scripts/HephaestusThermal.mm) |
| 复测与提交 | [版本记录](devices/baldur/records/) · [移植状态](devices/baldur/porting.toml) · [开发清单](devices/baldur/TODO.md) |

### 从源码开始

`main` 包含 UniXNU 框架和 [devices/baldur](devices/baldur/) 设备目录。仓库默认分支为 [device/baldur](https://github.com/PiPiGaui/UniXNU-baldur/tree/device/baldur)（根目录直接包含 `board.toml` 和 `porting.toml` 以兼容 UniXNU 官网自动收录）。

1. 按 [UniXNU 框架说明](README.upstream.md) 准备环境。使用 Python 3.11 或更高版本，在本仓库根目录检查子模块、适配记录和目标系统。

   ```sh
   git submodule update --init --recursive
   python3 scripts/porting-record.py check --device devices/baldur
   python3 unixnu status --json --os macos-27.3-26C5035r -D devices/baldur
   ```

2. 对照[板级构建指南](devices/baldur/README.md#配置与构建)准备匹配的系统输入、固件和本地平台参数。`board.toml` 还保留了未通过实机启动验证的 iPadOS 配置，构建 macOS 时请显式选定系统。
3. 准备好工具链后，从框架根目录配置并编译内核。

   ```sh
   ./unixnu defconfig baldur_macos_defconfig -D devices/baldur --out out --os macos-27.3-26C5035r
   ./unixnu kernel -D devices/baldur --out out --os macos-27.3-26C5035r -j 12
   ```

内核编译完成后，UEFI、图形插件和启动镜像仍需分别处理。[设备说明](devices/baldur/README.md)还收录了显示诊断、温控和 PD 旁路的用法。

### 致谢

感谢 [UniXNU](https://github.com/UniXNU/UniXNU) 和 [NativeMetal](https://github.com/UniXNU/NativeMetal) 的开发者。本设备分支保留了 [buhuisi 的 baldur 移植](https://github.com/buhuisi/UniXNU-baldur) 的提交历史，部分平台代码来自 [Wuji](https://github.com/K1ym/UniXNU-wuji)。

同平台适配与首页编排参考 [Iceland](https://github.com/zhangxucheng018/UniXNU-iceland)，显示与性能验证参考 [Caihong](https://github.com/breezeczz/UniXNU-caihong) 和 [Sheng](https://github.com/UniXNU/UniXNU-sheng)，充电策略参考 [tb323fu-linux](https://github.com/joonhoekim/tb323fu-linux)。

---

## English

UniXNU-baldur is [PiPiGaui](https://github.com/PiPiGaui)'s experimental [UniXNU](https://github.com/UniXNU/UniXNU) port of macOS 27.3 (`26C5035r`) to the Lenovo Legion Tab Y700 Gen 5. The board name in the source tree is `baldur`.

> [!WARNING]
> The tested TB323FU uses Android’s `userdata` partition for macOS. Installing this single-OS layout erases existing user data. Check your own partition map and back up your device. System images and vendor firmware are not included.

### Test hardware and support

The test unit has a Snapdragon 8 Elite Gen 5 (SM8850P), Adreno 840, DPU 13, 16 GB of RAM and 512 GB of UFS storage. Starting with R156, XNU `12377.121.6` runs 16 KiB logical pages over 4 KiB hardware pages (`VM16K`).

| Subsystem | Verified behavior | Limitations |
| --- | --- | --- |
| Tablet | 3040 × 1904 landscape desktop (`120 Hz`, zero flicker), GPU rotation, brightness, five simultaneous touches, **DPU 13 live `CursorPlane=1` hardware cursor (`592/592` latches, zero rejects)** + 4-layer flip self-test (`10/10`), front `GC08A8` sensor ID (`0x08a8`, 6/6 isolated rails), display sleep/wake | Multi-app automatic plane detachment, camera frame streaming, and full system suspend |
| Connectivity | Wi-Fi (R163 ARP keepalive + gateway probe, 0% loss under load, fixed `en0 Ipkts` & single BPF), SSH, Apple ID login (R159 FairPlay/AKS bridge), USB keyboards/mice on either port (R163 idle mux quiet), Bluetooth cold-boot BLE discovery, ADSP AudioReach + dual AW88461 speakers (`acf=74/74`) + WCD9395 dual analog microphones (`AMIC1+AMIC4`) full-duplex | Bluetooth HID pairing/reconnect, USB-C headset routing |
| Displays | Plug a USB-C monitor into the long edge after login. Direct 1440p120 / 4K60 / 4K120 2× HiDPI extension, direct `4K120 ↔ 4K60` switching without rollback, macOS system mirroring, and flicker-free `mode=2` zero-copy scanout | Booting with display attached; 8-bpc DSC output and dual-4K120 + 4-layer coexistence recheck |
| Graphics & Video | **NativeMetal V2 + 18 MiB GMEM default desktop** ([R164](devices/baldur/records/2026-12-26-r164.md): `rt-panel 1.47×/1.52×`, `4K 1.54×/1.59×`, `textures12-100 1.94×`, `580–600 4K fps`, peak `1705 FP32 GFLOPS / 63.1 GB/s`, `m2v` fallback retained) and **live Iris VPU 4.0 macOS 27.3 `VideoToolbox` zero-copy hardware decode** (`240/240` frames across H.264 / HEVC 8-bit NV12 / HEVC 10-bit P010, 0 errors) | Safari/Bilibili browser soak, default boot auto-enable, VP9/AV1 hardware sessions |
| Power | Power-aware 6E+2P dual-profile scheduling + `55..120 °C` ceiling ([R161](devices/baldur/records/2026-12-26-r161.md)–[R163](devices/baldur/records/2026-12-26-r163.md): `kern.unixnu_power_mode` bridge, `CoreMark 8T 222,779.17` `+19.4%` with 0 resets across 3× sustained `120 °C` runs, `qos8=initiated 5,012.5 AC / 5,026.7 Battery`, live physical unplug `ext=0` `120 Hz` `over16_7ms=0`), `0xAF000000` flight recorder (R164), asleep anti-reset guard, opt-in PD bypass | `0xAF000000` warm-reboot persistence check (R165), full system suspend, third-party chargers |

### Display and charging measurements

**Last device test**　[R164](devices/baldur/records/2026-12-26-r164.md) passes all 8 host ASan/UBSan suites and deploys online via double-readback `boot_b` update on TB323FU (inner UUID `30ADEF77-07ED-327E-95E2-58870675E572`, VM16K, **NativeMetal V2 + 18 MiB GMEM default desktop**): enables **Adreno 840 18 MiB GMEM** system-wide (`BaldurNativeMetal.bundle 11502e95`, ABBA `rt-panel 3040×1904` **`1.47×` host / `1.52×` GPU**, `4K` **`1.54×/1.59×`**, `textures12-100` **`1.94×` GPU**, 0 mismatches across 12 modes); achieves **first live macOS 27.3 `VideoToolbox` zero-copy multi-session hardware decode on Qualcomm Iris VPU 4.0** (`video-probe --require-hardware`: **`240/240` frames, 0 drops, 0 errors** across H.264 1080p `420v`, HEVC 8-bit 1080p `420v`, HEVC 10-bit P010 1080p `x420`, and H.264 repeat); adds R11 Wi-Fi RX BPF (`tcpdump -Q in` `4/4` ICMP), hardens BT/Audio/Camera/DP-DSC paths (R08–R16), and relocates the flight recorder to `0xAF000000` (`DBI_Dump` NoHob, armed for R165 warm-reboot persistence verification).

- [R164](devices/baldur/records/2026-12-26-r164.md) (UUID `30ADEF77`, `5b61a14e`): system-wide Adreno 840 18 MiB GMEM (`1.47×–1.94×` ABBA, 0 mismatches), live Iris VPU 4.0 `VideoToolbox` zero-copy H.264 + HEVC 8-bit + HEVC 10-bit P010 hardware decode (`240/240` frames, 0 errors), R11 Wi-Fi RX BPF (`4/4` ICMP), R08–R16 subsystem hardening, and `0xAF000000` flight recorder relocation.
- [R163](devices/baldur/records/2026-12-26-r163.md) (UUID `677C55F4`, `b340bf6d`): `55..120 °C` thermal ceiling (`CoreMark 8T 222,779.17` `+19.4%`, 3× hot stress 0 resets), default independent GPUSS `TSENS5` (`1200 MHz` even at `104.3 °C` CPU), MiWiFi IPv4 ARP/BPF/Skywalk/DMA fixes (`90/90` `0.0%` loss), `kern.unixnu_power_mode` bridge, `baldur-rotate pri=48`, and new `qos8=initiated` highs (`5,012.5 / 5,026.7`).
- [R162](devices/baldur/records/2026-12-26-r162.md) (UUID `19B0FC3E`, `14a65167`): live DPU 13 `CursorPlane=1` hardware cursor (`592/592` latches, `extra_only=232/240`, `active_pipes=3` across seam, zero rejects/flicker), `qos8=initiated` recovery (`5,002.0 / 4,906.6`), and physical unplug Battery verification (`ext=0`, zero fake PD cooldown, `120 Hz` `over16_7ms=0`).
- [R161](devices/baldur/records/2026-12-26-r161.md) (UUID `4FA132DD`, `f61da6da`): power-aware dual-profile 6E+2P scheduling (`BaldurBattery` power/bypass exports, dynamic Edge matrix with `UI_APP`/`GAME_MODE` Prime preference & `P→E` `dst_load==0` guard, `65%` battery small-core cap with FPS-first `100%` unlock); verified live `300/300` Prime UI pinning, `2362 MHz` pure-BG cap, `3629/4608 MHz` auto-unlock, and `120.00 Hz` Battery vs `119.99 Hz` AC (`over16_7ms=0`).

- [R160](devices/baldur/records/2026-12-26-r160.md) passes all 8 host sanitizer/gate suites and deploys live on TB323FU (inner UUID `2E91570A-B77E-3090-8000-EC4614727D81`): achieves **bit-exact Iris VPU 4.0 H.264 hardware decode** (`READY+DEC_EXACT`, cold & warm, `crc=1`, 0 faults), passes **DPU 13 10-frame 4-layer transparent flip self-test** while curing R160b cursor flicker/freeze (`119.96–120.07 Hz`, 200-step cursor sweep 0 stuck), reads **front camera `GC08A8` `0x08a8` 6/6** on isolated rails, promotes **NativeMetal V2 + adaptive GPU IRQ (`mode=2`)** to default desktop (`592.55–599.92 4K fps`, peak `1,705.20 FP32 / 1,690.83 FP16 GFLOPS / 63.06 GB/s`), enables **8-core full-throttle scheduling (`< 95 °C`)** (`4,492.5–4,992.3 Msteps/s`), and verifies audio, BT, Wi-Fi, FairPlay, and display sleep/wake.
- [R159](devices/baldur/records/2026-12-26-r159.md) (R159a `33ED66D2` / R159b `8DAB0A95`) adds `BaldurFairPlayIdentity` + `PE_builtin_boot_args` (live **Apple ID login** verified: `vmm_hide_hits=1459`, `fairplay_0x89c_uses=2`, `aks_refkey=1`), NativeMetal V2 UBWC 6.0 / direct-IOSurface patches, DP DSC v1.2/FEC parsing, hardened BT protocol + `check-baldur-bt.py`, PG27UCDM 4K120 `mode=2` (`flush=453 µs / copy=126 µs / over=0`), and Camera/VPU Phase-1 diagnostics closed out in R160.
- [R158](devices/baldur/records/2026-12-25-r158.md) passes all 8 host sanitizer/gate suites and deploys live on TB323FU: brings up **Qualcomm Iris VPU 4.0** (`128 ms` HFI `READY` from read-only LUN 0 `super/vendor_a`, `cb=76` coexisting with DPU13 `cb=75`), cures **4K120 zero-copy `mode=2` flicker** (user-confirmed completely stable, `copy=76 µs`, `dc cvac 290 µs`, `1,492` flips `0` faults/underruns), fixes **asleep warm-reset** (`3×` asleep bench 0 resets, 5/5 sleep/wake, awake **`1290.34 GFLOPS / 52.01 GB/s / 745.20 4K fps`**), and verifies direct `4K120 ↔ 4K60` switching, macOS system mirroring, WCD9395 mic restart, and zero-write Camera Phase-0 census.
- [R157](devices/baldur/records/2026-12-25-r157.md) passes 7 host checks and deploys live on TB323FU: brings up full-duplex WCD9395 dual analog mic capture (`AMIC1+AMIC4`, `48,000.0 Hz`, `+70.50 dB` 1 kHz acoustic FFT, user-confirmed OK), serializes ADSP/Wi-Fi cold-boot (`896 ms`, `wq=0`, `acf=74/74`), and hardens `mode=2` zero-copy (`5,044` flips, `0` faults/underruns; occasional flash kept on flicker-free `mode=1` for R158).
- [R156](devices/baldur/records/2026-12-25-r156.md) passes 7 host checks and deploys live on TB323FU: promotes 16 KiB logical pages (`VM16K`, `hw.pagesize=16384`), sets new CoreMark highs (`1T 31,809.15` / `8T 186,599.80` `+11.4%`), fixes `AW88461` volume pumping (`acf=74/74`), and cuts `mode=2` `latch_us` by `−75%` (residual brief lower-half flash and transient boot-1 ADSP/WCN race queued for R157).
- [R155](devices/baldur/records/2026-12-25-r155.md) passes 6 host sanitizer suites (incl. TSan) and deploys live on TB323FU: verifies runtime DPU 13 `SID 0x0800` `CB76<-CB2` takeover/revert, CoreMark 1T `31,796.50` high, `5,160` 4K120 zero-copy flips (`copyUs −78.4%`, `dp_under=0`), and isolates `mode=2` premature `relbuf` flicker plus `AW88461` `acf=0/0` pumping for R156 alongside 16 KiB logical pages.
- [R154](devices/baldur/records/2026-12-25-r154.md) passes 6 host sanitizer suites (incl. TSan) and deploys live on TB323FU: verifies 39-bit GPU VA (`8 GiB/app`, `3.00 GiB` live stress), `< 95 °C` thermal ceiling (`hw.baldur_thermal_limit_c` runtime `95→70→95`), DPU 13 `SID 0x0800` census, and R150 `full150` NativeMetal V2 desktop (`1507.51 FP32 GFLOPS / 51.68 GB/s`, 4K120 `120.00 Hz` `dp_under=0`, smooth Bilibili at `17.3%` WindowServer / `2.2%` WebKit.GPU CPU).
- [R153](devices/baldur/records/2026-12-25-r153.md) passes 6 host sanitizer suites (incl. TSan) and deploys live on TB323FU: verifies `1.7–1.91 GiB` paged GPU VRAM, `check151 bench` (`1256.49 FP32 GFLOPS / 49.17 GB/s`), ADSP `wq=0` cold-boot + `vol=86% / att=109`, segmented `200 µs` DP latch, default joint `7/1/1`, and heavy webpage recovery; isolates remaining compat `WindowServer` CPU (`85–94%`) and `70 °C` thermal `1000 MHz` GPU cap for R154.
- [R152](devices/baldur/records/2026-12-25-r152.md) fixes the R151 DP AUX GO-bit stall and audio volume double-attenuation (`40% → 88%`), documents the TB323FU 3-property AVB2 signing requirement (`2368 B` VBMeta), verifies 8-round dual-4K120 ABBA/BAAB with live TSENS5 ch11 DDR sensing (`65.8–67.7 °C`), Bluetooth cold-boot Session 1, Wi-Fi 0% loss, DPU13 Phase-0 register census, and captures the `1024 MiB` GPU pool bottleneck.
- [R151](devices/baldur/records/2026-12-25-r151.md) verified `BaldurBootResetReason`, Bluetooth cold-boot Session 1 with zero HCI timeouts, audible ADSP AudioReach + dual AW882xx speaker playback, TSENS5 DDR readings, and Touch/Pen `displayUUID` pairing on the tablet; the two live regressions (DP AUX and low speaker volume) were addressed in R152.
- [R150](devices/baldur/records/2026-12-25-r150.md) completed standalone 60-process ABBA+BAAB and `rotate-ab` validation on the tablet (`0` pixel mismatches, `7,471` submits `issued==retired`, desktop unchanged): `shared-rw` **−19.62%**, `layers` **−2.29%**, `rt-private` **−1.50%** (`workerToSchedule −38.1%`), `nocopy-rw` `30.00 MiB` post-fence direct IOSurface `dc civac` (`60/60`); slight regressions on `textures12` (+1.11%) and `buffers` (+3.44%) noted honestly.
- [R148](devices/baldur/records/2026-12-25-r148.md) compared serial and shared cache maintenance and copying at 120 requested moves/s per screen. The driver confirmed 85.21 and 85.09 external flips/s respectively. Serial remains the default.
- [R147](devices/baldur/records/2026-12-25-r147.md) compared the GPU governor and internal display activity before each external flip. Under dual-screen load, long gaps occurred both within and above the GPU request cap.
- [R146](devices/baldur/records/2026-12-25-r146.md) checks delivery markers against active gap totals. The tool verified 3,598 active intervals across 30 complete batches on R145.
- [R145](devices/baldur/records/2026-12-25-r145.md) separates time before, during and after parent completion. With a target of 60 internal and 120 external moves/s, the callback accounted for 0.020 ms on average. Another 5.53 ms elapsed from its return until the next successful validation.
- [R144](devices/baldur/records/2026-12-25-r144.md) aligns desktop copy and release logs with external flip confirmations. The initial scanout counts toward the hardware sequence.
- [R143](devices/baldur/records/2026-12-25-r143.md) found that only 2 of 77 long external confirmation gaps overlapped a recorded slow WindowMoved dispatch. Investigation continues.
- [R142](devices/baldur/records/2026-12-25-r142.md) measured external flip confirmation intervals on R140. With both test windows moving at 4K120 output, 36.7% reached 12.5 ms.
- [R141](devices/baldur/records/2026-12-25-r141.md) pairs AppKit event latency with thread CPU time on the R140 desktop. Startup stalls remain under investigation.
- [R140](devices/baldur/records/2026-12-25-r140.md) measured 85.34 external latches per second with serial copies and 86.96 with parallel copies. The gain nearly disappeared in reverse order. Serial remains the default.
- [R139](devices/baldur/records/2026-12-25-r139.md) checks purge and restore on two simulated GPU families across three builds. No tablet change.
- [R138](devices/baldur/records/2026-12-25-r138.md) preserves external fence retry deadlines across early wakeups. The optional shorter interval showed no consistent gain on the tablet.
- [R137](devices/baldur/records/2026-12-25-r137.md) reduces encoding time for pinned buffer views in isolated A840 tests. System compositor usage is unverified.
- [R136](devices/baldur/records/2026-12-25-r136.md) keeps descriptor snapshots opt-in after 6,048 checked frames showed mixed performance on the tablet.
- [R135](devices/baldur/records/2026-12-25-r135.md) adds live display and GPU snapshots. The R133 compatibility desktop averaged 112.08 external latches per second with WebKit movement alone and 91.18 with concurrent panel movement.
- [R134](devices/baldur/records/2026-12-25-r134.md) replays an unread SoCCP OPEN and retries the notification without duplicating the packet. Deployed in R138. Normal channel opening did not exercise the retry. Two unexpected R133 restarts remain under investigation.
- [R133](devices/baldur/records/2026-12-25-r133.md) measured dual-screen timing at 4K120. A subsequent boot stalled during SoCCP channel setup.
- [R132](devices/baldur/records/2026-12-25-r132.md) compared same-size WebKit and plain windows. Concurrent panel motion reduced external latches from about 111 to 98 per second.
- [R131](devices/baldur/records/2026-12-25-r131.md) measured 81 external latches per second during manual Safari dragging at 4K120. Stutter remains.
- [R130](devices/baldur/records/2026-12-25-r130.md) records R126 on the tablet. Shared-view median time fell from 7.19 to 4.51 ms. Internal screen swaps ranged from 102 to 115 per second.
- [R129](devices/baldur/records/2026-12-25-r129.md) aligns the mock transport and frontend on A840. Sixteen frames matched across the R120 and R121 builds.
- [R128](devices/baldur/records/2026-12-25-r128.md) checks late Metal completions separately from the timed display run. Host tests passed, tablet comparison pending.
- [R127](devices/baldur/records/2026-12-25-r127.md) isolates VBlank intervals across sleep and interrupt gaps. Host replay retained a genuine 50 ms interval. Hardware tests are pending.
- [R126](devices/baldur/records/2026-12-25-r126.md) integrates the R125 kernel with the R121 plugin. Six local images passed payload verification. See R130 for device results.
- [R125](devices/baldur/records/2026-12-25-r125.md) tracks DisplayPort attachments across coalesced events and rejects old frames. Only host replay has been completed.
- [R124](devices/baldur/records/2026-12-25-r124.md) resets pending external swap state when the system cancels the queue. Same-address reuse passed host replay. Device verification is pending.
- [R123](devices/baldur/records/2026-12-25-r123.md) combines the R122 kernel and R121 plugin. All 1,280 blocks across five images passed offline checks. No device update.
- [R122](devices/baldur/records/2026-12-25-r122.md) aligns cluster readbacks with elapsed time and the previous accepted request. Governor decisions matched in 200,000 simulated callbacks.
- [R121](devices/baldur/records/2026-12-25-r121.md) reduces host encoding time in the shared-view test. Eight PM4 frames matched. Device results are pending.
- [R120](devices/baldur/records/2026-12-25-r120.md) bounds linear compressed blits to the requested mip and slice. Host command and M4 data checks passed. Y700 testing is pending.
- [R119](devices/baldur/records/2026-12-25-r119.md) fixes dropped writes to aligned, writable no-copy textures of unspecified usage. Host checks passed. Device testing is pending.
- [R118](devices/baldur/records/2026-12-25-r118.md) restarts panel pacing on wake after repeated missed edges. The kernel passed host replay and awaits device testing.
- [R117](devices/baldur/records/2026-12-25-r117.md) checks BC7 uploads, subregions, downloads and padding. Aligned host cases passed. A840 data verification is pending.
- [R116](devices/baldur/records/2026-12-25-r116.md) uses the R114 kernel with the same native plugin and boot menu as R109. Four images passed offline checks. Device validation is pending.
- [R60](devices/baldur/records/2026-12-24-r60.md) reached **119.99 external scanout updates/s** with one animated window on the 4K120 display. Animating both screens brought the external count to **108.10/s**. [Moving a titled window rapidly](devices/baldur/records/2026-12-24-r61.md) reached **69.40 latches/s** on the first run with shadows. These counters measure display updates. Game FPS must be measured separately.
- [R68b](devices/baldur/records/2026-12-24-r68.md) reduced battery charging current to about **100 mA** on the original PPS adapter. The setting reapplied after a cable reconnect and a controlled restart. Turn off automatic PD bypass in Hephaestus Thermal 1.2 to resume normal charging. Electrical isolation of the battery remains unverified.

<details>
<summary>R69 through R115 tests and limitations</summary>

- [R115](devices/baldur/records/2026-12-25-r115.md) isolates Metal discovery and records startup markers separately. Host tests passed, tablet pending.
- [R114](devices/baldur/records/2026-12-25-r114.md) preserves existing RGB8 plans and considers higher link capacity for the same advertised timing. Built and tested on the host.
- [R113](devices/baldur/records/2026-12-25-r113.md) recovers a timed-out external mode once and rejects obsolete requests. Host tests passed, tablet verification pending.
- [R112](devices/baldur/records/2026-12-25-r112.md) checks the scan position before a delayed split desktop handoff. Built and replayed on the host only.
- [R111](devices/baldur/records/2026-12-25-r111.md) keeps the actual trained timing and checks lane and training capabilities. Kernel built, hardware validation pending.
- [R110](devices/baldur/records/2026-12-25-r110.md) checks desktop availability before remote tests and can prevent idle sleep for a limited time.
- [R109](devices/baldur/records/2026-12-25-r109.md) combines the R105 kernel and R108 graphics plugin. The signed image passed offline comparison and has not booted on the tablet.

- [R108](devices/baldur/records/2026-12-25-r108.md) preserves specialization data on shader copies. Tests passed with and without AIR on the build host.
- [R107](devices/baldur/records/2026-12-25-r107.md) adds an opt-in private BGRA8 tiling experiment and two-pass pixel checks. Device verification is pending.
- [R106](devices/baldur/records/2026-12-25-r106.md) traces rotation service teardown and early exit. Host tests only.
- [R105](devices/baldur/records/2026-12-25-r105.md) checks both panel sources on request. No primary buffer switch has been tested.
- [R104](devices/baldur/records/2026-12-25-r104.md) adds a default-off GPU governor recheck. Kernel built, hardware tests pending.
- [R103](devices/baldur/records/2026-12-25-r103.md) aligns CPU readback and GPU votes with window motion. Host replay only.
- [R102](devices/baldur/records/2026-12-25-r102.md) tests scissor-only changes on the build host. The driver option remains off.
- [R101](devices/baldur/records/2026-12-25-r101.md) links CPU-side work counters to capture waits. Host tests passed. No rollout yet.
- [R100](devices/baldur/records/2026-12-25-r100.md) reduces repeated packet checks. Output matched across three GPU targets in host replay.
- [R99](devices/baldur/records/2026-12-25-r99.md) checks the external source on retry. Host replay and image verification passed. Tablet tests are pending.
- [R98](devices/baldur/records/2026-12-25-r98.md) adds optional A840 relocation indexing on demand. Host output matched in 240 cases. Device testing is pending.
- [R97](devices/baldur/records/2026-12-25-r97.md) Optional external cache maintenance for pinned runs, compiled with host replay only.
- [R96](devices/baldur/records/2026-12-25-r96.md) A840 import runs and page array ownership, compiled and tested on the build host.
- [R95](devices/baldur/records/2026-12-25-r95.md) CPU thermal release on missing hotspot data, compiled and replayed offline.
- [R94](devices/baldur/records/2026-12-25-r94.md) aligns optional WindowServer CPU samples with display queue gaps. Tested offline only.
- [R93](devices/baldur/records/2026-12-25-r93.md) decouples panel IRQ wait tests from the overlay. Polling remains the default. Hardware tests are pending.
- [R92](devices/baldur/records/2026-12-25-r92.md) separates display queue timing in recorded traces and adds GPU allocation counters to the HUD. Device tests are pending.
- [R91](devices/baldur/records/2026-12-25-r91.md) cuts A840 shader retries in selected host workloads. UI and rotation showed no consistent gain. Device testing is pending.
- [R90](devices/baldur/records/2026-12-25-r90.md) allows concurrent submissions during large wired buffer clears. Host tests passed. Hardware timing is pending.
- [R89](devices/baldur/records/2026-12-25-r89.md) fixes primary blank and wake handling for cursor-only updates in host replay. Hardware tests are pending.
- [R88](devices/baldur/records/2026-12-25-r88.md) skips duplicate A840 shader retries. All 228 host comparisons produced identical output. Device tests are pending.
- [R87](devices/baldur/records/2026-12-25-r87.md) adds optional rotation startup timing. Historical replay and host pixel checks passed. Device tests are pending.
- [R86](devices/baldur/records/2026-12-25-r86.md) fixes the internal 120 Hz test profile in host replay. Default scheduling and external EDID are unchanged.
- [R85](devices/baldur/records/2026-12-25-r85.md) rechecks paired DSI counters and reports panel scan rates separately from swaps. Build and host replay passed. Device tests are pending.
- [R84](devices/baldur/records/2026-12-25-r84.md) adds test window tracking and Metal startup diagnostics. Host checks passed. Tablet access stalled during the unmodified baseline test. The cause remains open.
- [R83](devices/baldur/records/2026-12-25-r83.md) matched window timing to internal display callbacks. Each of the 35 fully traced long intervals contained three callbacks. Distinct visible positions still need verification.
- [R82](devices/baldur/records/2026-12-25-r82.md) confirmed the R81 native bundle in seven processes. Core Image and local Safari readbacks passed. Window motion still stalled with System Settings in front and during one Finder run while sharing the internal display.
- [R81](devices/baldur/records/2026-12-25-r81.md) disables hardware pass profiling on A840 following a queue stall. A restart restored the previous desktop. The new bundle passed isolated regression tests.
- [R80](devices/baldur/records/2026-12-25-r80.md) traced 2,810 internal swaps. The average time from retirement to the next submission was 11.83 ms in Settings and 4.46 ms in Finder with screen sharing. Avoid the separate hardware pass profiler after a GPU stall.
- [R79](devices/baldur/records/2026-12-25-r79.md) reduced median host frame time by 7.54% in an isolated twelve-texture test. Two lighter workloads showed slightly higher P99. That round used the R77 desktop.
- [R78](devices/baldur/records/2026-12-25-r78.md) aligned application events with rotation timing. All 60 long intervals during two shared-screen Settings trials included multiple software handoffs. Window movement still stalls. Hardware presentation timing remains unverified.
- [R77](devices/baldur/records/2026-12-25-r77.md) ran in WindowServer and the rotation service. Median wall time fell 6.3% and 11.4% versus R69 in two offscreen tests. Long intervals persist during window movement over active Settings with screen sharing. An unexpected R76 reboot remains under investigation.
- [R75](devices/baldur/records/2026-12-25-r75.md) verified opt-in Adreno 840 fence interrupts and a return to polling. Offscreen rotation took less time, but moving windows on a busy desktop still showed long frames. Polling remains the default.
- [R74](devices/baldur/records/2026-12-25-r74.md) measured 102.86 internal swaps/s with the desktop visible and 119.75 with the same window moving over an opaque background. Frame pacing on a busy desktop remains open.
- [R72](devices/baldur/records/2026-12-25-r72.md) adjusts rotation thread QoS during sustained motion on Adreno 840 NativeMetal V2. Four 36-second window movement runs averaged 90.33 internal swaps/s with inherited QoS and 92.61 with adaptive QoS. The HUD now shows mean and P95 host rotation latency.
- [R71](devices/baldur/records/2026-12-24-r71.md) measured ten stages of internal display delivery. In four 36-second window movement tests under launchd, interactive QoS for the rotation thread raised the mean from 93.39 to 96.54 swaps/s. R71b kept this setting opt-in.
- [R70](devices/baldur/records/2026-12-24-r70.md) reduced offscreen rotation time by 9.6% in a separate process. Window movement showed no consistent throughput improvement. WindowServer remained on R69.
- [R69](devices/baldur/records/2026-12-24-r69.md) reduced CPU time spent encoding A840 commands. Moving a window over System Settings reached 88.84–89.67 internal buffer swaps/s, up from 78.00 on R68b. An initial Safari Canvas 2D readback failed once and passed on subsequent launches.
</details>

### Building and testing

Use the [framework instructions](README.upstream.md) and [board guide](devices/baldur/README.md#配置与构建). Initialize submodules, supply matching local firmware and OS inputs, then run the [configuration and kernel commands](#从源码开始) from the repository root. The standalone [device/baldur branch](https://github.com/PiPiGaui/UniXNU-baldur/tree/device/baldur) contains just the board tree.

[Device configuration](devices/baldur/board.toml) · [Firmware list](devices/baldur/proprietary-files.txt) · [Test notes](devices/baldur/records/) · [Open work](devices/baldur/TODO.md)
