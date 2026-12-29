#!/usr/bin/env bash
set -euo pipefail

usage() {
    echo "Usage: bash ci/marble-sources.sh [--offline-rootless WORK_ROOT]" >&2
    echo "Offline mode requires a pristine pinned Git worktree at WORK_ROOT/src and no WORK_ROOT/out." >&2
    exit 2
}

fail() { echo "$*" >&2; exit 1; }

offline_rootless=0
if [[ "${1-}" == --offline-rootless ]]; then
    [[ $# == 2 ]] || usage
    offline_rootless=1
    repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)
    root=$(cd -- "$2" && pwd -P)
    VARIANT=rootless
    [[ "$root$repo" != *[[:space:]]* ]] || fail "The Kbuild paths must not contain whitespace"
    unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE GIT_COMMON_DIR GIT_OBJECT_DIRECTORY
    export GIT_NO_LAZY_FETCH=1 GIT_ALLOW_PROTOCOL=
else
    [[ $# == 0 ]] || usage
    : "${GITHUB_WORKSPACE:?}" "${RUNNER_TEMP:?}"
    repo=$GITHUB_WORKSPACE
    root=$RUNNER_TEMP/marble
    mkdir -p "$root"
fi
cd "$root"
lock() { jq -er --arg name "$1" --arg field "$2" '.sources[$name][$field]' "$repo/config/upstream-lock.json"; }
nova_lock() { jq -er --arg name "$1" --arg field "$2" '.[$name][$field]' "$repo/config/nova-lock.json"; }
fetch_pinned() {
    local dir=$1 url=$2 rev=$3
    local cache_dir=""
    if [[ -n "${MARBLE_LOCAL_CACHE-}" ]]; then
        local key="${dir##*/}"
        case "$key" in
            src) cache_dir="$MARBLE_LOCAL_CACHE/src" ;;
            modules) cache_dir="$MARBLE_LOCAL_CACHE/modules" ;;
            Nova) cache_dir="$MARBLE_LOCAL_CACHE/nova" ;;
        esac
    fi
    if [[ -n "$cache_dir" && -d "$cache_dir/.git" ]] && \
       git -C "$cache_dir" cat-file -e "${rev}^{commit}" 2>/dev/null; then
        git clone -q --no-hardlinks --no-checkout "$cache_dir" "$dir"
    else
        local fetched=0
        git init -q "$dir"
        for delay in 2 8 0; do
            if git -C "$dir" fetch -q --depth=1 --no-tags "$url" "$rev"; then
                fetched=1
                break
            fi
            (( delay > 0 )) && sleep "$delay"
        done
        (( fetched )) || fail "cannot fetch $url $rev"
    fi
    git -C "$dir" checkout -q --detach "$rev"
    test "$(git -C "$dir" rev-parse HEAD)" = "$rev"
}
fetch_source() { fetch_pinned "$1" "$(lock "$2" url)" "$(lock "$2" revision)"; }
if (( offline_rootless )); then
    # Refuse to mix this recipe with a prepared source or output tree.
    [[ -d src && ! -L src && ! -e out && ! -L out ]] ||
        fail "Offline mode needs WORK_ROOT/src and no WORK_ROOT/out"
    [[ "$(git -C src rev-parse --show-toplevel)" == "$root/src" ]] ||
        fail "WORK_ROOT/src must be the root of its own Git worktree"
    [[ "$(git -C src rev-parse HEAD)" == "$(lock kernel revision)" ]] ||
        fail "WORK_ROOT/src is not the locked kernel revision"
    state=$(git -C src status --porcelain --untracked-files=all --ignored=matching)
    [[ -z "$state" ]] || fail "WORK_ROOT/src is not pristine; use a fresh detached worktree"
else
    fetch_source src kernel
    fetch_source modules vendor_modules
    ln -s src sm8450
