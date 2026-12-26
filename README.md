# UniXNU-pjh110

UniXNU Format 2 device repository for **OPPO Reno11 5G (`PJH110`, MediaTek MT6896 / Dimensity 8200, 12 GiB LPDDR5)**.

## Hardware Summary
- **SoC**: MediaTek MT6896 (ARMv8.2-A, no PAC: 4× Cortex-A55 @ `0x000..0x300` + 4× Cortex-A78 @ `0x400..0x700`)
- **Interrupt Controller / Timer**: ARM GICv3 (`GICD 0x0C000000`, `GICR 0x0C040000`, stride `0x20000`), 13 MHz generic timer, PSCI via SMC
- **Display**: Dual-pipe MT6896 OVL + RDMA + DSC0 + Command-Mode DSI0 (`1080×2412`, stride `4352`, FB `0xFE1A0000`)
- **Storage**: UFS 3.1 (`0x11270000`, 4096 B native sectors, HPB LUN 2)
- **USB**: MediaTek MTU3 (`0x11201000` MAC / `0x11203E00` IPPC / `0x11E40000` T-PHY)

## Current Bring-Up Status
- [x] Non-destructive temporary boot channel (`fastboot boot` RAWBOOT-UEFI, stock ColorOS 16 untouched)
- [x] UEFI Dual-Pipe Display (`1080×2412`) + UniXNU Graphical Boot Menu
- [x] UEFI 3-Key Hardware Input (Vol+/Vol-/Power)
- [x] UEFI UFS 3.1 (`LUN 0/1/2` HPB + GPT) + Native USB CDC-ACM Live Serial (`COMx`)
- [x] `UniXNU` + `DarwinBoot` (`32 MiB` alignment + RGBX GOP) handoff to XNU kernel verified on hardware
- [ ] Official upstream `UniXNU/UniXNU` (`ipados-17.7.11-21H461`, pure `arm64`) kernel build via GitHub Actions macOS runner
- [ ] MT6896 command-mode DSI `0x2C` display flush & USB/UFS kernel drivers integrated into upstream XNU

## Cloud Build (GitHub Actions)
Trigger **Actions → Build PJH110 UniXNU Kernel (iPadOS 17.7.11) → Run workflow** to build `kernel.macho`, `kernel.macho.adt`, and `kernel.macho.trustcache` on GitHub's free macOS runner.
