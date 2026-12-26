# UniXNU-pjh110

UniXNU Format 2 device repository for **OPPO Reno11 5G (`PJH110`, MediaTek MT6896 / Dimensity 8200, 12 GiB LPDDR5)**.

## Scope

- Board configuration (`board.toml`), local SoC definition (`soc/mt6896/`), device tree (`dts/pjh110.dts`), and kernel defconfig (`configs/pjh110_defconfig`) targeting `ipados-17.7.11-21H461` (`arm64`, 4 KiB pages, no PAC).
- Packaging templates (`package/unixnu.toml`) and bring-up scripts (`scripts/`).
- Hardware facts, subsystem status, and evidence are maintained in [`porting.toml`](porting.toml).

## Dependencies

- Core build driver and OS/arch profiles: [`UniXNU/UniXNU`](https://github.com/UniXNU/UniXNU)
- Components: `ArmDTPlatform`, `ArmCpu`, `SoftwareAES`, `XnuPrelink`, `DarwinBoot`
- Firmware: MT6896 EDK2 UEFI port (`SimpleFbDxe` dual-pipe DSC, `KeypadDxe`, `MtkUfsDxe` LUN 0/1/2 HPB, `MtkUsbLogDxe`, `UniXNU` + `DarwinBoot`)

## Build

```sh
git clone https://github.com/UniXNU/UniXNU
cd UniXNU
./unixnu defconfig pjh110_defconfig -D ../UniXNU-pjh110
./unixnu fetch -D ../UniXNU-pjh110
./unixnu status -D ../UniXNU-pjh110
./unixnu build kernel prelink payload -D ../UniXNU-pjh110
```

## Porting Record

See [`porting.toml`](porting.toml) and the [UniXNU porting guides](https://unixnu.com/porting/).