fi
git -C src apply --index "$repo/patches/kernel/stable-6.6.165.patch"
test "$(git -C src write-tree)" = "$(jq -r '.stable.merged_tree' "$repo/config/upstream-lock.json")"
grep -qx 'SUBLEVEL = 165' src/Makefile
git -C src apply "$repo/patches/kernel/marble-kbuild-dts-override.patch"
git -C src apply "$repo/patches/kernel/ufs-resume.patch"
git -C src apply "$repo/patches/kernel/marble-qcom-ramdump-nonblocking-devcd.patch"
git -C src apply --exclude='KernelSU/*' "$repo/patches/kernel/seccomp-detached-filter.patch"
git -C src apply "$repo/patches/thinlto/kernel.patch"
git -C src apply "$repo/patches/thinlto/mihw-memlat.patch"
git -C src apply "$repo/patches/kernel/oplus-pressure-readaround.patch"
git -C src apply "$repo/patches/kernel/oplus-walt-marked-idle-exit.patch"
git -C src apply "$repo/patches/kernel/oplus-walt-marked-rt-idle-exit.patch"
git -C src apply "$repo/patches/kernel/oplus-mglru-cool-unmap.patch"
git -C src apply "$repo/patches/kernel/oplus-mglru-demand-readaround.patch"
git -C src apply "$repo/patches/kernel/oplus-marble-kswapd-swappiness.patch"
git -C src apply "$repo/patches/kernel/oplus-walt-pipeline-candidate-eligibility.patch"
git -C src apply "$repo/patches/kernel/oplus-walt-bulk-wakeup-eligibility.patch"
git -C src apply "$repo/patches/kernel/oplus-walt-rt-latency-class-order.patch"
git -C src apply "$repo/patches/kernel/oplus-marble-reclaim-file-trylock.patch"
git -C src apply "$repo/patches/kernel/oplus-walt-rt-cluster-packing.patch"
git -C src apply "$repo/patches/kernel/oplus-walt-rt-packing-idle-budget.patch"
git -C src apply "$repo/patches/kernel/oplus-marble-kvmalloc-probe-nowake.patch"
git -C src apply "$repo/patches/kernel/oplus-buffered-interleave-pressure.patch"
test ! -e src/drivers/mihw
test ! -e src/include/linux/mihw_memlat.h
cp -R "$repo/drivers/mihw" src/drivers/
cp "$repo/include/linux/mihw_memlat.h" src/include/linux/
sha256sum --quiet -c "$repo/config/mihw-sources.sha256"
if (( ! offline_rootless )); then
    git -C modules apply "$repo/patches/drivers/0001-0002-group-e.mbox"
    git -C modules apply "$repo/patches/thinlto/drivers.patch"
    sha256sum --quiet -c "$repo/config/thinlto-sources.sha256"
    git -C modules apply "$repo/patches/drivers/marble-coloros-oplus-display-dsi.patch"
    git -C modules apply "$repo/patches/drivers/marble-coloros-oplus-display-esd-status.patch"
    git -C modules apply "$repo/patches/drivers/marble-oplus-touch-game.patch"
    git -C modules apply "$repo/patches/drivers/marble-oplus-touch-gestures.patch"
    git -C modules apply "$repo/patches/drivers/marble-devinfo-providers.patch"
    git -C modules apply "$repo/patches/drivers/marble-kgsl-osvelte-gpu.patch"
    git -C modules apply "$repo/patches/drivers/marble-p4-hw-drivers.patch"
    git -C modules apply "$repo/patches/drivers/marble-upstream-hw-drivers.patch"
    git -C modules apply "$repo/patches/drivers/marble-kgsl-scm-nowarn.patch"
    git -C modules apply "$repo/patches/drivers/marble-kgsl-a725-ahb-nowarn.patch"
    git -C modules apply "$repo/patches/drivers/marble-sde-cwb-safety.patch"
    git -C modules apply "$repo/patches/drivers/marble-driver-security-pm-fixes.patch"
    git -C modules apply "$repo/patches/drivers/marble-oplus-touch-aod-gestures.patch"
    git -C modules apply "$repo/patches/drivers/marble-dsi-aod-panoramic-brightness.patch"
    git -C modules apply "$repo/patches/drivers/marble-disp-feature-als-events.patch"
    git -C modules apply "$repo/patches/drivers/marble-m16t-36-02-0a-display-support.patch"
    git -C modules apply "$repo/patches/drivers/marble-m16t-36-02-0a-aod-30hz.patch"
    git -C modules apply "$repo/patches/drivers/marble-kgsl-oplus-gpu-minidump.patch"
    git -C modules apply "$repo/patches/drivers/marble-aw882xx-cali-once.patch"
    git -C modules apply "$repo/patches/drivers/marble-goodix-spi-pm-resume-wait.patch"
    git -C modules apply "$repo/patches/drivers/marble-wlan-cnss2-recovery-fixes.patch"
    git -C modules apply "$repo/patches/drivers/marble-optfix26-disp-touch-hw.patch"
    git -C modules apply "$repo/patches/drivers/marble-optfix26-wlan-ipa-rmnet.patch"
    git -C modules apply "$repo/patches/drivers/marble-optfix27-drv.patch"
    git -C modules apply "$repo/patches/drivers/marble-optfix28-wifi-drv.patch"
    git -C modules apply "$repo/patches/drivers/marble-optfix29-voice-audio-bt.patch"
    git -C modules apply "$repo/patches/drivers/marble-optfix29-fr-ipa-rmnet-dsp.patch"
    git -C modules apply "$repo/patches/drivers/marble-optfix29-fr-wlan-bt-nfc.patch"
    git -C modules apply "$repo/patches/drivers/marble-optfix29-fr-disp-gpu-cam.patch"
    git -C modules apply "$repo/patches/drivers/marble-optfix29-panel-0d0b-esd.patch"
    git -C modules apply "$repo/patches/drivers/marble-dsi-legacy-widebus-rgb888.patch"
    git -C modules apply "$repo/patches/drivers/marble-als-wake-backlight.patch"
    git -C modules apply "$repo/patches/drivers/marble-optfix29-3-drivers.patch"
    git -C modules apply "$repo/patches/drivers/marble-audio-accessory-restart.patch"
    git -C modules apply "$repo/patches/drivers/marble-goodix-lifecycle.patch"
    git -C modules apply "$repo/patches/drivers/marble-camera-sensor-state.patch"
    git -C modules apply "$repo/patches/drivers/marble-display-hotpath.patch"
    git -C modules apply "$repo/patches/drivers/marble-wlan-runtime.patch"
    git -C modules apply "$repo/patches/drivers/marble-kgsl-runtime.patch"
    git -C modules apply "$repo/patches/drivers/marble-ipa-runtime.patch"
    git -C modules apply "$repo/patches/drivers/marble-video-runtime.patch"
    git -C modules apply "$repo/patches/drivers/marble-bt-runtime.patch"
    git -C modules apply "$repo/patches/drivers/marble-goodix-replay.patch"
    git -C modules apply "$repo/patches/drivers/marble-ipa-queue-recovery.patch"
    git -C modules apply "$repo/patches/drivers/marble-wcd938x-mbhc-lifetime.patch"
    git -C modules apply "$repo/patches/drivers/marble-goodix-reservation.patch"
    git -C modules apply "$repo/patches/drivers/marble-ipa-ready-lifetime.patch"
    git -C modules apply "$repo/patches/drivers/marble-ipa-pipe-state.patch"
    git -C modules apply "$repo/patches/drivers/marble-rmnet-ll-client.patch"
    git -C modules apply "$repo/patches/drivers/marble-bt-frontend-cleanup.patch"
    git -C modules apply "$repo/patches/drivers/marble-camera-start-rollback.patch"
    git -C modules apply "$repo/patches/drivers/marble-wlan-counter-order.patch"
    git -C modules apply "$repo/patches/drivers/marble-mbhc-card-resources.patch"
    git -C modules apply "$repo/patches/drivers/marble-wlan-scan-close.patch"
    git -C modules apply "$repo/patches/drivers/marble-wlan-idle-restart.patch"
    git -C modules apply "$repo/patches/drivers/marble-vidc-playback.patch"
    git -C modules apply "$repo/patches/drivers/marble-sde-vsync-completion.patch"
    git -C modules apply "$repo/patches/drivers/marble-ipa-pm-client-resolve.patch"
    git -C modules apply "$repo/patches/drivers/marble-upstream-qpr2-module-fixes.patch"
    git -C modules apply "$repo/patches/drivers/marble-upstream-qpr2-driver-bugfixes.patch"
    git -C modules apply "$repo/patches/drivers/marble-goodix-gesture-reset-irq-clear.patch"
    git -C modules apply --whitespace=error-all "$repo/patches/stability/modules/marble-wlan-recovery-enqueue.patch"
    git -C modules apply --whitespace=error-all "$repo/patches/stability/modules/marble-wlan-rx-flush.patch"
    git -C modules apply --whitespace=error-all "$repo/patches/stability/modules/marble-wlan-tx-ac-threshold.patch"
    git -C modules apply --whitespace=error-all "$repo/patches/stability/modules/marble-wlan-event-handoff.patch"
    git -C modules apply --whitespace=error-all "$repo/patches/stability/modules/marble-wlan-wlfw-arrival.patch"
    git -C modules apply --whitespace=error-all "$repo/patches/stability/modules/E1-sde-poll-unwind.patch"
    git -C modules apply --whitespace=error-all "$repo/patches/stability/modules/E2-sde-idle-detached.patch"
    git -C modules apply --whitespace=error-all "$repo/patches/stability/modules/E4-sde-connector-put.patch"
    git -C modules apply --whitespace=error-all "$repo/patches/stability/modules/E5-sde-resume-locks.patch"
    git -C modules apply --whitespace=error-all "$repo/patches/stability/modules/E7-sde-resume-error.patch"
