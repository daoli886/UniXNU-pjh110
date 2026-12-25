# UniXNU-pjh110

OPPO Reno11 5G (`PJH110`, MediaTek MT6896 / Dimensity 8200) board repository for UniXNU.

## Structure (planned per `x9-ref` porting guide)
- `board.toml` — PJH110 hardware definition & memory/DT parameters
- `patches/` — MT6896 ARMv8.2-A / 49-region mblock / SMP / TLBI / GPU XNU patches
- `drivers/` — MT6896 display, keypad/touch, UFS 3.1, CPUFreq, MTU3 USB, Mali-G610 MC6 (Panthor/IOSurface)

## Status
- Repository initialized at milestone `M3A` (UEFI display + UniXNU menu + 3-key hardware input verified on device).
- Next: Stage `3C` (UEFI UFS 3.1 GPT enumeration) → Stage `3D` (`board.toml` + ADT + `DarwinBoot` early XNU boot).
