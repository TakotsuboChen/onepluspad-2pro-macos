# 外置 USB-C NVMe 启动分支说明 / External USB-C NVMe Branch Guide

本仓库是 [`yzddmr6/onepluspad-2pro-macos`](https://github.com/yzddmr6/onepluspad-2pro-macos) 的**薄补丁栈软分叉（Soft Fork）**。

- **`main` / `dev`**：与上游严格保持快进同步，不含任何自定义修改。
- **`external-usb-nvme`**：基于上游 `dev` 叠加的**外置 USB-C NVMe 启动补丁栈**（仅 3 个独立提交，跟随上游 `dev` 定期 `rebase`）。

> **重要提示**：上游维护者已在 [`#1047`](https://github.com/yzddmr6/onepluspad-2pro-macos/issues/1047) 中明确说明**不收录外置硬盘启动**（以免增加第二套安装、更新与恢复路径的维护成本），同时将通用的 5 Gbps 限速修复（`#1051` → `e1520327` / `d580cd27`）合入 `dev` 随 `1.1.0` 发布。  
> **与外置硬盘启动相关的问题请在本仓库提交 Issue，不要提交到上游官方仓库。**

---

## 与上游 `dev` 的全部差异（仅 3 个提交）

| 顺序 | 提交内容 | 上游状态 |
| :--- | :--- | :--- |
| 1 | `image/system_disk.py` + `tests/image/test_external_disk.py`：新增 `verify_external_target()` 与 `write_external_disk()`，支持将 512 B 扇区双 APFS GPT 系统盘安全写入 Linux USB 整盘设备 | 仅本分支维护 |
| 2 | `Sm8750ExternalRoot.h`、`NativeUfs`、`RootLayout.h`、`NativeRamBlock`：在内置 LUN 0 无 `macos` 分区时保持 UFS 只读就绪（供 ADSP/Wi-Fi/蓝牙/传感器/`macos_nvram` 使用），并跳过空的易失 Data 盘 | `#1049` 已关闭，本分支维护 |
| 3 | `UsbHostSleep.h`、`Sm8750UsbHost`、`Sm8750XhciHost`、`XhciSleepProp.h`：`s2idle` 期间经 U3 + `CMD_CSS`/`CMD_CRS` + `IOPlatformWakeAction`（优先级 `40000u`）保持 xHCI 主机状态不断连 | `#1050` 评审中；上游合入后下次 `rebase` 移除 |

（原本的 `force_gen1 = true` 5 Gbps 限速补丁已被上游吸收到 `dev`，本分支直接继承上游版本，不再重复携带。）

---

## 快速上手

### 1. 拉取分支

```bash
git clone -b external-usb-nvme https://github.com/TakotsuboChen/onepluspad-2pro-macos-external-nvme.git
cd onepluspad-2pro-macos-external-nvme
```

### 2. 写入外置 USB-C NVMe 系统盘

`image/system_disk.py` 当前提供的是带多重安全校验的 **Python API**（暂未封装独立 CLI 子命令），在 Linux（或通过 usbipd 挂载 USB 盘的 WSL2）下调用 `write_external_disk()` 前请确认目标盘为整盘节点（如 `/dev/sdX`）：

- 强制校验 USB 总线、整盘节点（拒绝分区节点）、未挂载、未作为 RAID/DM 底层、无活动 swap、逻辑扇区 512 B、容量 ≥ 24 GiB；
- 持有 `O_EXCL` 独占锁，拒绝未确认的已有 GPT Disk GUID（需显式传入 `expected_disk_guid`），拒绝已有 MBR/LUKS/APFS/exFAT/NTFS/ext 签名；
- 写后回读校验保护性 MBR 以及主/备 GPT CRC 与 Disk GUID。

示例签名：

```python
from pathlib import Path
from image import system_disk

# 先只读校验目标设备，确认 size / existing_gpt_guid
info = system_disk.verify_external_target("/dev/sdX")
print(info)

# os_image、uuids 与 mkapfs 取自 tools/build 的构建产物
system_disk.write_external_disk(
    os_image=Path("path/to/macos-os.img"),  # 已有 NXSB 仅重排时可为 None
    device="/dev/sdX",
    uuids=uuids,
    mkapfs="path/to/mkapfs",
    # 若目标盘已有 GPT，必须显式传入 Disk GUID 二次确认：
    # expected_disk_guid="XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX",
)
```

> **警告**：写入会覆写目标整盘数据，操作前请务必用 `lsblk -o NAME,TRAN,SIZE,MODEL,MOUNTPOINT` 核对设备名。

### 3. 构建启动镜像与持久化配置

按上游 [`docs/BUILD.md`](BUILD.md) 准备输入与依赖后，使用持久化数据与 ESP 模式构建：

```bash
tools/build desktop --inputs /path/to/inputs --output /path/to/build \
    --esp --persistent-data --reset-after 0 --model opd2413 \
    --disk-size-mib <TARGET_MIB>
```

（若使用其他已支持型号，请将 `--model` 替换为 `opd2415` 或 `opd2409`；不加 `--reset-after 0` 时默认会在 300 秒后复位。）

- 将生成的 `BOOT.BIN` 放入内置 `macos_esp` 分区的 `/EFI/DARWIN/BOOT.BIN`（保留原有的 `IDENTITY.BIN` 不要覆盖）。
- 详细主机端测试可在仓库根目录运行 `tests/image/test_external_disk.py` 以及 `tests/host-tests.toml` 中登记的相关测试项。

---

## 已知限制与后续计划

1. **待机功耗偏高（目前保持 VBUS 不断电）**：`s2idle` 期间为了避免外置根盘掉线，USB-C OTG 5 V VBUS 保持供电；实测在 RTL9210B + PM9A1 硬盘盒（关闭盒体自动休眠固件配置）上约 3%/小时，高于内置 UFS（约 2%/晚）。**睡眠断 VBUS + `IOBlockStorageDevice` 代理方案正在独立实验分支验证，未完成真机测试前不并入本分支。**
2. **未插盘启动兜底**：自动检测无盘并快速重启回 `UniXNU` 菜单的逻辑暂未合入本分支；启动前请保持外置硬盘已连接。
3. **无独立命令行写盘器**：`image/system_disk.py` 的 CLI 封装待后续补齐。

---

## 同步上游（维护与二开参考）

本仓库已配置 `.github/workflows/sync-upstream.yml`（每天定时与手动触发）：自动快进同步 `main`/`dev`、在临时分支试 `rebase external-usb-nvme`、检查双语 README 横幅并跑通 5 项宿主单测；若遇到冲突或未配置含 `Workflows` 写权限的 `SYNC_TOKEN` Secret，会暂停推送并在本仓库开一条提醒 Issue。

本地手动同步：

```bash
git remote add upstream https://github.com/yzddmr6/onepluspad-2pro-macos.git
git fetch upstream

git checkout main && git merge --ff-only upstream/main
git checkout dev && git merge --ff-only upstream/dev
git checkout external-usb-nvme && git rebase upstream/dev
```

---

## English Summary

This repository is a **thin soft fork** of [`yzddmr6/onepluspad-2pro-macos`](https://github.com/yzddmr6/onepluspad-2pro-macos):

- `main` and `dev` strictly fast-forward mirror upstream.
- `external-usb-nvme` carries only three commits on top of upstream `dev`: (1) guarded raw 512 B USB disk writer helpers in `image/system_disk.py`, (2) read-only `NativeUfs` without an internal `macos` partition plus skipping an empty volatile Data disk (`#1049`), and (3) `s2idle` xHCI state preservation via U3 + `CMD_CSS`/`CMD_CRS` + `IOPlatformWakeAction` (`#1050`, still under upstream review). Upstream's merged `force_gen1 = true` cap (`e1520327` / `d580cd27`) is inherited directly.
- Upstream closed `#1047` as out-of-scope (`not_planned`). Please open external-NVMe issues **in this fork**, not upstream.
- Known caveat: `s2idle` keeps 5 V OTG VBUS powered to avoid dropping the root disk (~3%/h measured on an RTL9210B + PM9A1 enclosure with enclosure sleep disabled vs ~2%/overnight on internal UFS). An experimental VBUS-cut sleep proxy is kept separate pending hardware verification.

Licensed under `BSD-2-Clause-Patent` (`LICENSE`). Original copyright belongs to `yzddmr6` and contributors.
