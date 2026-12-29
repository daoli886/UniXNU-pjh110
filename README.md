# UniXNU-pjh110

OPPO Reno11 5G（`PJH110`，联发科 MT6896 / 天玑 8200）的 **100% 纯 UniXNU** Format 2 设备仓库。

## 目标平台

- **SoC**：MediaTek MT6896 / Dimensity 8200（4× Cortex-A55 + 3× Cortex-A78 + 1× Cortex-A78 Prime，ARMv8.2-A **无 PAC**），纯 `arm64`、4 KiB 页配置。
- **GPU**：ARM Mali-G610 MC6（Valhall CSF v3，`0x13000000`，GPUEB `0x13C40000`，最高 **950 MHz**）。
- **OS Profile**：`ios-16.7.16-20H392`（`xnu-10063.141.1` / Darwin 23.6.0，预链接 `21H461` 纯 `arm64` kext + 原生 APFS `20H392` 根卷 / SystemOS Cryptex / TrustCache / D22AP ADT）。
- **核心组件**：`ArmDTPlatform`、`ArmCpu`、`SoftwareAES`、`RamBlock`、`GopFramebuffer`、`AppleKeyStoreState`、`ShengHidInput`、`XnuPrelink`、`DarwinBoot`。

## 当前已实机验证里程碑

在不改动原厂 ColorOS 16（`boot_a`、`userdata`、`vbmeta*`、`lk_b` 均 100% 原厂保留）的前提下，通过 `lk_a`（`lk-v2-o87`）+ `fastboot boot` 临时启动 UEFI 并加载 `boot_b`（64 MiB 4K ESP）：

- **8 核 SMP + 双域 TLBI 桥 + 3 簇满频**：8 核全开（`smp=1`），GICv3 SGI 0 跨 VMID 域 TLBI 桥（零超时、零代码签名错误），CSRAM 3 簇满血 `2.0 / 3.0 / 3.1 GHz`。
- **Mali-G610 MC6 @ 950 MHz 硬件加速桌面**：`MtkMali`（GPUEB 供电调频 950 MHz + CSF MCU 固件 + Panthor/MaliService + `AGXAccelerator` 伪装）配合 `NGPUADD2`（`PearlMetal` + 标准 64B 对齐 `v36` PanVK），实机点亮 iOS 16.7.16 彩色锁屏/主屏幕（0 GPU fault / 0 panic）。
- **UFS 3.1 HS-G3 与持久化可写 Data 存储**：`MtkUfs` 承接 UEFI HS-G3 ×2 链路发布 LUN 2（`OS` + `SystemOS` 只读），并在 `iOS-OS` 分区尾部安全窗口实现 `NativeRamBlock` `PersistOverlay` 写回持久化存储（`WRITE(10)` + `SYNCHRONIZE CACHE(10)`，硬边界钳制保护原厂分区）。
- **显示 / 触摸 / 按键**：`GopFramebuffer` 桥接 MT6896 双管线命令模式 DSI `0x2C`（`1080×2412` OLED），`MtkInput` 支持 FocalTech FT3683G SPI2 触摸屏与 MT6363/KPD 实体键（音量+/音量-/电源，音量+与音量-同按触发 Home）。
- **免驱串口与免按键一键重启**：`MtkUsb`（MTU3 USB CDC-ACM 虚拟串口 `COMx`）实时镜像内核/用户态日志，支持上位机以 **`1200 baud` 或 `SEND_BREAK`** 经 USB EP0 直接触发 PSCI 热重启回 ColorOS。

各子系统硬件寄存器、补丁清单与实机验证证据详见 [`porting.toml`](porting.toml)。

## 目录说明

| 路径 | 内容 |
| :--- | :--- |
| `board.toml` | Format 2 板级配置、`kernel_args`、组件列表与 `[payload.adt]` |
| `configs/pjh110_defconfig` | 内核编译 defconfig（纯 `arm64` 4K 页） |
| `dts/pjh110.dts` | 板级设备树（12 GiB LPDDR5 等） |
| `soc/mt6896/dts/` | MT6896 8 核 / GICv3 / 13 MHz Timer / UFS DTSI |
| `soc/mt6896/drivers/MtkUfs/` | MT6896 UFS 3.1 驱动、`NGPUADD2` 预载与 `NativeRamBlock` 持久化存储后端 |
| `soc/mt6896/drivers/MtkDisplay/` | `GopFramebuffer` / `AppleH1CLCD` / `AppleKeyStore` / 3 簇 CPUFreq 胶水 |
| `soc/mt6896/drivers/MtkMali/` | MT6896 GPUEB 950 MHz + Mali-G610 MC6 CSF + `AGXAccelerator`/`MaliService` 驱动 |
| `soc/mt6896/drivers/MtkInput/` | FT3683G 触摸屏（SPI2/I2C3/SPMI）与 MT6363/KPD 实体按键 HID 驱动 |
| `soc/mt6896/drivers/MtkUsb/` | MTU3 USB CDC-ACM 虚拟串口与 EP0 `1200 baud` 热重启驱动 |
| `soc/mt6896/patches/xnu/` | MT6896 专用 XNU 补丁集（SMP/TLBI 桥、DSI/pstore、SystemOS/Preboot、iOS 16 UserClient ABI 桥等） |
| `scripts/` | 驱动归档构建脚本与 ADT / Data Seed / ESP / GPU Addon 打包工具 |

