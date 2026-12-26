# Agent Instructions

Read [`porting.toml`](porting.toml) and the [UniXNU porting documentation](https://unixnu.com/porting/) before changing board configuration, DTS, kernel patches, or drivers.

- Keep `board.toml` (`schema_version = 2`) and `porting.toml` (`schema_version = 1`) synchronized.
- Update the owning area in `porting.toml` whenever code or configuration under its `paths` changes.
- Never commit Apple IPSW files, kernelcaches, trust caches, Data seeds, or vendor proprietary binaries; list vendor inputs in `proprietary-files.txt`.
- Validate records with `python3 scripts/porting-record.py check --device .` from `UniXNU/UniXNU`.
