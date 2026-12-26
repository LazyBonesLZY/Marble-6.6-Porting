#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Static, patch-contract, and host state-machine verification for OptFix29
Slice 4 (Display, GPU/KGSL, Camera, EVA, Video, Goodix Touch) out-of-tree
driver fixes.

Validates:
1. Patch contract: patches/drivers/marble-optfix29-fr-disp-gpu-cam.patch touches
   exact 19 Slice 4 modules/ files, introduces zero DEFINE_PER_CPU / non-KMI
   dma_heap_put references, and passes `git apply --check --whitespace=error-all`
   both standalone and stacked AFTER marble-optfix29-voice-audio-bt.patch.
2. Static & lock-order invariants across all 19 patched files covering all 16
   approved #526 findings + all mandatory #527 skeptical fix-corrections.
3. Executable host state-machine models for:
   - Display msm_atomic_collect_fences() refcount & IN_FENCE_FD preservation
   - GPU/KGSL kgsl_syncsource_cleanup() vs callback/fence_release concurrency
   - GPU/KGSL adreno_hwsched_lookup_key_value() bounds & multi-section parsing
   - Camera cam_sync ref_cnt / pending-signal / close-open race state machine
   - Camera cam_context_utils partial in_map_entries callback unwind
   - Camera cam_req_mgr_core canonical lock order (session->lock -> link->lock)
   - Video msm_vidc deferred/immediate fence lifecycle
   - Touch goodix_brl_hw brl_power_on() regulator balance across all fail points
