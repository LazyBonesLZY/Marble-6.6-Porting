# Marble 6.6 Porting

Redmi Note 12 Turbo／POCO F5（Marble）的 Android 内核适配审计仓库。以已验收的 r31 Group E 为基准，记录出厂 5.10 到 6.6 的修复、原厂 Android 用户态输入和离线回归方法。裸 GKI 与 Nova 使用同一套经过 ABI 核对的 Group E 驱动。

- [修复过程与 A–E 实机对照](docs/FIX-HISTORY.zh.md)
- [当前 6.6.165 Rootless 内核的离线准备](docs/OFFLINE-ROOTLESS.zh.md)
- [历史 r31 修复和驱动资料](docs/REPRODUCE.zh.md)
- [OPlus 调度与内存适配、开关及验证](docs/OPLUS-MARBLE.zh.md)
- [ColorOS 游戏调度、GEAS 建议和 FreqQoS 仲裁](docs/MARBLE-SCHED-ASSIST.zh.md)
- [M16T 面板物理 DPI 兼容修复](docs/REPRODUCE.zh.md#marble-m16t-面板物理-dpi)
- [用户态兼容层源码、构建和显示库适配说明](docs/USERSPACE-COMPAT.zh.md)
- [需自备的二进制与历史差异](docs/VENDOR-INPUTS.zh.md)
- [18 项历史 vendor 文件清单](config/vendor-binary-inputs.json)及[模块映射](config/module-layout-reference.json)
- [上游与工具链锁定](config/upstream-lock.json)和[验收记录](verification/)和[本次补丁与 ABI 复验](verification/audit-source-recheck.txt)
- [许可与鸣谢](NOTICE.md)（原创文档与整理的验证资料采用 CC BY 4.0）

这里的复现目标是相同功能和可验证的 ABI、依赖、签名及运行结果。既往实测的 Image／模块哈希用作参照。重新签名或改变构建环境会改变哈希。完整历史卡刷 ZIP 的原始载荷、配套工具和发布密钥各有独立来源。Recovery 独立维护。

历史 r31 Android 安装流程读取目标槽的原分区、重建并回读。此处提供变更流程和离线复现指引。文中的实机结果均来自已存档的试验。
