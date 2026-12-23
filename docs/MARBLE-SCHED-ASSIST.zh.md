# Marble 6.6：ColorOS 调度与帧控

`kernel-overlay/` 存放新增源码；`marble-oplus-sched-assist.patch` 只在 WALT 内接线。
两个变体均保留原生 WALT、CPU 亲和性和热限制。不提供 HMBird，旧版本用于占位的
`oplus_hmbird`、`oplus_cfb`、`oplus_game` 别名已撤下。

## 装载与控制

编译和 early 归档不等于加载。制作 vendor_boot 时保留原加载顺序，在 sched-walt.ko
之后按依赖加载 oplus_bsp_sched_assist.ko，再加载 oplus_bsp_frame_boost.ko 和
oplus_bsp_game_opt.ko。storage_log.ko、oplus_hans.ko 独立加载。需实际底包的
modules.load、depmod 和 SELinux 规则配合；不要和原底包同名模块重复加载。

- `/proc/oplus_scheduler/sched_assist`：UX、IM、场景、重要进程、audio 子目录和六槽
  pipeline。系统标签可申请 WALT MVP，应用请求限自身线程组，不赋予前台 I/O 身份。
- `/proc/oplus_cpu/ua_ctrl`、`/proc/oplus_frame_boost/{ctrl,sys_ctrl,info}`：UAD、帧组和
  CFBT 事件。和游戏模块分开计时、撤销。仅实现源码中的命令子集。
- `/proc/game_opt`：系统先设置 `game_pid`（进程组长），可用 `rt_info` 指定同组单个
  渲染线程。`frame_sync/sync_ctrl` 用 0xdf ioctl 传帧事件，`produce/consume/tl_pred`
  读最近的对应事件。`frame_load_track/flt_enable` 打开后以线程 CPU 时间差计算忙时和
  归一化负载，`std_window_size` 为纳秒。只统计选中线程，不假装覆盖整组或每个簇。
- `task_boost/htb_enable` 与 `early_detect/ed_enable` 默认关闭，`htb_strategy` 为 0
  时逐帧申请、1 时仅迟帧。QoS 以 CPU:kHz 配置，受真实 OPP、当前上限和短时租约限制，
  未配置不投票。清除 game_pid、匹配消费或超时会撤销。`/proc/oplus_freqreq_monitor`
  监测实际 QoS 请求。`/proc/task_info`、`/proc/oplus_locking` 由 WALT 提供。
- `/proc/storage/buf_log` 仅记录采样时刻、CPU、操作和完成字节数；默认关闭，写 1/0 或
  clear。HANS 仅上报事件，冻结决策由用户态负责。
- `/proc/oplus_mem/fault_around` 控制文件缺页邻页映射，与 MGLRU 预读分开；0 单页，
  1 继承内核设置，其他有效值是二次幂页数，上限 256 KiB。默认继承。

此处的 6.6 代码未在运行 5.10 的设备上验证。不要从对象编译结果推断已加载或帧率收益。

## GEAS 游戏建议与 FreqQoS 仲裁（Marble SM7475）

对照 OnePlusOSS `android_kernel_modules_and_devicetree_oneplus_sm8850` 的
`4c03af1d6d462b9573a7a9f85b983c6bae49497a`，以下路径相对于 `vendor/oplus/kernel/cpu/`：

- `game_opt/geas_assist.c`、`geas/cpu/geas_cpu_external.h`、`geas/cpu/pipline_eas.c`、
  `geas/cpu/geas_cpu_para.c`：系统游戏服务提供候选布局和逐帧负载，内核返回推荐结果。
- `freq_qos_arbiter/qos_arbiter.c`：UAH 的 CPU 限制通过 sysfs 进入原生 FreqQoS。
  Marble 不移植供体的私有 plist、SBE 独占或撤销第三方请求的逻辑。

### 游戏建议（不直接绑核、锁频）

