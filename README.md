# UniXNU-baldur

**联想拯救者 Y700 五代（TB323FU / `baldur`，SM8850P）的 UniXNU Format 2 设备仓库。**

## 定位与免责声明

- **这是技术研究与 bring-up 记录，不是刷机教程。** 仓库面向参与 UniXNU 移植的开发者和自动化 Agent；不提供逐步刷机指引，也不承诺任何可用性。
- **当前不可日常使用。** P0 只完成设备仓库骨架与构建配置：`unixnu status` / `defconfig` 解析通过，首次 CI 打包进行中，**尚无任何经实机验证的 iPadOS 27 或 macOS 镜像**。触控、GPU 桌面、音频、Wi-Fi/蓝牙、电源管理等仍为 P1–P4 待办；iPadOS 27 没有软件渲染兜底，桌面点亮依赖尚未验证的 GPU 链路。
- **不包含、不提供 Apple 固件或系统镜像。** 本仓不含任何 Apple 二进制、IPSW、专有固件或密钥（见 `.gitignore`）；`proprietary-files.txt` 只记录需要从自有设备提取的固件路径与校验值。
- **风险自负。** 刷机涉及写入分区，可能导致数据丢失、设备变砖、失去保修或无法接收 OTA。作者与贡献者不对任何损坏负责；没有完成离线全量备份前不要动手（见下方「安全红线」）。
- **如果你的目标只是把 Y700 当成 iPad 日常使用：现在做不到，不建议为此折腾。** 更现实的日常方案是 Linux 桌面路线；本仓是冲着玩、做研究和长期观察的项目。

一条分支同时服务两个目标：

| OS profile | 角色 | 内核 / ABI | 设备身份（ADT） | 主 defconfig |
| --- | --- | --- | --- | --- |
| `ipados-27.0.1-24A446`（默认） | 主线：合并 `UniXNU-wuji` 的 iPadOS 27 支持 | xnu-12377.121.6 / arm64e / 4 KiB 页 | `iPad17,3` / `J820AP`，`chip_id 8142`，`board-id 12` | `baldur_ipados27_defconfig` |
| `macos-27.3-26C5035r`（`[os_overrides]`） | 保留 `y700g5-macos` 的 M0–M4 桌面 bring-up 路径 | xnu-12377.121.6 / arm64e / 4 KiB 页 | `Mac17,11` / `K114cAP`，`chip_id 0x6050`，`board-id 4` | `baldur_macos_defconfig` |

> 状态：**P0 骨架完成**（2026-12-21），已发布到 GitHub（`main` 分支），`checks` 与 `Device documentation` 工作流通过。
> `unixnu status` / `defconfig` 对两个 profile 均解析通过；尚未在实机上验证任何镜像，首次 `package` 构建进行中。逐项状态与证据见 [porting.toml](porting.toml)。

## 硬件与固件基线（2026-12-20 只读核验）

| 项目 | 实测值 |
| --- | --- |
| 机型 / 代号 | `TB323FU`（国行 `TB323FU_PRC`）/ `baldur` |
| 固件 / 系统 | `TB323FU_CN_OPEN_USER_Q00020.0_A16_ZUXOS_2.0.12.088_ST_260610`（Android 16，ZUXOS 18.0） |
| SoC / 虚拟化 | Qualcomm `SM8850P`（`canoe` / `kaanapali`），8 核 Oryon（6E + 2P），Gunyah EL2 |
| 内存 | 16 GiB LPDDR（`/memory` 高端连续段 `0x8c0000000..0xc0000000` 共 13 GiB 无空洞）；`owned_memory_size = 0x200000000`（8 GiB） |
| 存储 | 512 GB UFS；LUN 0 GPT 含 `unixnu` 分区 `first_lba 39216128 .. last_lba 123871226`（4 KiB LBA，约 322.93 GiB），保留 128 GiB Android |
| 屏幕 / 帧缓冲 | CSOT 8.8" `1904 × 3040` 120 Hz 双 DSI LCD；`0xfc800000` + `0x2b00000`，stride `7616`，`a8r8g8b8`（必须 Write-Combine 映射） |
| 按键 | Volume Up：`TLMM GPIO 101`；Power / Volume Down：`PMK8850 PON`（SPMI `0xC426000`） |
| 启动状态 | `locked` / `green`；2026-12-20 摸底为槽位 `_a`，2026-12-21 复核为 `_b`（刷写前以设备实际为准）；仅通过 LTBox 匹配国行（PRC）的 `gbl_root_baldur` 进入，当前无 Root |