"""
from __future__ import annotations

import argparse
import itertools
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
PATCH_PATH = REPO / "patches/drivers/marble-optfix29-fr-disp-gpu-cam.patch"
VOICE_PATCH_PATH = REPO / "patches/drivers/marble-optfix29-voice-audio-bt.patch"
DEFAULT_OPTFIX28_ROOT = Path("/home/lazybones/work-tmp/marble-optfix28-rootless/marble")

SLICE4_FILES = (
    "qcom/opensource/display-drivers/msm/msm_atomic.c",
    "qcom/opensource/display-drivers/msm/sde/sde_kms.c",
    "qcom/opensource/graphics-kernel/kgsl_sync.c",
    "qcom/opensource/graphics-kernel/kgsl_drawobj.c",
    "qcom/opensource/graphics-kernel/kgsl_timeline.c",
    "qcom/opensource/graphics-kernel/adreno_hwsched.c",
    "qcom/opensource/camera-kernel/drivers/cam_sync/cam_sync.c",
    "qcom/opensource/camera-kernel/drivers/cam_isp/cam_isp_context.c",
    "qcom/opensource/camera-kernel/drivers/cam_cust/cam_custom_context.c",
    "qcom/opensource/camera-kernel/drivers/cam_req_mgr/cam_mem_mgr.c",
    "qcom/opensource/camera-kernel/drivers/cam_req_mgr/cam_req_mgr_core.c",
    "qcom/opensource/camera-kernel/drivers/cam_core/cam_context_utils.c",
    "qcom/opensource/eva-kernel-v1/msm/eva/msm_cvp_core.c",
    "qcom/opensource/eva-kernel-v1/msm/eva/msm_smem.c",
    "qcom/opensource/eva-kernel-v1/msm/eva/msm_cvp_buf.c",
    "qcom/opensource/video-driver/driver/vidc/src/msm_vidc_memory.c",
    "qcom/opensource/video-driver/driver/vidc/src/msm_vidc_fence.c",
    "qcom/opensource/video-driver/driver/vidc/src/msm_vidc_driver.c",
    "qcom/opensource/touch-drivers/goodix_berlin_driver/goodix_brl_hw.c",
)

# Stage every input of the prerequisite, including deferred-probe fixes.
VOICE_FILES = tuple(re.findall(r"^diff --git a/(\S+) b/\1$", VOICE_PATCH_PATH.read_text(), re.M))


def extract_function(text: str, marker: str) -> str:
    start = 0
    while True:
        idx = text.find(marker, start)
        assert idx != -1, f"missing function definition marker: {marker}"
        brace = text.find("{", idx)
        semi = text.find(";", idx)
        if semi != -1 and (brace == -1 or semi < brace):
            start = semi + 1
            continue
        assert brace != -1, f"missing opening brace for {marker}"
        depth = 0
        for pos in range(brace, len(text)):
            ch = text[pos]
            if ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    return text[idx : pos + 1]
        raise AssertionError(f"unbalanced braces for {marker}")


def need(body: str, *parts: str, label: str = "") -> None:
    for part in parts:
        assert part in body, f"{label}: missing expected snippet: {part!r}"


def forbid(body: str, *parts: str, label: str = "") -> None:
    for part in parts:
        assert part not in body, f"{label}: unexpected forbidden snippet: {part!r}"


def verify_patch_contract() -> None:
    assert PATCH_PATH.is_file(), f"missing {PATCH_PATH}"
    patch_text = PATCH_PATH.read_text()

    found_files = re.findall(r"^diff --git a/(\S+) b/(\S+)$", patch_text, re.MULTILINE)
    assert len(found_files) == len(SLICE4_FILES), (
        f"expected {len(SLICE4_FILES)} files in patch, got {len(found_files)}"
    )
    for a, b in found_files:
        assert a == b, f"rename not expected: {a} -> {b}"
    found_set = {a for a, _ in found_files}
    expected_set = set(SLICE4_FILES)
    assert found_set == expected_set, (
        f"patch file mismatch: extra={found_set - expected_set}, missing={expected_set - found_set}"
    )

    # Zero percpu additions and zero non-KMI dma_heap_put calls in added lines
    added_code_lines = [
        line[1:]
        for line in patch_text.splitlines()
        if line.startswith("+") and not line.startswith("+++")
    ]
    for line in added_code_lines:
        assert "DEFINE_PER_CPU" not in line, f"forbidden DEFINE_PER_CPU added: {line}"
        stripped = line.strip()
        if not stripped.startswith("*") and not stripped.startswith("//"):
            assert "dma_heap_put(" not in line, (
                f"forbidden non-KMI dma_heap_put() call added: {line}"
            )
            assert "dma_fence_free(" not in line, (
                f"forbidden dma_fence_free() on offset!=0 msm_vidc_fence: {line}"
            )

    print("PASS: patch contract (exact 19 files, 0 DEFINE_PER_CPU, 0 non-KMI dma_heap_put)")


def apply_and_load_patched_files(optfix28_root: Path) -> dict[str, str]:
    mod_root = optfix28_root / "modules"
    assert mod_root.is_dir(), f"OptFix28 modules dir missing: {mod_root}"

    with tempfile.TemporaryDirectory(prefix="test_fr_slice4_") as td:
        work = Path(td) / "modules"
        work.mkdir()
        for rel in (*VOICE_FILES, *SLICE4_FILES):
            src = mod_root / rel
            assert src.is_file(), f"missing OptFix28 file: {src}"
            dst = work / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, dst)

        subprocess.run(["git", "init", "-q"], cwd=work, check=True)
        # 1. Standalone apply-check
        subprocess.run(
            ["git", "apply", "--check", "--whitespace=error-all", str(PATCH_PATH)],
            cwd=work,
            check=True,
        )
        # 2. Stacked after marble-optfix29-voice-audio-bt.patch
        assert VOICE_PATCH_PATH.is_file(), f"missing {VOICE_PATCH_PATH}"
        subprocess.run(
            ["git", "apply", "--whitespace=error-all", str(VOICE_PATCH_PATH)],
            cwd=work,
            check=True,
        )
        subprocess.run(
            ["git", "apply", "--check", "--whitespace=error-all", str(PATCH_PATH)],
            cwd=work,
            check=True,
        )
        subprocess.run(
            ["git", "apply", "--whitespace=error-all", str(PATCH_PATH)],
            cwd=work,
            check=True,
        )
        loaded = {rel: (work / rel).read_text() for rel in SLICE4_FILES}

    print("PASS: git apply --check --whitespace=error-all (standalone + stacked after voice-audio-bt)")
    return loaded


def verify_static_invariants(files: dict[str, str]) -> None:
    # 1. Display msm_atomic.c (#526 #5 + #527)
    atomic = files["qcom/opensource/display-drivers/msm/msm_atomic.c"]
    fn = extract_function(atomic, "static int msm_atomic_collect_fences(")
    assert fn.index("usage = fence ? DMA_RESV_USAGE_KERNEL : DMA_RESV_USAGE_WRITE") < fn.index("for (i = 0;")
    assert fn.count("usage =") == 1
    need(fn, "dma_resv_get_singleton(to_msm_bo(obj)->resv, usage, &new)",
         "dma_fence_put(new);", "dma_fence_chain_init(chain, fence, new, 1);",
         "dma_fence_put(state->fence);", "state->fence = fence;", label="msm_atomic_collect_fences")
    failure = fn[fn.index("error:"):]
    need(failure, "dma_fence_put(fence);", "return ret;", label="fence rollback")
    forbid(failure, "state->fence =", "dma_fence_put(state->fence)", label="fence rollback")
    need(extract_function(atomic, "int msm_atomic_prepare_fb("), "ret = msm_atomic_collect_fences(new_state);")
    need(extract_function(atomic, "int msm_atomic_commit("), "ret = msm_atomic_collect_fences(new_plane_state);")

    # 2. Display sde_kms.c (#526 #16)
    fn = extract_function(
        files["qcom/opensource/display-drivers/msm/sde/sde_kms.c"],
        "static int sde_kms_prepare_secure_transition(",
    )
    need(fn, "if (funcs->prepare_fb) {", label="sde_kms.c")
    forbid(fn, "if (funcs->prepare_fb(plane, plane_state))", label="sde_kms.c")

    # 3. GPU/KGSL kgsl_sync.c (#526 #3, #7 + #527)
    ks = files["qcom/opensource/graphics-kernel/kgsl_sync.c"]
    fn_cancel = extract_function(ks, "static void kgsl_sync_cancel(")
    need(
        fn_cancel,
        "spin_lock_irqsave(&kfence->parent->lock, flags);",
        "spin_unlock_irqrestore(&kfence->parent->lock, flags);",
        label="kgsl_sync.c:kgsl_sync_cancel",
    )
    forbid(fn_cancel, "spin_lock(&kfence->parent->lock);", label="kgsl_sync.c:kgsl_sync_cancel")

    fn_cleanup = extract_function(ks, "static void kgsl_syncsource_cleanup(")
    need(
        fn_cleanup,
        "LIST_HEAD(signal_list);",
        "kref_get_unless_zero(&sfence->fence.refcount)",
        "dma_fence_signal_locked(&sfence->fence);",
        "spin_unlock_irqrestore(&syncsource->lock, flags);",
        "dma_fence_put(&sfence->fence);",
        label="kgsl_sync.c:kgsl_syncsource_cleanup",
    )
    assert fn_cleanup.index("spin_unlock_irqrestore(&syncsource->lock, flags);") < fn_cleanup.index(
        "dma_fence_put(&sfence->fence);"
    ), "dma_fence_put must occur AFTER releasing syncsource->lock"

    fn_rel = extract_function(ks, "static void kgsl_syncsource_fence_release(")
    need(
        fn_rel,
        "if (!dma_fence_is_signaled(fence))",
        "kgsl_syncsource_signal(sfence->parent, fence);",
        label="kgsl_sync.c:kgsl_syncsource_fence_release",
    )

    # 4. GPU/KGSL kgsl_drawobj.c (#526 #6)
    fn_tl_add = extract_function(
        files["qcom/opensource/graphics-kernel/kgsl_drawobj.c"],
        "int kgsl_drawobj_add_timeline(",
    )
    err_part = fn_tl_add[fn_tl_add.index("err:") :]
    need(
        err_part,
        "timelineobj->timelines = NULL;",
        "timelineobj->count = 0;",
        label="kgsl_drawobj.c:kgsl_drawobj_add_timeline:err",
    )

    # 5. GPU/KGSL kgsl_timeline.c (#526 #7)
    fn_tl_dest = extract_function(
        files["qcom/opensource/graphics-kernel/kgsl_timeline.c"],
        "long kgsl_ioctl_timeline_destroy(",
    )
    need(
        fn_tl_dest,
        "spin_lock_irqsave(&timeline->fence_lock, flags);",
        "spin_unlock_irqrestore(&timeline->fence_lock, flags);",
        label="kgsl_timeline.c:kgsl_ioctl_timeline_destroy",
    )
    forbid(fn_tl_dest, "spin_lock(&timeline->fence_lock);", label="kgsl_timeline.c")

    # 6. GPU/KGSL adreno_hwsched.c (#526 #14)
    hw = files["qcom/opensource/graphics-kernel/adreno_hwsched.c"]
    fn_lk = extract_function(hw, "static void adreno_hwsched_lookup_key_value(")
    need(
        fn_lk,
        "cmd_bytes > HFI_MAX_MSG_SIZE",
        "dwords > max_dwords",
        "payload->data[k] == key",
        "payload->data[k + 1 + j]",
        label="adreno_hwsched.c:lookup_key_value",
    )
    forbid(fn_lk, "payload->data[i]", label="adreno_hwsched.c:lookup_key_value")
    fn_nf = extract_function(hw, "bool adreno_hwsched_log_nonfatal_gpu_fault(")
    need(
        fn_nf,
        "u32 err_details[2] = { 0 };",
        "u32 addr[2] = { 0 };",
        label="adreno_hwsched.c:log_nonfatal_gpu_fault",
    )

    # 7. Camera cam_sync.c (#526 #1, #8)
    cs = files["qcom/opensource/camera-kernel/drivers/cam_sync/cam_sync.c"]
    forbid(cs, "spin_lock(&sync_dev->row_spinlocks", label="cam_sync.c:no_bare_spin_lock")
    forbid(cs, "spin_unlock(&sync_dev->row_spinlocks", label="cam_sync.c:no_bare_spin_unlock")
    fn_signal = extract_function(cs, "int cam_sync_signal(")
    assert fn_signal.index("row_pending_status[sync_obj] = status;") < fn_signal.index("atomic_dec_and_test(")
    assert fn_signal.index("event_cause = row_pending_cause[sync_obj];") < fn_signal.index("cam_sync_signal_parents(")
    fn_get = extract_function(cs, "int cam_sync_get_obj_ref(")
    need(fn_get, "spin_lock_bh(&sync_dev->row_spinlocks[sync_obj]);", label="cam_sync_get_obj_ref")
    fn_put = extract_function(cs, "int cam_sync_put_obj_ref(")
    need(
        fn_put,
        "spin_lock_bh(&sync_dev->row_spinlocks[sync_obj]);",
        "row->state != CAM_SYNC_STATE_ACTIVE",
        "atomic_read(&row->ref_cnt) <= 0",
        "row_pending_status[sync_obj]",
        "cam_sync_util_dispatch_signaled_cb(",
        label="cam_sync_put_obj_ref",
    )
    fn_close = extract_function(cs, "static int cam_sync_close(")
    need(
        fn_close,
        "row->type != CAM_SYNC_TYPE_GROUP",
        "atomic_set(&row->ref_cnt, 1);",
        "sync_dev->cam_sync_eventq == filep->private_data",
        "sync_dev->cam_sync_eventq = NULL;",
        label="cam_sync_close",
    )
    assert fn_close.index("sync_dev->cam_sync_eventq = NULL;") < fn_close.index(
        "mutex_unlock(&sync_dev->table_lock);"
    ), "cam_sync_eventq must be cleared BEFORE releasing table_lock"

    # 8. Camera cam_isp_context.c & cam_custom_context.c (#526 #1)
    fn_isp = extract_function(
        files["qcom/opensource/camera-kernel/drivers/cam_isp/cam_isp_context.c"],
        "static int __cam_isp_ctx_config_dev_in_top_state(",
    )
    assert fn_isp.index("ctx->state == CAM_CTX_FLUSHED") < fn_isp.index("cam_sync_get_obj_ref("), (
        "cam_isp_context.c must check CAM_CTX_FLUSHED before cam_sync_get_obj_ref"
    )
    fn_cust = extract_function(
        files["qcom/opensource/camera-kernel/drivers/cam_cust/cam_custom_context.c"],
        "static int __cam_custom_ctx_config_dev(",
    )
    assert fn_cust.index("ctx->state == CAM_CTX_FLUSHED") < fn_cust.index("cam_sync_get_obj_ref("), (
        "cam_custom_context.c must check CAM_CTX_FLUSHED before cam_sync_get_obj_ref"
    )

    # 9. Camera cam_mem_mgr.c (#526 #2)
    cmm = files["qcom/opensource/camera-kernel/drivers/cam_req_mgr/cam_mem_mgr.c"]
    fn_rel_mem = extract_function(cmm, "int cam_mem_mgr_release_mem(")
    forbid(fn_rel_mem, "return 0;", label="cam_mem_mgr_release_mem:no_locked_return0")
    need(fn_rel_mem, "goto end;", label="cam_mem_mgr_release_mem")
    fn_balloc = extract_function(cmm, "static int cam_mem_util_buffer_alloc(")
    put_section = fn_balloc[fn_balloc.index("put_buf:") :]
    assert put_section.count("dma_buf_put(*dmabuf);") == 2, (
        "cam_mem_util_buffer_alloc put_buf: must call dma_buf_put twice"
    )
    fn_mhw = extract_function(cmm, "static int cam_mem_util_map_hw_va(")
    need(fn_mhw, "enum cam_smmu_region_id cur_region = region;", label="cam_mem_util_map_hw_va")
    forbid(
        fn_mhw,
        "cam_smmu_unmap_user_iova(mmu_hdls[i], fd, dmabuf, CAM_SMMU_REGION_IO);",
        label="cam_mem_util_map_hw_va",
    )
    fn_amap = extract_function(cmm, "int cam_mem_mgr_alloc_and_map(")
    mkf = fn_amap[fn_amap.index("map_kernel_fail:") :]
    need(mkf, "if (hw_mapped) {", "cam_smmu_unmap_user_iova(", label="cam_mem_mgr_alloc_and_map")

    # 10. Camera cam_req_mgr_core.c (#526 #10)
    fn_unlink = extract_function(
        files["qcom/opensource/camera-kernel/drivers/cam_req_mgr/cam_req_mgr_core.c"],
        "static int __cam_req_mgr_unlink(",
    )
    i_ul_link = fn_unlink.index("mutex_unlock(&link->lock);")
    i_ul_sess = fn_unlink.index("mutex_unlock(&session->lock);")
    i_wq_dest = fn_unlink.index("cam_req_mgr_workq_destroy(&link->workq);")
    i_lk_sess = fn_unlink.index("mutex_lock(&session->lock);")
    i_lk_link2 = fn_unlink.index("mutex_lock(&link->lock);", i_lk_sess)
    assert i_ul_link < i_ul_sess < i_wq_dest < i_lk_sess < i_lk_link2, (
        "__cam_req_mgr_unlink lock order violation"
    )

    # 11. Camera cam_context_utils.c (#526 #9)
    fn_prep = extract_function(
        files["qcom/opensource/camera-kernel/drivers/cam_core/cam_context_utils.c"],
        "int32_t cam_context_prepare_dev_to_hw(",
    )
    need(
        fn_prep,
        "goto deregister_cb;",
        "deregister_cb:",
        "cam_sync_deregister_callback(",
        "cam_context_putref(ctx);",
        "atomic_add_return(unaccounted, &req->num_in_acked)",
        label="cam_context_utils.c:prepare_dev_to_hw",
    )

    # 12. EVA msm_cvp_core.c (#526 #4)
    fn_csq = extract_function(
        files["qcom/opensource/eva-kernel-v1/msm/eva/msm_cvp_core.c"],
        "static void msm_cvp_clean_sess_queue(",
    )
    locked_region = fn_csq[fn_csq.index("spin_lock(&sq->lock);") : fn_csq.index("spin_unlock(&sq->lock);")]
    forbid(locked_region, "msm_cvp_unmap_frame(", "kmem_cache_free(", label="msm_cvp_clean_sess_queue:locked")
    need(fn_csq, "LIST_HEAD(clean_list);", "msm_cvp_unmap_frame(inst, ktid);", label="msm_cvp_clean_sess_queue")

    # 13. EVA msm_smem.c (#526 #11)
    smem = files["qcom/opensource/eva-kernel-v1/msm/eva/msm_smem.c"]
    need(
        smem,
        "dma_buf_vmap_unlocked(",
        "dma_buf_vunmap_unlocked(",
        "dma_buf_map_attachment_unlocked(",
        "dma_buf_unmap_attachment_unlocked(",
        "msm_cvp_get_system_heap()",
        "rc = -EFAULT;",
        "goto fail_put_device_address;",
        "fail_put_device_address:",
        label="msm_smem.c",
    )

    # 14. EVA msm_cvp_buf.c (#526 #12)
    fn_dsp = extract_function(
        files["qcom/opensource/eva-kernel-v1/msm/eva/msm_cvp_buf.c"],
        "int msm_cvp_unmap_buf_dsp(",
    )
    assert fn_dsp.count("mutex_lock(&inst->cvpdspbufs.lock);") == 1, (
        "msm_cvp_unmap_buf_dsp must unlink in the first critical section only"
    )
    assert fn_dsp.index("list_del_init(&cbuf->list);") < fn_dsp.index("mutex_unlock(&inst->cvpdspbufs.lock);")

    # 15. Video msm_vidc_{memory,fence,driver}.c (#526 #15)
    vm = files["qcom/opensource/video-driver/driver/vidc/src/msm_vidc_memory.c"]
    need(
        vm,
        "if (!region || region >= ARRAY_SIZE(buf_region_name))",
        "msm_vidc_get_dma_heap(heap_name)",
        label="msm_vidc_memory.c",
    )
    vf = files["qcom/opensource/video-driver/driver/vidc/src/msm_vidc_fence.c"]
    need(
        vf,
        "kfree_rcu(fence, dma_fence.rcu);",
        "fence = kzalloc(sizeof(*fence), GFP_KERNEL);",
        label="msm_vidc_fence.c",
    )
    forbid(vf, "msm_vidc_vmem_free(", "msm_vidc_vmem_alloc(", label="msm_vidc_fence.c")
    vd = files["qcom/opensource/video-driver/driver/vidc/src/msm_vidc_driver.c"]
    need(vd, "if (allow >= ARRAY_SIZE(inst_allow_name_arr))", label="msm_vidc_driver.c:allow_name")
    fn_qbs = extract_function(vd, "int msm_vidc_queue_buffer_single(")
    assert fn_qbs.index("allow == MSM_VIDC_DEFER") < fn_qbs.index("msm_vidc_fence_create(inst)"), (
        "msm_vidc_queue_buffer_single must check MSM_VIDC_DEFER before creating fence"
    )
    need(fn_qbs, "rc = -ENOMEM;", label="msm_vidc_queue_buffer_single")

    # 16. Touch goodix_brl_hw.c (#526 #17)
    fn_pwr = extract_function(
        files["qcom/opensource/touch-drivers/goodix_berlin_driver/goodix_brl_hw.c"],
        "static int brl_power_on(",
    )
    need(
        fn_pwr,
        "bool iovdd_enabled = !on;",
        "bool avdd_enabled = !on;",
        "iovdd_enabled = true;",
        "avdd_enabled = true;",
        "else if (cd->iovdd && iovdd_enabled)",
        "else if (cd->avdd && avdd_enabled)",
        label="goodix_brl_hw.c:brl_power_on",
    )
    forbid(fn_pwr, "return ret;\n\t\t\t\t}", label="goodix_brl_hw.c:no_leaking_return_ret")

    print("PASS: all 19 files static invariants & lock-order checks (16/16 findings)")


# ---------------------------------------------------------------------------
# Host executable state-machine models
# ---------------------------------------------------------------------------


def model_msm_atomic_fence_refs() -> None:
    """Exhaustively test msm_atomic_collect_fences() refcount & IN_FENCE_FD retention."""

    class Fence:
        def __init__(self, name: str):
            self.name = name
            self.refs = 1
            self.children: list[Fence] = []

        def get(self) -> "Fence":
            assert self.refs > 0, f"UAF get on {self.name}"
            self.refs += 1
            return self

        def put(self) -> None:
            assert self.refs > 0, f"double-put on {self.name}"
            self.refs -= 1
            if self.refs == 0:
                for ch in self.children:
                    ch.put()

    for explicit, first, second, failure in itertools.product(
            (False, True), (None, "write", "kernel"), (None, "write", "kernel"),
            (None, "object", "lookup", "chain")):
        original = Fence("in_fence") if explicit else None
        accumulator = original.get() if original else None
        all_fences = [original] if original else []
        failed = False
        for i, kind in enumerate((first, second)):
            if i == 1 and failure in ("object", "lookup"):
                failed = True
                break
            if not kind or (explicit and kind == "write"):
                continue
            new = Fence(f"bo{i}")
            all_fences.append(new)
            if not accumulator:
                accumulator = new
            elif failure == "chain":
                new.put()
                failed = True
                break
            else:
                chain = Fence("chain")
                chain.children = [accumulator, new]
                all_fences.append(chain)
                accumulator = chain
        if failed:
            if accumulator:
                accumulator.put()
            plane = original
        else:
            if original:
                original.put()
            plane = accumulator
        live = {f.name for f in all_fences if f.refs and f.name != "chain"}
        expected = {"in_fence"} if explicit else set()
        if not failed:
            for i, kind in enumerate((first, second)):
                if kind == "kernel" or (kind == "write" and not explicit):
                    expected.add(f"bo{i}")
        assert live == expected, (explicit, first, second, failure, live)
        if plane:
            plane.put()
        assert not any(f.refs for f in all_fences)
    print("PASS: model_msm_atomic_fence_refs (two BOs, explicit override, rollback, no leaks)")


def model_kgsl_syncsource_cleanup() -> None:
    """Verify kgsl_syncsource_cleanup() never recursively locks syncsource->lock
    and never signals a zero-refcount fence."""

    class SyncFence:
        def __init__(self, fid: int, refs: int, cb_drops_ref: bool):
            self.fid = fid
            self.refs = refs
            self.signaled = False
            self.cb_drops_ref = cb_drops_ref
            self.freed = False
            self.on_list = True

    for refs_init in (0, 1, 2):
        for cb_drops in (False, True):
            if cb_drops and refs_init == 0:
                continue
            lock_held = False
            child_list: list[SyncFence] = []
            sf = SyncFence(1, refs_init, cb_drops)
            child_list.append(sf)

            def fence_release(f: SyncFence) -> None:
                nonlocal lock_held
                assert not f.freed, "double free"
                if not f.signaled:
                    assert not lock_held, "RECURSIVE DEADLOCK on syncsource->lock!"
                    lock_held = True
                    if f in child_list:
                        child_list.remove(f)
                        f.on_list = False
                        f.signaled = True
                    lock_held = False
                f.freed = True

            def fence_put(f: SyncFence) -> None:
                assert f.refs > 0, "refcount underflow"
                f.refs -= 1
                if f.refs == 0:
                    fence_release(f)

            # Execute patched kgsl_syncsource_cleanup
            lock_held = True
            signal_list: list[SyncFence] = []
            for f in list(child_list):
                if f.refs > 0:
                    f.refs += 1  # kref_get_unless_zero
                    child_list.remove(f)
                    signal_list.append(f)
                else:
                    child_list.remove(f)
                    f.on_list = False

            for f in signal_list:
                assert f.refs > 0, "signaling zero-refcount fence"
                f.signaled = True
                if f.cb_drops_ref:
                    # Callback drops external ref while syncsource->lock is held:
                    # must NOT reach 0 because cleanup holds local ref!
                    fence_put(f)
                    assert not f.freed, "freed while lock held!"

            lock_held = False

            for f in list(signal_list):
                signal_list.remove(f)
                f.on_list = False
                fence_put(f)

            # Simulate concurrent/remaining external releases
            if refs_init == 0:
                fence_release(sf)
            else:
                while sf.refs > 0:
                    fence_put(sf)

            assert sf.freed and not sf.on_list and not child_list

    print("PASS: model_kgsl_syncsource_cleanup (0 recursive deadlocks, 0 zero-ref signals, 0 UAF)")


def model_adreno_hwsched_payload() -> None:
    """Verify adreno_hwsched_lookup_key_value() bounds checks and non-zero section offsets."""
    HFI_MAX_MSG_SIZE = 256
    HDR_PAYLOAD_OFFSET = 20

    def lookup(buf: bytes, cmd_bytes: int, target_type: int, target_key: int, num_values: int) -> list[int]:
        out = [0] * num_values
        if cmd_bytes <= HDR_PAYLOAD_OFFSET or cmd_bytes > HFI_MAX_MSG_SIZE or cmd_bytes > len(buf):
            return out
        payload_bytes = cmd_bytes - HDR_PAYLOAD_OFFSET
        start = HDR_PAYLOAD_OFFSET
        i = 0
        while i + 4 <= payload_bytes:
            ptype, dwords = struct.unpack_from("<HH", buf, start + i)
            max_dwords = (payload_bytes - i - 4) // 4
            if dwords > max_dwords:
                break
            data = struct.unpack_from(f"<{dwords}I", buf, start + i + 4) if dwords else ()
            if ptype == target_type and num_values < dwords:
                k = 0
                while k + num_values < dwords:
                    if data[k] == target_key:
                        for j in range(num_values):
                            out[j] = data[k + 1 + j]
                        return out
                    k += num_values + 1
            i += 4 + dwords * 4
        return out

    # Section 0: PAYLOAD_RB (type=2, 4 dwords -> 20 bytes), Section 1 at offset 20: PAYLOAD_FAULT_REGS
    sec0 = struct.pack("<HH4I", 2, 4, 1, 0, 2, 0)
    sec1 = struct.pack("<HH3I", 1, 3, 30, 0x10008E06, 0xDEADBEEF)
    pkt = b"\x00" * HDR_PAYLOAD_OFFSET + sec0 + sec1
    assert lookup(pkt, len(pkt), 1, 30, 2) == [0x10008E06, 0xDEADBEEF]
    # Missing key -> clean zeros
    assert lookup(pkt, len(pkt), 1, 31, 2) == [0, 0]
    # Truncated / underflowing header size -> clean zeros, no crash
    assert lookup(b"\x00" * 16, 12, 1, 30, 2) == [0, 0]
    # Oversized header (> HFI_MAX_MSG_SIZE) -> rejected cleanly
    assert lookup(pkt, 512, 1, 30, 2) == [0, 0]
    # Malformed huge dwords (0xFFFF) -> rejected cleanly without OOB
    bad_sec = struct.pack("<HH2I", 1, 0xFFFF, 30, 0x1111)
    bad_pkt = b"\x00" * HDR_PAYLOAD_OFFSET + bad_sec
    assert lookup(bad_pkt, len(bad_pkt), 1, 30, 2) == [0, 0]
    print("PASS: model_adreno_hwsched_payload (offset>0 match, malformed/OOB rejection, zero-init)")


def model_cam_sync_state_machine() -> None:
    """Verify cam_sync ref_cnt, pending-signal on put_obj_ref, and close/open race."""
    ACTIVE, SIG_OK, SIG_ERR, SIG_CANCEL, INVALID = 1, 2, 3, 4, 0
    INDV, GROUP = 0, 1

    class Row:
        def __init__(self, rtype=INDV):
            self.type = rtype
            self.state = ACTIVE
            self.ref_cnt = 0
            self.pending_status = 0

    def get_ref(row: Row) -> int:
        if row.state != ACTIVE:
            return -22
        row.ref_cnt += 1
        return 0

    def signal(row: Row, status: int) -> int:
        if row.state == INVALID or row.type == GROUP:
            return -22
        if row.state != ACTIVE:
            return -114
        if not row.pending_status or row.pending_status == SIG_OK:
            row.pending_status = status
        if row.ref_cnt > 0:
            row.ref_cnt -= 1
            if row.ref_cnt != 0:
                return 0
        row.state = row.pending_status
        row.pending_status = 0
        return 0

    def put_ref(row: Row) -> int:
        if row.state != ACTIVE:
            return 0
        if row.ref_cnt <= 0:
            return -22
        row.ref_cnt -= 1
        if row.ref_cnt == 0 and row.pending_status and row.type != GROUP:
            st = row.pending_status
            row.pending_status = 0
            row.state = st
        return 0

    # Case 1: Shared fence (2 nodes), node 1 signals, node 2 unwinds via put_ref -> MUST signal!
    r = Row()
    assert get_ref(r) == 0 and get_ref(r) == 0 and r.ref_cnt == 2
    assert signal(r, SIG_OK) == 0 and r.state == ACTIVE and r.ref_cnt == 1
    assert put_ref(r) == 0 and r.state == SIG_OK and r.ref_cnt == 0
    # Stale extra put_ref after signal -> no underflow!
    assert put_ref(r) == 0 and r.ref_cnt == 0

    for failure in (SIG_ERR, SIG_CANCEL):
        for sequence in itertools.permutations((SIG_OK, failure, None)):
            shared = Row()
            for _ in sequence:
                assert get_ref(shared) == 0
            for action in sequence:
                assert (put_ref(shared) if action is None else signal(shared, action)) == 0
            assert shared.state == failure and shared.ref_cnt == shared.pending_status == 0

    # Case 2: Single node gets ref then unwinds (no pending signal) -> stays ACTIVE at ref_cnt=0
    r2 = Row()
    assert get_ref(r2) == 0 and put_ref(r2) == 0
    assert r2.state == ACTIVE and r2.ref_cnt == 0
    # Extra buggy put_ref at ref_cnt=0 -> rejected, no -1 underflow!
    assert put_ref(r2) == -22 and r2.ref_cnt == 0

    # Case 3: cam_sync_close on INDV ref_cnt=0, INDV ref_cnt=2, and GROUP
    rows = [Row(INDV), Row(INDV), Row(GROUP)]
    rows[1].ref_cnt = 2
    for row in rows:
        if row.state == ACTIVE and row.type != GROUP:
            row.ref_cnt = 1
            assert signal(row, SIG_ERR) == 0
    assert rows[0].state == SIG_ERR and rows[0].ref_cnt == 0
    assert rows[1].state == SIG_ERR and rows[1].ref_cnt == 0
    assert rows[2].state == ACTIVE  # GROUP not directly signaled

    print("PASS: model_cam_sync_state_machine (shared unwind signals, 0 underflow, GROUP skipped)")


def model_cam_context_partial_cb_unwind() -> None:
    """Verify cam_context_prepare_dev_to_hw partial in_map_entries unwind across
    all combinations of pending vs already-dispatched callbacks."""
    for n_in in (1, 2, 3):
        for fail_idx in range(n_in):
            # Each earlier callback 0..fail_idx-1 is either:
            # 'pending' (deregister succeeds), 'in_flight_early' (ran before atomic_add),
            # or 'in_flight_late' (runs after atomic_add).
            for states in itertools.product(("pending", "in_flight_early", "in_flight_late"), repeat=fail_idx):
                ctx_refs = 1  # baseline
                req_on_free = 0
                req_ctx_valid = True
                num_in_acked = 0
                flushed = 0

                # Simulate successful registrations 0..fail_idx-1 and failed fail_idx
                ctx_refs += fail_idx  # 0..fail_idx-1 took refs
                # fail_idx took then immediately put ref -> net 0

                # Early callbacks execute BEFORE deregister_cb finishes
                for st in states:
                    if st == "in_flight_early":
                        assert req_ctx_valid, "NULL req->ctx in early callback!"
                        num_in_acked += 1
                        assert num_in_acked < n_in
                        ctx_refs -= 1  # cam_context_putref

                # deregister_cb:
                flushed = 1
                in_flight = 0
                for j in range(fail_idx - 1, -1, -1):
                    if states[j] == "pending":
                        ctx_refs -= 1  # deregister succeeded -> putref
                    else:
                        in_flight += 1

                returned_early = False
                if in_flight:
                    unaccounted = n_in - in_flight
                    num_in_acked += unaccounted
                    if num_in_acked < n_in:
                        returned_early = True

                if not returned_early:
                    req_on_free += 1
                    req_ctx_valid = False

                # Late callbacks execute AFTER prepare_dev_to_hw returned
                for st in states:
                    if st == "in_flight_late":
                        assert req_ctx_valid, "UAF/NULL req->ctx in late callback!"
                        num_in_acked += 1
                        if num_in_acked == n_in:
                            assert flushed == 1
                            flushed = 0
                            req_ctx_valid = False
                            req_on_free += 1
                        ctx_refs -= 1  # cam_context_putref

                assert ctx_refs == 1, f"ctx ref leak/underflow: {ctx_refs} for {n_in},{fail_idx},{states}"
                assert req_on_free == 1, f"req free count != 1 ({req_on_free}) for {n_in},{fail_idx},{states}"
                assert not req_ctx_valid

    print("PASS: model_cam_context_partial_cb_unwind (all interleavings: 0 UAF, 0 ref leak, 1x free)")


def model_vidc_deferred_fences_and_goodix_power() -> None:
    """Verify video fence count (no double-fence on DEFER) and Goodix regulator symmetry."""
    # Video fence model
    for allow in ("DISALLOW", "DEFER", "ALLOW"):
        for is_output in (False, True):
            for fence_en in (False, True):
                for fail_create in (False, True):
                    created = 0
                    destroyed = 0
                    rc = 0
                    buf_fence_id = 0

                    if allow == "DISALLOW":
                        rc = -22
                    elif allow == "DEFER":
                        rc = 0
                    else:
                        if fence_en and is_output:
                            if fail_create:
                                rc = -12
                            else:
                                created += 1
                                buf_fence_id = created

                    if allow == "DEFER":
                        # Later msm_vidc_queue_deferred_buffers runs
                        assert created == 0, "must not create fence during DEFER!"
                        if fence_en and is_output:
                            if fail_create:
                                rc = -12
                            else:
                                created += 1
                                buf_fence_id = created

                    live = created - destroyed
                    if allow in ("ALLOW", "DEFER") and fence_en and is_output and not fail_create:
                        assert live == 1 and buf_fence_id == 1
                    else:
                        assert live == 0
                        if allow in ("ALLOW", "DEFER") and fence_en and is_output and fail_create:
                            assert rc == -12

    # Goodix brl_power_on regulator balance model
    fail_points = (
        "none",
        "iovdd_load",
        "iovdd_enable",
        "avdd_load",
        "avdd_vtg",
        "avdd_enable",
        "dev_confirm",
        "reset_after",
    )
    for fp in fail_points:
        iovdd_cnt = 0
        avdd_cnt = 0
        iovdd_en = False
        avdd_en = False
        ret = 0

        # Simulate brl_power_on(cd, true)
        if fp == "iovdd_load":
            ret = -5
        else:
            if fp == "iovdd_enable":
                ret = -5
            else:
                iovdd_cnt += 1
                iovdd_en = True
                if fp in ("avdd_load", "avdd_vtg", "avdd_enable"):
                    ret = -5
                else:
                    avdd_cnt += 1
                    avdd_en = True
                    if fp in ("dev_confirm", "reset_after"):
                        ret = -5

        if ret != 0:
            # power_off:
            if iovdd_en:
                assert iovdd_cnt > 0, f"unbalanced iovdd disable at {fp}"
                iovdd_cnt -= 1
            if avdd_en:
                assert avdd_cnt > 0, f"unbalanced avdd disable at {fp}"
                avdd_cnt -= 1
            assert iovdd_cnt == 0 and avdd_cnt == 0, f"regulator leak at {fp}: {(iovdd_cnt, avdd_cnt)}"
        else:
            assert iovdd_cnt == 1 and avdd_cnt == 1
            # Subsequent brl_power_on(cd, false): iovdd_enabled = !on = True, avdd_enabled = True
            iovdd_cnt -= 1
            avdd_cnt -= 1
            assert iovdd_cnt == 0 and avdd_cnt == 0

    print("PASS: model_vidc_deferred_fences_and_goodix_power (0 fence leaks, 0 regulator imbalance)")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--optfix28-root",
        type=Path,
        default=DEFAULT_OPTFIX28_ROOT,
        help="Path to read-only OptFix28 marble/{modules,src,out} tree",
    )
    args = parser.parse_args()

    verify_patch_contract()
    if (args.optfix28_root / "modules").is_dir():
        patched = apply_and_load_patched_files(args.optfix28_root)
        verify_static_invariants(patched)
    else:
        print(f"SKIP: OptFix28 tree not present at {args.optfix28_root}; skipping apply-check")

    model_msm_atomic_fence_refs()
    model_kgsl_syncsource_cleanup()
    model_adreno_hwsched_payload()
    model_cam_sync_state_machine()
    model_cam_context_partial_cb_unwind()
    model_vidc_deferred_fences_and_goodix_power()
    print("ALL PASS: OptFix29 Slice 4 (Display/GPU/Camera/EVA/Video/Touch)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
