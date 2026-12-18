# Marble 6.6：OPlus 已移植的策略

这份移植基于 `LazyBonesLZY/Marble-6.6-Porting` 的 `marble66-cos17` 提交
`b0daf106b4e30d755f5c87d5c0b271c0bd1e759d`。这是用于复现源码的仓库，不是手机镜像。
八个控制项均默认关闭。它们不是整套 OPlus 模块或私有 proc ABI 的替代品。
本地已取得锁定源码时，可用 [现行 Rootless 离线入口](OFFLINE-ROOTLESS.zh.md)复用 CI 的同一补丁和配置顺序；不要直接复制历史 r31 配置。

## mmap 随机读附近的预读窗口

`marble_pressure_readaround` 针对普通任务：空闲页低于全局保留页估计时，缩小
mmap 读缺页时的普通 read-around 窗口。不改显式顺序读、超大页、实时或 deadline 任务。
[一加固定源码](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/mm/dynamic_readahead/dynamic_readahead.c) 使用自家 UX 标记和钩子；这里没有假定那些接口已移植。

## 缓冲读：限制交错访问中的额外异步预读

[OnePlus 动态预读源码](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/mm/dynamic_readahead/dynamic_readahead.c#L127-L138)另有独立的缓冲预读规则。这里不替换其对应厂商回调，只为 Marble 的常规文件缓冲读增加一个内部入口。`marble_pressure_buffered_readahead` 默认关闭，独立于 mmap 围读开关。

开启后，只在空闲页低于原生保留页且读到交错流留下的异步标记时，缩小原生算法查完下一缺页后的额外窗口。保留原先的寻孔范围，窗口不缩到实际读请求页数以下。稳定顺序读、同步读、mmap、显式 WILLNEED、THP/大 folio、特殊分配上下文、RT/DL、负 nice 和实时 I/O 优先级保持原样；有现存的厂商最大预读回调时也不叠加策略。

[验证记录](../verification/buffered-interleave-pressure.json)：原版、默认关闭和开启的实际 C 路径成对跑了 1,413,720 组主机输入，只有 116 组缩小额外窗口；`filemap.o`/`readahead.o` 在锁定配置下编译并局部链接为 AArch64。不是完整镜像重建或真机吞吐测试。

## MGLRU：取消映射后的冷文件页

`marble_mglru_cool_unmap` 是内核布尔参数，默认关闭。[一加固定实现](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/mm/mglru_opt/mglru_opt.c#L149-L155)在最后一个 PTE 映射移除后将未映射的文件页列为较早回收的候选。这里没有移植厂商的私有符号查找、额外钩子或引用计数实现。

Marble 版在 ARM64 的 TLB 批量释放阶段取一次开关和 MGLRU 状态，复用本内核已声明的 `deactivate_file_folio()`；不改变页表清除、TLB 刷新或交换缓存引用的顺序。只在准备排队时处理已进入某一 LRU 世代、无用户映射、无近期访问标记的普通干净文件缓存基础页。匿名、shmem/swap-backed、大页、脏页、正在回写、mlock 或不可回收的页不进队。现有队列执行时会再检查是否已重新映射、是否不可回收；若随后变脏，由原有写回规则处理。这个提示不是立刻回收、强制清缓存或关闭内存保护；尚未实测缺页率、回收速度、卡顿或能耗。

`python3 verification/test-oplus-cold-unmap.py <内核树>` 使用生产筛选及释放循环核对 32,768 组条件和批次编码；三份实际内存组件 `swap_state.o`、`swap.o`、`mmu_gather.o` 已按同一 Marble ThinLTO/CFI 配置部分链接为 AArch64 对象。不是整内核或实机验证。

## MGLRU：同步 mmap 围读只给实际请求优先级

[一加 MGLRU 的固定实现](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/mm/mglru_opt/mglru_opt.c#L128-L148)将文件实际缺页和在缺页处理中顺便加入页缓存的 folio 分开。原实现使用全局钩子和厂商激活回调；Marble 不照搬这些入口。

`marble_mglru_demand_readaround`（默认关闭）的作用限于 MGLRU 开启且为有局部性的普通同步 mmap 围读。对不含故障页号、没有独立访问/工作集证据的 folio，取消“因为当前线程在处理缺页，所以自动晋升到最年轻世代”的优先级。包含真实故障页的整个 folio 保留原策略；已重访或已记录访问的 folio 也保留。以后被实际访问的页仍交给原生 MGLRU 访问跟踪，不阻止晋升。大 folio 分配和回退到普通页均传递同一故障页号。

不改变预读范围、I/O 提交、显式顺序读、异步预读、THP 专用路径、小米驱动、厂商回调或公开结构布局。该参数可与 `marble_pressure_readaround` 分开使用；后者调整窗口大小，此项只调整初始缓存优先级。主机测试使用真实准入、分配及回退函数：`python3 verification/test-oplus-demand-readaround.py <内核树>` 覆盖 61,440 组输入和最高页号边界。六个相关内存组件已用目标配置编译并部分链接；没有真机命中率或缺页率数据。

## 回收：给 kswapd 独立的交换倾向

[一加 zram_opt.c 的固定实现](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/mm/zram_opt/zram_opt.c#L85-L108)明确区分后台 kswapd 和直接回收的 swappiness。这里借鉴这种拆分，不复制一加的数值、私有 ZRAM/HybridSwap 检测或 trace 注册。

`/proc/sys/vm/marble_kswapd_swappiness` 取值 0–200：0（默认）完全沿用原策略；正值只替代 kswapd 常规回收使用的全局交换倾向。它不写 `vm.swappiness` 或任何 cgroup 设置，不覆盖 VM 的禁交换、内存组的交换限额、主动/指定 cgroup 回收、v1 非根组自己的 swappiness、最后一轮紧急回收或禁 I/O 路径。原 Android 回调仍先收到原值；如果相关厂商回调已接管，即便没改变原数值，也不要叠加本策略。锁定仓库的 Qualcomm `mem-hooks.ko` 源码没有注册这些回收权重钩子，但系统镜像可以装载其他回调。

必须有真实交换空间且至少留够相应回收扫描的一批页（MGLRU 用 `MIN_LRU_BATCH`，传统 LRU 用 `SWAP_CLUSTER_MAX`）；只允许 NUMA 迁移或配置里有 `CONFIG_ZRAM=m` 均不算。对满足条件的交换设备都可生效，不假设设备一定是 ZRAM，也不改变压缩算法、写回或内存限额。这样可分别试验后台压缩/换出的积极程度，而不改前台直接回收；不能声称一定加速。

`python3 verification/test-oplus-kswapd-swappiness.py <内核树>` 对比补丁前后的实际 MGLRU 函数和两种回收的权重入口，在 MEMCG 有/无的主机替身上共通过 2,752,512 组输入（每组检查 MGLRU 和传统入口）。实际 `vmscan.o`、`memcontrol.o`、`swapfile.o` 已按同一 ARM64 ThinLTO/CFI 配置部分链接。没有整机、真实 ZRAM I/O 或延迟/功耗测量。

## 普通直接回收达到分配目标后不再同步扫最后一组 slab

[固定 OnePlus kshrink_slabd](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/mm/async_reclaim_opt/kshrink_slabd/kshrink_slabd.c#L75-L100)
及其 [DDK 定义](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/mm/oplus_local_modules.bzl#L57-L64)
区分调用者同步 slab 工作与后台处理。这里没有装它的 worker，也没有
因为其单槽已占用就放弃必须的回收。本项只调整当前 Rootless 的普通
分配路径，不新增开关、写口、全局回收池或调频策略。

全局 order-0 普通直接回收的首次非紧急遍历中，如果刚处理的非根 memcg
的 LRU 确实跨过原生退出目标，且该遍历按原条件可以结束，就不再在这次
分配上补跑最后一组 slab；仍保留原生让出 CPU、回写、统计、组保护和
回收记账。剩余 slab 不移交给一个新线程，交由之后正常回收。整组目标
回收、内存低水位兜底、后台 kswapd、根 slab、显式强制回收、实际
回写压力、禁 I/O/FS、实时/继承实时优先级及装有相关厂商钩子的位置
均照旧。定向回收不吃这一优化。

[验证记录](../verification/oplus-direct-slab-goal.json)包含实际 ARM64
vmscan 对象、旧字段的 DWARF 布局对照以及主机准入/调用比对，不是
SoC 真机缺页率、吞吐或卡顿百分比。Nova 未加此补丁。

## WALT：pipeline 主选与备选 CPU 使用同一准入检查

[一加固定源码 sa_fair.c](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/cpu/sched/sched_assist/sa_fair.c#L543-L552)在选核前把任务亲和性和活动 CPU 相交，并按平台配置去除暂停核。Marble 原先只对最初分配的 pipeline 核检查这些条件；若它已有 pipeline 任务，切换到前核或扫描其他备选时没有复用同一检查。

修复后以任务当时允许的 CPU 集合、活动状态和 WALT 暂停状态筛选所有候选，保留原先的选择顺序：优先无其他 pipeline 任务的前核，其次首个符合条件的 pipeline 核，无合适备选则保留合法主选。若最初分配也不可用，沿用普通 WALT 选核。原唤醒和迁移兜底、CPU 亲和性、拓扑、调频/热控制均不变，不新增线程或开关。选核跟踪中的 idle 提示也在快路径前写入；没有把快路径越过通用的最终核验。该修复不声称消除后续状态变化的所有竞态。

`python3 verification/test-oplus-walt-pipeline-candidates.py <内核树>` 在 37,748,736 组主机快照上对比实际旧、新选择器，过滤 530,432 个旧的不合格选择，保留 16,246,784 个旧的合法比较结果。变更后的 WALT 已按 ARM64 ThinLTO/CFI 编译并部分链接；没有在手机上模拟调频、暂停 CPU 或测量收益。

## WALT：批量唤醒的上一核候选

Marble 的批量唤醒分支原先只看上一核是否在任务亲和掩码内。如果上一核已暂停、退出活动状态或不再允许，这次批量提示不能成为提前返回上一核的理由，也不能成为常规搜索中排除唤醒者所在 CPU 的理由。

按上一节相同的一加候选过滤原则复用已校验的 CPU 准入函数，并且让早退与扫描排除共用一次批量判断。有效上一核仍走原有捷径，有效的同核分流仍按原规则进行；不合格则走原有普通 WALT 选择，不因失败的批量提示排除一个本可考虑的 CPU。没有新增设置、未改现有阈值（默认 1000，允许 2–1000）、亲和性、暂停策略、拓扑、调频或最终通用唤醒兜底。

`python3 verification/test-oplus-walt-bulk-wakeup.py <内核树>` 用真实前后分支验证 2,949,120 组主机快照：过滤 276,480 个旧的无效快返，46,080 个模拟状态中恢复考虑唤醒者 CPU 的机会，1,105,920 个有效或普通确有对照的状态保持原结果。上一个 pipeline 验证也重跑。WALT 已按目标 ARM64 ThinLTO/CFI 配置编译并部分链接；尚无真机延迟或功耗数据。

### 为什么暂不增加全局高阶预读绕过

一加同一份 [zram_opt.c:231–237](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/mm/zram_opt/zram_opt.c#L231-L237)的该钩子无条件改用普通页。Marble 的锁定配置已启用 THP 和 EROFS，raw EROFS 映射确实能申请大 folio；但压缩 EROFS、当前树的 ext4/f2fs 不占用这个路径。对官方 Global OS3.0.4.0.VMRMIXM 与 CN OS3.0.5.0.VMRCNXM 已校验 OTA 数据范围的 vendor 样本查 inode 布局：Global 1650 个（压缩 1621，raw 29，其中 raw ≥16 KiB 两个固件相关库），CN 286 个（压缩 259，raw 27，其中 raw ≥16 KiB 为零）。样本不是整分区，也不是当前 ColorOS 17 安装的运行追踪。尚无数据表明这个钩子适合全局启用；保留真实缺页、顺序读和 THP 的原分配策略。

## WALT：已标记普通线程的前核唤醒捷径

一加 [sa_audio.c](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/cpu/sched/sched_assist/sa_audio.c#L595-L613)
按任务的音频标记检查候选 CPU 的空闲退出延迟，阈值为 60 微秒；
[sa_common.c](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/cpu/sched/sched_assist/sa_common.c#L1560-L1565)
用该判定过滤候选。**这里借鉴的是深睡退出延迟的判定，不是照搬该候选掩码或整个音频调度器。**

在 Marble 的 WALT fair 路径中，之前的 CPU 只要空闲且满足原有约束，可以不再遍历候选。
新增的 `/proc/sys/walt/marked_prev_idle_exit_us` 是此捷径的退出延迟预算（微秒，可由管理员设置）：

- `0`：默认，保持原有快路径，不读 cpuidle 状态。
- 正值：仅对已有 `/proc/sys/walt/sched_low_latency` 显式标记的线程生效。前核的空闲退出延迟**大于**该值时，回到原 WALT 候选搜索；等于预算不放弃捷径。60 是一加的参考值，不是 Marble 的实测推荐。
- 不按进程名猜测音频身份。已有标记不只可能用于音频；启用预算前应核对当前系统哪些线程使用此标记。不用为了启用它修改全局利用率阈值。
- 这不是 CPU 黑名单、更改亲和性或修改 cpuidle 状态。原 CPU 仍可能最终被选中。没有新调度钩子、CPU 编号、频率表、总线/内存延迟投票，没有修改小米 MI DCVS 或 WALT smart_freq。实时调度路径没有在本项中修改。

## WALT：已标记实时线程的候选筛选

`/proc/sys/walt/marked_rt_idle_exit_us`（微秒，默认 0）是独立于 fair 快路径的实时任务预算。它用于 WALT 的常规实时候选扫描及簇内打包（见下文）；已命中的同步唤醒不受影响。

非零预算只作用于由 `sched_low_latency` 显式标记、且需要新选目标的线程。候选核必须先通过 WALT 原有的可用性、优先级/容量候选掩码、暂停、IRQ、超载检查。已空闲且退出延迟超过预算的 CPU 先暂缓考虑。如果没有可选目标且确实暂缓过 CPU，**在同一候选掩码内取消预算重选一次**；不修改调用者的亲和性或频率，不屏蔽最后一个可用核。不扩展到未标记的实时线程，不覆盖预先给出的目标。扫描有明确上界，不是硬实时延迟保证。

在已应用补丁的内核源码上执行 `python3 verification/test-oplus-rt-idle.py <内核树>`，比较真实修改前后的选择函数以及只剔除超预算深睡状态后的参照选择。固定运行队列快照的 524,288 组情况中，13,758 组改选目标，10,722 组回到原目标。它验证选择逻辑，不衡量音频时延或能耗。

## WALT：实时选核先比较低延迟保护类别

[一加 sa_common.c](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/cpu/sched/sched_assist/sa_common.c#L1543-L1578)先避开已有重型或动画等低延迟工作的候选 CPU，必要时保留原候选。Marble 自己的 RT 候选扫描有相似的分类，但同负载时沿用前核、比较退出延迟或累计负载的并列规则没有限制在同一类别。当首个候选正在服务低延迟任务时，这些规则可能错过随后遍历到的更适合的核。

只修正原 WALT 候选扫描中的判断顺序。同类型候选仍按瞬时负载、前核、空闲退出延迟、累计负载的原有顺序取舍；某一类没有候选时不删除另一类。原 CPU 优先级与亲和掩码、活动/暂停筛选、集群走访、深睡预算及其兜底、同步唤醒与打包快路径均未改；不新增开关、调频或线程。

`python3 verification/test-oplus-walt-rt-class-order.py <内核树>` 在独立排序参照下对比真实选择函数。1,179,648 组主机快照中修正 12,564 个跨类别并列选择，保留 40,800 个必须回到原候选掩码的深睡兜底；另外验证四核簇的更低负载备选不再丢失。此前深睡预算的独立差分测试也继续通过。WALT 按目标 ARM64 ThinLTO/CFI 配置重编链接为可重定位对象，不是装载或真机性能验证。

## WALT：RT 簇内打包不跨簇、不跳过优先级准入

[一加 sa_fair.c](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/cpu/sched/sched_assist/sa_fair.c#L543-L552)以实际簇掩码收窄候选；[一加 sa_common.c](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/cpu/sched/sched_assist/sa_common.c#L1468-L1489)在原实时搜索确有候选后才调整选择。Marble 两个 RT 打包分支原先分别从簇首按编号递增，可以选到簇外，甚至在 CPU 优先级搜索没有返回候选时快返。已核对原厂 CN OS3.0.5.0.VMRCNXM 和 Global OS3.0.4.0.VMRMIXM 的 `cpu-map`：两者均有 4+3+1 布局，但代码沿用 WALT 从真实拓扑生成的簇掩码，不固化 CPU 编号区间。

两条 RT 路径现在共用一个簇内扫描。每个备选必须属于原簇及任务的调度域，实际在线、活跃、未暂停，并允许任务在该核运行（含 32 位兼容范围和原缩小掩码）。它必须满足现有容量约束及相应的实时运行数上限，且最高排队 RT 优先级必须低于待放置任务。备选仍使用原簇的利用率和频率条件，不从簇首继承该核并不满足的阈值。

`cpupri` 的最低优先级掩码只代表已找到的最优优先级组，不是全部可抢占核。如果强行与该掩码相交，在其他簇有空闲核时就可能丢失合法的低优先级同簇打包。因此快路径要求搜索成功，再逐核检查优先级，而不把最低组当成额外亲和性限制。无合法打包目标时，保持原有完整搜索、优先级优先的容量兜底、默认开关、同步唤醒和通用队列复核。普通搜索仍可合法跨簇；没有改调频和热策略。

`python3 verification/test-oplus-walt-rt-cluster-packing.py <内核树>` 使用固定的真实 CPU 优先级代码及两条原/新调用路径。196,608 组唤醒/推送快照中拒绝了旧的 24,576 个越簇快返和 33,280 个无 CPU 优先级候选快返（两类可重叠），保留 10,480 个原打包结果；另核对仍可合法打包到最低组外的同簇核、容量兜底和同步唤醒。WALT 已按 ARM64 ThinLTO/CFI 配置重新编译和部分链接；没有真机延迟或能耗结论。

### 已标记 RT 线程：簇内打包也检查退出延迟预算

[一加 sa_audio.c](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/cpu/sched/sched_assist/sa_audio.c#L595-L613)依据已标记任务和当前空闲状态判断退出延迟；[sa_common.c](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/cpu/sched/sched_assist/sa_common.c#L1561-L1577)在过滤后无合适结果时有恢复候选的逻辑。Marble 的打包快路径原先在已有 `marked_rt_idle_exit_us` 检查之前返回。这里将同一开关用于两条 RT 打包入口；没有新增开关、借用一加固定的延迟数值或改变调频。

仅当预算非零、线程已显式标记且 CPU 确实空闲时，才考虑设备当时的空闲态退出时间。等于预算、没有空闲态读数或 CPU 正在运行时，不因该预算排除。先考虑预算内的合法同簇备选；如果没有，按原缩小掩码和完整掩码走常规搜索，而不是扩张亲和性或优先级范围。常规路径没有可接受的预算内目标时，以原准入条件重新检查打包候选，不复用可能已暂停的旧选择。若仍有合法深睡核，保留原打包兜底；如果打包已不可行，保留原常规搜索结果。默认关闭、未标记任务和同步唤醒保持原行为。

`python3 verification/test-oplus-walt-rt-packing-idle-budget.py <内核树>` 使用真实优先级搜索、常规选择和两条 RT 打包分支。98,304 组主机快照中有 496 组改用预算内同簇核、72 组改用预算内常规目标、1,224 组保留原深睡打包选择；另验证扫描期间出现暂停时不会沿用失效候选、调用者已给出的目标不启用额外预算、默认路径没有额外读取空闲态。WALT 已按目标 ARM64 ThinLTO/CFI 配置重新编译和部分链接；没有真机延迟或功耗结论。

## 回收：只在轻量直接回收中避开繁忙的文件反向映射锁

[一加 kshrink_lruvecd](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/mm/async_reclaim_opt/kshrink_lruvecd/kshrink_lruvecd.c#L213-L268)
用厂商钩子尝试获取反向映射读锁，再把部分隔离页交给独立线程。Marble 的访问引用检查本身已有 trylock；真正解除映射时，还可能等同一把锁。这里借鉴「本轮不等繁忙读锁」，不接管隔离页的生命周期。未移入私有页位、额外线程、绑核或回收特权，也未照搬 [kshrink_slabd 的单槽替换](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/mm/async_reclaim_opt/kshrink_slabd/kshrink_slabd.c#L75-L100)：单槽已被占用时，该实现仍可跳过调用者的同步 slab 回收。

`/proc/sys/vm/marble_reclaim_file_trylock` 仅接受 0 或 1，默认 0。开启后，只在用户任务的普通、允许进入文件系统的全局 order-0 直接回收中，且扫描优先级仍在默认值时尝试。MGLRU 可根据可回收页数量直接降低初始优先级，此时沿用原策略。已用完轻量扫描后的完整重试、紧急/较高压力回收、休眠、内存组限制或主动回收、kswapd、无文件系统路径及已经接管 trylock 的厂商回调不采用这个选项。

只处理映射着的干净、没有回写、非 swap-backed 的普通文件基础页。读锁空闲时执行原解除映射；遇到原生锁争用且仍映射时，以现有 LRU 流程归还该页，不把它当作已释放页。其他未能解除映射的原因仍按原规则处理。PTE、TLB 刷新、原有映射保护和换出顺序不改；这不是整个回收过程都不会等待的承诺。

`python3 verification/test-oplus-reclaim-file-trylock.py <内核树>` 使用真实回收分支和真实文件反向映射遍历，对比是否等待、是否调用解除映射、是否持锁和是否误算释放。含 MEMCG / 不含 MEMCG 共验证 4,194,304 个入口条件、5,120 个锁和页状态，覆盖锁忙且仍映射、锁忙期间映射已由其他路径移除、非锁失败、厂商优先及默认路径。目标配置的 `vmscan.o` 和 `rmap.o` 已用 Android Clang r510928 编译并部分链接成 ARM64 对象。还没有真机分配延迟、功耗或压力吞吐数据。

## 分配：只收敛普通高阶 kvmalloc 试探的后台唤醒

[一加 kswapd_opt.c](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/4c03af1d6d462b9573a7a9f85b983c6bae49497a/vendor/oplus/kernel/mm/kswapd_opt/kswapd_opt.c#L144-L160)在高阶分配钩子中清除整组回收标志。Marble 的 `kvmalloc_node()` 已默认不让普通大块连续试探做直接回收，但仍可借 `__GFP_KSWAPD_RECLAIM` 为该次高阶试探唤醒后台回收和整理。这里只借鉴后半步，不移植全局 GFP 屏蔽。

`/proc/sys/vm/marble_kvmalloc_probe_nowake` 仅支持 0 或 1，默认 0。开启后，仅对确有连续分配试探、也能走原 vmalloc 回退的高阶普通 GFP_KERNEL 请求生效（Marble 的 4 KiB 页配置下，低端边界为严格大于 32 KiB）。需要优先争取连续内存的 RETRY_MAYFAIL、NOFAIL、其他特殊标志、不可抢占或受限回收上下文，以及已由这条路径上的 Android 分配回调接管的请求均不变。寻常的清零和内存组记账标志也不改。

仅首次 kmalloc 试探被去掉这一后台唤醒请求；原试探仍执行，非连续回退用调用者原来的标志、NUMA 目标及映射模式。直接 kmalloc、用户态/文件系统其他分配、DMA 和回收水位公式均未改。这个选项可能减少一次投机的高阶整理，也可能减少为将来同阶申请提前整理的机会；实际回退仍可能按原策略唤醒后台线程。没有真机时延、碎片或功耗结论。

`python3 verification/test-oplus-kvmalloc-probe-nowake.py <内核树>` 对比真实旧、新 `kvmalloc_node()` 和页分配标志转换，4 KiB 与 64 KiB 主机替身共验证 6,537,216 组调用条件；改变只发生在 126 个合格试探，保留所有原 `vmalloc` 调用及其标志。目标是 4 KiB ARM64：`util.o`、`slab_common.o`、`page_alloc.o` 和 `vmalloc.o` 已用同一 r510928 ThinLTO/CFI 配置编译并部分链接，不是整内核或实机验证。

### 复核范围

在已应用补丁的内核源码旁，可运行 `python3 verification/test-oplus-idle-shortcut.py <内核树>`。
它提取生产快路径，使用模拟的 WALT 输入验证：禁用、未标记、不同标记位组合、边界延迟、亲和性、在线/空闲/暂停/保留以及集群约束。
主机分支测试不等于调度器实机行为。Android Clang r510928（18.0.0）、ARM64、rootless 配置加项目 ThinLTO 和 COS 片段，已编译/部分链接整个 `kernel/sched/walt/sched-walt.o`。不是可装载 KO、整机镜像或跑分；音频掉帧、唤醒延迟和功耗仍需设备上对照测量。