## 目录结构

- `board.toml` — Format 2 板级配置（`schema_version = 2`）：组件、defconfig、补丁链顺序、固件 overlay、`[userdata]`、`[payload]` / `[payload.runtime]` / ADT，以及 `macos-27.3-26C5035r` 的 `[os_overrides]`。
- `configs/baldur_ipados27_defconfig`（默认）、`configs/baldur_macos_defconfig`（macOS override）。
- `feeds.toml` — 两个本地源：`sm8850`（`kind = "soc"`，`local = "soc/sm8850"`）与 `baldur`（`kind = "package"`，`local = "package"`）。
- `soc/sm8850/` — 本地过渡 SoC 层（`soc.toml`、`configs/sm8850.config`、`dts/sm8850.dtsi`、`include/sm8850_hw.h`、`patches/xnu-12377/` 2 个补丁）。在官方审核过的 `UniXNU-sm8850-common` 出现前随本仓维护。
- `dts/baldur.dts` — 板级 DTS（来自 `y700g5-macos`，已过 M1/M2 实机验证）。
- `firmware/` — 纯开源 UEFI overlay：`BootShim/BootShim.S`、`Configs/baldur.toml`、`Platforms/Lenovo/baldurPkg`，以及 `patches/darwinboot/0001-darwinboot-lzma-kernel.patch`。
- `package/` — 板级 `Baldur*` 组件包（ArmCpu、EarlyConsole、UsbCdc、GopDisplay、Ufs、SourceStorage、Macos27Services、SoftMetal、A840）。
- `patches/` — 设备补丁：`xnu/core/0001..0015`（`core/series` 为 macOS override 用）、`xnu/series`（iPadOS 27 用；P1 已 rebase：`0009` 的 `serial_console.c` 段适配 xnu-12377 去掉 `console_mirror` 后的 `_cnputc`，`0011` 因 xnu-12377 重写 `zalloc.c` 而暂时移出，`0004`/`native-smp-secondary` 与上游 `arm64-aff2-mpidr-and-16cpus.patch` 重复已删）、`pre-os/`（macOS override 用）。`mesa/` 与 `adreno-metal/` 已移除：设备仓同名目录会遮蔽上游 `UniXNU/UniXNU` 的 `patches/mesa` 模块（39 个 Turnip/A840 补丁），Mesa 补丁改由上游 main 提供。
- `scripts/package.sh` — 官方 `examples/device/scripts/package.sh` 打包入口；其余 `scripts/build-baldur-*.py`、`sync-uefi-baldur.py`、`build-uefi.sh`、`probe-device.sh` 等来自 `y700g5-macos`。
- `tools/ci_audit.py` — 离线仓库审计；`tools/baldur_bootargs.py`、`ci_*.py` 为 `y700g5-macos` 时期 macOS 流水线遗留辅助。
- `proprietary-files.txt` — 4 个 `gen80200_*` 固件输入清单（SHA-256 待本机提取后回填；固件本体不入库）。
- `unixnu.lock`、`local.toml.example`、`.github/workflows/` — 源 pin、本地覆盖示例、CI。
- `docs/`、`device/`、`hardware.toml` — `y700g5-macos` 的 M0–M4 技术契约与只读实测基线（历史文档，构建以 `board.toml` 为准）。

## 校验（在 macOS / Linux / WSL 的 UniXNU 检出中执行）

```sh
cd ../UniXNU
./unixnu fetch -D ../UniXNU-baldur
./unixnu defconfig baldur_ipados27_defconfig -D ../UniXNU-baldur
./unixnu status --json -D ../UniXNU-baldur
./unixnu tree -D ../UniXNU-baldur
python3 scripts/porting-record.py check --device ../UniXNU-baldur
```

离线审计（任意有 Python 3.11+ 的机器）：`python3 tools/ci_audit.py`。

## 打包

`board.toml` 的 `[arch] page_size = 4096`，两个 defconfig 都是 4 KiB CPU 页（`CONFIG_XNU_ARM64_16K_PAGES=n`）。
调用 `scripts/package.sh` 时**只传 `--os 27` 或 `--os macos`，不要传 `--page-size`**：页面大小由 defconfig 决定，而传 `--page-size 4k` 会让脚本去找不存在的 `*_4k_defconfig`。

