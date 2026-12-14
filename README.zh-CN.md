# GptGuard

[English](README.md) | 中文

> [!CAUTION]
> **分发声明：请勿将本项目及其发布文件发布或转载至酷安，严禁使用任何中国的网盘进行分发。**

独立的 Windows 11 ARM64 磁盘类上层过滤驱动（`WinShengGptGuard.sys`），防止 Windows 重写 SM8550 4K UFS 盘的 GPT 分区表起始偏移。

## 主要功能

- 以 `Start=0` 挂载于 4K UFS LUN 的 `disk.sys` 之上、`partmgr` 之下
- 保持 `PartitionEntryLBA = 2` 不变，避免破坏 XBL/UEFI 与 HyperOS 启动

作为子模块集成于 [SharkyWoA-sheng](https://github.com/SharkyWoA/SharkyWoA-sheng)。

## 许可证

本项目采用 **GNU Affero General Public License v3.0 或更高版本（`AGPL-3.0-or-later`）** 开源，详见 [LICENSE](LICENSE)。
