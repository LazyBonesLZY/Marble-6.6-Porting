# Marble 6.6 OPlus 网络接口与机制首批移植

本批只处理能在合并后的 `6.6.165-android15-8-geea27d8eb2f7-4k` Rootless
内核中独立验证的网络路径。参考的 SM8850 donor 锁定为：modules
`4c03af1d6d462b9573a7a9f85b983c6bae49497a`、soc
`d56830f69fa7cdda22716d65c8a7c89848938cf2`、common
`4f5102fdbc811bcc0fd952daaa584db66d40c725`。

## 已交付补丁

- `patches/kernel/marble-oplus-net-gro-linear-head.patch`
  - 在 `skb_gro_reset_offset()` 中缓存真实线性 `skb->data` 和线性长度。
  - 线性包头命中时不再把它当作 page frag 去 `memcpy`；只有缓存的直接页片段才走
    `gro_pull_from_frag0()`。这保持了慢路径的 `pskb_may_pull()`，没有改变 GRO 合并
    协议、队列上限或校验策略。
- `patches/kernel/marble-oplus-net-tcp-rcvq.patch`
  - `tcp_rcv_space_adjust()` 的 `copied_seq - rcvq_space.seq` 是采样期间收到的总量，
    其中仍排在接收队列里的 `rcv_nxt - copied_seq` 不能算作已经被用户消费。
  - 先扣除 backlog，`inq >= copied` 时只重新开始采样，避免无符号下溢把应用受限连接
    误判为高速消费并扩大接收缓冲。没有改 TCP 拥塞算法、默认 CUBIC/BBR 或 sysctl。
- `patches/kernel/marble-oplus-net-wcc-channels.patch`
  - 保留原 donor 的 `oplus_wcc_sync` family、同步命令和
    `OPLUS_SYNC_SUPPORTED_CHANNELS_GET` 属性名。
  - 接口接入 cfg80211 内部真实的 `wlan0 -> wiphy->bands[] -> channels[]`，只返回当前
    supported-band 中未标记 `IEEE80211_CHAN_DISABLED` 的 MHz 列表。
  - 仅允许 `CAP_NET_ADMIN`；登记只记录实际 netlink sender portid，不信任消息中的 PID。
    这是只读查询，不启动扫描、不写固件、不改变 regulatory、不收集 UID/进程/应用统计，
    不实现 donor 中的伪造 stub DBS/PHY/avoid 列表或异步 timer。

## 接线与配置

WCC 补丁将 `oplus_wificapcenter.o` 编入 `cfg80211.ko`，并新增可选
`CONFIG_OPLUS_FEATURE_WIFI_CAPCENTER`。这是有意的真实接线：cfg80211 内部拥有
`wiphy` 注册表和锁；没有把不存在的公开导出符号或假的独立模块接口塞进 6.6。
现有配置默认不自动打开它，需在目标 defconfig/config fragment 明确启用；这不修改本仓库
的 `ci/config`。GRO 与 TCP 两个补丁分别直接接入已有 `net/core/gro.o` 与
`net/ipv4/tcp_input.o`，无需新用户态接口。

5.10.226 ColorOS 17 已加载的 `oplus_game_first`、`oplus_score`、`oplus_vnet`、
`oplus_wificapcenter`、`oplus_data_module` 和 `oplus_connectivity_routerboost` 已作为
接口参考核对。不能把“5.10 已加载”当成 6.6 可移植证明：donor 的 `oplus_vnet` 主体
明确只在 `< 6.1` 编译；game/score/routerboost/data 依赖原 ColorOS 用户态协议、UID/应用
状态和 vendor ABI，本批不假接、不补隐私采集、不做激进队列或优先级控制。

## 离线验证

在非 `/tmp` 工作区执行：

```sh
export TMPDIR=/home/lazybones/work-tmp/marble-net-port-XXXX
python3 verification/test-marble-net-port.py /path/to/merged/src
```

已完成的真实 Kbuild 对象检查使用 Android Clang r510928、`ARCH=arm64 LLVM=1
LLVM_IAS=1 LOCALVERSION=`，并成功生成：

- `net/core/gro.o`
- `net/ipv4/tcp_input.o`
- `net/wireless/cfg80211.o`（测试配置显式启用 WCC）
- release：`6.6.165-android15-8-geea27d8eb2f7-4k`

三份补丁已在独立副本上执行 `git apply --check` 后应用，并通过 `git diff --check`。
verification JSON 记录了 donor、工具链、配置和限制。没有执行 adb、实机刷写、完整 Image、
模块签名、DTBO、真实 Wi-Fi 扫描、吞吐 benchmark 或 ROM 用户态激活，因此本批不是可刷发布包，
也不宣称 ColorOS 会自动调用新接口。