```sh
# iPadOS 27.0.1（默认 profile）
UNIXNU_UNIQUE_CHIP_ID=<1~16位十六进制，本机为16位chip serial> scripts/package.sh --os 27 --uefi ../uefi-baldur --init-data

# macOS 27.3（override）
UNIXNU_UNIQUE_CHIP_ID=<1~16位十六进制，本机为16位chip serial> scripts/package.sh --os macos --uefi ../uefi-baldur
```

`--uefi ../uefi-baldur` 需要一份 Mu-Silicium 检出（`y700g5-macos` 锁定 `Project-Silicium/Mu-Silicium@08e225dcf92bf954fae48ac6eda3d2d572191d12`），
其 `baldurPkg` / `Configs/baldur.toml` / `BootShim` 由 `board.toml [firmware] preflight` 的 `scripts/sync-uefi-baldur.py` 从本仓 `firmware/` 幂等同步。
CI 见 `.github/workflows/package.yml`（手动触发，`os` 可选 `27` / `macos`；默认平台种子 `00000001`，可用 secret `UNIXNU_UNIQUE_CHIP_ID` 覆盖；本板为 Qualcomm 64 位 chip serial，secret 接受 1~16 位非零十六进制）。

## 安全红线

1. **禁止 OTA**：`ZUXOS 2.0.12.088` 是当前唯一已知的 GBL 入口与内存映射基线。
2. **先备份再动分区**：任何写入前完成 EDL 9008 全量备份并异地留存；Stage 1 启动不写盘，Stage 2 只写 `unixnu` 分区。
3. **禁止提交闭源/敏感文件**：固件、备份、Apple 二进制、个人 CPUID/序列号与密钥都在 `.gitignore` 中屏蔽。
4. **禁止手刷上游 `gbl_root_canoe`**：锁 BL 状态下仅用匹配国行（PRC）的 LTBox `gbl_root_baldur`；勿改 `recovery` / `vbmeta` / `dtbo` / `vendor_boot` / `super`。
5. **UEFI 零高通闭源 DXE**：禁止引入未打补丁的 `ClockDxe` / `PmicDxeLa` / `HALIOMMUDxe` / `ArmSmmuDetach`（会切断 LCD 扫描时钟导致白屏）。
6. **不读 `TLMM 0x0F000000`、不在显示时钟开启前读 `MDSS 0x09800000`**（挂死/复位）。

## 已知 P0 遗留（P1 起处理）

- XNU 补丁链已按 xnu-12377.121.6 做 P1 重基：整条 114 → 111 条序列（上游 `patches/` 95 + 上游 `profiles/` 3 + soc 2 + 设备 core 11）在干净的 `ac9718fb` 树上本地逐条 `git apply` 通过；`0011-baldur-zone-map-va.patch` 因 xnu-12377 重写 `zalloc.c`（非 macOS 为 `ZONE_MAP_MAX 8 GiB` / `ZONE_MAP_VA_SIZE 24 GiB`）暂时移出，若 P2 实机启动在 `kmem_range_init` 报 VA 不足再按新布局重写；`0013`–`0015` 仅保留给 macOS override。
- `[payload.runtime]` 目前 `gpu_addon = false`、`appsync = false`：上游 `build-boot-runtime.py` 的 AppSync 分支需要 owner addon，二者需在 P3 接入 A840 NGPUADD2 addon 时一起打开。
- `proprietary-files.txt` 4 条哈希待本机提取后填写；`[payload.runtime]` 的 `audio_tool` / `wifi_tool` / `bluetooth_tool` 为 P4 预留注释。
- `scripts/build-uefi.sh` 仍面向 `y700g5-macos` 的 Docker 流程（`upstream/Mu-Silicium`），未接入 Format 2 `unixnu build firmware`。
- `tools/ci_*.py`、`tools/baldur_bootargs.py` 沿用 `y700g5-macos` 路径假设，P1 再按 Format 2 结构适配或移除。

参考：[Port a device](https://unixnu.com/porting/) · [Device repository](https://unixnu.com/porting/device-repository) · [Records](https://unixnu.com/porting/records)