fi
git -C src apply "$repo/patches/kernel/marble-cos-fp.patch"
git -C src apply "$repo/patches/kernel/marble-oplus-mm-01-swappiness.patch"
git -C src apply "$repo/patches/kernel/marble-oplus-mm-02-alloc-adjust.patch"
git -C src apply "$repo/patches/kernel/marble-oplus-mm-03-kswapd.patch"
cp "$repo/drivers/input/fingerprint/xiaomi_fingerprint.c" src/drivers/input/fingerprint/

# WALT/UX are shared by both variants. Apply their prerequisites exactly once.
git -C src apply "$repo/patches/kernel/oplus-walt-mvp-runnable-budget.patch"
git -C src apply "$repo/patches/kernel/marble-walt-mvp-cooldown.patch"
git -C src apply "$repo/patches/kernel/oplus-walt-sync-binder-ux.patch"
git -C src apply "$repo/patches/kernel/oplus-marble-walt-binder-idle-legacy-ux.patch"
git -C src apply "$repo/patches/kernel/oplus-marble-walt-cgroup-per-destination.patch"
git -C src apply "$repo/patches/kernel/oplus-walt-newidle-mvp-tiebreak.patch"
git -C src apply "$repo/patches/kernel/marble-walt-newidle-rt-source-retry.patch"
git -C src apply "$repo/patches/kernel/marble-walt-pipeline-admission.patch"
git -C src apply "$repo/patches/kernel/marble-walt-binder-late-sync-ux.patch"
git -C src apply "$repo/patches/kernel/marble-walt-oplus-pipeline-retry.patch"
git -C src apply "$repo/patches/kernel/marble-walt-manual-pipeline-eligible-slot.patch"
git -C src apply "$repo/patches/kernel/marble-walt-mvp-empty-budget-epoch.patch"
git -C src apply "$repo/patches/kernel/marble-oplus-net-wcc-channels.patch"
git -C src apply "$repo/patches/kernel/marble-walt-binder-epoch-prime-vote.patch"
git -C src apply "$repo/patches/kernel/marble-oplus-sched-assist.patch"
git -C src apply "$repo/patches/kernel/marble-p1-walt-hooks.patch"
# Overlay only new sources. Never overwrite a file from a changed base.
while IFS= read -r -d '' path; do
    target="src/${path#"$repo/kernel-overlay/"}"
    [[ ! -e "$target" && ! -L "$target" ]] || fail "Overlay collision: $target"
    install -D -m 0644 "$path" "$target"