先装载 `sched-walt.ko`、调度辅助及 `oplus_bsp_game_opt.ko`，再装载
`oplus_bsp_geas.ko`。后者引用前者的 proc 创建接口，卸载时先移除并排空
`/proc/game_opt/geas_assist`。节点为 root:system 0660，调用者限 root/system。
`/proc/geas/frame_arrive` 仍是原来的单负载诊断接口，不是帧率控制器。

`geas_assist` 保留供体 0xdd ioctl 的字段偏移和对齐。`0xc0b8dd00` 设置 1–3 个
线程的 TID 和候选排布；`0xc0b8dd01` 输入 CPU/线程 util、上一布局、软上下限，
返回 1 时才有新的建议，返回 0 时应沿用用户态回退策略。命令编码中的 184 是
load 结构大小，**不是**整个参数块大小。原始参数块为 19792 字节，load 偏移
19600，输出偏移 19760，仅回写 20 字节（四个 kHz 槽、布局号和三个 CPU 号）。
不读取供体电压和动态功耗表。前三个频率槽对应 0–3、4–6、7，第四槽固定为 0。

只评估启用的候选，过滤离线、WALT halt、亲和性不符、32 位任务不支持或重复的核。
未给候选表时使用 Marble 的 Gold/Prime 组合。先扣除旧位置上对应的线程负载，
再按新布局汇总；使用本机 EM 状态、targetload、policy 上下限、待生效的 MAX
请求和热压力。优先减小算力缺口，其次比较动态能耗估计，同等缺口且成本相差
不超过 2% 时保留旧布局。无有效线程、拓扑不匹配、缺 EM 或无合法 OPP 时返回 0。
这是本机简化能耗模型，不复刻 SM8850 的共享供电、静态漏电、GPU 或内存调频。

### CPU 限制（会实际提交请求）

`oplus_bsp_freqqos.ko` 注册 `/sys/kernel/qos_arbiter/parameters/`，并保留
`/proc/oplus_freq_arbiter/` 兼容入口。两者的 `cpu_min_freq`、`cpu_max_freq`、
`thermal_max_freq` 共享 `CPU:kHz` 配置。读回的是各 CPU 请求，不是当前频率。
完整校验一行后才应用；同一 policy 取最高 MIN、最低 MAX 和热上限，按本机非
boost 频点向上取整 MIN、向下取整 MAX，上限优先。每个 policy 最多一对请求，
未配置时不投票。原生 cpufreq 继续仲裁 DCVS 和其他散热约束。
写入涉及整簇离线且没有可用 policy 时返回 `-ENODEV`，不提交其他簇的部分请求。

MIN 写 0 释放；MAX 和热上限写 0、-1 或 INT_MAX/UINT_MAX 释放对应 CPU 请求。
清除临时热上限后，原有 MIN/MAX 重新参与计算。**这些是持久请求**，与
`/proc/game_opt` 的帧租约无关；调用者退出游戏时应主动恢复写入前的向量。
模块卸载或 policy 销毁时移除本模块的请求。不要把供体 kHz 表直接写给 Marble。

### 验证

- 主机：`python3 verification/test-marble-geas-qos.py <合并后的 src>`，用驱动实际
  函数测试 ABI、候选选择、热压力、无效输入、共享 policy、失败回滚和销毁。
- 实机先只读检查 `/proc/geas/stats` 中 `assist`、`fallback` 的增量及
  `/proc/oplus_freq_arbiter/stats`，同时采集 `/sys/devices/system/cpu/cpufreq/policy*/`
  下的 `related_cpus`、`scaling_governor`、`scaling_min_freq`、`scaling_max_freq`。
  计数不变化时检查模块装载、HAL 路径、权限及 SELinux，不能把节点存在视作已经调用。
- 同一应用、帧率、温度和亮度下对照帧时间 P95/P99、掉帧、各簇驻留、温升和功耗。
  `assist` 增加只说明内核算出了建议，不能证明用户态采纳，更不能直接换算成 FPS 收益。
