# Marble 6.6 Porting

面向 **Redmi Note 12 Turbo / POCO F5（代号 `marble`，SM7475 / Waipio-Ukee）** 的 Android 15 GKI **6.6.165** 内核与外置驱动移植仓库。

当前主开发分支 `marble66-cos17` 面向 **ColorOS 17** 适配，采用 **纯 Rootless GKI（`CONFIG_KSU=n`）+ 28 组外置厂商模块** 构建架构，在保留 GKI KMI / BTF 稳定性的前提下完成硬件驱动、OPlus 调度/内存/网络/存储子系统以及上游 `sm8450-6.6` 缺陷修复的集成与自动化验证。仓库同时完整保留历史 r31 Group E 与 Nova 内置配方用于审计与对照。

## 规格概览

| 项目 | 说明 |
| --- | --- |
| 目标机型 | Redmi Note 12 Turbo / POCO F5 (`marble`) |
| 平台 / 架构 | Qualcomm SM7475 (`ukee` / `waipio`)，ARM64，4 KiB 页大小 |
| 内核基线 | Linux `6.6.165`（`android15-6.6`，KMI Generation 8） |
| 上游源码 | `tgiraud2007/android_kernel_xiaomi_sm8450-{6.6,modules-6.6,devicetrees-6.6}`（版本锁定见 [config/upstream-lock.json](config/upstream-lock.json)） |
| 编译工具链 | AOSP Clang `r510928`（LLVM 18，ThinLTO）+ 固定版 `dtc v1.7.2` |
| 构建变体 | CI 默认构建 `rootless`（GKI `Image` + 签名外置 `.ko` + 签名验证通过的 `dtbo.img`） |
| 质量门禁 | 宿主机 C/契约回归套件、确定性 GKI release 校验、全量模块 CMS 签名与 `Image` 证书比对、`depmod` 零未解析符号、BTF 一致性 |

## 核心适配与修复范围

- **平台与硬件使能**：Group E 原生 QSEECom / SMCInvoke 监听分发（Widevine L1 / `HW_SECURE_ALL`）、M16T（`36_02_0a` / `36_0d_0b`）显示与全景 AOD / 物理 DPI / ESD 恢复、Goodix GT9916R 触控（休眠唤醒、手势、游戏模式、DMA SPI 缓冲与生命周期硬化）、音频（AW882xx / WCD938x MBHC / LPASS-CDC TX & VA）、相机（Synx v1 / 资源回滚）、WLAN（QCA6490 恢复与空闲关断）、蓝牙（`btpower` 5.10 HAL 兼容与卸载收敛）、IPA / RMNET、VIDC 编解码、UFS / ICE 待机恢复、电池与快充遥测、触觉马达。
- **ColorOS 17 / OPlus 子系统**：WALT / UX `sched_assist`、GEAS 与 FreqQoS 仲裁、`oplus_mm` / HybridSwap / ZRAM / MGLRU、前台 I/O（FGIO）、HANS、DFR、网络（WCC / TCP / GRO）、`healthinfo` 与 `devinfo`。
- **上游缺陷同步与稳定性治理**：持续审查并同步 `tgiraud2007` `seventeen` / `seventeen-qpr2` 经验证的崩溃与竞态修复（含 `mtdoops` 映射、WALT `mvp_locking` 空指针/ww_mutex 防护、非对称 RT `pull_rt_task` 容量适配、`btpower` 结构体越界修复、WLAN REO 运行时 PM 与丢失状态回收、LPASS-CDC 计数器下溢与卸载 UAF、VIDC 级别/色域/范围修正、Goodix 启动竞态与事件 ACK 时序、DSI 亮屏状态同步及深睡待机/统计修复），同时对会破坏 Android GKI 6.6 KMI 的上游改动（如 KGSL `rt_mutex`）保持显式隔离。

## 目录结构

| 路径 | 用途 |
| --- | --- |
| [ci/](ci/) | 源码恢复（`marble-sources.sh`）、确定性版本标识（`marble_release.py`）、内核与 28 组模块构建（`marble-build.py`）、DTBO 往返与 AVB 验签（`dtbo.py`）、全量模块签名与依赖校验（`marble-verify.py`） |
| [config/](config/) | 上游与工具链锁定清单（`upstream-lock.json`、`nova-lock.json`）、内核配置片段与 KMI 符号白名单（`config/kernels/`）、板级构建次序与模块布局参考 |
| [patches/](patches/) | 按层次维护的主线内核补丁（`patches/kernel/`）、外置驱动补丁（`patches/drivers/`）、ThinLTO、设备树与历史 Nova 补丁 |
| [kernel-overlay/](kernel-overlay/) | ColorOS 17 新增内核子系统源码（OPlus 调度、内存、网络、存储、电池、DFR 等），构建时按零冲突校验覆盖至源码树 |
| [drivers/](drivers/) / [include/](include/) | 独立维护的内核侧板级驱动与公共头文件（`mihw`、`xiaomi_fingerprint` 等） |
| [userspace/](userspace/) | 三个自研用户态兼容层源码、符号导出表与构建脚本（MIT 许可） |
| [verification/](verification/) | 宿主机 C 模型、静态契约、补丁堆栈重放与实机验证记录 |
| [docs/](docs/) | 架构设计、离线构建、子系统移植与历史复现文档 |
| [history/](history/) | 历史 r31 Widevine A–D 试验补丁归档 |
| [LICENSES/](LICENSES/) | 仓库涉及的开源许可全文与上游版权声明 |

