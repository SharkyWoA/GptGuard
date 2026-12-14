# GptGuard

English | [中文](README.zh-CN.md)

> [!CAUTION]
> **分发声明：请勿将本项目及其发布文件发布或转载至酷安，严禁使用任何中国的网盘进行分发。**

Standalone Windows 11 ARM64 Disk Class Upper Filter driver (`WinShengGptGuard.sys`) protecting SM8550 4K UFS GPT headers from Windows partition table relocation.

## Features

- Boot-start (`Start=0`) filter attached above `disk.sys` / below `partmgr` on 4K UFS LUNs
- Keeps `PartitionEntryLBA = 2` intact so XBL/UEFI and HyperOS remain bootable

Built as part of [SharkyWoA-sheng](https://github.com/SharkyWoA/SharkyWoA-sheng).

## License

Licensed under the **GNU Affero General Public License v3.0 or later (`AGPL-3.0-or-later`)**. See [LICENSE](LICENSE).
