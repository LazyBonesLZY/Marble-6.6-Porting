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
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t u32;
typedef unsigned long long u64;
#define SDE_MODE_DPMS_ON 0
#define SDE_MODE_DPMS_OFF 5
#define READ_ONCE(x) (x)
#define DEFINE_MUTEX(name) int name
#define DEFINE_SPINLOCK(name) int name
#define spin_lock_irqsave(p,flags) do { assert(!*(p)); ++*(p); (flags)=0; } while (0)
#define spin_unlock_irqrestore(p,flags) do { assert(*(p)==1 && (flags)==0); --*(p); } while (0)
#define mutex_lock(p) do { assert(!*(p)); ++*(p); } while (0)
#define mutex_unlock(p) do { assert(*(p)==1); --*(p); } while (0)
struct dsi_panel {
    bool panel_initialized;
    int power_mode;
    struct { bool esd_enabled; } esd_config;
};
struct drm_connector { int id; };
struct dsi_display { struct dsi_panel *panel; const char *display_type; void *panel_node; };
struct dsi_mode_info { u32 h_active, v_active, refresh_rate; u64 clk_rate_hz; };
struct kobject { int live, attrs; };
struct attribute { const char *name; unsigned mode; };
struct kobj_attribute {
    struct attribute attr;
    ssize_t (*show)(struct kobject *, struct kobj_attribute *, char *);
    ssize_t (*store)(struct kobject *, struct kobj_attribute *, const char *);
};
#define __ATTR_RO(name) { .attr = {#name, 0444}, .show = name ## _show }
struct attribute_group { struct attribute **attrs; };
static struct kobject parent_obj, child_obj;
static struct kobject *kernel_kobj = &parent_obj;
static int fail_create, fail_group, created, put, removed;
static struct kobject *kobject_create_and_add(const char *name, struct kobject *parent)
{
    assert(!strcmp(name,"oplus_display") && parent==kernel_kobj && !child_obj.live);
    if (fail_create) return NULL;
    child_obj.live = 1;
    ++created;
    return &child_obj;
}
static int sysfs_create_group(struct kobject *kobj, const struct attribute_group *group)
{
    assert(kobj==&child_obj && child_obj.live && !child_obj.attrs);
    for (int i=0;i<3;i++) assert(group->attrs[i] && group->attrs[i]->mode==0444);
    assert(!strcmp(group->attrs[0]->name,"power_status") &&
           !strcmp(group->attrs[1]->name,"dump_info") &&
           !strcmp(group->attrs[2]->name,"esd_status") && group->attrs[3]==NULL);
    if (fail_group) return -ENOMEM;
    return (child_obj.attrs = 1), 0;
}
static void sysfs_remove_group(struct kobject *kobj, const struct attribute_group *group)
{
    assert(kobj==&child_obj && child_obj.live && child_obj.attrs);
    child_obj.attrs=0;
    ++removed;
}
static void kobject_put(struct kobject *kobj)
{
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
    int node=0;
    struct dsi_display primary={&a,"primary",&node}, second={&b,"secondary",&node};
    struct dsi_display unbound={&a,"primary",NULL}, different={&a,"other",&node};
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
    assert(!child_obj.live && !created);
    fail_create=1;
    marble_oplus_display_bind(&primary);
    assert(!child_obj.live && !created && !oplus_primary);
    fail_create=0;fail_group=1;
    marble_oplus_display_bind(&primary);
    assert(!child_obj.live && created==1 && put==1 && !oplus_primary);
    fail_group=0;
    marble_oplus_display_bind(&primary);
    marble_oplus_display_bind(&primary);
    assert(child_obj.attrs && oplus_primary==&primary && created==2);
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
    marble_oplus_display_unbind(&primary);
    assert(esd_status_show(NULL,NULL,text)==-ENODEV);
    assert(!child_obj.live && created==put && removed==1 && !oplus_primary);
    assert(dump_info_show(NULL,NULL,text)==-ENODEV);
    marble_oplus_display_bind(&primary);
    expected(&esd_status_attr,"0\n");
    assert(dump_info_show(NULL,NULL,text)==-ENODATA);
    marble_oplus_display_unbind(&primary);
    assert(!child_obj.live && created==put && removed==2);
    puts("PASS: original strings, six DPMS codes, secondary selection, unavailable modes, registration failure, real ESD capability and rebind");
}
"""
with TemporaryDirectory(prefix="marble-oplus-display-host-") as work:
    p = Path(work) / "display-check.c"
    exe = Path(work) / "display-check"
    p.write_text(shim + "\n#include <sys/types.h>\n" + actual + run)
    subprocess.run(shlex.split(os.environ.get("CC", "cc")) +
                   ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                    "-O2", "-fsanitize=undefined", "-fno-sanitize-recover=all",
                    str(p), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
