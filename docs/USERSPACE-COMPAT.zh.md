# 用户态兼容层

项目的触控、背光、FastRPC 三个小型兼容层来自早期 r31‑E 构建工作区。`userspace/` 包含对应 C 源码、符号导出表和可移植的构建脚本。C 源码与构建脚本采用 [MIT 许可](../LICENSES/MIT.txt)。替换库需和目标 ROM 的接口及加载配置匹配。

## 构建

使用带 AArch64 Android API 35 支持的 Clang 和 LLD。历史构建的触控和 FastRPC 使用 Clang 21。源代码与编译产物可放在不同目录，`OUT` 是本地输出目录。`ROM_VENDOR_LIB64`、`ROM_BIONIC_LIB64` 和 `ROM_VNDK_LIB64` 分别指向用户自行提供的目标 ROM vendor、Bionic 和匹配的 VNDK 库目录。请用同一底包或已验证的配套版本提供链接输入。[Android NDK 编译文档](https://developer.android.com/ndk/guides/other_build_systems)

~~~sh
CC=clang-21 ./userspace/build.sh touch "$OUT"

CC=clang-21 ./userspace/build.sh backlight "$OUT" \
    "$ROM_VENDOR_LIB64/libhidltransport.so" "$ROM_VENDOR_LIB64/libsdmutils.so"

CC=clang-21 ./userspace/build.sh rpc-heap "$OUT" \
    "$ROM_BIONIC_LIB64/libc.so" "$ROM_VNDK_LIB64/libdmabufheap.so"
~~~

- `libmarble_touch_compat.so` 只转换目标触控服务在 `/dev/xiaomi-touch` 上的旧版请求，其他 fd 的请求继续转发。它需要经验证的 TouchFeature 服务加载关系。
- `libmb_blfix.so` 提供经过 CFI 核对的背光回退。它依赖目标 ROM 的 `libsdmutils.so` 和 `libhidltransport.so`。加载方需满足下一节的行为。
- `libmrpc_heap.so` 为经验证的 FastRPC 库提供 `DmabufSetName`，其他 heap API 继续从底包的 `libdmabufheap.so` 解析。配套的厂商 RPC 文件见[本地输入清单](VENDOR-INPUTS.zh.md)。

可以用 `llvm-readelf -h -d --dyn-syms` 验证 AArch64、SONAME、依赖和导出。触控导出 `ioctl@@LIBC`，FastRPC 导出 `DmabufSetName`。背光应依赖目标 ROM 两个输入库，并保持 `NODELETE`。不同版本的工具链和链接输入可能改变历史文件 SHA‑256。

## 原厂显示库需要达到的行为

适配点是目标 composer 使用的 `libsdmcore.so`。历史基线见 [vendor 清单](../config/vendor-binary-inputs.json) 中该文件的 `base_sha256`。

1. 让显示库在自己的加载组加载 `libmb_blfix.so`。`libhidltransport.so` 和 `libsdmutils.so` 仍须能通过原接口解析。
2. 保持该加载组及其兼容函数在 `Sys::open_` 引用期间有效。历史实现使用 `NODELETE` 固定显示库的根加载组，避免 compositor 关闭句柄后留下悬空函数指针。
3. 打开旧 `brightness_clone` 或 `max_brightness_clone` 路径遇到 `ENOENT` 时，分别回退到标准内核背光的 `brightness` 或 `max_brightness` 节点。保留原路径成功的结果，权限和 I/O 错误沿原路径返回。写亮度、色彩、温控仍由原组件处理。
4. 验收真实 composer 进程加载及重开、手动调光、息屏唤醒、自动亮度与无细闪。自动亮度还需要独立的 `light_events` 接口及匹配的传感器 HAL。

这里记录显示库应达到的行为。厂商 `libsdmcore.so` 与修改后的二进制由使用者在许可范围内自行准备。此构建脚本仅生成三个自有兼容库。

### ColorOS 17：长时间息屏后的自动亮度

本次实机的 64 位 `citsensorservice@2.0-impl.so`（SHA-256 前缀 `0a80de01367f`，与历史 r31 载荷不同）通过 `/dev/mi_display/disp_feature` 订阅掩码 `0x83`：电源状态（0）、背光（1）、HBM（7）。只提供 `brightness_clone`（5）和 `51_brightness`（6）不足以更新这版屏下光感算法的背光记录。故障日志中，亮屏后 `AutomaticController` 收到连续的 `MAIN_LUX=0`，将目标从 3335 降到 5，约 2.5 秒后才恢复到 3101。

[M16T 背光事件补丁](../patches/drivers/marble-als-wake-backlight.patch)在完全 OFF 时报告背光归零，下一次点亮时报告面板成功写入的亮度，供算法重置滤波记录。AOD 退出时，如果背光写入先于 ON 通知，则等到 ON 再交付。没有改动亮度曲线、最低值、温控或传感器读数。补丁在 `msm_drm.ko` 中，不能只更新 `Image`。

- 离线：对应用完补丁的模块树执行 `python3 verification/test-disp-feature-als-events.py <模块树>`。
- 真机复验：固定环境光，开启自动亮度，分别关闭和开启全景 AOD，等待 `power_status` 进入完全 OFF 后再等数分钟亮屏。对照 `dumpsys display` 的 `BrightnessEvent` 和 `logcat` 里的 `MAIN_LUX`、`AutomaticController`、`Animating brightness`，检查 `policy=BRIGHT` 时是否仍从正常值跌到最低再回升。不要将超时前的 `policy=DIM` 当作故障。另测暗室、手动最低亮度及 AOD 直接唤醒。

## 构建复验

三份源码均用 Clang 21、LLD 与本地配套 ROM 输入重编为 AArch64 Android 共享库。产物 SHA‑256 全部与历史 r31 的对应项一致。[历史校验值](../config/vendor-binary-inputs.json)

触控与 FastRPC 的主机行为测试通过。ELF 检查通过，包括导出符号、SONAME、链接依赖和背光的 NODELETE。本次源码发布未重新上机验证。

## ColorOS：OPlus 软件 fence

Rootless 构建选中 **CONFIG_OPLUS_SYNC_FENCE=y**，在内核注册原名字符设备
**/dev/oplus_sync** 和 class **oplus_sync**。每次 open 分配独立软件 timeline：

- ioctl 0xc0285700 使用 40 字节结构（32 位阈值、32 字节名称、偏移 36 的 32 位 fd），返回真正的 Linux sync_file fd。
- ioctl 0x40045701 使用 32 位增量，只推进当前 open 的 timeline；fence 的 driver_name 为 **oplus_sync**。

[OnePlus SM8850 原驱动](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/graphics/oplus_sync_fence.c)
和[对应产品 Bazel 模块表](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/graphics/oplus_local_modules.bzl)
共同给出内核 ABI 和构建接入依据。OnePlus 构建独立模块；Marble 6.6
复用本机 dma_fence/sync_file timeline，内建而不增加模块清单项。它不替换
Xiaomi 显示驱动，不启用 SW_SYNC debugfs，也不重建原驱动无实际用途的
sysfs 属性或更改设备权限。原有 Nova 构建配置不变。

已验证 ARM64 ThinLTO/CFI 相关对象编译和局部链接、主机 ABI 和多阶段初始化
错误回收。没有特定 ColorOS 底包的 compositor、ueventd 和 SELinux 日志，
尚未确认实际设备上的节点访问与显示流程，也不把此接口视作整个产品适配完成。

## ColorOS：OPlus Jank CPU 频点驻留读数

**/proc/jank_info/cpu_jank_info/long_freq_duration** 是 OPlus schedinfo
原名只读节点，Marble rootless 通过 **CONFIG_OPLUS_JANK_FREQ_DURATION=y**
内建这个入口，不冒充完整的 **oplus_bsp_schedinfo** 模块。
以 CPUFreq policy 的实际有效频表和代表核输出每个频点的最长**已完成**
驻留，沿用原列格式及 1024 微秒单位，不把累计 time_in_state 或仍在进行
的区间当最长值；暂无活动 policy 时不会返回伪造数据。

[OnePlus 频点实现](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/cpu/sched/sched_info/osi_freq.c)、
[父 proc 目录实现](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/cpu/sched/sched_info/oplus_sched_info.c#L78-L96)
和 [Qualcomm 产品模块清单](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/cpu/oplus_local_modules.bzl#L149-L173)
给出 ABI 与集成依据。Marble 用原生成功的 fast switch 和普通切换通知统计，
按运行时 policy 选择 CPU，不硬编码 SM8850 集群或频率。该入口不接管
WALT、Xiaomi 调频、热控制，且不改原 CPUFreq 统计或设备权限。

没有目标底包的 MIDAS 进程注册和调用凭据，因此未实现 OnePlus 特定
MIDAS 标记者的读后清零，也不生成其他未实现的 schedinfo 节点。
实际 ARM64 CPUFreq 核心与 stats 编译、局部链接和主机语义验证已通过；
没有完整镜像、真机或读取进程验证。

## ColorOS：OPlus Jank 短窗 CPU 忙时

Rootless 的 **CONFIG_OPLUS_JANK_CPU_LOAD=y** 在同一 Jank 目录提供原名
只读节点 **/proc/jank_info/cpu_jank_info/cpu_load**（0444）。它返回一行
0–100 的整数，统计最近 **134,217,728 纳秒**内全体 possible CPU 的忙时
占比。使用 Marble 原生 tick CPU 记账，不拿 loadavg、WALT util 或频率冒充。
空闲/I/O 等待不算忙，guest 时间在 Linux 已计入 user 或 nice，不重复加。
CPU 离线期间不积累忙时，已经实际记录的忙时会随窗口自然老化。

[原版读入口](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/cpu/sched/sched_info/osi_cpuload.c#L681-L695)
和[有效窗常量](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/cpu/sched/sched_info/osi_base.h#L86-L99)
确定接口。Marble 以实际 cpustat 样本插值普通 tick，并在无 tick 的空闲区间
按末端采到的增量处理，精度受内核 tick 记账限制。启动尚未积满一个窗口时
返回 EAGAIN，而非伪造读数。不启动额外定时器，不改变调度权限、选核、
频率策略、Xiaomi 驱动或 Nova。这个只读入口不包括 cpu_load32、
cpu_load32_scale、MIDAS 或完整 schedinfo。

已编译 ARM64 记账、CPUFreq 和该入口三个对象并局部链接，主机验证包括
8,720 次滚动窗口取样、空闲、CPU 热插拔、路径权限和注册失败回收。
没有新版整镜像或设备上的 ColorOS 消费者验证。

## ColorOS：OPlus 共享内存换出读数

Rootless 的 **CONFIG_OPLUS_SHMEM_SWAPPED_MEMINFO=y** 在原有只读
**/proc/meminfo** 中提供 **ShmemSwapped:**（kB）。它统计当前仍分配到 swap
槽的 shmem 基础页，不计匿名内存的换出、不用 SwapTotal 减 SwapFree 估算。
换入、swapoff、截断、打洞或读失败后真正释放换出槽时会扣回，错误标记
不再持有换出槽，删除标记不会重复扣除。现有 Shmem、SwapCached 和
SwapFree 字段、原生回收流程、proc 权限与 Nova 配置不变。

[OnePlus SM8850 的字段和记账入口](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/mm/mm_osvelte/sys-memstat.c#L120-L141)及
[该产品的内存模块清单](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/mm/oplus_local_modules.bzl#L251-L269)
给出原名与语义。Marble 从引导开始记原生 shmem 账本，不依赖厂商私有
符号查找、遍历进程或载入厂商模块。此处只提供 ShmemSwapped，不生成
未接入真实来源的 Ion、GPU 或 UX 内存字段，也不声称安装了完整的
oplus_bsp_mm_osvelte 模块。尚无目标 ColorOS 读取进程或真机运行的验证。

## ColorOS：ZRAM 的 OPlus zstdn

Rootless 的 **CONFIG_CRYPTO_OPLUS_ZSTDN=y** 内建原名 **zstdn** 压缩器，可通过
ZRAM 已有的 **comp_algorithm** 接口选择。它确实以 Zstd level 1 压缩，
并通过原生 Zstd 解压；既有 Zstd level 3 和 Marble 默认 **lz4** 都不变。
不改变已有的设备权限、初始化后不可切换主算法的行为、交换配置或重压缩策略。

[OnePlus SM8850 的 zstdn 实现](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/mm/hybridswap_zram/zstd/crypto_zstd.c)
和[产品构建清单](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/mm/oplus_local_modules.bzl#L251-L269)
给出算法名和级别；[该 SoC 的 ZRAM 后端表和分配路径](https://github.com/OnePlusOSS/android_kernel_oneplus_sm8850/blob/d56830f69fa7cdda22716d65c8a7c89848938cf2/drivers/block/zram/zcomp.c#L16-L70)
实际列出 zstdn，并用 Crypto API 创建压缩实例。OnePlus 模块自带 Zstd 1.4.10，Marble 用当前内核的
Zstd 1.5.2，因此提供相同的算法选择和标准 frame，不承诺不同版本产生
逐字节相同的压缩结果。Marble 以原生内建方式注册，无需新增模块导出；
没有将带不同 DSLAB 优化的 [zstdn_o](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/mm/zstd_o/compress/zstd_fast.c)
伪装成未移植的同一算法。不更改生产 Crypto Manager 测试或 FIPS 设置。
尚未验证用户所用 ColorOS 底包是否会主动选择 zstdn。

已验证 ARM64 ThinLTO/CFI 开关两种构型，开启时连接真实 Zstd 的 24 个内核对象。
`python3 verification/test-coloros-oplus-zstdn.py <内核树>` 可复查生产回调的
压缩回读、原有测试帧、注册失败与列表格式，需要主机 C 编译器和 libzstd 开发库。
本批未整编镜像或上机。


## ColorOS：原名 UFS 存储遥测模块

Rootless 的 **CONFIG_OPLUS_FEATURE_STORAGE_IO_METRICS=m** 编出
**oplus_bsp_storage_io_metrics.ko**。在模块成功加载后，新增 10 个只读入口：

- **/proc/oplus_storage/io_metrics/forever/**：
  **ufs_total_read_size_mb**、**ufs_total_read_time_ms**、
  **ufs_total_write_size_mb**、**ufs_total_write_time_ms**、
  **ufs_read_lat_dist**、**ufs_write_lat_dist**。读写总量是 UFS 完成事件的
  UPIU 期望字节数，按二进制 MiB 向下取整，不是文件大小或实际成功字节。
  总时间是命令发出到完成的时间累计（毫秒），不含块层排队时间。
  延时分布是八栏计数，边界为 100/200/500 微秒与 2/20/100/500 毫秒，
  边界归入左栏，保留末尾逗号和换行。
- **/proc/oplus_storage/io_metrics/**：**ioLatencyStat** 输出最近 10 秒
  按先读后写分组的 10 行 count, MiB；**io_dist_stats_500ms**、
  **io_dist_stats_2s**、**io_dist_stats_5s** 各输出最近对应时间窗内的
  五栏读完成计数和一栏读 MiB。窗口按 100 毫秒分格并包含当前格。
  2/20/100/500 毫秒为五栏的边界；短窗 MiB 与原版一样，先各栏向下
  取整再相加。完成和读取使用同一单调时钟，窗口格换代不会复用旧计数。

[原厂 Qualcomm DDK 定义](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/storage/oplus_storage_modules.bzl#L49-L103)、
[原厂 vendor_boot 列表](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/kernel_platform/oplus/config/modules.vendor_boot.list.oplus#L8-L15)、
[原版节点表](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/storage/common/io_metrics/procfs.c#L589-L704)和
[原版 UFS 完成回调与窗口](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/storage/common/io_metrics/ufs_metrics.c)
共同给出来源；Marble 原生 UFS core 在已填好完成时间、释放命令和
UPIU 之前通知同名 vendor hook。采集 READ/WRITE 6、10、16，不记录
UNMAP、管理命令、无有效时间戳的事件，不接管存储策略、错误返回或时序。

CI 对 rootless 仅增加这一项精确的在树模块路径，并将它归入现有
early 模块归档的 lib/modules 目录，遵循原有产物处理、签名与校验。
原有 441 项模块和 86 项 early 历史参考全保留，Nova 不增加模块。
early 归档不是 vendor_boot 镜像；目标底包的加载表、SELinux 路径访问
和真正使用节点的进程未在设备上验过。不载入另一个同名供应商模块。

只提供 UFS 只读子集。未实现 block/F2FS 指标、可写 enable/reset/debug、
异常 I/O dump 或独立 storage_log.ko；不会把这些功能映射到零值文件。

`python3 verification/test-coloros-oplus-ufs.py <内核树>` 可复验生产回调的
主机统计、CSV、注册失败回收和窗口换代。
[模块与内建功能覆盖表](OPLUS-COLOROS-COVERAGE.zh.md) 区分原厂实现和目前适配状态。


## ColorOS：原名电池只读状态

Rootless 的 **CONFIG_OPLUS_BATTERY_TELEMETRY=y** 在已有的
**qti_battery_charger_main.ko** 中接入 **/sys/class/oplus_chg/battery/**。
提供下列只读属性，不加载独立的 OPlus 充电控制驱动：

| 原名 | Marble 的真实来源 | 返回 |
| --- | --- | --- |
| battery_soh | QTI BATT_SOH，原生 state_of_health 使用同一项 | 1–100 的健康百分比 |
| battery_cc | QTI BATT_CYCLE_COUNT，原生 power_supply 的循环数 | 非负生命周期循环次数，含真实的 0 |
| battery_fcc | QTI BATT_CHG_FULL，原生 CHARGE_FULL | 真实学习满充量，由微安时转换为整数毫安时 |
| design_capacity | QTI BATT_CHG_FULL_DESIGN，原生 CHARGE_FULL_DESIGN | 设计容量，由微安时转换为整数毫安时 |
| gauge_vbat | QTI BATT_VOLT_NOW，原生 VOLTAGE_NOW | 当前单电芯表计读数，由微伏截取为整数毫伏 |

[OnePlus SM8850 原版的节点实现](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/charger/v2/oplus_configfs.c#L723-L781)、
[相同 class 与 battery 目录](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/charger/v2/oplus_configfs.c#L4909-L4934)、
[实际 Qualcomm 充电产品选项](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/charger/bazel/defconfig/oplus_canoe_perf_config.bzl)
和 [Linux power-supply 单位](https://docs.kernel.org/6.6/power/power_supply_class.html)
是名称、语义和单位依据。Marble 用已存在、在 QTI 设备范围内的属性，
不复制 OPlus 多电芯权重、SOH/FCC 系数，不从百分比或别的供应商计数反推。

读数沿用 QTI 的串行 PMIC GLINK 读事务，必须收到同属性的正常响应才显示，
链路不可用、命令被原驱动阻止、无有效响应或不可信数值会返回错误，不填
100% 或缺省容量。已有原生接口的断连缓存行为不变；新入口不在 probe
时额外查询硬件。兼容目录注册失败不阻止原生充电，卸载时先撤掉并等待
读者再拆原生 provider。未改限流、充电协议、充电认证、温控、快速充电
或固件。未代替 oplus_charger_present 启动字符串；没有增加
battery_rm、充电认证或可写控制节点。保留 Nova 原配置。

主机用实际本批代码核对事务返回、数据单位和注册清理；ARM64 编译结果
见 [验证记录](../verification/coloros-oplus-battery-telemetry-build.json)。
目标底包的 SELinux 路径、Health HAL 读取及物理电池数值未上机验收。

[OnePlus 原版 gauge_vbat](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/charger/v2/oplus_configfs.c#L1206-L1213) 取真实电量计的 mV，不是电池限压或 USB/充电泵电压。在 [小米已明确的单电芯目标](https://www.mi.com/redmi-note-12-turbo/specs) 上，复用 [Marble 已有毫伏口径](https://github.com/tgiraud2007/android_kernel_xiaomi_sm8450-6.6/blob/828187e31c110a2b29df6927cf7e07aaaf287242/drivers/power/supply/qti_battery_charger.c#L727-L736)。不复制供体失败时的默认电压，无合格响应就返回错误。见 [gauge_vbat 的局部验证](../verification/coloros-oplus-battery-gauge-voltage.json)；不是新增充电策略或完整充电模块。


## ColorOS：DSI 显示的原名只读查询

Rootless 的既有 **msm_drm.ko** 在原生主屏绑定后提供
**/sys/kernel/oplus_display/power_status** 和 **/sys/kernel/oplus_display/dump_info**。
它们只读，不新增模块，不注册第二套亮度、渲染、电源或触控驱动，不创建
原版的写口或面板寄存器调试入口。

- **power_status** 的一行格式是 **kernel power :N**。直接读取绑定面板的
  DSI/DPMS 状态；OnePlus 和 Marble 头文件的 ON、LP1、LP2、STANDBY、
  SUSPEND、OFF 数值一致。只有单个提供者时读取它，有主次屏且主屏已
  初始化时主屏优先，否则可读已初始化的次屏。两个都没初始化且没有
  可证明的当前目标时返回无数据，不伪造原厂保留的上次选择。
- **dump_info** 使用主屏成功枚举的第一个 DSI 模式，不拿正在切换的
  刷新档或 DRM 像素时钟代替。保留原行格式和旧标签：height 对应
  h_active，width 对应 v_active，frame_rate 是模式的 Hz，clk_rate
  是原生的 DSI clk_rate_hz（零表示此模式未给出该字段）。没拿到成功
  数据时返回错误。模式缓存销毁前撤回快照，解绑或移除时撤回提供者；
  sysfs 不持有原生模式缓存指针。

[OnePlus 原版属性](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/qcom/opensource/display-drivers/oplus/SM8850/oplus_display_sysfs_attrs.c#L953-L995)、
[原版显示选择](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/qcom/opensource/display-drivers/oplus/SM8850/oplus_display_utils.c#L316-L343)、
[Qualcomm canoe 显示构建](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/qcom/opensource/display-drivers/targets/canoe.bzl#L5-L31)
和 [Marble 锁定原生 DSI](https://github.com/tgiraud2007/android_kernel_xiaomi_sm8450-modules-6.6/blob/65014260f19ab34922f2a3a2069a90fc0191bf95/qcom/opensource/display-drivers/msm/dsi/dsi_display.c)
给出接口与真实提供者。不把需要 DCS 实际读取的 panel_id、panel_dsc
或序列号做成软值，也不把通用 max_brightness 当作原版正常亮度上限。

使用原生 Linux 只读权限 0444。目标 ColorOS 底包的 sysfs 标签、访问
权限、休眠/亮屏和消费者还没有实机核对。新显示源码仅属于普通 rootless
外置驱动构建，Nova、内核 Image、原有签名政策和模块清单未变。
[显示模块编译验证](../verification/coloros-oplus-display-dsi-build.json)、
主机可复查脚本 **verification/test-coloros-oplus-display-dsi.py <外置模块树>**。
