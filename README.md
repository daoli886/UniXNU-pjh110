# UniXNU-pjh110

UniXNU Format 2 device repository for **OPPO Reno11 5G (`PJH110`, MediaTek MT6896 / Dimensity 8200, 12 GiB LPDDR5)**.

[中文说明](#中文说明) · [English](#english)

---

## 中文说明

本仓库是 **OPPO Reno11 5G（型号 `PJH110`，联发科 MT6896 / 天玑 8200）** 移植官方 UniXNU 的 **Format 2（`schema_version = 2`）设备仓库**。

### 1. 目标平台与系统选型

- **SoC 架构约束**：MT6896 为 **ARMv8.2-A（无 PAC 指针认证）**，无法运行 `arm64e` 的 `ipados-26/27` 或 `macos-27`。
- **目标系统配置（OS Profile）**：`ipados-17.7.11-21H461`（对应 `iPad7,1` / A10X，**`xnu-10063.141.1` / Darwin Kernel Version 23.6.0**）。
- **页表与编译参数**：纯 `arm64`（禁 `arm64e`）、**4 KiB 页**（`page_size = 4096`），禁 `cpus=1`，不使用 `serial=3`（避免与视频控制台互斥导致黑屏）。

### 2. 当前真机实测进度（截至 2026-12-26）

已在真机通过 `fastboot boot` 纯内存临时启动链路实测验证（原厂 `boot_a` ColorOS 16 完全未动）：

- **UEFI 与加载链路已通**：
  - UEFI 双管线亮屏、UniXNU 启动菜单、音量加/减与电源三按键；
  - UFS 3.1（LUN 0/1/2 HPB）读取 4 KiB 扇区 FAT16 ESP（`-F 16 -S 4096 -s 1`）；
  - USB CDC-ACM 日志通道（`VID:PID=1D6B:0104`）与 `!RB` 远程重启；
  - `MtkUfsDxe` 32-bit DMA bounce buffer 与 `DarwinBoot` 256 KiB 分块读修复后，**49.6 MiB（`51,970,048 B`）`kernel.macho` 已能在约 1 分钟内完整读取并 `done: Success`**，成功执行 `ExitBootServices` 并以 `CurrentEL = 1` 移交内核。
- **官方 iPadOS 17.7.11 已在屏幕滚出日志并进入 IOKit**：
  - 大屏实时滚出 `Darwin Kernel Version 23.6.0` 文本控制台日志（双管线 DSI `0x2C` 命令模式刷屏补丁生效）；
  - pstore 补丁把内核输出实时写入 `0x480AF000` 的 `DBGC` ramoops 环，回读已验证；
  - 内核已依次跑通：`pmap_startup` / VM 内存区初始化 → IOKit → NVRAM proxy（CHRP NVRAM 正常解析）→ AppleImage4 / AMFI / Sandbox 安全策略加载 → APFS（`v236.140.6`）与 zlib 模块 → Skywalk 网络栈自测全部 `PASSED` → SMP `cpu_start()`（CPU 1/2/3）；
  - 按 UniXNU 官方《bring-up 顺序》，**阶段 5（内核入口）已达成**。
- **当前卡点（阶段 6：存储与根卷）**：
  - 日志最后停在 `Waiting on <dict ... IOMedia ... UUID=04769D26-...>`，即在等待 `board.toml` `[payload.adt] root_match_volume_uuid` 指定的根文件系统卷；
  - 当前 ESP 仅含 `kernel.macho` 与 `.adt`（无 RamDisk 根卷），内核也尚未启用 MT6896 UFS 块存储驱动；
  - 根卷等待后内核会发生复位（先进入 BROM 再按 OPPO 启动标记进入 Recovery）；正在通过 `mt6896-wdt-disable.patch` 排查看门狗超时与根卷 panic 的具体行为，并推进根文件系统挂载。

### 3. 仓库结构与关键补丁

| 路径 | 说明 |
| :--- | :--- |
| `board.toml` | Format 2 板级配置（SoC `mt6896`、Profile `ipados-17.7.11-21H461`、组件列表、`kernel_args`、`[payload]` 60 MiB FAT16 ESP） |
| `configs/pjh110_defconfig` | 纯 `arm64` 4 KiB 页基线 defconfig（启用 `ArmDTPlatform`、`ArmCpu` 等） |
| `soc/mt6896/` | 本地 SoC 定义（`soc.toml`、MT6896 DTSI、XNU 补丁集） |
| `dts/pjh110.dts` | 设备 DTS（内存、板级节点） |
| `scripts/make-pjh110-adt.py` | 生成 Apple 扁平 ADT（`kernel.macho.adt`）脚本 |
| `scripts/make-pjh110-esp.py` | 构建 FAT16 ESP 参考脚本（注意线上刷机使用 4K 扇区 `-S 4096 -s 1` 版本） |
| `porting.toml` | UniXNU 官方 13 个 area 移植记录与真机/宿主证据（由 `porting-record.yml` CI 校验） |

**`soc/mt6896/patches/xnu/` 补丁一览**：

1. `mt6896-armcpu-weak-hooks.patch`：为静态链接 `ArmCpu` 库补齐 7 个 `weak` 默认钩子符号；
2. `mt6896-console-dsi-pstore.patch`：注册 `0x480AF000` ramoops pstore 串口后端；补全 32-bit `vc_colors` 不透明 Alpha（`0xFF`），`-v` 时立即切入文本控制台，并驱动 MT6896 双管线 DSI `0x2C` 刷屏（正常限速 30 Hz、panic 同步刷屏）；
3. `mt6896-panic-log-dt.patch`：取消树莓派 `BCM2837.h` 硬编码的 `PLATFORM_PANIC_LOG_PADDR`（`0x3c0fc000` 在 MT6896 DRAM 起点 `0x40000000` 以下，曾导致 `PE_create_console` 数据中止），改为走设备树 `pram` 查找分支；
4. `mt6896-wdt-disable.patch`：在 pstore 串口初始化阶段关闭 MT6896 TOPRGU 看门狗（`0x1C007000`），避免根卷等待阶段被硬件看门狗提前硬复位。

### 4. 构建与打包

上游内核构建在 macOS（推荐 `macos-15-intel` runner，Xcode 26.0.1）上完成。本仓库 `.github/workflows/build-kernel.yml` 为 `workflow_dispatch` 手动触发，支持缓存增量构建（约 10 分钟）：

```sh
# 本地/自托管 macOS 构建命令等价形式：
git clone https://github.com/UniXNU/UniXNU
cd UniXNU
./unixnu defconfig pjh110_defconfig -D ../UniXNU-pjh110
./unixnu fetch -D ../UniXNU-pjh110
./unixnu status -D ../UniXNU-pjh110
./unixnu build kernel prelink payload -D ../UniXNU-pjh110
```

> **真机 ESP 注意**：上游 `build payload` 生成的是 512 字节扇区 FAT 镜像；PJH110 的 UFS 逻辑块为 **4096 字节**，必须重打包为 **60 MiB、4K 扇区 FAT16**（`mkfs.vfat -F 16 -S 4096 -s 1`）后放入 `\EFI\UniXNU\unixnu.toml`、`Payloads\kernel.macho` 与 `Payloads\kernel.macho.adt`。

### 5. 真机测试与安全红线

- **绝不触碰分区**：严禁刷写 `boot_a`、`userdata`、`vbmeta*`；UEFI 一律通过 `fastboot boot`（`RAWBOOT-UEFI` 格式，由 `lk-v2-o87` 引导）纯内存临时启动。
- **`boot_b` 非活跃槽**：仅将 4K FAT16 ESP 刷入非活跃的 `boot_b`（64 MiB 槽）用于加载器读取；执行 `fastboot flash boot_b` 前必须核对文件大小与 SHA-256。
- **不要改错配置文件**：`boot_b` 上生效的 `unixnu.toml` 由 `board.toml` 的 `[payload] kernel_args` 在构建时生成；`package/unixnu.toml` 中旧的 `serial=3` / `yukino-*` 参数不用于当前官方上游内核链路。

### 6. 无串口 / 免拍照日志回读

1. **UEFI / DarwinBoot 阶段**：电脑端监听 `VID:PID=1D6B:0104` 对应的 USB CDC-ACM 串口（必须核对 VID:PID，勿误连其他 USB 转串口），可实时读到 `DARWINBOOT: ReadFile ...` 与 `hand-off` 日志。
2. **XNU 内核阶段（pstore + Skyward）**：`ExitBootServices` 后 UEFI USB 停止服务属正常现象；内核日志持续写入 `0x480AF000` 的 ramoops 环。当设备复位/重启进入 Recovery 后，若设备装有 Skyward（Recovery 环境），它会自动归档 pstore 并清空 `/sys/fs/pstore`，可从以下路径直接 `adb pull`（Recovery 下 `adb shell` 自带 root）：

   ```sh
   # 查看 Skyward 自动保存的最新一轮日志目录
   adb shell 'ls -lt /skyward/run/logs/'
   # 拉取 pstore 控制台日志（Git Bash 下请前置 MSYS_NO_PATHCONV=1）
   MSYS_NO_PATHCONV=1 adb pull /skyward/run/logs/<时间戳>/pstore/console-ramoops-0 .
   ```

   若没有 Skyward，则长按电源键回原厂 ColorOS（已 root），使用 `adb shell su -c "cat /sys/fs/pstore/console-ramoops-0"` 读取（若 USB 未枚举可执行 `pnputil /scan-devices`）。

更多硬件参数与分区域证据请参阅 [`porting.toml`](porting.toml)，以及[官方 UniXNU 移植指南](https://unixnu.com/porting/)。

---

## English

UniXNU Format 2 device repository for **OPPO Reno11 5G (`PJH110`, MediaTek MT6896 / Dimensity 8200, 12 GiB LPDDR5)**.

### Scope

- Board configuration (`board.toml`), local SoC definition (`soc/mt6896/`), device tree (`dts/pjh110.dts`), and kernel defconfig (`configs/pjh110_defconfig`) targeting `ipados-17.7.11-21H461` (`arm64`, 4 KiB pages, no PAC).
- Packaging templates (`package/unixnu.toml`) and bring-up scripts (`scripts/`).
- Hardware facts, subsystem status, and evidence are maintained in [`porting.toml`](porting.toml).
- Verified live progress so far: UEFI UFS + 4K FAT16 ESP loading of the 49.6 MiB `kernel.macho`, DarwinBoot EL1 handoff, MT6896 dual-pipe DSI `0x2C` text console scrolling `Darwin Kernel Version 23.6.0` on screen, and pstore readback; upstream XNU currently reaches IOKit root `IOMedia` matching (Stage 6 root volume bring-up in progress).

### Dependencies

- Core build driver and OS/arch profiles: [`UniXNU/UniXNU`](https://github.com/UniXNU/UniXNU)
- Components: `ArmDTPlatform`, `ArmCpu`, `SoftwareAES`, `XnuPrelink`, `DarwinBoot`
- Firmware: MT6896 EDK2 UEFI port (`SimpleFbDxe` dual-pipe DSC, `KeypadDxe`, `MtkUfsDxe` LUN 0/1/2 HPB, `MtkUsbLogDxe`, `UniXNU` + `DarwinBoot`)

### Build

```sh
git clone https://github.com/UniXNU/UniXNU
cd UniXNU
./unixnu defconfig pjh110_defconfig -D ../UniXNU-pjh110
./unixnu fetch -D ../UniXNU-pjh110
./unixnu status -D ../UniXNU-pjh110
./unixnu build kernel prelink payload -D ../UniXNU-pjh110
```

### Porting Record

See [`porting.toml`](porting.toml) and the [UniXNU porting guides](https://unixnu.com/porting/).
