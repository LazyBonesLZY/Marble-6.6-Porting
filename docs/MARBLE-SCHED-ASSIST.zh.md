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
