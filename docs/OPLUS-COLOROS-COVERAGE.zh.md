# Marble ColorOS：原厂接口覆盖和依赖

把实际实现、原厂选择、候选和实机结果分开。对照固定的 OnePlus SM8850
[模块树](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/tree/4c03af1d6d462b9573a7a9f85b983c6bae49497a)、
[Qualcomm SoC overlay](https://github.com/OnePlusOSS/android_kernel_oneplus_sm8850/tree/d56830f69fa7cdda22716d65c8a7c89848938cf2)
和 [6.12 Common](https://github.com/OnePlusOSS/android_kernel_common_oneplus_sm8850/tree/4f5102fdbc811bcc0fd952daaa584db66d40c725)。
目标为 Marble 6.6 / SM7475，不直接移用 donor 的 CPU 集群、板级电源或 DT 参数。

| 范围 | Marble 当前状态 | 下一步的证据门槛 |
| --- | --- | --- |
| 显示和同步 | 原名 /dev/oplus_sync 接入原生 fence；原名 power_status、dump_info 接到原生 DSI 只读状态。未移植整个 OPlus 显示栈。 | 需要目标 composer 与设备上的真实读取、休眠恢复、节点权限验证。 |
| 调度与 UI | WALT/MI DCVS 仍是原有控制者；已有原名 Jank CPU 聚合忙时、最长 OPP 驻留。 sched_assist 的预算与同簇空闲拉取平局已接到原生 WALT MVP；未移植原厂调度模块。 | 原厂 sched_assist、frame_boost、CFBT 尚未完整移植。先对照真实帧事件、运行队列语义、锁生命周期和 WALT/thermal 请求仲裁，而不是加载第二套控制。 |
| 调度类、HMBird 和调频 | 只做证据核对，未移植或启用。 | Common 的 SCHED_CLASS_EXT、Qualcomm OPlus 开关、HMBird DDK 和 hmbird governor 是不同层次；先建立 6.6 的可信接口和实际 CPUFreq 所有权。 |
| 内存和压缩 | ShmemSwapped、真实 zstdn 已接入 rootless；默认 lz4 未变。另有保持原默认的 Marble 内存优化。 Rootless 也接入了普通直接回收达到目标后不跑最后一组可选 slab 的窄策略，未装原厂异步 worker。 | 不把 zstdn_o、整个 mm_osvelte 或 hybridswap 作为完成；沿实际原厂依赖逐项查证。 |
| 存储统计 | 原名 oplus_bsp_storage_io_metrics.ko 接入十个 UFS 读入口与六个 block 完成次数/大小入口。 | 原厂 block 分层延迟未移植；不写覆盖 io_start_time_ns。F2FS 统计是原厂低于 6.6 的旧分支，未在 SM8850 6.12 产品启用。 |
| 其他存储/工作队列 | 独立 storage_log、oplus_wq_dynamic_priority 尚未移植。 | storage_log 源码创建 /proc/storage/buf_log，和 UFS 统计不同，不能假定可复用其开放的原版访问。工作队列需先证明原生可用的类型化入口、真实影响和无宿主冲突。 |
| 充电、电池、USB | 原名 battery_soh、battery_cc、design_capacity 接入已有 QTI 读事务；保留 Xiaomi/QTI、温度和限流，未替换充电栈。 | 原名 oplus_charger_present 是启动/模块字符串，不等于 USB ONLINE。真正充电 v2 环节逐项确认硬件和提供者后再接准确的非控制读取路径。 |

## 调度层次

- [Common GKI](https://github.com/OnePlusOSS/android_kernel_common_oneplus_sm8850/blob/4f5102fdbc811bcc0fd952daaa584db66d40c725/arch/arm64/configs/gki_defconfig#L1-L20)
  选 SCHED_CLASS_EXT，Common 也有实际的 kernel/sched/ext.c。Marble 6.6 当前
  没有这个文件；不能通过搬一个 Kconfig 得到同一调度类。
- [SM8850 仓库 canoe perf 产品选项](https://github.com/OnePlusOSS/android_kernel_oneplus_sm8850/blob/d56830f69fa7cdda22716d65c8a7c89848938cf2/configs/canoe_perf.bzl#L441-L475)
  实际列出 OPLUS_FEATURE_SCHED_EXT、SCHED_CFBT、LOADBALANCE、PIPELINE 等内建
  开关，sched_assist、frame_boost 等是各自的模块配置。源码里的开关不等于
  已知任一底包采用了对应路径。
- [Qualcomm DDK](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/cpu/oplus_local_modules.bzl#L108-L178)
  实际定义并打出 oplus_bsp_sched_ext，依赖 sched_assist、waker_identify、
  locking_strategy 及 Qualcomm minidump。模块初始化还检查
  /soc/oplus,hmbird/config_type 的配置，不能为了通过初始化硬塞 donor 节点。
- [HMBird II governor](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/cpu/sched_ext/hmbird_II/hmbird_II_freqgov.c#L921-L941)
  实际注册名是 hmbird，另一个
  [game_opt SCX 头](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/cpu/game_opt/cpufreq_scx_main.h)
  只有声明和对 WALT 的包含，不是另一个可独立工作的 cpufreq governor。
  Marble 的 cpufreq_walt.c 注册 walt，MI DCVS 仍管理板子的频率请求。
- [frame_boost 的产品选项和源码](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/cpu/sched/frame_boost/oplus_frame_boost_local_modules.bzl#L26-L62)
  显式接入 sched_assist、WALT，并按配置加入 CFBT。依赖未匹配前不输出空壳。

### sched_assist：按依赖移植，不宣布整包完成

1. 原厂 [canoe perf 产品](https://github.com/OnePlusOSS/android_kernel_oneplus_sm8850/blob/d56830f69fa7cdda22716d65c8a7c89848938cf2/configs/canoe_perf.bzl#L447-L454)
   选择 sched_assist 模块与 group、audio、loadbalance、pipeline、DDL。
   [固定 DDK](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/cpu/oplus_local_modules.bzl#L54-L105)
   把任务、队列、状态、计时和桥接源分开，另外按配置拼接组件。
2. Rootless 已把 [UX 按类型和实际运行时间预算的行为](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/cpu/sched/sched_assist/sa_priority.c#L629-L694)
   落到 Marble 自己的 WALT MVP。Binder、普通及 pipeline 仍使用 Marble
   原来的 3、12、24 ms CPU 执行预算，不搬 donor 数值。重入按新候选
   类型判断；迁移、可运行重排保留已消费的 CPU 时间，即使它晚于源
   核 WALT 出队回调记账。真正阻塞后才重置预算，不重置其他 WALT
   状态，也不向 RT/DL 提供任何新抢占。该项不新增用户接口、组权限、
   绑核、频率请求或第二条运行队列。
3. 要实现完整组件，下一层是原版任务/线程分类及继承的生命周期，然后
   对照真实系统消费者逐项接 group、frame/pipeline、audio 和 DDL，再
   验证消费者、权限和依赖。既有 WALT Binder 位不是完整原厂继承，
   也不表示 HMBird/SCX 可直接运行。原版用户指针标记、任意亲和性限制
   或放宽可写权限不属于此基础层。
4. 可选 sa_blockio 不计入此版本。原厂借旧 dm-bufio hook 传任务地址；
   当前 Marble 该 hook 传实有缓冲区字节数，不能用地址阈值重解释。
   原生 kblockd 已是高优先级，不再建 donor 的第二套 workqueue，也
   不使用硬编码指令偏移；这些不是把已有 UFS 遥测当作 I/O 提速。

源码路径的主机行为和限定 ARM64 WALT 编译见
[运行预算验证](../verification/oplus-walt-mvp-runnable-budget.json)。
没有目标底包的运行追踪、整内核重编或真机收益测量。

#### Marble 原生 WALT 的节流恢复

这不是另一个 OnePlus 模块。WALT 原先进队列优先模式太久会主动冷却，
但退出冷却只在已标记线程自己运行时检查：如果当时全是普通 CFS 线程
在运行，允许重新开始的时间可以被漏掉。继续冷却时，唤醒回调又可能
否决普通 CFS 选择。

把同一队列的冷却计时从线程预算记账中分开：普通 fair tick、唤醒和
fair 选取也能发现冷却结束。冷却仍在进行时由普通 CFS 决定，无须
WALT 否决；进入、结束都保留原 500/100 ms 时限和条件，不增加 RT/
DL、cgroup、CPU 归属或频率控制。共享接入 Rootless 与归档 Nova 变体。
[节流与原预算验证](../verification/marble-walt-mvp-cooldown.json)。

#### sched_assist / Binder：同步调用借来的 UX 提示按事务归还

[固定 IPC DDK](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/ipc/oplus_local_modules.bzl#L7-L18)
把原厂 Binder 策略作为独立模块打包，它依赖 sched_assist。本批 Rootless
只落其中普通同步请求的 UX 生命周期，不复制整模块或其控制面。原版
[发放](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/ipc/binder_sched.c#L845-L875)
与[匹配撤回](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/ipc/binder_sched.c#L1026-L1048)
分别是给接收方继承 UX 状态、在对应事务完成时撤掉 Binder 借来的部分。

已由现有 WALT 接口明确标记的线程发出普通同步请求时，可以让
普通公平类 Binder 工作线程使用原来的短时间提示。事务 ID 来自原生 Binder
内核对象，不是应用传入的标志。完成及失败使用既有恢复回调匹配 ID，错配
不清除，等待新工作且没有旧同步调用时可兜底撤回。已借用的外层 ID
不会被嵌套调用替换。真正撤回时移除仍残留的对应 Binder MVP 队列状态，
保留独立的旧提示、已耗预算和调频策略。原有单向 Binder、
RTG/RT/DL、CPU 亲和、授权及默认门槛不变。不新增 KMI 入口或可写节点。
没有实现多级继承、原厂用户态场景、异步事务专用策略或 HMBird/SCX。
[本批验证](../verification/oplus-walt-sync-binder-ux.json)。

#### sched_assist / loadbalance：首个 RT 源不合格时继续

[OnePlus sched_assist 的音频空闲平衡](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/cpu/sched/sched_assist/sa_audio.c#L538-L593)
会继续尝试其他源。本批只复用这个选择规则；没有导入音频标签、状态写口、
厂商用户线程标记或新调度节点。原生 Marble WALT 只尝试第一个有
pushable 任务的源，即使加锁后候选对目标不合格也会放弃。

保持原源检查顺序及原 `250 us` 边界。首源仍合格时结果不变；候选消失、
不满足有效亲和、禁止迁移或离开目标根调度域时，才看下一个源。只迁一个
原生 picker 已选中且可迁移的 RT 任务；不改优先级、调度类或任何亲和掩码。
双锁可能暂放目标 rq 锁，重新拿到时复查目标是否仍闲、活动、未暂停、
未保留、无高 IRQ 或本地 RT；目标不合格则停止 RT 拉取。普通 fair 路径
继续用既有准入，不用 RT 后备替代之。
[ARM64 与 31,432 个主机场景](../verification/marble-walt-newidle-rt-source-retry.json)
是源码级验证，不是 iOS、完整音频驱动、整内核或实机效果。

#### 内存：后台 cold/pageout 扫描在有调度需求时让出

[OnePlus SM8850 Common 的 MADV_COLD / MADV_PAGEOUT 页表遍历](https://github.com/OnePlusOSS/android_kernel_common_oneplus_sm8850/blob/4f5102fdbc811bcc0fd952daaa584db66d40c725/mm/madvise.c#L441-L467)
按现有 `SWAP_CLUSTER_MAX` 阈值检查该不该让出。Marble 复用自己的锁、
页表和回收路径：有待调度工作才退出 lazy MMU、放开 PTE 锁，调度后
从原地址重新映射并读取。重映射失败也用原收尾处理此前已隔离的 folio；
没有扩展回收范围或改写页的权限、所有权、LMKD、memcg、swap 策略。
已换出的条目仍向原有观察者传回相同计数；只有无监听且非 LOCKDEP
调试路径时才跳过为此计数而取得的 swap 锁。

[23,520 个主机扫描场景及真实 ARM64 madvise 对象检查](../verification/marble-oplus-madvise-pte-latency.json)
已通过。主机事件是模拟，不是真机后台卡顿数据；不是完整 mm_osvelte，
不新增同名空节点，也不默认开启 WBT 或要求 ROM 改用 cgroup v2。


### 调度与后台压力：减少 PSI 状态判断的热路径开销

固定的 [OnePlus SM8850 Common PSI 实现](https://github.com/OnePlusOSS/android_kernel_common_oneplus_sm8850/blob/4f5102fdbc811bcc0fd952daaa584db66d40c725/kernel/sched/psi.c#L240-L264)
已采用 [Tvrtko Ursulin 的上游判断改动](https://github.com/torvalds/linux/commit/0ec208ce9834929769ace0e2a506106192d08069)。
Marble Rootless 的实际配置 `CONFIG_PSI=y`、`PSI_DEFAULT_DISABLED=n`，调度切换
及 I/O／内存 stall 都会走已有 PSI 记账。只把逐状态判断和 switch 换成一次
生成相同的位图；保留 6.6 的时钟、每组同步、reclaim 与 IRQ 记账、Android
hooks、唤醒及 /proc/pressure 接口。当前默认命令行含
`cgroup_disable=pressure`，所以不能把 v2 分组压力统计作为默认已启用；
系统级 PSI 和原有 LMKD 读数/阈值没有重配。没有新增 OPlus 节点。

双 IRQ 配置的实际 C 用 UBSan 对比 82,944 个状态与 6,144 个变更；在原
Rootless ARM64 ThinLTO/KCFI 配置下编译并重链接整个调度器 utility 对象，
该函数 972→940 字节，181 项对外定义与 241 项引用的名称、类型一致。
见 [验证记录](../verification/marble-oplus-psi-state-mask.json)；不是新版
全编/KMI、目标 ROM 或真机流畅度结论。


### 内存换入：共享 swapcache 竞争时保留一个备用页

固定 [OnePlus Common 换入路径](https://github.com/OnePlusOSS/android_kernel_common_oneplus_sm8850/blob/4f5102fdbc811bcc0fd952daaa584db66d40c725/mm/swap_state.c#L436-L549)
携带 [Zhaoyu Liu 的原始换入分配优化](https://github.com/torvalds/linux/commit/1d3440305e07c166c3752edb5e212bf324cf3252)。
Marble 的 Rootless 配置启用 SWAP；普通映射以及 shmem 的换入预读仍会进入
现有 swapcache 通道。遇到同一个条目已由别的进程保留而缓存尚不可见时，
本次读只保留一个未发布、未加锁、未计费的 order-0 folio；缓存命中或终止时
释放备用页，取得缓存归属后依旧按原流程加锁、memcg 计费、refault、入 LRU。
保留 swapoff、厂商等待 hook 和等待条件，也不动单引用 ZRAM 同步快路径。

实际源函数经 UBSan 对照 4,896 种路径；四次竞争后成功的样例从五次备用页
分配减到一次。等待期间持有一个备用页，所以不能把分配次数直接解释为
内存占用下降。原配置 ARM64 ThinLTO/KCFI 对象编译与局部链接通过，外部
引用与导出原样；唯一不同的外部定义名是编译器生成的 initcall 源码行号。
见 [验证记录](../verification/marble-oplus-swap-cache-reuse-folio.json)；
不是新增 OPlus 节点，也不是整编、新 ROM 启动或实机提速结论。


### 前台读取：正常 F2FS 完成路径合并一次页状态发布

固定 [OnePlus Common 的读完成](https://github.com/OnePlusOSS/android_kernel_common_oneplus_sm8850/blob/4f5102fdbc811bcc0fd952daaa584db66d40c725/mm/filemap.c#L1575-L1590)
携带 [Matthew Wilcox 的一次原子发布](https://github.com/torvalds/linux/commit/0410cd844ed0af3db3cb510d877d62c66d26e5cc)。
Marble 原生普通 F2FS bio 只在既有 I/O、解密和完整性要求完成后把状态交给
folio_end_read。保留这个边界、压缩簇通道、等待队列与写回。ARM64 的成功读
无状态争用时，以一次 release CAS 同时发布 Uptodate 与解锁；比较不匹配、
I/O 失败或其他架构继续走原 6.6，已设的 Uptodate 也不会被反转。现有等待者
由原来的唤醒函数处理，在原子发布后加入的锁等待者仍由原代码检查锁状态。

两份实际 C 主机 fixture 对照 4,096 个状态和 8,192 次普通并发发布交接；
Rootless ARM64 ThinLTO/KCFI 对象实编和局部链接通过，对外符号不变。
LSE 的无争用成功分支从两个原子写及单独屏障改为一个 release CAS；不能
据此宣称设备时延或吞吐提升。见 [验证记录](../verification/marble-oplus-folio-read-completion.json)。

## 网络：原生 FQ 冷流记录回收

参考 [OnePlus SM8850 Common FQ](https://github.com/OnePlusOSS/android_kernel_common_oneplus_sm8850/blob/4f5102fdbc811bcc0fd952daaa584db66d40c725/net/sched/sch_fq.c)
和 [其对应的上游改动](https://github.com/torvalds/linux/commit/8f6c4ff9e0522da9313fbff5295ae208af679fed)。
Marble 只在应用原 FQ 队列且查找冷流第一次未命中时，沿当前桶复用原来的过期、
已脱离记录回收，至多八个。成功删除会重新确定树的插入位置。保留原来的高阈值
回收、已命中以及急迫控制包路径，不碰速率、优先级、包、权限、路由、软硬件配置或
默认队列，也不改变 CUBIC/BBR。这不补齐 oplus_network_tuning 私有接口，无法证明
指定 ColorOS ROM 当前启用该队列，更无真机网络提速结论。

[源码级复验和 ARM64 证据](../verification/marble-oplus-fq-cold-bucket-gc.json)。

## 显示：主屏只读 ESD 后端状态

补上原名 `/sys/kernel/oplus_display/esd_status` (0444)，与固定
[OnePlus SM8850 ABI](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/qcom/opensource/display-drivers/oplus/SM8850/oplus_display_sysfs_attrs.c)
保持主屏且输出 `0\n` 或 `1\n`。Marble 两套 M16T 面板用小米 ESD IRQ；
只有现有主 DSI 连接器实际完成 IRQ 注册才算后端存在，连接器撤销或主 DSI 解绑时清除。
正常休眠的瞬时禁用不等于没有后端；从不改 IRQ、面板恢复、寄存器、功耗或权限，不是实时
健康检测。保留真实通用 ESD 支持，未就绪不报假值。已独立 ARM64 编译链接两个真实对象；
同版整套外置模块、目标 ROM SELinux 与真机显示行为仍须验证。

[本轮范围证据](../verification/coloros-oplus-display-esd-status.json)。

## 存储和电源

### OPlus 电池只读：battery_fcc

新增 /sys/class/oplus_chg/battery/battery_fcc（0444）。读取 Marble QTI 整包电量计
自己的 CHARGE_FULL（学习后的满充容量），按 OPlus ABI 从微安时转整毫安时。
与现有 design_capacity 的厂家设计值明确分开。不把相对库仑计当绝对剩余容量，
不模仿供体的专属计量校正，也不写充电器、学习参数、温控、限制值或策略。

[生产 C 辅助函数的 8,195 个主机转换边界和事务错误检查](../verification/test-coloros-oplus-battery-telemetry.py)；
供体源码接口已核，隔离 QTI ARM64 组合模块重新链接与 103 CRC/3 导出实证见
[构建证据](../verification/coloros-oplus-battery-fcc.json)。这不证明 ColorOS HAL 已读取
或真机电池学习值已验证。


### 普通 I/O 提交：减少 I/O cgroup 的空队列对象

[OnePlus SM8850 Common 的 I/O priority 路径](https://github.com/OnePlusOSS/android_kernel_common_oneplus_sm8850/blob/4f5102fdbc811bcc0fd952daaa584db66d40c725/block/blk-ioprio.c#L134-L174)
直接取 BIO 关联的 cgroup 中真实保存的策略。Marble 保留此来源，而不是用
当时提交线程替代；仅去除每个 cgroup/磁盘组合不携带策略的对象及其初始化。
在原有内建策略成功注册、发布后仍应用原先所有 I/O 类别；未关联或未成功注册
保持原优先级。SCSI 队列重绑等待、blk-throttle 失败回收、访问许可、两套
prio.class 接口、原始 zoned-write 保护、Xiaomi、WBT / BFQ 均没有改。
两端实际选择 CONFIG_BLK_CGROUP_IOPRIO。减少的是可避免的对象和间接查找，
未验证具体 ROM 的策略值、UFS 延迟或吞吐，不是假造厂商节点。

[真实 ARM64 开关对象及普通 BIO 主机模型](../verification/marble-oplus-blkcg-ioprio.json)。

### F2FS 压缩文件读取：四页簇减少两次指针表分配

[OnePlus SM8850 Common 的 F2FS 上下文](https://github.com/OnePlusOSS/android_kernel_common_oneplus_sm8850/blob/4f5102fdbc811bcc0fd952daaa584db66d40c725/fs/f2fs/f2fs.h#L1735-L1739)
把页面指针表放进上下文。Marble 6.6 仅对恰好四页且实际压缩页数为 1–3 的簇
把 raw/compressed 两个指针表内联；临时页数组和延后释放仍留原路径。
较大的 8–256 页簇、诊断分配故障点和小缓存未创建的情形仍用原机制。
已核对的原厂 Marble CN/Global fstab 对 /data 使用 F2FS、compress_mode=user、
compress_cache；未验证目标 ROM 的具体挂载和压缩文件比例。
减少的是普通成功路径两次对象/指针表分配和对应释放，不是少读两页或修改
磁盘格式、校验、加解密、fs-verity、回写/GC、低内存模式，也不代表总内存
下降、吞吐或真机时间改善。

[80,160 个源码级主机模拟检查和原生 ARM64 验证](../verification/marble-oplus-f2fs-small-dic.json)；
此小改动不冒充完整 OPlus 动态工作队列或文件系统模块。


- [原始 block metrics](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/storage/common/io_metrics/block_metrics.c#L175-L279)
  和 [另一个 storage_log 模块](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/storage/storage_feature_in_module/common/storage_log/storage_log.c#L192-L226)
  与 UFS 读口分别核对。不能用 UFS 汇总或 diskstats 代替 block 层分段完成；
  没有新增全局可写或报告文件转储入口。

#### 原名 block 完成次数和大小

[固定 SM8850 Qualcomm DDK](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/storage/oplus_storage_modules.bzl#L49-L81) 和
[产品模块表](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/kernel_platform/oplus/config/modules.vendor_boot.list.oplus#L8-L15)
都包含 `oplus_bsp_storage_io_metrics.ko`。
[原厂节点](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/storage/common/io_metrics/procfs.c#L539-L579)
的 block 子集在 6.12 有效；相邻 F2FS 表项则只注册于低于 6.6。Rootless 复用
现有 `oplus_bsp_storage_io_metrics.ko` 和同一 `forever` 目录，
新增 `/proc/oplus_storage/io_metrics/forever/bio_{read,write}_{cnt,avg_size,size_dist}`
共六个 0444 节点，十个 UFS 读入口保留。

用 Marble 已定义的 `block_rq_complete` 统计成功且有数据的读写完成事件。
名字里的 `bio` 不代表逐 BIO 或一次累计整条请求：原 ABI 对成功分段完成也计数，
尺寸用回调当时尚未推进的请求长度，avg_size 以字节计，size_dist 保留五个
区间和尾逗号。每 CPU 单独记账，读取汇总可能 CPU；不读任务/文件身份，
不写原生请求时间戳、不新增 issue 探针、不改变调度、完成顺序或权限。
没有假冒原版延迟统计、F2FS 节点、debug 或 reset_stat。
[主机和 ARM64 限定模块验证](../verification/oplus-storage-block.json) 已通过；
新源尚未整编 Image 或在目标 ROM/真机运行。这是统计兼容，不是 I/O 提速。
- [charger_present 提供者](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/boot/cmdline_parser/oplus_charger_present.c)
  实为 root 读写的启动/模块字符串，无 PMIC、USB 热插拔或硬件控制。
  Marble 活跃的 QTI USB ONLINE 可以被供电上报策略遮蔽，不是同样的数据。
  [原厂充电产品配置](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/charger/bazel/defconfig/oplus_canoe_perf_config.bzl)
  是另一层。先找具体用户态读取和原生数据，不套 VOOC/UFCS/PPS 参数。

#### WALT group：同一批任务按各自目的组归类

Rootless 原生 WALT 在 CPU cgroup attach 里只取第一条目的 CSS，然而
[Marble 的 cgroup 迭代器](https://github.com/tgiraud2007/android_kernel_xiaomi_sm8450-6.6/blob/828187e31c110a2b29df6927cf7e07aaaf287242/include/linux/cgroup.h#L272-L292)
约定 v2 批次允许不同目的组。`cgroup_update_dfl_csses()` 会一次处理各子组，
不能把第一个组的 `colocate` 套给后面的任务。
[一加对应 WALT](https://github.com/OnePlusOSS/android_kernel_oneplus_sm8850/blob/d56830f69fa7cdda22716d65c8a7c89848938cf2/kernel/sched/walt/walt.c#L3745-L3772)
也保留了这一假设；[sched_assist 的 group](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/cpu/sched/sched_assist/sa_group.c#L326-L339)
则分别跟踪 foreground、background 和 top-app，不能把这些组混同。

修复仅从每次迭代给出的目的 CSS 读取原有 WALT `colocate`。同目的组、
传统层级、WALT 已关闭均保持原行为。不改变任何组的策略、权限、绑核、
RT/DL、频率或 LMKD，也不新增原厂 DDL、Audio、Frame Boost 用户接口。
它是适配 group 前的一项原生正确性修复，不代表完整移植了 sched_assist。
测试覆盖这些条件，目前没有实机批量迁移或性能结论。

#### sched_assist / Binder：闲置时归还旧路径的临时 UX

[OnePlus 的 Binder 调度](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/ipc/binder_sched.c#L1024-L1034)
会在 Binder 工作者重新等待进程工作时结束借来的 UX。Marble 已有对应
的空闲通知：工作者没有待回复的事务栈，也没有自己的待处理工作，
在加入进程等待名单前交还优先级。现有普通同步事务已按事务 ID 归还；
更早的 WALT Binder 标记则要等另一笔事务改写，可能延续到无关工作。

Rootless 现在只在这个空闲边界退休普通 fair 工作者的旧 Binder 标记。
它使用 WALT 现有结构的对齐空隙，不跟 pipeline 或 procfs 共写标志位；
原 trace 标志格式不变。没有借用标记时不做原子交换。普通同步事务的
ID、调度准入、已有优先级、RT/DL、线程亲和性、权限、one-way 排序、
进程或 Binder 节点选择均保持原样。没有接入厂商私有的 async 标记或
提权机制，也没有真机验证。

#### sched_assist / Binder：共享队列迟到接单

[OnePlus 对没有立即分到工作线程的普通同步请求](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/ipc/binder_sched.c#L1215-L1276)
保留 UX 资格。Marble 原有的 WALT 在提交时只给已经选中的 Binder 工作线程
发放短提示；共享队列等待后才领取的工作，会在接收者自身执行同一回调，
旧代码把它当成无须处理。

Rootless 使用 Binder 已有事务锁钉住原发送任务，只在已有可用的 WALT
普通 fair 同步标签仍成立时补发相同事务 ID。释放事务锁和任务引用后，
在接收者原生队列锁下重查普通 fair、仍可运行和无现存外层借用；
只有当前还没入 MVP 队列且符合其规则，才复用原有 3 ms 上限接入，
既有 class、已用预算、冷却及事务恢复路径都保留。发送者退出、缺失、
异步、RT/DL 或不能明确归属时不补发。没有复制外部 Binder 共享工作
队列重排、用户控制、厂商私有任务标记或 RT 策略。
[主机与 ARM64 WALT 验证](../verification/marble-walt-binder-late-sync-ux.json)；
尚未测目标 ROM 的 IPC 响应时间。

#### sched_assist / loadbalance：同簇空闲拉取只处理现有平局

[锁定产品选项](https://github.com/OnePlusOSS/android_kernel_oneplus_sm8850/blob/d56830f69fa7cdda22716d65c8a7c89848938cf2/configs/canoe_perf.bzl#L447-L454)
选择 sched_assist 与 loadbalance；[原厂的普通 UX 拉取](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/cpu/sched/sched_assist/sa_balance.c#L3377-L3475)
在空闲平衡候选中识别已入队的 UX，并保留候选 CPU 准入。本批取其思路，
不复制原厂 runqueue、任务标记、阈值和迁移控制。

仅 Rootless 的普通公平类空闲拉取严格扫描生效。两个候选必须都通过原生
亲和、运行状态及迁移检查，并同簇、同 CPU cgroup、同 nice、同利用率。
只有已在原生 MVP 队列、原类型预算未耗尽、且在这个源核本次入队更早的
候选才可赢过普通候选。入队时间在重排或迁移后会更新，不代表任务全程
等待时长。已有 MVP 候选不被此规则推开。任一核冷却、暂停、部分暂停，
目标核忙或已经保留、有高 IRQ、线程容量不合，或者系统正用原存储加速、
轮转平衡或 CFS bandwidth 时，不走新增分支。

普通利用率排序、六个合格项的原扫描上限、强制兜底、跨簇、RT/DL、
亲和与频率均未改；无新接口、权限、队列或运行预算。见
[功能与 ARM64 符号验证](../verification/oplus-walt-newidle-mvp-tiebreak.json)。
主机比较和 ARM64 WALT 局部链接不等于已测真机流畅度或改善幅度。

#### EROFS：只读压缩分区的 Zstandard 兼容

[锁定的 OnePlus 6.12 Common GKI 配置](https://github.com/OnePlusOSS/android_kernel_common_oneplus_sm8850/blob/4f5102fdbc811bcc0fd952daaa584db66d40c725/arch/arm64/configs/gki_defconfig#L703-L705)
开启 EROFS Zstd。此前 Marble 6.6 的 EROFS 不识别该原厂格式。
Rootless 接入[原厂流式读取解码器](https://github.com/OnePlusOSS/android_kernel_common_oneplus_sm8850/blob/4f5102fdbc811bcc0fd952daaa584db66d40c725/fs/erofs/decompressor_zstd.c)
及其输入/输出页切换，通过原生 6.6 解压分派和生命周期读取算法 3。
已有 LZ4 和其他分支保留（Rootless 与归档 Nova 共用该补丁）；不写入、转换或制作分区镜像。
本项是格式支持，不代表目标 ColorOS 镜像已证实使用 Zstd 或有实测提速。
见[主机读回与 ARM64 开关验证](../verification/marble-erofs-zstd.json)；
未做整核构建、挂载或实机测试。

#### sched_assist / pipeline：不占任务实际不能用的偏好槽

[锁定的 OnePlus 原厂选择](https://github.com/OnePlusOSS/android_kernel_oneplus_sm8850/blob/d56830f69fa7cdda22716d65c8a7c89848938cf2/configs/canoe_perf.bzl#L447-L454)
启用 sched_assist；[原厂公平调度的 pipeline 前门](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/cpu/sched/sched_assist/sa_fair.c#L543-L558)
先按任务亲和、活动状态和系统暂停掩码筛选 CPU。此前 Marble 只在唤醒
真正选择 CPU 时做完整检查，原生 pipeline 的自动分配仍可能留住不合法的
旧偏好，提前占掉另一个普通任务能用的槽。

Rootless 自动 pipeline 在旧槽保留、新槽选择和低簇降级时检查本任务的
实际候选；交换两项偏好前，分别确认两边都能用对方的目的核，单向升级也
只接受可用目的核。保持正常的优先顺序、显式 special 选核、普通 manual
初始分配、core_ctl 触发、WALT 唤醒复核、RT/DL 与原亲和设置；没有搬
硬编码集群编号、调频、热限制或新增用户控制。无可用偏好时走原兜底。
[见主机矩阵和 ARM64 WALT 验证](../verification/marble-walt-pipeline-admission.json)。
这是现有 pipeline 的一部分，不是原厂 sched_assist 全量或真机性能结果。
