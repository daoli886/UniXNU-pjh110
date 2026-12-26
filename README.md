# UniXNU-pjh110

UniXNU Format 2 device repository for **OPPO Reno11 5G (`PJH110`, MediaTek MT6896 / Dimensity 8200, 12 GiB LPDDR5)**.

## 中文简介

- **目标 Profile**：`ipados-17.7.11-21H461`（`xnu-10063.141.1`，纯 `arm64`、4 KiB 页；MT6896 为 ARMv8.2-A 无 PAC）。
- **当前状态**：UEFI / DarwinBoot 读取并移交内核、大屏 DSI 控制台滚出 XNU 日志、pstore 回读均已真机验证；内核目前推进到 IOKit 等待根卷（`IOMedia`），后续做 MT6896 根卷/存储适配。
- **构建**：用 GitHub Actions `build-kernel.yml`（手动触发），或按 [UniXNU 官方流程](https://unixnu.com/porting/)构建。
- **打包注意**：上游 payload 默认是 512B 扇区 FAT；本机 UFS 需重打包为 **60 MiB 4K 扇区 FAT16**（`mkfs.vfat -F 16 -S 4096 -s 1`）。`boot_b` 上生效的内核参数由 `board.toml` 的 `[payload] kernel_args` 决定。
- **安全**：只用 `fastboot boot` 临时启动 UEFI；不碰 `boot_a` / `userdata` / `vbmeta*`；仅 ESP 写非活跃的 `boot_b` 且刷前核对 SHA-256。
- **内核日志**：`0x480AF000` pstore 环在重启后由 Recovery 下的 Skyward 自动归档到 `/skyward/run/logs/<时间戳>/pstore/`，直接 `adb pull` 即可。

## Details & Evidence / 详情与证据

- 各子系统状态、硬件参数与真机证据：`porting.toml`
- 中文构建与日志回读说明、英文详情见下节。

## English

Format 2 (`board.toml`) device definition, local SoC module (`soc/mt6896/`), XNU patches, defconfig (`configs/pjh110_defconfig`), and helper scripts (`scripts/`) for PJH110 (`ipados-17.7.11-21H461`).

- **Dependencies**: [`UniXNU/UniXNU`](https://github.com/UniXNU/UniXNU); components `ArmDTPlatform`, `ArmCpu`, `SoftwareAES`, `XnuPrelink`, `DarwinBoot`.
- **Build**:
  ```sh
  ./unixnu defconfig pjh110_defconfig -D ../UniXNU-pjh110
  ./unixnu fetch -D ../UniXNU-pjh110
  ./unixnu build kernel prelink payload -D ../UniXNU-pjh110
  ```
- **Porting record**: [`porting.toml`](porting.toml) and the [UniXNU porting guides](https://unixnu.com/porting/).
