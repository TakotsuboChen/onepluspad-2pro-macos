<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 外置 USB-C NVMe 使用指南

本仓库是 [`yzddmr6/onepluspad-2pro-macos`](https://github.com/yzddmr6/onepluspad-2pro-macos) 的扩展分支，当前提供外置 USB-C NVMe 原生启动与断电休眠。已有 `macos_esp` 和 `macos_nvram` 时保留内置 Android 数据；原厂新机首次安装需新建这两个引导分区并清空一次 Android 数据。

> **反馈说明**：上游已在 [`#1047`](https://github.com/yzddmr6/onepluspad-2pro-macos/issues/1047) 明确不收录外置启动。本分支相关问题请提交到[本仓库 Issues](https://github.com/TakotsuboChen/onepluspad-2pro-macos-ext/issues)，不要提到上游仓库。

---

## 为什么要做这个分支 & 存储占用

- **背景与初衷**：上游已在 [`#1047`](https://github.com/yzddmr6/onepluspad-2pro-macos/issues/1047) 明确不收录外置启动。本分支在不改动上游 `main` 和 `dev` 镜像的前提下，把 macOS 装到外置 USB-C NVMe 盘上，省下平板内置 UFS 空间，并加上断电休眠，整夜 9h48m 掉电 `1%`。
- **内置 UFS 占用（合计仅 `1.01 GiB`）**：无内置 `macos` 分区，仅创建 **`1 GiB` `macos_esp`**（实机已用约 `613 MB` / 剩余 `409 MB`，含 `BOOT.BIN`、`BOOT.PREV.BIN`、原厂备份与在线安装环境）+ **`8 MiB` `macos_nvram`**。
- **外置 NVMe 占用**：使用**整盘**（图形化 `install-external` 要求 ≥ 48 GiB，本地源码 `system_disk.py` 最低 ≥ 24 GiB，推荐 ≥ 128 GiB）；macOS 系统卷实测约占 **`13 GiB`**（`237.5 GiB` 盘上剩余约 `198 GiB+` 可用）。

---

## 与上游内置 UFS 版的对比

| 维度 | 上游 `yzddmr6/onepluspad-2pro-macos` | 本分支 `ext` |
| :--- | :--- | :--- |
| **macOS 系统盘位置** | 内置 UFS `macos` 分区 | 外置 USB-C NVMe 整盘（512 B 扇区 GPT） |
| **是否改动内置 Android 数据** | 全新安装需重分区并清空 | 已有 `macos_esp` 时完整保留；纯原厂新机首次切分 `macos_esp`/`macos_nvram` 会清空一次 Android 数据 |
| **存储链路与速度** | 内置 UFS（顺序读约 4.35 GB/s） | USB 3.2 Gen 1（5 Gbps 限速，实测约 400–450 MB/s） |
| **深度休眠（`s2idle`）** | 约 2% / 晚 | 睡眠自动切断 USB-C 5 V VBUS + 盘代理冻结/验 `xid` 续播；整夜 9h48m 掉电 `1%`（`62% -> 61%`，约 `0.10%/h`，DDR 驻留 `99.86%`） |
| **OTA 在线更新** | `ErhaiStatus` → 启动菜单 → `installer.img` | **完全一致**，端点指向本仓库 Releases（仅跟踪正式版） |
| **首次图形化安装** | `installer.img` 触控向导 | 同构 `installer.img`：拔电脑线插 NVMe 硬盘盒后自动弹出 `外置 USB 安装` 主按钮（单测全过，空白盘原厂新机首测持续收集中） |

---

## 硬件准备

1. **平板型号**：一加平板 2 Pro（OPD2413）、OPPO Pad 4 Pro（OPD2409）或 OnePlus Pad 3（OPD2415），已解锁 Bootloader。
2. **外置 USB-C NVMe 硬盘盒与 SSD**：
   - 建议使用支持 **512 B 逻辑扇区**的 M.2 NVMe SSD（图形化 `install-external` 要求 **≥ 48 GiB**，本地源码 `system_disk.py` 最低 ≥ 24 GiB，日常推荐 ≥ 128 GiB）；
   - 硬盘盒建议选用支持**关闭桥接芯片自动休眠（Idle/Standby Sleep）**的常见主控（如 RTL9210B 类桥接芯片）并搭配稳定的 USB-C 数据线。避免使用会自行断链掉盘且不支持禁用的硬盘盒固件。
   - **重要**：连接至 USB-C 的外置盘在**全新写入**时会清空该外置盘全部数据，请提前备份外置盘资料。
3. **电量与供电**：首次安装或执行 OTA 更新前建议保持平板电量 ≥ 30%，若使用扩展坞或外置盘功耗较高，建议优先确保连接可靠。

---

## 使用方式 A：与上游一致的图形化安装与 OTA 更新（推荐）

本分支的 Release 与上游使用完全相同的 **7 个官方同构资产**（`erhai-prebuilt-{boot,host-tools,kernel,userland}.tar.zst`、`installer.img`、`prebuilt-manifest.json`、`PREBUILT-SHA256SUMS`），且更新源已切换至本仓库 Releases（仅识别纯净三段式正式版 `vMAJOR.MINOR.PATCH`，忽略 `prerelease`）。

### 1. 日常 OTA 更新（体验与上游完全一致）

1. 在 macOS 桌面右上角打开 **ErhaiStatus**，检测到本仓库新正式版后点击 **“重启并更新”**；
2. 平板重启进入统一启动菜单，选择 **“安装与更新”**；
3. 在触控界面点击 **“检查新版本”** → **“更新到 vX.Y.Z”**；
4. 安装器自动识别外置 USB-C NVMe 系统盘（512 B 扇区 GPT + APFS 容器），**不会格式化或改动外置盘用户数据**；仅原子替换内置 `macos_esp` 中的引导文件（`BOOT.BIN` 自动备份为 `BOOT.PREV.BIN`）、`VERSION`、`UniXNU.efi` 与 `Ext4Dxe.efi`；当上游 `firmware/` 变动（如 `v1.1.0` → `v1.2.0`）时，还会更新当前活动槽位 `boot_a` 或 `boot_b`。`krunkit` 等用户态组件随 `BOOT.BIN` 的 Project 卷交付，无需写入外置盘；
5. 自动识别当前活动槽位（`boot_a` 或 `boot_b`），完成后重启直接进入新版本 macOS。

### 2. 首次启动 / 进入安装环境

1. 从本仓库 [Releases](https://github.com/TakotsuboChen/onepluspad-2pro-macos-ext/releases) 下载 `installer.img`；
2. 按上游 [`docs/INSTALL.md`](INSTALL.md#启动安装环境) 的步骤进入 `fastboot` 并临时启动 `installer.img`（`fastboot boot installer.img`）；
3. 进入触控欢迎页后，**拔掉电脑数据线并插上外置 USB-C NVMe 硬盘盒**；安装环境会自动退出 gadget 切回 Host 模式，并在约 1.5–2 秒内自动刷新显示 **`外置 USB 安装`** 主按钮（若暂未出现请等待硬盘盒完成枚举）；
4. 点击 **`外置 USB 安装`** 并核对确认页提示：已有 `macos_esp` + `macos_nvram` 的平板仅清空外置盘并保留内置 Android 数据；纯原厂新机（无 `macos_esp`）会同时列出清空一次 Android 数据；**切勿误选右侧 `开始`（内置 UFS 全新安装）**。

---

## 使用方式 B：进阶本地源码构建与写盘

如果你希望从源码自行构建，或需要直接将 macOS 镜像写入空白外置 USB-C NVMe：

### 1. 拉取分支

```bash
git clone https://github.com/TakotsuboChen/onepluspad-2pro-macos-ext.git
cd onepluspad-2pro-macos-ext
```

### 2. 写入外置 USB-C NVMe 系统盘

`image/system_disk.py` 提供带多重安全护栏的 Python API，在 Linux（或通过 `usbipd` 挂载 USB 盘的 WSL2）下调用前请先用 `lsblk -o NAME,TRAN,SIZE,MODEL,MOUNTPOINT` 核对整盘设备节点（如 `/dev/sdX`）：

- 强制校验：USB 总线、整盘节点（拒绝分区节点）、未挂载、未作为 RAID/DM 底层、无活动 swap、逻辑扇区 512 B、容量 ≥ 24 GiB；
- 持有 `O_EXCL` 独占锁，拒绝未经确认的已有 GPT Disk GUID（需显式传 `expected_disk_guid`），拒绝常见文件系统签名误覆盖；
- 写后回读校验保护性 MBR 以及主/备 GPT CRC 与 Disk GUID。

```python
from pathlib import Path
from image import system_disk

# 先只读校验目标整盘，确认 size / existing_gpt_guid
info = system_disk.verify_external_target("/dev/sdX")
print(info)

# os_image、uuids 与 mkapfs 取自 tools/build 构建产物
system_disk.write_external_disk(
    os_image=Path("path/to/macos-os.img"),
    device="/dev/sdX",
    uuids=uuids,
    mkapfs="path/to/mkapfs",
    # 若目标盘已有 GPT，必须显式传入 Disk GUID 二次确认：
    # expected_disk_guid="XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX",
)
```

### 3. 构建启动镜像（ESP + 持久化模式）

按上游 [`docs/BUILD.md`](BUILD.md) 准备好依赖后：

```bash
tools/build desktop --inputs /path/to/inputs --output /path/to/build \
    --esp --persistent-data --reset-after 0 --model opd2413 \
    --disk-size-mib <TARGET_MIB>
```

（若为其他已支持型号，请替换 `--model` 为 `opd2415` 或 `opd2409`。）  
将生成的 `BOOT.BIN` 写入内置 `macos_esp` 的 `/EFI/DARWIN/BOOT.BIN`（**保留原有的 `IDENTITY.BIN` 不要覆盖**）。

---

## 与上游的全部差异（薄补丁栈）

本分支仅在上游正式版之上维护 4 块高度内聚的修改（**不改动 `kernel.macho`、GPU、显示、Wi-Fi、音频与桌面用户态**）：

| 模块 | 主要文件 | 作用与上游状态 |
| :--- | :--- | :--- |
| **外置写盘与安装/OTA** | `image/system_disk.py`、`tools/installer/{layout,boot_slot,tablet}.py`、`boot/installer/ui/ui.c`、`tests/` | 安全写入 512 B 扇区外置 USB GPT 系统盘；支持 `external-macos` / `linux-external-macos` 布局、A/B 槽位与外置盘无损 OTA |
| **只读 UFS 与空 Data 盘**（`storage`） | `Sm8750ExternalRoot.h`、`NativeUfs.cpp`、`RootLayout.h`、`NativeRamBlock.cpp` | 内置 LUN 0 无 `macos` 分区时保持 UFS 只读就绪（供 ADSP/Wi-Fi/蓝牙/传感器/`macos_nvram`），跳过空的易失 Data 盘 |
| **VBUS 断电深睡与磁盘代理**（`usb` / `power`） | `Sm8750UsbHost`、`Sm8750XhciHost`、`ErhaiUsbDiskProxy`、`ErhaiPower` | `s2idle` 前同步刷盘、冻结并校验 `xid`，切断 USB-C 5 V VBUS；唤醒复电重枚举校验 `xid` 后零错回放在途/排队写入，含无界 drain 修复与 PM 延迟重挂 |
| **分支分流与云端 CI** | `boards/erhai/status-profile.json5`、`tools/build-support/prebuilt.py`、`tools/installer/tablet.py`、`tools/installer-build`、`.github/workflows/` | 更新端点指向本仓库并仅跟踪正式版；每 4 小时跟进上游 `main` 新正式版并跑宿主单测；构建时将 CalVer `VERSION` 写入 `installer.img` |

（DWC3 5 Gbps Gen 1 限速已合入上游 `v1.2.0` 正式版。）

---

## 真机实测数据与已知限制

### R20 长睡实测（`v1.1.0` 基线：外置 USB-C NVMe + 真·断电 `s2idle`）

- **测试条件**：手动触发 `Software Sleep`，连续休眠 **`3060.754 s`（51 分 0 秒）**，电源键唤醒，期间外置 SSD 指示灯完全熄灭（5 V VBUS 切断）。
- **零崩溃 / 零重启**：`kern.boottime` 不变，`last_reset: an orderly restart`，`last_panic: none`，`driver cancels 0`，`rpmh-tx err:0`。
- **深度休眠驻留率**：`cxsd` **99.83%**（`3055.645 s`）、`ddr` **99.85%**（`3056.307 s`）、`apss` **99.90%**（`3057.661 s`）。
- **复电重枚举速度**：唤醒后 **`2.861 s`** 完成上电、重枚举与 `xid` 一致性校验（`rebind #1`）。
- **I/O 与代理零错误**：`enqueued 6738 == replayed 6738`，`queued 0`，`inFlight 0`，`replayErr/completeErr/submitErr/syncTimeouts/wrapFull/lastSyncRc` 全为 `0`；累计读取 `9.76 GB`、写入 `712.66 MB` 零错误零重试。
- **待机掉电**：51 分钟短测 `65% -> 65%`（**`0%`**）；**整夜 `35,306 s`（`9 小时 48 分钟`）实测 `62% -> 61%`（仅掉 `1%`，约 `0.10%/h`；即便按 `±1%` 电量计量化误差上界 `2%` 计，亦仅 `0.20%/h`）**。
- **连续 6/6 轮休眠/唤醒（含自动 `Idle Sleep` `597 s` 与二次连睡 `rebind #6`）**：累计深睡 `39,497.079 s`（`10.97 h`），`suspends 6 (aborted 0)`、`driver cancels 0`，`cxsd 99.83% / ddr 99.86% / apss 99.90%`，`enqueued 12,093 == replayed 12,093`，累计读 `10.93 GB` / 写 `1.91 GB` 全 `0 err / 0 retry`。

### `013d5961`（变基后等效 `6c223ced`，`keep-xhci` + `nub::joinPMtree` + `0x13 pre-sync`）唤醒死锁修复实测

为消除 VBUS 断电 `s2idle` 唤醒时偶发的 `30 s` `pm=1` AB-BA 死锁（以及 `IOPMrootDomain` 双父边引发的看门狗复位与 `0x14` 竞态取消），后续版本引入 `Sm8750UsbHostNub::joinPMtree()` 重定向电源树、`keep-xhci` 保留控制器电源上下文并在 `PMRD 0x13` 预刷盘：

- **4/4 轮连续实测（`aborted 0`，零重启 zero panic）**：`total 133,138 ms`，`cxsd 132.510 s / ddr 132.538 s`（**`99.53%`** 深度睡眠），`0x13 pre-sync` 4/4 轮均 **`5 ms`**。
- **唤醒耗时与零错误**：Wake #1–#4 分别为 `3.439 s` / `3.420 s` / **`0.324 s`**（未踩冷页时秒开）/ `3.093 s`，`timed out` **`0` 次**；`ProxyStats` `rebinds=4`，`enqueued 10,436 == replayed 10,436`，`inFlight=0`，`completeErr/replayErr/submitErr/syncTimeouts=0`。

### 已知限制

1. **吞吐上限为 USB 3.2 Gen 1（5 Gbps）**：受控制器信号稳定性与上游 `force_gen1` 约束，顺序读写低于内置 UFS，日常桌面开发与网页浏览流畅。
2. **硬盘盒兼容性**：若使用会强制进入私有深度休眠且无法唤醒的桥接固件，可能导致唤醒重枚举超时或拒绝重挂；RTL9210 桥接芯片已启用 `usb-storage.quirks=0bda:9210:u` 强制 BOT 模式以提升稳定性。
3. **当前已验证自动 `Idle Sleep` 与连续多轮休眠**：零 panic / 零错误；仍建议跨不同硬盘盒主控持续回归反馈。
4. **版本号规则（`vYY.M.REV` + Immutable Releases）**：`ErhaiStatus` 与安装器仅接受纯净三段式 `vMAJOR.MINOR.PATCH` 且忽略 `prerelease`。自 `v1.1.0` 之后，本仓库切换为**独立无前导零 CalVer `vYY.M.REV`**（如 `v26.12.1` → `v27.1.1`，避免与上游 `v1.x` 撞车并 100% 兼容现有三段式客户端），在 Release 正文首行与 `prebuilt-manifest.json` 中标注上游基线（`upstream_tag`），并通过 `--release-version` 将实际 CalVer 写入 `installer.img` 内的 `release.json`、`erhai-installer.json` 与 `src/VERSION`；预发布直接沿用纯净 `vYY.M.REV` Tag 与 GitHub `Pre-release` 徽章，验证通过后原地转正为 `Latest`（零重编）。历史 `v1.0.1` / `v1.1.0` 永久保留不删改；启用 GitHub **Immutable Releases** 后，新发布的 Tag 与资产不可覆写。
5. **虚拟机 `krunkit` 注意事项**：`v1.2.0` 起系统已自带 `krunkit`，使用 Docker 或 Linux 虚拟机时请勿通过 Homebrew 安装 `krunkit`，会覆盖系统内置版本导致无法启动；用法见 [`userland/virt/README.md`](../userland/virt/README.md)。

---

## 分支拓扑与给上游提 PR（完全隔离）

- **`main` / `dev`**：与上游 `yzddmr6/onepluspad-2pro-macos` 严格快进同步，**不包含任何自定义提交**。
- **`ext`**：默认发布分支，仅叠加外置启动补丁栈与本仓库自动化配置。
- **给上游提交非外置启动功能 PR**：永远从 **`origin/dev`** 切出干净分支，不要从 `ext` 切：

```bash
git fetch origin
git checkout -b fix/your-topic origin/dev
# ... 修改、提交、跑 tools/pr-check ...
git push fork fix/your-topic
# 在 GitHub 将 PR 目标设为 yzddmr6/onepluspad-2pro-macos 的 dev 分支
```

上游合入后，本分支下次自动同步 rebase 时会自动消除重复补丁，补丁栈始终保持极简。

---

## 自动同步与发布流程

- **同步保护**：`.github/workflows/sync-upstream.yml` 每 4 小时（`17 */4 * * *` UTC）同步上游并跑宿主单测。rebase 冲突或单测失败时自动暂停并开同步告警 Issue；检测到上游新正式版时只构建 `draft` 候选版并单独开待验收 Issue，绝不直接发为 `Latest`。
- **三通道发版**：
  1. **`artifact`**：默认模式，只上传 7 天 CI 产物用于本机自测，不碰 GitHub Releases。
  2. **`draft` / `prerelease`**：先建 Draft 上传全部 7 个资产并通过校验与隐私扫描；维护者优先在 `artifact` 或 `Draft` 阶段完成冒烟验证（未公开不占号），确认需要社区测试再转为 `prerelease` 锁定不可变字节（默认更新器自动忽略）。若已公开的 `prerelease` 发现缺陷，直接跳过该版本号并在旧版顶部标注作废说明，绝不复用或原地覆写。
  3. **`promote-release.yml`**：经分级浸泡（普通修复至少 24 小时合并发版，驱动或安装改动 72 小时到 7 天，电源或引导改动 1 到 2 周）并覆盖冷启动、重载、热插拔与多轮休眠唤醒后，勾选 `confirm_soak` 并通过 `release` 环境审批，核对 7/7 SHA-256 与 Sigstore 验签再转正为 `Latest`，全程不覆写资产。
- **坏版处理**：已发布正式版出现严重问题时，先改为 `Pre-release` 摘掉 `Latest`，在正文顶部写明故障与回滚方法，再用最小改动发更高版本号的新版。
- **云端构建**：全部跑在 `ubuntu-latest`，复用上游未改动组件，在 `ghcr.io/yzddmr6/erhai-macos-build` 容器里重编 6 个原生 kext（`NativeUfs`、`NativeRamBlock`、`ErhaiPower`、`Sm8750UsbHost`、`Sm8750XhciHost`、`ErhaiUsbDiskProxy`），再组装 `installer.img`。

---

## 故障回滚与排查

1. **OTA 更新后无法启动**：进入恢复/Android 挂载内置 `macos_esp`，将 `EFI/DARWIN/BOOT.PREV.BIN` 改回 `BOOT.BIN` 即可秒回上一版本（**保留 `IDENTITY.BIN` 不要删改**）。
2. **报告问题时请附上**：平板型号、活动槽位（`a`/`b`）、硬盘盒主控类型、Release 版本号、以及 `EFI/DARWIN` 下的相关日志/报错截图。
