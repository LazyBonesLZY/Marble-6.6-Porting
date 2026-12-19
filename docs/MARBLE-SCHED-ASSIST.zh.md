# Marble OPlus sched_assist / game / frame 控制层

本批把 SM8850 sched_assist 的用户态控制 ABI 接到 Marble 原生 WALT，而不是再引入一套调度器。
原生 WALT 继续负责 CPU 选择、MVP 时间片、Binder、热暂停、亲和性和 RT/DL；OPlus 控制层只负责
给任务设置受权限保护的 UX / pipeline intent，最终仍经过 WALT 的现有候选校验。

## 接口

- `/proc/oplus_scheduler/sched_assist/`
  - `sched_assist_enabled`
  - `sched_assist_scene`
  - `ux_task` / `ux_task_app`
  - `im_flag` / `im_flag_app`
  - `sched_impt_task`
  - `pipeline_pids_cpus`
- `/proc/oplus_frame_boost/ctrl`
- `/proc/oplus_frame_boost/info`
- `/proc/oplus_game/game_opt`
- `/proc/oplus_game/enable`
- `/proc/oplus_hmbird/enable`
- `/proc/oplus_hmbird/property`
- `/proc/oplus_cfb/boost`

系统控制入口要求 root/system；`*_app` 只允许应用操作自己的线程组。无效 PID、内核线程、跨 UID
和越过 Marble CPU 数量的 pipeline 请求都会失败。

## 行为边界

- UX 状态进入 WALT 的现有低延迟/MVP admission，不直接改 `cpus_allowed`、频率、RT 优先级或 thermal mask。
- pipeline / game 目标必须经过 affinity、online、partial-halt、capacity、overutilized 和已有 WALT
  候选检查；无合法候选时回到原生 WALT。
- frame/CFBT 将任务映射为已有 WALT UX 等级，并由原有 MVP 预算限制执行时长。
- HMBird 接口在 Marble 上复用 WALT 的有界 pipeline intent；没有伪造 SM8850 专用 SCHED_CLASS_EXT、
  BPF scheduler class 或 HMBird 专用硬件参数。

## 构建

`CONFIG_OPLUS_FEATURE_SCHED_ASSIST=m` 由 `marble-cos.fragment` 打开，模块名为
`oplus_bsp_sched_assist.ko`。内核和模块共享 `CONFIG_MARBLE_SA_CORE` 的小型 ABI，前台 I/O、
frame/game 控制不会依赖未加载模块的符号。

## 限制

SM8850 的完整 sched_assist 还包含和其 Android common 绑定的 OPlus CFS timeline、HMBird
SCHED_CLASS_EXT 和 proprietary frame service。Marble 6.6 没有这些宿主 ABI，因此本批移植的是
真实节点、权限和可由 WALT 证明的行为，不复制 donor 的 kprobe 偏移、CPU 编号、功耗参数或第二套
调度器。完整 Image、模块签名和真机写节点验收仍需 CI/设备回归。