done < <(find "$repo/kernel-overlay" -type f -print0)
case "$VARIANT" in
nova)
    # The Nova variant builds the builtin-new branch. It is a single-unit
    # kernel/ tree, not the old drivers/kernelsu Kbuild layout, so the
    # in-tree drivers/kernelsu slot becomes a symlink to it.
    fetch_pinned src/Nova "$(nova_lock nova url)" "$(nova_lock nova revision)"
    echo "$(nova_lock nova maintenance_patch_sha256)  $repo/$(nova_lock nova maintenance_patch)" |
        sha256sum --quiet -c -
    git -C src/Nova apply "$repo/$(nova_lock nova maintenance_patch)"
    test -d src/drivers/kernelsu && test ! -L src/drivers/kernelsu
    mv src/drivers/kernelsu "$root/unused-kernelsu"
    ln -s ../Nova/kernel src/drivers/kernelsu
    test src/drivers/kernelsu/Makefile -ef src/Nova/kernel/Makefile
    test src/drivers/kernelsu/ksu.c -ef src/Nova/kernel/ksu.c
    grep -qx 'int __init ksu_init(void)' src/Nova/kernel/ksu.c
    grep -qx 'config KSU_MANUAL_HOOK' src/Nova/kernel/Kconfig
    echo "$(nova_lock susfs patch_sha256)  $repo/$(nova_lock susfs patch)" |
        sha256sum --quiet -c -
    git -C src apply "$repo/$(nova_lock susfs patch)"
    test -f src/fs/susfs.c
    ;;
