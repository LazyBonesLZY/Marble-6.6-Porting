# Marble 前台 I/O 首批接线

## 证据边界

对照的是固定的 OnePlus SM8850 模块树（vendor commit
`4c03af1d6d462b9573a7a9f85b983c6bae49497a`）。其 `vendor_boot` 清单实际包含
`oplus_wq_dynamic_priority.ko`，源码覆盖 loop、`kverityd`、fs-verity 和
blk-mq 延迟工作；这不是把 `io_metrics` 统计当作加速机制。实机为 ColorOS
17.0.0 / 5.10.226，观察到 `/sys/block/sda/queue/scheduler` 为 `[bfq]`，且使用
blkio v1。

原厂 `sa_blockio.c` 依赖旧版 `android_vh_dm_bufio_shrink_scan_bypass` 的任务地址
语义；Marble 6.6 的同名 hook 参数不是任务地址，因此不移植。原厂
`oplus_wq_dynamic_priority` 使用硬编码 kprobe 偏移和第二套工作队列，也不直接
复制：它会破坏 Rootless 的生命周期边界，并可能让后台工作饥饿。

## 补丁路径

1. `patches/kernel/marble-oplus-fgio-01-bio-bfq.patch`
   - 在原生 `submit_bio()` 完成真实 ioprio/blkcg 关联后，为小型 demand read
     设置内部 `BIO_MARBLE_FG` 标志。
   - 只接受当前任务的真实 io css、一级 `top-app`/`foreground` 组和可选
     `marble_sa_task_ux(current)`；不依据统计、不继承借来的或过期 css。
   - BFQ 只在已经允许的 injection 路径内选择最多四个候选，同簇/同组/同
     ioprio/同 weight 且预算足够；每次前台插入后强制一个 FIFO turn。它不改变
     BFQ 权重、预算、low_latency、调度器选择或设备队列。
   - 当本地任务可安全运行且请求已经进入原生 elevator 时，减少一次无必要的
     kblockd round-trip；不绕过 elevator、throttle、merge 或 queue ownership。

2. `patches/kernel/marble-oplus-fgio-02-verity-workqueues.patch`
   - 对带有真实 `BIO_MARBLE_FG` 的 ext4/F2FS demand read，把验签工作送入
     有界 `oplusfsverity`/`kverityd-fg` 高优先级、可回收工作队列。
   - 原始 `fsverity_read_queue`、每个 dm-verity target 的 `kverityd`、错误处理、
     FEC 和 metadata prefetch 全部保留；分配失败自动回退。没有关闭或放宽
     fs-verity/dm-verity 安全校验。

3. `patches/kernel/marble-oplus-fgio-03-loop-reads.patch`
   - 仅对只读 loop、同一 blkcg worker 的待处理读请求，在原有单消费者列表内
     最多向前看五项，执行一次前台读选择；一次选择后必须先服务队首。
   - 保留原 workqueue、freezable 属性、per-blkcg worker、memcg/blkcg 关联和
     写入顺序；可写 loop 不重排。

没有新增原厂不存在的 proc/sysfs 控制节点。`oplus_wq_dynamic_priority` 的原名
只作为源码/接线依据，不凭空制造 `/proc` ABI。

## sched_assist 接口约定

若启用调度标签，首批只依赖：

```c
#include <linux/marble_sa.h>
static inline bool marble_sa_task_ux(struct task_struct *p);
```

要求该函数可在提交路径调用、不睡眠、只读当前已发布的标签；未启用
`CONFIG_MARBLE_SA_CORE` 时返回 `false`。它只参与前台资格判断，不拥有 CPU
放置、时间片、频率、RT/DL 抢占、cgroup 或 I/O 权限写入。

## 验证和限制

已对实际合并 Rootless `src` 执行三份补丁的 `git apply --check`，并以 out 的原始
`.config` 用 Android Clang 18.0.4 编译涉及的 ARM64 对象，再以 `ld.lld -r` 做
独立可重定位链接。`verification/marble-fgio.json` 记录对象和补丁校验值，
`verification/test-marble-fgio.py` 可重复执行静态边界检查。

当前未做 adb、真机 boot、完整镜像链接、真实 I/O 压力、前后台延迟/吞吐测量；因而
不能宣称 ColorOS 设备上的收益。实机仍以原有 BFQ/blkio v1 和 Xiaomi/QTI 控制面
为准，补丁没有替换它们，也没有提供后台饥饿保证之外的调度承诺。