## 构建与打包（支持本机 Linux/WSL2 交叉编译与 GitHub Actions）

### 1. 编译内核与 Payload

```sh
./unixnu build kernel --device /path/to/UniXNU-pjh110

./unixnu build payload \
  --device /path/to/UniXNU-pjh110 \
  --unique-chip-id 504A483131303031 \
  --kernel out/pjh110/ios-16.7.16-20H392/pjh110/kernel/kernel.macho \
  --owner-trust-cache /path/to/pjh110-20H392-gpu-trust.bundle \
  --data-ramdisk /path/to/scratch-data.img
```

### 2. 重打包 64 MiB 4K 扇区 ESP（53 MiB FAT + 11 MiB GPU Addon）

- 将 `payload.img` 解出并给 `EFI/UniXNU/unixnu.toml` 追加 `[ui]\nscale = 2`；
- 按 4096 B 扇区打包前 53 MiB：`mformat -i esp53.img -M 4096 -T 13568 -c 1 -v PJH110ESP ::` 并拷入全部文件；
- 将本地生成的 `pjh110-mali-gpuaddon.bin`（`NGPUADD2`，≤ 11 MiB）拼接至偏移 `53 MiB` 处补零对齐 64 MiB，刷入非活跃槽 `boot_b`。

## ⚠️ 注意事项与避坑铁律

1. **必须传 `--unique-chip-id 504A483131303031`**：本地执行 `./unixnu build payload` 时务必显式传入该参数（确认生成的 `kernel.macho.adt` 为 `14,076 B` 且包含 `unique-chip-id`）。遗漏会导致内核永不发布 `IOPlatformUUID`，引起 `configd` 永久阻塞在 `gethostuuid`（syscall `#142`）进而级联死锁 `nehelper → profiled → SpringBoard` 黑屏。
2. **`boot-args` 总长度严禁达到或超过 608 字节**：iOS 16 的 `watchdogd` 读取 boot-args 缓冲区上限为 608 B；超限会截断尾部的 `disable-watchdogd=1` 等参数并引发看门狗重启或异常。
3. **PanVK 必须使用标准 64B 线性纹理对齐版本（`v36`）**：放宽至 16B 对齐的实验构建（如 `v55-align16`）会绕过 `metal2vulkan` 的 shadowed-texture 拷贝，导致 Mali-G610 纹理采样读全 0（黑屏）。
4. **持久化 Data 分区初始化与保护**：
   - `NativeUfs` 的持久化写回窗口严格锁定在 40 GiB `iOS-OS` 分区（`sdc86`）尾部偏移 `+8 GiB`（LBA `54,087,680` 起，最大 4 GiB），驱动启动时校验 `iOS-OS` GPT 名称与 `Apple_APFS` 类型 GUID，并对全部读写执行硬边界钳制，物理上不会触及 `boot_a`、`userdata`、`OS` 或 `SystemOS`；
   - **仅在首次格式化空窗口（或明确需要重置 `/private/var`）时**临时在 `kernel_args` 加一次 `data-reset=1`，待首次进入系统并完成 5 秒写回落盘后必须移除 `data-reset=1`，否则每次开机都会清空用户数据。
5. **4K 扇区 ESP 格式化参数**：`mformat -M 4096` 必须显式指定 `-T <MiB×256> -c 1`（53 MiB = `13568` 扇区），否则 `mformat` 会按 512B 扇区误算容量导致 UEFI 无法挂载。
6. **刷机与合规红线**：
   - UEFI 仅通过 `fastboot boot uefi-pjh110-rawboot.img` 临时启动，只刷写非活跃槽 `boot_b`，**严禁**改动 `boot_a`、`userdata`、`vbmeta*`、`lk_b`；
   - **严禁**向 Git 仓库提交 Apple IPSW、kernelcache、TrustCache、Data Seed 或任何厂商/专有二进制（`gpueb.bin`、`mali_csffw.bin`、`PearlMetal`、`libpearl-panvk.dylib` 等），所有外部输入均在本地按 [`proprietary-files.txt`](proprietary-files.txt) 与 `scripts/make-pjh110-gpu-addon.py` 自行准备。

## 日志回读与免按键重启

- **实时 USB 串口（推荐）**：XNU 启动后枚举为 Windows 免驱虚拟串口（`COMx`），115200 波特率实时接收内核与用户态日志。
- **免按键热重启回 ColorOS**：无需按电源+音量键，直接在 PC 端以 **`1200 baud`** 打开该 `COMx` 并发送 `BREAK`（或 `serial.Serial('COM6', 1200).send_break(0.1)`），`MtkUsb` 会在 EP0 立即触发 PSCI `0x84000009` 热复位回 ColorOS，随后可通过 `adb reboot bootloader` 回到 Fastboot。
- **pstore 断电前日志**：内核日志同步镜像至 `0x480AF000` ramoops 环，热重启回 ColorOS 后可用 `su -c cat /sys/fs/pstore/console-ramoops-0` 读取（注意长按实体键冷断电会丢失内存 pstore）。

## 参考

- 移植记录与实机证据：[`porting.toml`](porting.toml)
- UniXNU 官方移植文档：<https://unixnu.com/porting/>