rootless)
    ;;
*) exit 2 ;;
esac
# Shared ColorOS 17 kernel capabilities for both Rootless and Nova variants.
git -C src apply "$repo/patches/kernel/oplus-marble-direct-slab-after-goal.patch"
git -C src apply "$repo/patches/kernel/marble-oplus-madvise-pte-latency.patch"
git -C src apply "$repo/patches/kernel/marble-oplus-psi-state-mask.patch"
git -C src apply "$repo/patches/kernel/marble-oplus-swap-cache-reuse-folio.patch"
git -C src apply "$repo/patches/kernel/marble-oplus-folio-read-completion.patch"
git -C src apply "$repo/patches/kernel/marble-erofs-zstd-read.patch"
git -C src apply "$repo/patches/kernel/marble-oplus-f2fs-small-dic.patch"
git -C src apply "$repo/patches/kernel/marble-oplus-blkcg-ioprio-no-queue-data.patch"
git -C src apply "$repo/patches/kernel/marble-oplus-fq-cold-bucket-gc.patch"
git -C src apply "$repo/patches/kernel/marble-coloros-oplus-sync-fence.patch"
git -C src apply "$repo/patches/kernel/marble-coloros-oplus-jank-freq-duration.patch"
git -C src apply "$repo/patches/kernel/marble-coloros-oplus-cpu-load.patch"
git -C src apply "$repo/patches/kernel/marble-coloros-oplus-shmem-swapped.patch"
git -C src apply "$repo/patches/kernel/marble-coloros-oplus-zstdn.patch"
git -C src apply "$repo/patches/kernel/marble-coloros-oplus-storage-ufs.patch"
git -C src apply "$repo/patches/kernel/marble-coloros-oplus-storage-block.patch"
git -C src apply "$repo/patches/kernel/marble-coloros-oplus-battery-telemetry.patch"
git -C src apply "$repo/patches/kernel/marble-coloros-oplus-battery-fcc.patch"
git -C src apply "$repo/patches/kernel/marble-mm-swap-out-skip-shadow.patch"
git -C src apply "$repo/patches/kernel/marble-coloros-oplus-usb-cc-orientation.patch"
git -C src apply "$repo/patches/kernel/marble-coloros-oplus-battery-gauge-voltage.patch"
git -C src apply "$repo/patches/kernel/marble-f2fs-plain-casefold-exact-match.patch"
git -C src apply "$repo/patches/kernel/marble-f2fs-last-readahead-bio-vector.patch"
git -C src apply "$repo/patches/kernel/marble-vmstat-reuse-failed-cas.patch"
git -C src apply "$repo/patches/kernel/marble-readahead-stop-on-cache-oom.patch"
git -C src apply "$repo/patches/kernel/marble-fq-separate-internal-count.patch"
git -C src apply "$repo/patches/kernel/marble-zram-local-map-same-filled-scan.patch"
git -C src apply "$repo/patches/kernel/marble-ufs-coloros-devinfo.patch"
git -C src apply "$repo/patches/kernel/marble-coloros-oplus-healthinfo-cpu-info.patch"
git -C src apply "$repo/patches/kernel/marble-och-cpu-voltage.patch"
git -C src apply "$repo/patches/kernel/marble-mm-validate-compaction-fast-min-target.patch"
git -C src apply "$repo/patches/kernel/marble-oplus-net-gro-linear-head.patch"
git -C src apply "$repo/patches/kernel/marble-oplus-net-tcp-rcvq.patch"
git -C src apply "$repo/patches/kernel/marble-oplus-fgio-01-bio-bfq.patch"
git -C src apply "$repo/patches/kernel/marble-oplus-fgio-02-verity-workqueues.patch"
git -C src apply "$repo/patches/kernel/marble-oplus-fgio-03-loop-reads.patch"
git -C src apply "$repo/patches/kernel/marble-oplus-chg-wired-event.patch"
git -C src apply "$repo/patches/kernel/marble-devinfo-providers.patch"
git -C src apply "$repo/patches/kernel/marble-mm-fault-control.patch"
git -C src apply "$repo/patches/kernel/marble-hans-hooks.patch"
git -C src apply "$repo/patches/kernel/marble-p2-mm-storage.patch"
git -C src apply "$repo/patches/kernel/marble-p3-devinfo-net-chg.patch"
git -C src apply "$repo/patches/kernel/marble-p4-mm.patch"
git -C src apply "$repo/patches/kernel/marble-upstream-mm-fs-opt.patch"
git -C src apply "$repo/patches/kernel/marble-p4-cpu.patch"
git -C src apply "$repo/patches/kernel/marble-upstream-cpu-opt.patch"
git -C src apply "$repo/patches/kernel/marble-p4-net.patch"
git -C src apply "$repo/patches/kernel/marble-p4-power-dfr.patch"
git -C src apply "$repo/patches/kernel/marble-p4-hw.patch"
git -C src apply "$repo/patches/kernel/marble-upstream-hw-opt.patch"
git -C src apply "$repo/patches/kernel/marble-p5-mm.patch"
git -C src apply "$repo/patches/kernel/marble-zram-kcompressd-quiesce.patch"
git -C src apply "$repo/patches/kernel/marble-p5-cpu.patch"
git -C src apply "$repo/patches/kernel/marble-walt-stability-fixes.patch"
git -C src apply "$repo/patches/kernel/marble-p5-net.patch"
git -C src apply "$repo/patches/kernel/marble-p5-dfr-power.patch"
git -C src apply "$repo/patches/kernel/marble-p5-storage-dft.patch"
git -C src apply "$repo/patches/kernel/icc-debugfs.patch"
git -C src apply "$repo/patches/kernel/clk-debugfs.patch"
git -C src apply "$repo/patches/kernel/marble-erofs-nowarn.patch"
git -C src apply "$repo/patches/kernel/marble-dwc3-probe-debugfs.patch"
git -C src apply "$repo/patches/kernel/marble-mi-thermal-log.patch"
git -C src apply "$repo/patches/kernel/marble-intree-driver-hardening.patch"
git -C src apply "$repo/patches/kernel/marble-charger-lifetime.patch"
git -C src apply "$repo/patches/kernel/marble-charger-lowvolt-guard.patch"
git -C src apply "$repo/patches/kernel/marble-panel-notifier-lifetime.patch"
git -C src apply "$repo/patches/kernel/marble-p6-dmabuf-fence-ux.patch"
git -C src apply "$repo/patches/kernel/marble-p6-safe-ux-io-freeze.patch"
git -C src apply "$repo/patches/kernel/marble-p7-oplus-upstream-opt.patch"
git -C src apply "$repo/patches/kernel/marble-ufs-no-req-polled-poison.patch"
git -C src apply "$repo/patches/kernel/marble-hv-haptics-kvcalloc.patch"
git -C src apply "$repo/patches/kernel/marble-overlayfs-zram-fixes.patch"
git -C src apply "$repo/patches/kernel/marble-optfix26-intree-hw.patch"
git -C src apply "$repo/patches/kernel/marble-optfix27-intree-hw.patch"
git -C src apply "$repo/patches/kernel/marble-optfix27-mm-net.patch"
git -C src apply "$repo/patches/kernel/marble-optfix28-wifi-core.patch"
git -C src apply "$repo/patches/kernel/marble-sm8975-mm-swappiness.patch"
git -C src apply "$repo/patches/kernel/marble-optfix29-fr-intree.patch"
git -C src apply "$repo/patches/kernel/marble-optfix29-3-intree.patch"
git -C src apply "$repo/patches/kernel/marble-hybridswap-device-accounting.patch"
git -C src apply "$repo/patches/kernel/marble-thermal-zone-read-lifetime.patch"
git -C src apply "$repo/patches/kernel/marble-fsa4480-lifetime.patch"
git -C src apply "$repo/patches/kernel/marble-ucsi-glink-recovery.patch"
git -C src apply "$repo/patches/kernel/marble-pmic-glink-lifetime.patch"
git -C src apply "$repo/patches/kernel/marble-ufs-qos-lifetime.patch"
git -C src apply "$repo/patches/kernel/marble-qcom-lpm-runtime.patch"
git -C src apply "$repo/patches/kernel/marble-charger-monitor.patch"
git -C src apply "$repo/patches/kernel/marble-hv-haptics-runtime.patch"
git -C src apply "$repo/patches/kernel/marble-charger-online-work.patch"
git -C src apply "$repo/patches/kernel/marble-ufs-thermal-affinity.patch"
git -C src apply "$repo/patches/kernel/marble-battery-temperature-samples.patch"
git -C src apply "$repo/patches/kernel/marble-glink-link-recovery.patch"
git -C src apply "$repo/patches/kernel/marble-lpm-sample-validity.patch"
git -C src apply "$repo/patches/kernel/marble-haptics-fifo-rollback.patch"
git -C src apply "$repo/patches/kernel/marble-ufs-policy-recovery.patch"
git -C src apply "$repo/patches/kernel/marble-bootconfig-verified-boot-sanitize.patch"
git -C src apply "$repo/patches/kernel/marble-standby-ufs-stats-mld.patch"
git -C src apply "$repo/patches/kernel/marble-upstream-mtdoops-memremap.patch"
git -C src apply "$repo/patches/kernel/marble-upstream-qpr2-kernel-bugfixes.patch"
git -C src apply "$repo/patches/kernel/marble-gpu-adreno-tz-120hz-ramp.patch"
cp "$repo/config/kernels/abi_symbollist.raw" src/
cat "$repo/config/kernels/marble-devinfo-providers.symbols" >> src/abi_symbollist.raw
mkdir out
fragments=("$repo/config/kernels/$VARIANT.config" "$repo/config/kernels/marble66-thin.fragment")
if [ "$VARIANT" = nova ]; then
    fragments+=("$repo/config/kernels/nova-full.fragment")
