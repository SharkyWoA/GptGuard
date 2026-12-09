# GptGuard

> [!CAUTION]
> **分发声明：请勿将本项目及其发布文件发布或转载至酷安，严禁使用任何中国的网盘进行分发。**

**GptGuard** is a standalone Windows 11 ARM64 **Disk Class Upper Filter** driver (`WinShengGptGuard.inf`, `WinShengGptGuard.sys`, `src/WinShengGptGuard.c`, `src/WinShengGptCore.h`, v1.0.0.0) for Qualcomm SM8550 (`sheng`, Xiaomi Pad 6S Pro 12.4).

## Problem Solved

On Xiaomi SM8550 UFS 4.0 LUN 0..5 (4096-byte logical sectors, `FirstUsableLBA = 6`, Primary `PartitionEntryLBA = 2`), Windows 11 26H2 `partmgr.sys` rewrites Primary GPT Header (LBA 1) with `PartitionEntryLBA = FirstUsableLBA - EntrySectors` (`5` or `3`) without relocating the partition entry array out of LBA 2. On reboot, Qualcomm XBL fails Primary GPT CRC32 validation and drops into EDL (`05c6:9008`).

## Architecture

- **Device Stack Position**: GptGuard attaches to `DiskDrive` class `{4d36e967-e325-11ce-bfc1-08002be10318}` `UpperFilters` ordered **strictly before `partmgr`** (`["WinShengGptGuard", "partmgr"]`), placing it **below `partmgr.sys` and above `disk.sys`** (`\Driver\partmgr -> \Driver\WinShengGptGuard -> \Driver\disk -> \Driver\storufs`).
- **Target Disk Identification**: Probes `IOCTL_STORAGE_QUERY_PROPERTY` (`BusType == BusTypeUfs [19]`) and `IOCTL_DISK_GET_DRIVE_GEOMETRY` (`BytesPerSector == 4096`) after `IRP_MN_START_DEVICE` completes; non-UFS or non-4K disks (USB, VHD, etc.) run in zero-overhead passthrough mode.
- **Boot Self-Heal & In-Flight `IRP_MJ_WRITE` Interception**:
  - Reads LBA 0..5 once during `IRP_MN_START_DEVICE` (`PASSIVE_LEVEL`) into a 16 KiB `NonPagedPoolNx` LBA 2..5 cache, healing any pre-existing `pelba != 2` corruption before `partmgr.sys` starts.
  - Runtime writes outside `[4096, 24576)` take a zero-overhead passthrough fast path.
  - Writes touching LBA 2..5 update the in-memory cache; writes touching LBA 1 with `pelba != 2` and matching effective LBA 2..5 IEEE CRC32 are rewritten via a temporary `NonPagedPoolNx` shadow buffer + shadow MDL (caller's original buffer is never mutated), restoring `PartitionEntryLBA = 2` and recomputing the 92-byte Header CRC32 before `disk.sys` sees the IRP.
  - Strictly fail-open on any mapping, allocation, or CRC mismatch.
- **WDM Storage Filter Compliance**: 100% non-paged code and data, `IO_REMOVE_LOCK`, `IRP_MN_DEVICE_USAGE_NOTIFICATION` (`DO_POWER_PAGABLE` tracking for paging/hibernation/dump files), and read-only telemetry CDO (`\\.\WinShengGptGuard`, `IOCTL_GPTGUARD_GET_STATUS`).

## Emergency Rollback (WinPE / Offline)

```cmd
reg load HKLM\OFF_SYS W:\Windows\System32\config\SYSTEM
X:\Windows\System32\WinShengGptFix.exe --uninstall-filter OFF_SYS\ControlSet001
reg unload HKLM\OFF_SYS
```

Part of [`SharkyWoA/SharkyWoA-sheng`](https://github.com/SharkyWoA/SharkyWoA-sheng).

## License

This project is free software: you can redistribute it and/or modify it under the terms of the **GNU Affero General Public License** as published by the Free Software Foundation, either **version 3** of the License, or (at your option) any later version (`AGPL-3.0-or-later`).

This program is distributed in the hope that it will be useful, but **WITHOUT ANY WARRANTY**; without even the implied warranty of **MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE**. See the [LICENSE](LICENSE) file for the full GNU Affero General Public License v3.0 text.
