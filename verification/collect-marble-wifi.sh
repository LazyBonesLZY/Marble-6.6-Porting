#!/system/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Run BEFORE reboot from a USB-connected host:
# adb shell sh < verification/collect-marble-wifi.sh > marble-wifi.txt
# Read only. No scans, resets, SSIDs, addresses, packet dumps or full logs.

show() {
    if [ -r "$1" ]; then
        value=$(cat "$1" 2>/dev/null) || return
        printf '%s: %s\n' "$1" "$value"
    fi
}

printf 'kernel: '; uname -r
printf 'uptime: '; cut -d' ' -f1 /proc/uptime
for key in wifi_on wifi_scan_always_enabled mobile_data; do
    printf '%s: ' "$key"
    timeout 3 settings get global "$key" 2>/dev/null || echo unavailable
done
for service in cnss-daemon vendor.wifi_hal_legacy wificond wpa_supplicant; do
    printf '%s: %s\n' "$service" "$(getprop init.svc.$service)"
done
for mod in cnss2 qca6490; do
    show "/sys/module/$mod/initstate"
    show "/sys/module/$mod/srcversion"
done
if [ ! -d /sys/class/net/wlan0 ]; then echo 'wlan0: absent'; fi
show /sys/class/net/wlan0/operstate
for file in /sys/bus/platform/drivers/*cnss*/firmware_ready /sys/kernel/cnss/firmware_ready; do
    show "$file"
done
for dev in /sys/bus/pci/drivers/cnss_pci/????:??:??.?; do
    [ -d "$dev" ] || continue
    show "$dev/device"
    show "$dev/power/runtime_status"
    show "$dev/power/runtime_usage"
    show "$dev/power/runtime_suspended_time"
done

# Match only known fields; do not print arbitrary connection history.
echo 'framework:'
timeout 7 dumpsys wifi 2>/dev/null | grep -E '^(Wi-Fi is (enabled|disabled|enabling|disabling|unknown)|mWifiLogProto\.num(HalCrashes|WificondCrashes|SupplicantCrashes|SetupClientInterfaceFailureDueTo(Hal|Wificond|Supplicant))=[0-9]+|num_toggle_(off|on)_(normal|privileged): [0-9]+)$'
# dmesg is commonly restricted. Print only timestamps and fixed failure
# markers, not the raw log lines that can contain user traffic.
echo 'kernel markers (seconds since boot):'
timeout 5 dmesg 2>&1 | awk '
/Permission denied|Operation not permitted/ { print "dmesg unavailable"; next }
/cnss|qca6490|WLAN|wlan_hdd/ {
    if (!match($0, /Psoc idle timeout elapsed|Failed to idle restart host driver|[Ii]dle restart failed|waiting for idle restart to complete|WLAN start timed out|Failed to start WLAN modules|Failed to start adapter|Failed to start the wlan_modules|WLAN is currently recovering|PCI link down|Failed to resume PCI link|FW boot timed out|Platform aborted WLAN recovery|WLAN driver in bad state on ON|Recovery powerup failed|Failed to open hif|Failed to Open CDS|PMO Runtime resume failed|[Mm][Hh][Ii] not initiated/)) next
    msg = substr($0, RSTART, RLENGTH)
    t = "?"; if (match($0, /^\[ *[0-9]+\.[0-9]+\]/)) t = substr($0, RSTART, RLENGTH)
    if (match($0, /idle restart failed: -?[0-9]+, modules [0-9]+, driver state 0x[0-9a-fA-F]+|WLAN start timed out, driver state 0x[0-9a-fA-F]+/)) msg = substr($0, RSTART, RLENGTH)
    print t, msg
}' | tail -60