fi
fragments+=("$repo/config/kernels/marble-cos.fragment" "$repo/config/kernels/marble-coloros-abi.fragment")
# Keep merge_config from inheriting an unrelated output config or prefix.
KCONFIG_CONFIG="$root/out/.config" CONFIG_=CONFIG_ \
    bash -f src/scripts/kconfig/merge_config.sh -m -O out "${fragments[@]}"
python3 "$repo/ci/marble_release.py" --prepare "$root/src" "$root/out" "$repo/config/upstream-lock.json"

if (( offline_rootless )); then
    echo "Prepared rootless $root/src and $root/out/.config (kernel sources only; use the pinned Clang)."
    exit 0
fi

if [[ -n "${MARBLE_LOCAL_CLANG-}" && -x "$MARBLE_LOCAL_CLANG/clang" ]]; then
    bin="$MARBLE_LOCAL_CLANG"
else
    url=$(lock clang url)
    rev=$(lock clang revision)
    tc=$(lock clang toolchain)
    mkdir -p "llvm/$tc"
    if curl -fLsS --retry 2 --connect-timeout 20 --max-time 420 \
        "$url/+archive/$rev/$tc.tar.gz" -o clang.tar.gz && tar -xzf clang.tar.gz -C "llvm/$tc"; then
        bin="$root/llvm/$tc/bin"
    else
        git init -q prebuilt
        git -C prebuilt fetch --filter=blob:none --depth=1 --no-tags "$url" "$rev"
        git -C prebuilt remote add aosp "$url"
        git -C prebuilt config remote.aosp.promisor true
        git -C prebuilt config remote.aosp.partialclonefilter blob:none
        git -C prebuilt checkout "$rev" -- "$tc"
        bin="$root/prebuilt/$tc/bin"
    fi
fi
"$bin/clang" --version | tee clang-version.txt
grep -F 'r510928' clang-version.txt
for tool in ld.lld llvm-ar llvm-nm llvm-objcopy llvm-strip; do test -x "$bin/$tool"; done
if [[ -n "${GITHUB_PATH-}" ]]; then
    echo "$bin" >> "$GITHUB_PATH"
fi
