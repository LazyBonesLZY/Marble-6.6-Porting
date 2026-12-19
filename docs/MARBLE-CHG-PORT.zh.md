# Marble 充电/电源适配（首批）

首批只接入实际有效的 **事件行为**，不移植 OPlus 充电控制栈。

## 补丁

- `patches/kernel/marble-oplus-chg-wired-event.patch`
- `verification/marble-chg-port-wired-event.json`

补丁基于合并后的 Rootless QTI provider，可在
`/home/lazybones/work-tmp/marble-review-hH7EggEd/src` 通过 `git apply --check`。

## 接线

SM8850 canoe/perf 的 OPlus v2 在 wired online/type 变化时刷新 `battery`
power-supply。Marble 6.6 的 `BC_USB_STATUS_GET` 原本只刷新原生 `usb`。
补丁在已有 `CONFIG_OPLUS_BATTERY_TELEMETRY` 下：

1. 收到真实 `BC_USB_STATUS_GET` 后，复用现有 `usb_type_work`；
2. 在工作线程中串行读取真实 `USB_ONLINE`、`USB_ADAP_TYPE`，不在 GLINK RX 回调中发读请求；
3. 只在已验证的 online/type 相对上次样本确实变化时，延迟刷新原生 `battery` power-supply；
4. 首个样本和 GLINK 重启后的样本只建立基线。

这会让已有的 `/sys/class/power_supply/battery` uevent 路径获得实际的插拔/类型变化，
不伪造 OPlus 的 USB 状态值。

## 保护边界与限制

没有写入充电电流、电压、温度限制、协议、认证或身份；没有绕过错误响应，也没有
加入 OPlus 充电器、VOOC/UFCS、power-role 控制或通用统计节点。`oplus_charger_present`
启动字符串不等于 USB ONLINE，未移植。真实设备曾确认
`/sys/class/power_supply/battery/model_name` 为 `M16T_5000mah`，但本批不据此推导
未确认的 FG1 属性编号。

## 验证

- 合并后 Rootless `git apply --check`：PASS。
- ARM64 `qti_battery_charger_main.o`：PASS，使用现有 6.6.165 配置/Clang 工作副本。
- 既有 telemetry 主机回放：PASS（18 个读/错误/生命周期场景及边界换算）。
- 未做实机、adb、完整 Image、签名、SELinux 或 ColorOS HAL 验收。
