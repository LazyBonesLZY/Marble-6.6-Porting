/* SPDX-License-Identifier: GPL-2.0-only */
/* Host fixture compiles the same header the Marble QCOM module includes. */
#include <stdlib.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <limits.h>
#include <string.h>
#include <stdio.h>
#include <assert.h>
#include <sys/types.h>
#define LUT_MAX_ENTRIES 40U
#define PAGE_SIZE 4096
#define HZ_PER_KHZ 1000UL
#define CPUFREQ_ENTRY_INVALID (~0U)
#define CPUFREQ_TABLE_END (~1U)
#define U32_MAX UINT_MAX
#define BUILD_BUG_ON(x) _Static_assert(!(x), "bad build bound")
#define ARRAY_SIZE(a) (sizeof(a)/sizeof((a)[0]))
#define container_of(p,t,m) ((t*)((char*)(p)-offsetof(t,m)))
struct device;struct attribute{const char *name;int mode;};struct device_attribute{struct attribute attr;ssize_t (*show)(struct device*,struct device_attribute*,char*);};
struct attribute_group{const char *name; struct attribute **attrs;};struct kobject{unsigned cpu;};struct device{struct kobject kobj;bool exists;int refs;};
struct dev_pm_opp{unsigned long hz,uv;bool enabled;int refs;};
struct cpufreq_frequency_table{unsigned frequency;};struct cpufreq_policy{struct cpufreq_frequency_table *freq_table;unsigned related_cpus;};
#define cpufreq_for_each_entry(e,t) for(e=t;e->frequency!=CPUFREQ_TABLE_END;++e)
#define sysfs_attr_init(a) do{}while(0)
#define IS_ERR(p) (!(p))
static struct device devices[8];
static struct dev_pm_opp opps[8][LUT_MAX_ENTRIES];
static int sql_add,sql_rm,published[8],collide,get_cnt,put_cnt;
static struct device *get_cpu_device(unsigned i){assert(i<8);return devices[i].exists?&devices[i]:NULL;}
static struct device *get_device(struct device*d){if(d)++d->refs;return d;}
static void put_device(struct device*d){assert(d&&d->refs>0);--d->refs;}
static struct dev_pm_opp *dev_pm_opp_find_freq_exact(struct device*d,unsigned long hz,bool valid){assert(valid);for(int i=0;i<40;i++){struct dev_pm_opp*o=&opps[d->kobj.cpu][i];if(o->hz==hz && o->enabled){++o->refs;++get_cnt;return o;}}return NULL;}
static unsigned long dev_pm_opp_get_voltage(struct dev_pm_opp *o){assert(o->refs>0);return o->uv;}
static void dev_pm_opp_put(struct dev_pm_opp *o){assert(o->refs>0);--o->refs;++put_cnt;}
#define cpumask_empty(m) (!(m))
#define cpumask_first(m) ((unsigned)__builtin_ctz(m))
#define sysfs_emit_at(buf,n,...) snprintf(buf+n,PAGE_SIZE-n,__VA_ARGS__)
static int sysfs_create_group(struct kobject*k,const struct attribute_group*g){++sql_add;assert(!strcmp(g->name,"cpufreq_health")&&g->attrs[1]==NULL);assert(g->attrs[0]->mode==0444&&!strcmp(g->attrs[0]->name,"cpu_voltage"));if(collide||published[k->cpu])return -1;published[k->cpu]=1;return 0;}
static void sysfs_remove_group(struct kobject*k,const struct attribute_group*g){assert(g&&!strcmp(g->name,"cpufreq_health"));assert(published[k->cpu]);published[k->cpu]=0;++sql_rm;}
#include "qcom-cpufreq-och-voltage.h"
static void clean(void){assert(get_cnt==put_cnt);for(int i=0;i<8;i++){assert(!devices[i].refs&&!published[i]);for(int j=0;j<40;j++)assert(!opps[i][j].refs);}sql_add=sql_rm=collide=get_cnt=put_cnt=0;memset(opps,0,sizeof(opps));for(int i=0;i<8;i++)devices[i]=(struct device){{i},true,0};}
static int checks;
int main(void){struct cpufreq_frequency_table f[42];char ref[PAGE_SIZE],b[PAGE_SIZE];clean();
for(unsigned j=0;j<2091;j++){
 struct marble_och_voltage v={0};struct cpufreq_policy p={f, (unsigned[]){0xf,0x70,0x80,0x24}[j%4]};unsigned parent=cpumask_first(p.related_cpus),n=1+j%40;int off=0;
 for(unsigned i=0;i<n;i++){unsigned freq=300000+i*19200;f[i].frequency=freq;opps[parent][i]=(struct dev_pm_opp){(unsigned long)freq*1000, (unsigned long)(514+(i*7+j)%802)*1000+999,true,0};}
 f[n].frequency=CPUFREQ_TABLE_END;
 for(unsigned i=n;i;i--)off+=snprintf(ref+off,sizeof(ref)-off,"%lu,",opps[parent][i-1].uv/1000);
 marble_och_voltage_register(&v,&p);assert(v.count==n&&v.parent==&devices[parent]&&sql_add==1);
 assert(get_cpu_device(parent)->refs==1);assert(get_cnt==put_cnt && get_cnt==(int)n);
 marble_och_voltage_register(&v,&p);assert(sql_add==1&&get_cnt==(int)n);
 assert(v.attr.show(v.parent,&v.attr,b)==off&&!strcmp(ref,b));assert(b[off-1]==','&&!strchr(b,'\n'));
 /* Donor snapshot persists across late OPP changes; unregister then republish. */
 opps[parent][0].uv=780000;opps[parent][0].enabled=false;memset(b,0,sizeof(b));assert(v.attr.show(v.parent,&v.attr,b)==off&&!strcmp(ref,b));
 marble_och_voltage_remove(&v);assert(!v.parent&&sql_rm==1);marble_och_voltage_remove(&v);assert(sql_rm==1);
 marble_och_voltage_register(&v,&p);assert(!v.parent);opps[parent][0].enabled=true;marble_och_voltage_register(&v,&p);assert(v.parent&&v.mv[0]==780);marble_och_voltage_remove(&v);
 ++checks;clean();
}
for(unsigned k=0;k<11;k++){struct marble_och_voltage v={0};struct cpufreq_policy p={f,0xf};for(unsigned i=0;i<40;i++){f[i].frequency=100+i;opps[0][i]=(struct dev_pm_opp){(unsigned long)(100+i)*1000,650000,true,0};}f[40].frequency=CPUFREQ_TABLE_END;
 switch(k){case 0:p.freq_table=NULL;break;case 1:p.related_cpus=0;break;case 2:devices[0].exists=false;break;case 3:f[0].frequency=CPUFREQ_TABLE_END;break;case 4:f[15].frequency=CPUFREQ_ENTRY_INVALID;break;case 5:f[7].frequency=0;break;case 6:opps[0][20].enabled=false;break;case 7:opps[0][22].uv=0;break;case 8:opps[0][3].uv=998;break;case 9:f[40].frequency=142;f[41].frequency=CPUFREQ_TABLE_END;break;case 10:collide=1;break;}
 marble_och_voltage_register(&v,&p);assert(!v.parent&&!published[0]);marble_och_voltage_remove(&v);assert(!sql_rm);++checks;clean();
}
printf("%d passing cases (real C header; OPP holes, missing lookup, bounds, lifecycle, DAC and formatting).\n",checks);return 0;}
