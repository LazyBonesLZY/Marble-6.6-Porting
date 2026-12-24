#!/usr/bin/env python3
"""Exercise the packed metadata ABI from the actual C source, with no display."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
from tempfile import TemporaryDirectory

modules = Path(sys.argv[1])
source = modules / "qcom/opensource/display-drivers/msm/dsi/dsi_display_oplus_compat.c"
actual = re.sub(r"(?m)^#include .*\n", "", source.read_text())
shim = r"""
#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
typedef uint32_t u32;
typedef unsigned long long u64;
#define SDE_MODE_DPMS_ON 0
#define SDE_MODE_DPMS_OFF 5
#define MARBLE_DEVINFO_LCD 0
#define READ_ONCE(x) (x)
#define min(a, b) ((a) < (b) ? (a) : (b))
#define DEFINE_MUTEX(name) int name
#define DEFINE_SPINLOCK(name) int name
#define spin_lock_irqsave(p,flags) do { assert(!*(p)); ++*(p); (flags)=0; } while (0)
#define spin_unlock_irqrestore(p,flags) do { assert(*(p)==1 && (flags)==0); --*(p); } while (0)
#define mutex_lock(p) do { assert(!*(p)); ++*(p); } while (0)
#define mutex_unlock(p) do { assert(*(p)==1); --*(p); } while (0)
struct seq_file { void *private; };
struct proc_dir_entry { int live; };
struct device_node { const char *name; };
struct dsi_mode_info { u32 h_active, v_active, refresh_rate; u64 clk_rate_hz; };
struct dsi_display_mode { struct dsi_mode_info timing; };
struct dsi_panel_mi {
    bool hbm_active, hbm_reg53, doze, lhbm;
    u32 lhbm_nits, last_bl_lvl, doze_request;
    u32 lhbm_alpha_size, lhbm_alpha_max, lhbm_alpha_or;
    const u32 *lhbm_alpha;
    int batch;
};
struct dsi_panel {
    bool panel_initialized;
    int power_mode;
    int panel_lock;
    struct { bool esd_enabled; } esd_config;
    struct { u32 brightness, bl_max_level; } bl_config;
    struct { bool ext_bridge_mode; } host_config;
    struct dsi_display_mode *cur_mode;
    struct dsi_panel_mi mi;
};
struct drm_connector { int id; };
struct dsi_display_mi {
    int lock;
    void *worker;
    int lhbm_work;
    u32 lhbm_target;
    bool fod_ui;
};
struct dsi_display {
    struct dsi_panel *panel;
    const char *display_type;
    struct device_node *panel_node;
    struct dsi_display_mi mi;
    u64 panel_id, dyn_bit_clk, cached_clk_rate;
    bool dyn_bit_clk_pending;
    void *fw;
};
struct kobject { int live, attrs; };
struct attribute { const char *name; unsigned mode; };
struct kobj_attribute {
    struct attribute attr;
    ssize_t (*show)(struct kobject *, struct kobj_attribute *, char *);
    ssize_t (*store)(struct kobject *, struct kobj_attribute *, const char *, size_t);
};
#define __ATTR_RO(name) { .attr = {#name, 0444}, .show = name ## _show }
#define __ATTR(_name, _mode, _show, _store) \
    { .attr = {#_name, _mode}, .show = _show, .store = _store }
struct attribute_group { struct attribute **attrs; };
static struct kobject parent_obj, child_obj, panel_obj;
static struct kobject *kernel_kobj = &parent_obj;
static struct proc_dir_entry lcd_proc;
static int fail_create, fail_group, created, put, removed, devinfo_live;
static int kstrtobool(const char *s, bool *res)
{
    if (!s || !*s) return -EINVAL;
    if (s[0] == '1' || s[0] == 'y' || s[0] == 'Y') { *res = true; return 0; }
    if (s[0] == '0' || s[0] == 'n' || s[0] == 'N') { *res = false; return 0; }
    return -EINVAL;
}
static int kstrtoint(const char *s, unsigned int base, int *res)
{
    char *end = NULL;
    long v;
    if (!s || !*s) return -EINVAL;
    errno = 0;
    v = strtol(s, &end, (int)base);
    if (errno || end == s || (*end && *end != '\n') || v < INT_MIN || v > INT_MAX)
        return -EINVAL;
    *res = (int)v;
    return 0;
}
static int __attribute__((unused)) kstrtou32(const char *s, unsigned int base, u32 *res)
{
    char *end = NULL;
    unsigned long v;
    if (!s || !*s || s[0] == '-') return -EINVAL;
    errno = 0;
    v = strtoul(s, &end, (int)base);
    if (errno || end == s || (*end && *end != '\n') || v > UINT32_MAX)
        return -EINVAL;
    *res = (u32)v;
    return 0;
}
static int dsi_panel_set_backlight(struct dsi_panel *panel, u32 lvl)
{
    panel->bl_config.brightness = lvl;
    return 0;
}
static bool kthread_queue_work(void *worker, int *work) { return worker != NULL; }
static int dsi_panel_mi_request_doze(struct dsi_panel *panel, u32 val)
{
    panel->mi.doze_request = val;
    return 0;
}
static int dsi_panel_mi_flat_status(struct dsi_panel *panel, bool *enabled)
{
    *enabled = false;
    return -EOPNOTSUPP;
}
static void marble_devinfo_print(struct seq_file *m, const char *ver,
                                 const char *manu, const char *fw) {}
static struct proc_dir_entry *marble_devinfo_register(int id,
    int (*show)(struct seq_file *, void *), void *priv)
{
    assert(id == MARBLE_DEVINFO_LCD && show && priv && !devinfo_live);
    devinfo_live = 1;
    return &lcd_proc;
}
static void marble_devinfo_unregister(struct proc_dir_entry *entry)
{
    if (!entry) return;
    assert(entry == &lcd_proc && devinfo_live == 1);
    devinfo_live = 0;
}
static struct kobject *kobject_create_and_add(const char *name, struct kobject *parent)
{
    if (!strcmp(name, "oplus_display")) {
        assert(parent == kernel_kobj && !child_obj.live);
        if (fail_create) return NULL;
        child_obj.live = 1;
        ++created;
        return &child_obj;
    }
    assert(!strcmp(name, "panel") && parent == &child_obj && child_obj.live && !panel_obj.live);
    panel_obj.live = 1;
    return &panel_obj;
}
static int sysfs_create_group(struct kobject *kobj, const struct attribute_group *group)
{
    if (kobj == &panel_obj) {
        assert(panel_obj.live && !panel_obj.attrs);
        assert(group->attrs[0] && !strcmp(group->attrs[0]->name, "dynamic_dsi_clock") &&
               group->attrs[1] == NULL);
        panel_obj.attrs = 1;
        return 0;
    }
    assert(kobj==&child_obj && child_obj.live && !child_obj.attrs);
    for (int i=0;i<3;i++) assert(group->attrs[i] && group->attrs[i]->mode==0444);
    assert(!strcmp(group->attrs[0]->name,"power_status") &&
           !strcmp(group->attrs[1]->name,"dump_info") &&
           !strcmp(group->attrs[2]->name,"esd_status"));
    int count = 0;
    while (group->attrs[count]) {
        assert(group->attrs[count]->mode == 0444 || group->attrs[count]->mode == 0660);
        ++count;
    }
    assert(count == 20);
    if (fail_group) return -ENOMEM;
    return (child_obj.attrs = 1), 0;
}
static void sysfs_remove_group(struct kobject *kobj, const struct attribute_group *group)
{
    if (kobj == &panel_obj) {
        assert(panel_obj.live && panel_obj.attrs);
        panel_obj.attrs = 0;
        return;
    }
    assert(kobj==&child_obj && child_obj.live && child_obj.attrs);
    child_obj.attrs=0;
    ++removed;
}
static void kobject_put(struct kobject *kobj)
{
    if (kobj == &panel_obj) {
        assert(panel_obj.live && !panel_obj.attrs);
        panel_obj.live = 0;
        return;
    }
    assert(kobj==&child_obj && child_obj.live && !child_obj.attrs);
    child_obj.live=0; ++put;
}
static int sysfs_emit(char *buf, const char *fmt, ...)
{
    va_list ap;
    va_start(ap,fmt);
    int result=vsnprintf(buf,256,fmt,ap);
    va_end(ap);
    return result;
}
"""
run = r"""
static void expected(struct kobj_attribute *f, const char *s)
{
    char text[256];
    assert(f->attr.mode==0444 && f->show && !f->store);
    assert(f->show(&child_obj,f,text)==(ssize_t)strlen(s));
    assert(!strcmp(text,s));
}
int main(void)
{
    struct dsi_panel a={.power_mode=5}, b={.power_mode=5};
    struct device_node node={ .name = "qcom,mdss_dsi_m16t_36_02_0a_dsc_vid" };
    struct dsi_display primary={.panel=&a,.display_type="primary",.panel_node=&node};
    struct dsi_display second={.panel=&b,.display_type="secondary",.panel_node=&node};
    struct dsi_display unbound={.panel=&a,.display_type="primary",.panel_node=NULL};
    struct dsi_display different={.panel=&a,.display_type="other",.panel_node=&node};
    struct dsi_mode_info first={1080,2400,120,1364000000ULL}, absent={0};
    struct drm_connector conn={1}, secondary_conn={2}, stale_conn={3};
    char text[256];
    assert(esd_status_show(NULL,NULL,text)==-ENODEV);
    marble_oplus_display_esd_irq(&primary,&conn,true);
    assert(esd_status_show(NULL,NULL,text)==-ENODEV);
    assert(dump_info_show(NULL,NULL,text)==-ENODEV);
    assert(power_status_show(NULL,NULL,text)==-ENODEV);
    marble_oplus_display_bind(&unbound);
    marble_oplus_display_bind(&different);
    assert(!child_obj.live && !created && !devinfo_live);
    fail_create=1;
    marble_oplus_display_bind(&primary);
    assert(!child_obj.live && !created && !oplus_primary);
    fail_create=0;fail_group=1;
    marble_oplus_display_bind(&primary);
    assert(!child_obj.live && created==1 && put==1 && !oplus_primary);
    fail_group=0;
    marble_oplus_display_bind(&primary);
    marble_oplus_display_bind(&primary);
    assert(child_obj.attrs && panel_obj.attrs && devinfo_live==1 && oplus_primary==&primary && created==2);
    assert(dump_info_show(NULL,NULL,text)==-ENODATA);
    const char *states[]={"kernel power :0\n","kernel power :1\n","kernel power :2\n",
                           "kernel power :3\n","kernel power :4\n","kernel power :5\n"};
    for (int i=0;i<6;i++) {
        a.power_mode=i;
        expected(&power_status_attr,states[i]);
    }
    a.power_mode=6;
    assert(power_status_show(NULL,NULL,text)==-ENODATA);
    a.power_mode=5;

    marble_oplus_display_mode(&primary,&first);
    /* Later mutations of the input do not change the copied first mode. */
    first.h_active=720;
    expected(&dump_info_attr,
        "oplus_display_dump_info: height =1080,width=2400,frame_rate=120,clk_rate=1364000000\n");
    marble_oplus_display_mode(&second,&absent);
    expected(&dump_info_attr,
        "oplus_display_dump_info: height =1080,width=2400,frame_rate=120,clk_rate=1364000000\n");
    marble_oplus_display_mode(&primary,NULL);
    assert(dump_info_show(NULL,NULL,text)==-ENODATA);
    first.clk_rate_hz=0;
    marble_oplus_display_mode(&primary,&first);
    expected(&dump_info_attr,
        "oplus_display_dump_info: height =720,width=2400,frame_rate=120,clk_rate=0\n");
    marble_oplus_display_mode(&primary,&absent);
    assert(dump_info_show(NULL,NULL,text)==-ENODATA);

    expected(&esd_status_attr,"0\n");
    a.esd_config.esd_enabled=true;
    expected(&esd_status_attr,"1\n");
    a.esd_config.esd_enabled=false;
    expected(&esd_status_attr,"0\n");
    marble_oplus_display_bind(&second);
    b.esd_config.esd_enabled=true;
    marble_oplus_display_esd_irq(&second,&secondary_conn,true);
    marble_oplus_display_esd_irq(&primary,NULL,true);
    expected(&esd_status_attr,"0\n");
    marble_oplus_display_esd_irq(&primary,&conn,true);
    expected(&esd_status_attr,"1\n");
    marble_oplus_display_esd_irq(&primary,&stale_conn,false);
    expected(&esd_status_attr,"1\n");
    primary.panel=NULL;
    assert(esd_status_show(NULL,NULL,text)==-EINVAL);
    primary.panel=&a;
    marble_oplus_display_esd_irq(&primary,&conn,false);
    expected(&esd_status_attr,"0\n");
    marble_oplus_display_esd_irq(&primary,&conn,true);
    assert(power_status_show(NULL,NULL,text)==-ENODATA);
    b.panel_initialized=true; b.power_mode=2;
    expected(&power_status_attr,states[2]);
    a.panel_initialized=true; a.power_mode=1;
    expected(&power_status_attr,states[1]);
    marble_oplus_display_unbind(&second);
    assert(!oplus_secondary && child_obj.attrs);
    expected(&power_status_attr,states[1]);

    /* The flag means backend registered, independent of screen on/off. */
    a.power_mode=5;
    expected(&esd_status_attr,"1\n");

    /* Verify Oplus AOD light mode ABI (-1=auto, 0=HBM, 1=LBM) <-> Xiaomi (0/1/2). */
    assert(aod_light_mode_set_show(NULL,NULL,text)==(ssize_t)strlen("-1\n") && !strcmp(text,"-1\n"));
    assert(aod_light_mode_set_store(NULL,NULL,"0\n",2)==2 && a.mi.doze_request==1);
    assert(aod_light_mode_set_show(NULL,NULL,text)==(ssize_t)strlen("0\n") && !strcmp(text,"0\n"));
    assert(aod_light_mode_set_store(NULL,NULL,"1\n",2)==2 && a.mi.doze_request==2);
    assert(aod_light_mode_set_show(NULL,NULL,text)==(ssize_t)strlen("1\n") && !strcmp(text,"1\n"));
    assert(aod_light_mode_set_store(NULL,NULL,"-1\n",3)==3 && a.mi.doze_request==0);
    assert(aod_light_mode_set_show(NULL,NULL,text)==(ssize_t)strlen("-1\n") && !strcmp(text,"-1\n"));
    assert(aod_light_mode_set_store(NULL,NULL,"2\n",2)==-EINVAL && a.mi.doze_request==0);
    assert(aod_light_mode_set_store(NULL,NULL,"-2\n",3)==-EINVAL && a.mi.doze_request==0);

    marble_oplus_display_unbind(&primary);
    assert(esd_status_show(NULL,NULL,text)==-ENODEV);
    assert(aod_light_mode_set_show(NULL,NULL,text)==-ENODEV);
    assert(!child_obj.live && !panel_obj.live && !devinfo_live && created==put && removed==1 && !oplus_primary);
    assert(dump_info_show(NULL,NULL,text)==-ENODEV);
    marble_oplus_display_bind(&primary);
    expected(&esd_status_attr,"0\n");
    assert(dump_info_show(NULL,NULL,text)==-ENODATA);
    marble_oplus_display_unbind(&primary);
    assert(!child_obj.live && !panel_obj.live && !devinfo_live && created==put && removed==2);
    puts("PASS: original strings, six DPMS codes, secondary selection, unavailable modes, registration failure, real ESD capability, panel subgroup, devinfo, AOD light mode ABI and rebind");
}
"""
dsi_dir = modules / "qcom/opensource/display-drivers/msm/dsi"
sde_dir = modules / "qcom/opensource/display-drivers/msm/sde"
mi_h = (dsi_dir / "dsi_panel_mi.h").read_text()
mi_c = (dsi_dir / "dsi_panel_mi.c").read_text()
defs_h = (dsi_dir / "dsi_defs.h").read_text()
drm_c = (dsi_dir / "dsi_drm.c").read_text()
panel_c = (dsi_dir / "dsi_panel.c").read_text()
disp_c = (dsi_dir / "dsi_display.c").read_text()
enc_c = (sde_dir / "sde_encoder.c").read_text()
conn_c = (sde_dir / "sde_connector.c").read_text()
kms_c = (sde_dir / "sde_kms.c").read_text()
for needle, label in [
    ("u32 last_normal_bl_lvl;", "dsi_panel_mi.h last_normal_bl_lvl"),
    ("bool doze_continuous_bl;", "dsi_panel_mi.h doze_continuous_bl"),
    ("bool doze_hw_active;", "dsi_panel_mi.h doze_hw_active"),
    ("bool aod_als_applying;", "dsi_panel_mi.h aod_als_applying"),
    ("u32 dfps_hfp_fps;", "dsi_panel_mi.h dfps_hfp_fps"),
    ("bool fps_gamma_post_kickoff;", "dsi_panel_mi.h fps_gamma_post_kickoff"),
    ("bool video_trim_disabled;", "dsi_panel_mi.h video_trim_disabled"),
    ("bool need_enable_video_trim;", "dsi_panel_mi.h need_enable_video_trim"),
    ("bool dsi_panel_mi_is_m16t(struct dsi_panel *panel);", "dsi_panel_mi.h is_m16t decl"),
    ("bool dsi_panel_mi_fps_gamma_post_kickoff(struct dsi_panel *panel);", "dsi_panel_mi.h fps_gamma_post_kickoff decl"),
    ("void dsi_panel_mi_pre_aod_in_video(struct dsi_panel *panel);", "dsi_panel_mi.h pre_aod_in_video decl"),
    ("void dsi_panel_mi_post_aod_in_video(struct dsi_panel *panel);", "dsi_panel_mi.h post_aod_in_video decl"),
    ("bool dsi_panel_mi_is_dfps_hfp(struct dsi_panel *panel, u32 fps);", "dsi_panel_mi.h is_dfps_hfp decl"),
]:
    assert needle in mi_h, f"missing {label}"
for needle, label in [
    ("DSI_CMD_SET_MI_AOD_ENABLE_VIDEO_TRIM,", "dsi_defs.h enable video trim enum"),
    ("DSI_CMD_SET_MI_AOD_DISABLE_VIDEO_TRIM,", "dsi_defs.h disable video trim enum"),
]:
    assert needle in defs_h, f"missing {label}"
for needle, label in [
    ("static int dsi_panel_mi_exit_hw_doze(struct dsi_panel *panel)", "exit_hw_doze helper"),
    ("mi->doze_continuous_bl = true;", "continuous panoramic doze mode"),
    ("!panel->mi.doze_continuous_bl", "sync_doze_dbv continuous guard"),
    ("mi->doze_hw_active = true;", "hw doze tracking"),
    ("if (!mi->doze && *bl_lvl)", "last_normal_bl_lvl tracking"),
    ("dsi_panel_set_backlight(panel, cap);", "continuous aod_als_limit clamp"),
    ("static u32 dsi_panel_mi_continuous_doze_dbv(struct dsi_panel *panel)", "continuous doze dbv helper"),
    ("if (!mi->aod_als_applying)", "preserve unclamped last_bl_lvl across ALS limit"),
    ("if (!dsi_panel_mi_aod_als_active(panel))", "request_doze(0) re-applies auto/continuous doze"),
    ("if (!mi->doze && mi->hbm_reg53 && mi->last_bl_lvl > normal_max)", "guard LHBM_OFF_TO_HBM during panoramic doze"),
    ("(mi->aod_als_applying || mi->doze_continuous_bl ||", "preserve continuous doze across bl_min_level and legacy doze_request"),
    ("#define DSI_PANEL_MI_CONT_DOZE_FLOOR_DBV 152U", "panoramic continuous doze floor constant"),
    ("(mi->doze_continuous_bl || !mi->doze_request)) {", "enter continuous doze on OFF -> DOZE without 5-nit LBM fallback"),
    ("static u32 dsi_panel_mi_clamp_continuous_doze_dbv(struct dsi_panel *panel,", "continuous doze floor/ceiling clamp helper"),
    ("if (!dsi_panel_mi_track_doze_dbv(panel) || panel->bl_config.lp_mode)", "keep M16T video-mode 0x51 out of LPM"),
    ("if (mi->doze_continuous_bl)\n\t\treturn 0;", "isolate active continuous doze from legacy MI_SET_DOZE polls"),
    ("dbv = (mi->doze && mi->doze_continuous_bl) ?", "keep LHBM-on DBV aligned with continuous doze floor"),
    ('"xiaomi 36 02 0a video mode dsc dsi panel"', "36_02_0a M16T panel support"),
    ("bool dsi_panel_mi_is_m16t(struct dsi_panel *panel)", "dsi_panel_mi_is_m16t helper"),
    ("(!mi->doze_cmd_fps ||", "doze_cmd_fps == 0 support for 36_02_0a"),
    ("bool dsi_panel_mi_fps_gamma_post_kickoff(struct dsi_panel *panel)", "post-kickoff fps gamma helper"),
    ("static void dsi_panel_mi_disable_video_trim(struct dsi_panel *panel)", "36_02_0a disable video trim helper"),
    ("void dsi_panel_mi_pre_aod_in_video(struct dsi_panel *panel)", "pre_aod_in_video hook"),
    ("void dsi_panel_mi_post_aod_in_video(struct dsi_panel *panel)", "post_aod_in_video hook"),
    ("bool dsi_panel_mi_is_dfps_hfp(struct dsi_panel *panel, u32 fps)", "is_dfps_hfp helper"),
]:
    assert needle in mi_c, f"missing {label}"
assert "panel->mi.last_normal_bl_lvl ?" in panel_c, "missing dsi_panel_set_nolp normal BL restore"
assert "dsi_panel_mi_esd_irq_ctrl(panel, true);" in panel_c, "missing NOLP ESD IRQ re-enable"
assert "appended 30 Hz AOD DFPS mode" in panel_c, "missing 36_02_0a 30 Hz DFPS append"
assert "dsi_panel_mi_populate_default_cmd_sets(panel, prv_info);" in panel_c, "missing 36_02_0a video-trim fallback cmd sets"
assert "DSI_MODE_FLAG_VRR" in drm_c and "adj_mode->dsi_mode_flags &= ~(DSI_MODE_FLAG_DMS |" in drm_c, "missing active_changed VRR flag strip in dsi_drm.c"
assert "dsi_panel_mi_post_aod_in_video(display->panel);" in drm_c, "missing post_aod_in_video call in dsi_drm.c"
assert "dsi_display_mi_notify(display, DSI_DISPLAY_MI_DBV," in disp_c, "missing NOLP DBV ALS notify"
assert "dsi_panel_mi_is_m16t(display->panel)" in disp_c, "missing M16T check in dsi_display.c"
assert "mixed_hfp = dsi_panel_mi_is_dfps_hfp(" in disp_c, "missing mixed_hfp seamless DFPS check"
assert "dsi_panel_mi_pre_aod_in_video(display->panel);" in disp_c, "missing pre_aod_in_video call in dsi_display.c"
assert "((const u8 *)msg->tx_buf)[0] == MIPI_DCS_SET_DISPLAY_BRIGHTNESS" in disp_c, "missing M16T 0x51 async wait"
vid_dis_idx = disp_c.index("static int dsi_display_vid_engine_disable(")
assert "flush_workqueue(display->post_cmd_tx_workq);" in disp_c[vid_dis_idx:disp_c.index("static int dsi_display_phy_enable(", vid_dis_idx)], "missing vid_engine_disable post_cmd_tx_workq flush"
assert "_sde_encoder_mi_fps_gamma_post(post_gamma_panel);" in enc_c, "missing post-kickoff fps gamma hook"
assert "backlight_update_status(bd);" in conn_c, "missing cooling callback backlight_update_status"
assert "msm_property_install_volatile_range(" in conn_c, "missing volatile brightness property"
assert "c_conn->encoder) ?" in kms_c, "missing c_conn->encoder panel event fix"
print("PASS: panoramic AOD continuous DBV, 36_02_0a/36_0d_0b M16T parity, post-kickoff gamma, async 0x51 + vid_engine flush, and NOLP ESD/BL/ALS guards")
with TemporaryDirectory(prefix="marble-oplus-display-host-") as work:
    p = Path(work) / "display-check.c"
    exe = Path(work) / "display-check"
    m_floor = re.search(r"#define DSI_PANEL_MI_CONT_DOZE_FLOOR_DBV\s+\d+U", mi_c)
    assert m_floor, "missing DSI_PANEL_MI_CONT_DOZE_FLOOR_DBV define"
    def extract_fn(src, sig):
        idx = src.rindex(sig)
        brace = src.index("{", idx)
        depth = 0
        end = brace
        for i in range(brace, len(src)):
            if src[i] == "{":
                depth += 1
            elif src[i] == "}":
                depth -= 1
                if depth == 0:
                    end = i + 1
                    break
        return src[idx:end]

    clamp_fn = extract_fn(mi_c, "static u32 dsi_panel_mi_clamp_continuous_doze_dbv(")
    cont_fn = extract_fn(mi_c, "static u32 dsi_panel_mi_continuous_doze_dbv(")
    m16t_fn = extract_fn(mi_c, "bool dsi_panel_mi_is_m16t(")
    track_fn = extract_fn(mi_c, "static bool dsi_panel_mi_track_doze_dbv(")
    aod_als_fn = extract_fn(mi_c, "bool dsi_panel_mi_aod_als_supported(")
    fps_post_fn = extract_fn(mi_c, "bool dsi_panel_mi_fps_gamma_post_kickoff(")
    hfp_fn = extract_fn(mi_c, "bool dsi_panel_mi_is_dfps_hfp(")
    clamp_test = f"""
#define max_t(type, a, b) ((type)(a) > (type)(b) ? (type)(a) : (type)(b))
#define U16_MAX 65535U
#define DSI_OP_VIDEO_MODE 0
#define DSI_OP_CMD_MODE 1
{m_floor.group(0)}
{m16t_fn}
{track_fn}
{aod_als_fn}
{fps_post_fn}
{hfp_fn}
{clamp_fn}
{cont_fn}
static void test_continuous_doze_clamp(void)
{{
    struct dsi_panel p = {{
        .bl_config = {{ .bl_min_level = 8, .bl_max_level = 4095 }},
        .mi = {{ .aod_als_ceiling = 0 }},
    }};
    assert(dsi_panel_mi_clamp_continuous_doze_dbv(&p, 0) == 0);
    assert(dsi_panel_mi_clamp_continuous_doze_dbv(&p, 5) == 152);
    assert(dsi_panel_mi_clamp_continuous_doze_dbv(&p, 11) == 152);
    assert(dsi_panel_mi_clamp_continuous_doze_dbv(&p, 80) == 152);
    assert(dsi_panel_mi_clamp_continuous_doze_dbv(&p, 152) == 152);
    assert(dsi_panel_mi_clamp_continuous_doze_dbv(&p, 200) == 200);
    assert(dsi_panel_mi_clamp_continuous_doze_dbv(&p, 3000) == 2047);
    /* Direct OFF -> DOZE (last_bl_lvl == 0) starts at readable ~37-nit floor, not 5-nit LBM */
    p.mi.last_bl_lvl = 0;
    assert(dsi_panel_mi_continuous_doze_dbv(&p) == 152);
    p.mi.last_bl_lvl = 200;
    assert(dsi_panel_mi_continuous_doze_dbv(&p) == 200);
    p.mi.aod_als_ceiling = 31; /* thermal cap DBV 30 overrides floor 152 */
    assert(dsi_panel_mi_clamp_continuous_doze_dbv(&p, 11) == 30);
    assert(dsi_panel_mi_clamp_continuous_doze_dbv(&p, 200) == 30);
    p.mi.last_bl_lvl = 0;
    assert(dsi_panel_mi_continuous_doze_dbv(&p) == 30);
    p.mi.aod_als_ceiling = 5; /* thermal cap below bl_min_level floors at bl_min_level */
    assert(dsi_panel_mi_clamp_continuous_doze_dbv(&p, 11) == 8);
}}
static void test_m16t_dual_panel_support(void)
{{
    struct dsi_display_mode mode_120 = {{ .timing = {{ .refresh_rate = 120 }} }};
    struct dsi_display_mode mode_30 = {{ .timing = {{ .refresh_rate = 30 }} }};
    struct dsi_panel pa = {{
        .name = "xiaomi 36 02 0a video mode dsc dsi panel",
        .panel_mode = DSI_OP_VIDEO_MODE,
        .cur_mode = &mode_120,
        .mi = {{ .doze_lbm_dbv = 20, .doze_hbm_dbv = 245, .doze_cmd_fps = 0, .dfps_hfp_fps = 30, .fps_gamma_post_kickoff = true }},
    }};
    struct dsi_panel pb = {{
        .name = "xiaomi 36 0d 0b video mode dsc dsi panel",
        .panel_mode = DSI_OP_VIDEO_MODE,
        .cur_mode = &mode_120,
        .mi = {{ .doze_lbm_dbv = 20, .doze_hbm_dbv = 245, .doze_cmd_fps = 30, .dfps_hfp_fps = 30, .fps_gamma_post_kickoff = false }},
    }};
    struct dsi_panel other = {{
        .name = "visionox r66451 fhd plus video",
        .panel_mode = DSI_OP_VIDEO_MODE,
        .cur_mode = &mode_120,
        .mi = {{ .doze_lbm_dbv = 20, .doze_hbm_dbv = 245 }},
    }};
    struct dsi_panel cmd_pa = pa;
    cmd_pa.panel_mode = DSI_OP_CMD_MODE;

    assert(dsi_panel_mi_is_m16t(&pa));
    assert(dsi_panel_mi_is_m16t(&pb));
    assert(!dsi_panel_mi_is_m16t(&other));
    assert(!dsi_panel_mi_is_m16t(&cmd_pa));
    assert(!dsi_panel_mi_is_m16t(NULL));

    assert(dsi_panel_mi_track_doze_dbv(&pa));
    assert(dsi_panel_mi_track_doze_dbv(&pb));
    assert(dsi_panel_mi_aod_als_supported(&pa));
    assert(dsi_panel_mi_aod_als_supported(&pb));
    assert(!dsi_panel_mi_aod_als_supported(&other));
    assert(dsi_panel_mi_fps_gamma_post_kickoff(&pa));
    pa.cur_mode = &mode_30;
    assert(!dsi_panel_mi_fps_gamma_post_kickoff(&pa));
    pa.cur_mode = NULL;
    assert(!dsi_panel_mi_fps_gamma_post_kickoff(&pa));
    assert(!dsi_panel_mi_fps_gamma_post_kickoff(&pb));
    assert(!dsi_panel_mi_fps_gamma_post_kickoff(NULL));
    assert(dsi_panel_mi_is_dfps_hfp(&pa, 30));
    assert(!dsi_panel_mi_is_dfps_hfp(&pa, 60));
    assert(dsi_panel_mi_is_dfps_hfp(&pb, 30));
    assert(!dsi_panel_mi_is_dfps_hfp(&other, 30));
    assert(!dsi_panel_mi_is_dfps_hfp(NULL, 30));
}}
"""
    shim_ext = shim.replace(
        "struct { u32 brightness, bl_max_level; } bl_config;",
        "const char *name;\n    int panel_mode;\n    struct { u32 brightness, bl_min_level, bl_max_level; } bl_config;",
    ).replace(
        "u32 lhbm_nits, last_bl_lvl, doze_request;",
        "u32 lhbm_nits, last_bl_lvl, doze_request, aod_als_ceiling, doze_lbm_dbv, doze_hbm_dbv, doze_cmd_fps, dfps_hfp_fps;\n    bool fps_gamma_post_kickoff;",
    )
    run_ext = run.replace(
        "    puts(\"PASS:",
        "    test_continuous_doze_clamp();\n    test_m16t_dual_panel_support();\n    puts(\"PASS:",
    )
    p.write_text(shim_ext + "\n" + actual + clamp_test + run_ext)
    subprocess.run(shlex.split(os.environ.get("CC", "cc")) +
                   ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                    "-O2", "-fsanitize=undefined", "-fno-sanitize-recover=all",
                    str(p), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
