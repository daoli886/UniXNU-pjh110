# UniXNU-pjh110

OPPO Reno11 5G（`PJH110`，联发科 MT6896 / 天玑 8200，12 GiB LPDDR5）的 UniXNU Format 2 设备仓库。

## 目标平台

- SoC：MT6896（ARMv8.2-A，无 PAC），采用纯 `arm64`、4 KiB 页配置。
- OS Profile：`ipados-17.7.11-21H461`（`xnu-10063.141.1`，Darwin 23.6.0）。
- 核心组件：`ArmDTPlatform`、`ArmCpu`、`SoftwareAES`、`XnuPrelink`、`DarwinBoot`。

## 当前进度

已在原厂 ColorOS（`boot_a` 未改动）基础上通过 `fastboot boot` 临时启动实测：

- UEFI 显示、按键、UFS 3.1（4K FAT16 ESP）及 49.6 MiB 大内核读取移交均已打通；
- 屏幕可实时滚动 `Darwin Kernel Version 23.6.0` 内核日志，pstore 日志落盘与回读正常；
- 内核目前推进至 IOKit 等待根卷（`IOMedia`）挂载阶段，后续适配 MT6896 存储与根文件系统。

各子系统状态、硬件参数与验证证据详见 [`porting.toml`](porting.toml)。

## 目录说明

| 路径 | 内容 |
| :--- | :--- |
| `board.toml` | 板级配置、内核参数与 payload 打包参数 |
| `configs/pjh110_defconfig` | 内核编译 defconfig |
| `soc/mt6896/` | SoC DTSI、SoC 配置及 MT6896 专用 XNU 补丁集 |
| `dts/pjh110.dts` | 板级设备树 |
| `scripts/` | ADT / ESP 生成辅助脚本 |

## 构建与运行要点

构建使用 `UniXNU/UniXNU` 上游工具（或本仓库 Actions 里的 `build-kernel.yml` 手动触发）：

```sh
./unixnu defconfig pjh110_defconfig -D ../UniXNU-pjh110
./unixnu fetch -D ../UniXNU-pjh110
./unixnu build kernel prelink payload -D ../UniXNU-pjh110
```

注意事项：

1. 上游生成的 payload 默认是 512B 扇区 FAT；本机 UFS 需重打包为 **4K 扇区 FAT16**（`mkfs.vfat -F 16 -S 4096 -s 1`）。
2. 真机加载器读取 `boot_b` 上 ESP 的 `unixnu.toml`（由 `board.toml` 的 `kernel_args` 生成），不是仓库里的 `package/unixnu.toml`。
3. UEFI 只通过 `fastboot boot` 临时启动，不刷写 `boot_a`、`userdata`、`vbmeta*`。

## 日志回读

- **UEFI / DarwinBoot**：电脑监听 USB CDC-ACM 串口（`VID:PID=1D6B:0104`）。
- **XNU 内核**：日志写入 `0x480AF000` 的 ramoops 环；若重启进入 Recovery，设备上的 Skyward 会自动将其归档到 `/skyward/run/logs/<时间戳>/pstore/console-ramoops-0`，直接 `adb pull` 即可。

## 参考

- 移植记录与证据：[`porting.toml`](porting.toml)
- UniXNU 官方移植文档：<https://unixnu.com/porting/>
