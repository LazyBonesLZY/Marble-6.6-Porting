# Marble OPlus 内存与后台管理首批移植

补丁按 `01`、`02`、`03` 顺序在已 prepare 的 6.6 源树直接 `git apply`。只编辑本目录允许的 patches、verification 和本文档；不改小米保护，不接入私有 OPlus 模块。

## 证据

5.10.226 / ColorOS V17.0.0 实机只读记录显示 `/proc/oplus_mem/swappiness_para` 存在，内容为 `vm_swappiness: 100`、`direct_swappiness: 60`、`swapd_swappiness: 200`；`oplus_bsp_zram_opt.ko`、`oplus_hans.ko` 已加载，init 引用 `kswapd_load_stat` 与 `alloc_adjust_ctrl`。`libandroid_runtime.so` strings 含 `/proc/oplus_mem/fault_around`。donor 固定提交 `4c03af1d6d462b9573a7a9f85b983c6bae49497a` 的 `zram_opt.c` 明确分离 kswapd/direct；`kswapd_opt.c` 创建 alloc_adjust、load_stat、nice 节点；公开 donor 未创建 fault_around 写口，故不猜它的协议。

## 接线

- `01`：`swappiness_para` 保留原名；默认 0 继承原策略。后台仅在真实可用 swap、普通 kswapd、非 proactive/cgroup 回收且 vendor hook 未接管时调整；直接回收仅普通 order-0 首轮，保留 memcg/writeback/OOM 和现有保护。`dynamic_swappiness` 是两个 weight/文件缓存 MiB 阈值对。无 HybridSwap 所需线程，`swapd_swappiness` 返回 `-EOPNOTSUPP`，不做空壳。
- `02`：`alloc_adjust_ctrl` 默认 0；开启后只影响有逐阶或 vmalloc 回退的高阶试分配，保留 NOFAIL/RETRY_MAYFAIL、reclaim 上下文和 vendor alloc hook。
- `03`：`kswapd_nice` 只允许 CAP_SYS_NICE、范围 -3..3、操作真实 node-0 kswapd；`kswapd_load_stat` 是可开关的实际 kswapd order 运行时间累计。

```sh
for p in patches/kernel/marble-oplus-mm-*.patch; do git -C src apply "$PWD/$p"; done
python3 verification/test-oplus-marble-mm-port.py /path/to/prepared/src
```

## 验证/限制

Rootless 与 Nova 独立副本均以对应 prepared out、`ARCH=arm64 LLVM=1` 编译 vmscan、oplus_reclaim、util、IOMMU DMA、swapfile、memcontrol、page_alloc，并 `ld.lld -r` 局部链接成功；`.config` 哈希分别为 `06c4151dca889202acc706a1c6fa94281c8b79c2049c2fc7cfc25984fa270c27` 和 `4d0fc83cb024eeb37aedaced5215ffc67dd1e87e91e2d7d1cbd2c663fe7b5015`。临时源树累计 apply 通过，未 adb、未刷机、未测真实 zram I/O/延迟/功耗/OOM。`fault_around` 待拿到原厂读写调用后再移植。
