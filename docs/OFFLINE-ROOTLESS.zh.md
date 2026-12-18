# 现行 6.6.165 Rootless 内核的离线准备

历史 r31 文档中的单独 `rootless.config` 不是当前 ColorOS 17 的最终配置。在锁定源码上按旧流程得到的版本是 `6.6.164-4k-marble-r1`。旧流程也没有应用当前的 OPlus 补丁。现行入口从准备好的真实 Git 源、Android 分支/KMI 代和页大小生成版本。

本地已有 [锁定的内核 Git 对象](../config/upstream-lock.json) 时，用以下方式创建新工作树。整个准备步骤不下载内容，也不使用本地已有的 `out/.config`。

~~~sh
AUDIT=/path/to/Marble-6.6-Porting
KERNEL_REPO=/path/to/already-fetched-kernel
WORK_ROOT=/path/to/new-workspace

pin=$(jq -er '.sources.kernel.revision' "$AUDIT/config/upstream-lock.json")
mkdir -p "$WORK_ROOT"
git -C "$KERNEL_REPO" worktree add --detach "$WORK_ROOT/src" "$pin"
bash "$AUDIT/ci/marble-sources.sh" --offline-rootless "$WORK_ROOT"
~~~

入口要求 `src` 为锁定提交的干净工作树（包括没有忽略的旧构建文件），并拒绝任何已有的 `out`。路径不能含空白。脚本沿用生产流程中的 6.6.165 稳定补丁、Marble 基础修复、OPlus 补丁列表和配置片段，不另维护一份版本。它只准备 rootless 源码、内核配置和发布标识，不准备外置驱动、DTBO、工具链或镜像，也不需要签名私钥。

## DTS/DTBO 构建入口

锁定源码的 Makefile 有两套同名设备树规则。前一套把环境传入的 `dtstree` 和外置模块的 `KBUILD_EXTMOD_DTS` 覆盖回默认目录，后一套的 `.dtbo` 目标又只对内树可见。补丁归并为内树与外置模块共用的入口，保留默认目录和命令行参数，允许环境覆写；已选定外置 DTS 目录时，仍不会默默变成编译整棵内树。编译和安装仍用 Kbuild、DTC 及原有检查依赖。

[独立实编记录](../verification/kbuild-dts-override.json)包含普通 DTS 和覆盖层的环境、命令行、安装及合成验证。普通内树样本在修复前后逐字节一致；测试没有改 Marble 设备描述，也不替代目标 ROM 的 DTBO 或真机验收。

## 完整 Image 的内核头归档依赖

当前 rootless 配置保留 `CONFIG_IKHEADERS=m`。即使只构建 `Image`，Kbuild 也可能生成 `kernel/kheaders_data.tar.xz`；缺少 `cpio` 时只编译几个对象未必能发现，完整构建会报 `'cpio' could not be found`。在本地完整构建前确认 PATH 内有 GNU cpio、Perl、GNU tar 和 xz，Debian/Ubuntu 对应 `cpio perl tar xz-utils`。不要用关闭 IKHEADERS 来绕过缺少主机工具。托管 rootless 流程显式安装这些依赖，并在完整编译前按实际配置预检。 [构建故障与恢复验证](../verification/rootless-kheaders-host-preflight.json)。

## 核对版本与对象编译

使用锁定的 Android Clang r510928 及正常 Linux Kbuild 主机依赖。显式指向新输出目录的配置，避免 shell 中其他项目的 `KCONFIG_CONFIG` 影响构建。

~~~sh
export PATH="/path/to/clang-r510928/bin:$PATH"
clang --version | grep -F r510928
export KCONFIG_CONFIG="$WORK_ROOT/out/.config"

kmake() {
    make -C "$WORK_ROOT/src" O="$WORK_ROOT/out" \
        ARCH=arm64 LLVM=1 LLVM_IAS=1 LOCALVERSION= "$@"
}

kmake olddefconfig
kmake prepare
release=$(kmake -s kernelrelease)
test "$release" = "$(python3 "$AUDIT/ci/marble_release.py" "$WORK_ROOT/src" "$WORK_ROOT/out" "$AUDIT/config/upstream-lock.json")"
printf '%s\n' "$release"   # 6.6.165-android15-8-g<实际准备的 Git 提交短号>-4k
kmake -j4 kernel/sched/walt/sched-walt.o mm/vmscan.o mm/util.o \
    drivers/mihw/dcvs_arbi/dcvs_main.o drivers/soc/qcom/dcvs/memlat.o \
    drivers/input/fingerprint/xiaomi_fingerprint.o \
    drivers/input/touchscreen/xiaomi/xiaomi_touch.o
~~~

[实际离线准备和对象检查记录](../verification/rootless-offline-prep.json)。这些对象检查不等于整内核、外置驱动、签名或实机验收。完整 Android 构建仍需 [CI 流程](../.github/workflows/build-marble-66.yml) 中一致的 28 组外置驱动、同 ROM 的设备树和配套输入；按 [vendor 清单](VENDOR-INPUTS.zh.md)核对，不能把此预置目录当作可刷包。


## Kbuild 内核发布名称

参照 [Android GKI 发布版本结构](https://source.android.com/docs/core/architecture/kernel/gki-versioning)。
准备入口生成 `out/localversion.gki` 和 `out/kernel-build-identity.json`；
`uname -r` 由真正的 Kbuild `KERNELRELEASE` 产生，不是运行时改名。
`g…` 标记一个本次实际准备源码的可重建 Git 提交，包含锁定基线、稳定和
Marble 改动；准备时保留在本地引用，不替换原检出分支。`6.6.165` 是
合并稳定补丁后的版本，`android15-8` 来自源码的 Android 分支及 KMI 代，
`4k` 来自实际配置。没有可核验的官方 GKI 构建编号，不加 `ab` 后缀，
也不把本构建当作 Google 官方 GKI 二进制。

旧内核名称下构建的模块不能与新 Image 混装。打包在签名和复制模块
之前检查全部 `vermagic`，对外保留真实版本和源码身份记录。
早启及厂商模块仍使用原清单布局；同名变体不能据此互换。
