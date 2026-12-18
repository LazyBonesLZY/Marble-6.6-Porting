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