## 构建与验证

### GitHub Actions CI

完整自动化流程定义在 [.github/workflows/build-marble-66.yml](.github/workflows/build-marble-66.yml)：

1. 编译固定版 `dtc v1.7.2` 并验证带 AVB 签名的 `dtbo.img`。
2. 通过 `bash ci/marble-sources.sh` 恢复锁定上游源码、应用全套补丁与 `kernel-overlay/` 并拉取 AOSP Clang `r510928`。
3. 运行 `verification/` 下的宿主机 C 模型与结构契约测试套件。
4. 执行 `python3 -u ci/marble-build.py --kernel` 与 `--external` 构建内核及 28 组外置驱动。
5. 执行 `python3 -u ci/marble-verify.py` 完成全量 `.ko` strip、CMS 签名、证书比对、BTF 校验与 `depmod` 检查。

### 本地离线 Rootless 源码准备与验证

仅准备当前 `6.6.165` Rootless 内核源码与配置（不访问网络、不修改工作区外文件），详见 [docs/OFFLINE-ROOTLESS.zh.md](docs/OFFLINE-ROOTLESS.zh.md)：

```sh
bash ci/marble-sources.sh --offline-rootless /path/to/work_root
```

常用宿主机单测与契约检查示例：

```sh
bash -n ci/marble-sources.sh
python3 verification/test-marble-gki-release.py
python3 verification/test-marble-standby-fixes.py
python3 verification/test-marble-upstream-qpr2-fixes.py
python3 verification/test-marble-optfix29-3-fullreview.py --host-only
```

## 文档索引

### 核心构建与接口

- [现行 6.6.165 Rootless 内核的离线准备](docs/OFFLINE-ROOTLESS.zh.md)
- [OPlus 调度与内存适配、开关及验证](docs/OPLUS-MARBLE.zh.md)
- [ColorOS 游戏调度、GEAS 建议和 FreqQoS 仲裁](docs/MARBLE-SCHED-ASSIST.zh.md)
- [ColorOS 原厂接口覆盖和依赖](docs/OPLUS-COLOROS-COVERAGE.zh.md)
- [用户态兼容层源码、构建和显示库适配说明](docs/USERSPACE-COMPAT.zh.md)
- [需自备的本地二进制输入与发行边界](docs/VENDOR-INPUTS.zh.md)

### 子系统专项移植记录

- [内存与后台管理移植](docs/MARBLE-MM-PORT.zh.md)
- [前台 I/O 接线](docs/MARBLE-FGIO.zh.md)
- [网络接口与机制移植](docs/MARBLE-NET-PORT.zh.md)
- [触控游戏模式移植](docs/MARBLE-TOUCH-PORT.zh.md)
- [充电与电源适配](docs/MARBLE-CHG-PORT.zh.md)

### 历史归档与审计清单

- [修复过程与 Widevine A–E 实机对照](docs/FIX-HISTORY.zh.md)
- [历史 r31 修复、驱动复现与 M16T 物理 DPI 兼容](docs/REPRODUCE.zh.md)
- [上游与工具链版本锁定](config/upstream-lock.json) · [18 项历史 vendor 输入清单](config/vendor-binary-inputs.json) · [模块布局参考](config/module-layout-reference.json)
- [验收记录目录](verification/) · [补丁与 ABI 复验摘要](verification/audit-source-recheck.txt)

## 复现边界与声明

- 本仓库的复现目标是等价的功能行为与可验证的 KMI / ABI、模块依赖、CMS 签名与运行结果；重新签名或变更构建环境会改变最终镜像哈希。
- 厂商专有载荷、固件与 Recovery 不在本仓库分发范围之内，需由使用者从合法渠道获取并核对路径与摘要（见 [docs/VENDOR-INPUTS.zh.md](docs/VENDOR-INPUTS.zh.md)）。

## 许可、署名与鸣谢

完整条款与上游声明见 [NOTICE.md](NOTICE.md)：

- **项目文档与验证资料**：基础说明与历史验证资料由 **ZeroArch** 以 [CC BY 4.0](LICENSES/CC-BY-4.0.txt) 发布；`marble66-cos17` 分支在此基础上进行了 ColorOS 17 适配、后续补丁文档与维护更新。复用时请保留 ZeroArch 署名、许可链接并注明修改。
- **用户态兼容层**：[userspace/](userspace/) 下文件采用 [MIT 许可](LICENSES/MIT.txt)。
- **内核与驱动补丁**：[patches/](patches/)、[kernel-overlay/](kernel-overlay/)、[drivers/](drivers/) 及构建配置遵循所对应 Linux / 上游驱动目标文件的开源许可（主要为 [GPL-2.0](LICENSES/GPL-2.0.txt)，含 [Linux COPYING](LICENSES/Linux-COPYING.txt) 与 [Linux 系统调用例外](LICENSES/Linux-syscall-note.txt)；`ath_procfs.c` 等宽松许可文件声明单独保留于 [LICENSES/](LICENSES/)）。
- **致谢**：感谢 **ZeroArch**、Linux 内核社区、AOSP、`tgiraud2007` 及 SM8450 社区移植贡献者、Qualcomm Innovation Center、The LineageOS Project、SukiSU-Nova / KernelSU 社区及参与实机测试的反馈者。
