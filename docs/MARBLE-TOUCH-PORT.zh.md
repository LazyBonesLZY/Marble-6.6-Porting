# Marble 触控游戏模式移植（首批）

## 已确认的接线

- 实机记录为 `goodix_ts`，`/sys/class/touch/touch_dev/panel_vendor=q`、
  `touch_vendor=2`，显示面板为 `mdss_dsi_m16t_36_0d_0b_dsc_vid`。
- 6.6 Marble 的实际 DT 节点是 `m16t-touch@0`，兼容串为
  `goodix,gt9916S`，主触控 SPI，`goodix,touch-type = "primary"`；固件/配置
  通过现有 panel-ID 选择 `goodix_firmware_TM*.bin` 和
  `goodix_cfg_group_TM*.bin`，不新增伪 DT 节点。
- Pzqqt 5.10.226 的 Goodix 游戏工作路径使用 GT9916 的 `0x17`（游戏）和
  `0x18`（普通）包；6.6 现有 `0xC0` 只代表 240/480 报点率，不能冒充游戏
  开关。默认的已核对参数为 threshold=3、tolerance=2、aim=2、stability=2、
  edge=2。方向沿原游戏包的 bits 6..7：0=竖屏、1=90、2=270。
- OPlus 供体的原名节点是 `/proc/touchpanel/game_switch_enable` 和
  `/proc/touchpanel/oplus_tp_direction`；供体 Goodix GT9916 的 `0xC2` 是
  另一条 OPlus 驱动路径，未映射到 Marble 的 6.6 Goodix 驱动。

## 补丁与接线

`patches/drivers/marble-oplus-touch-game.patch` 只改外置
`qcom/opensource/touch-drivers/goodix_berlin_driver/`：

1. 串行化 Goodix 命令邮箱，避免游戏包与报点率/手势/复位命令互相覆盖。
2. 在已经完成 stage-2、主 SPI、Berlin-D、`m16t-touch`、`gt9916S`、主屏
   notifier、正常固件配置且非 trusted/QTS/host-processing 的设备上，才创建
   供体同名 proc 节点。
3. 游戏节点写十六进制值，按 `value != 0` 发送真实 `0x17/0x18` 包；方向节点
   只接受十进制 0..2。休眠、更新、未上电、未完成初始化时拒绝向 IC 写入。
4. 复位、ESD 恢复、正常恢复、配置请求成功和固件更新完成后恢复最后一次已
   接受的游戏/方向设置；默认启动不写游戏命令。

这不是 OPlus CPU `game_opt` 的假实现，也没有把 `TOUCH_MODE_REPORT_RATE`
改名成游戏模式；CPU 游戏优化和显示写接口不在这批补丁中。

## 验证

在合并后的外置模块 Git 树执行：

```sh
export TMPDIR=/home/lazybones/work-tmp/marble-touch-<work>/tmp
python3 verification/test-marble-touch-port.py /path/to/modules
make -C <kernel> O=<out> ARCH=arm64 LLVM=1 LLVM_IAS=1 \
  M=<modules>/qcom/opensource/touch-drivers \
  TOUCH_ROOT=<modules>/qcom/opensource/touch-drivers \
  CONFIG_MSM_TOUCH=m CONFIG_QTS_ENABLE=y CONFIG_TOUCHSCREEN_GOODIX_BRL=y \
  KCFLAGS=-I<kernel>/drivers/input/touchscreen/xiaomi goodix_ts.o qts.o
```

本次首批副本已通过 `goodix_ts.o`/`qts.o` 编译和 `git apply --check`；未使用
ADB、未改 CI/config、未改保护策略、未提交或推送。设备端 proc 写入和 IC ACK
仍需实机验证，当前没有把“节点存在”宣称为“固件已接受”。

## 限制

- 只针对已确认的 Marble `goodix_ts`/GT9916S 主屏；其他 Goodix、第二屏、
  Focal、Synaptics、HBP 或 SM8850 Canoe 供体不接线。
- `high_frame_rate`、平滑/灵敏度数组、OPlus `0xC2` 参数、触控 report-rate
  节点均未伪造或映射。
- 方向只改变真实游戏包的方向 bits，不提供完整 OPlus edge/grip 算法；普通
  模式的恢复包按 Pzqqt 5.10 的 `data[1]=0x80` 语义发送。
