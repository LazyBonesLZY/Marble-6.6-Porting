#!/usr/bin/env python3
"""Replay the actual typed QTI compatibility helpers against benign local test doubles."""
from pathlib import Path
import os,re,shlex,subprocess,sys,tempfile

srcdir=Path(sys.argv[1])/'drivers/power/supply'
src=(srcdir/'qti_battery_charger.c').read_text()
hdr=(srcdir/'qti_battery_charger.h').read_text()
def grab(pattern,source=src):
    hit=re.search(pattern,source,re.M|re.S)
    assert hit,pattern
    return hit.group()
for node in ('battery_fcc','typec_cc_orientation','gauge_vbat'):
    assert 'static DEVICE_ATTR_RO(%s);' % node in src
    assert '&dev_attr_%s.attr,' % node in src
for op in ('BC_BATTERY_STATUS_GET','BC_USB_STATUS_GET','BC_XM_STATUS_GET'):
    seq=grab(r'\tcase '+op+r':\n\t\tpst = &bcdev->psy_list\[[^\n]+\n.*?\n\tcase [^\n]+')
    assert seq.count('oplus_chg_capture_reply(bcdev, resp_msg, len);')==1,op
    assert seq.index('validate_message(')<seq.index('oplus_chg_capture_reply(')<seq.rindex('ack_set = true;'),op
header='\n'.join(re.findall(r'^#define (?:BC_\w+|MSG_OWNER_BC|MSG_TYPE_REQ_RESP|MAX_STR_LEN|CHG_DEBUG_DATA_LEN|BATTERY_SS_AUTH_DATA_LEN)\s+[^\n]+',hdr,re.M))
header+="\n"+grab(r'^#define MODEL_DEBUG_BOARD\s+[^\n]+')
wire=(Path(sys.argv[1])/'include/linux/soc/qcom/qti_pmic_glink.h').read_text()
wire_types='\n'.join([grab(r'^enum pmic_glink_state \{.*?^\};',wire),
    grab(r'^struct pmic_glink_hdr \{.*?^\};',wire)] +
    [grab(r'^enum '+name+r' \{.*?^\};',hdr) for name in
     ('psy_type','battery_property_id','usb_property_id','xm_property_id','xm_temp_state','xm_chg_debug_type')] +
    [grab(r'^struct '+name+r' \{.*?^\};',hdr) for name in
     ('battery_charger_req_msg','battery_charger_resp_msg','battery_model_resp_msg','xm_verify_digest_resp_msg',
      'xm_ss_auth_resp_msg','wls_fw_resp_msg','chg_debug_msg','wireless_fw_check_resp','wireless_fw_push_buf_resp',
      'wireless_fw_update_status','wireless_fw_get_version_resp','psy_state')])
shim=r'''
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CONFIG_OPLUS_BATTERY_TELEMETRY 1
#define CONFIG_BQ_FG_UPDATE 1
#define IS_BUILTIN(option) (option)
#define READ_ONCE(x) (x)
#define MSEC_PER_SEC 1000
#define ktime_before(a, b) ((a) < (b))
#define ktime_add_ms(t, ms) ((t) + (ms))
static int64_t simulated_ms;
#define ktime_get_boottime() simulated_ms
#define WRITE_ONCE(x,v) ((x)=(v))
#define lockdep_assert_held(x) assert(*(x))
#define lockdep_assert_held_write(x) assert(*(x))
#define check_mul_overflow(a,b,p) __builtin_mul_overflow((a),(b),(p))
#define complete(p) (++*(p))
#define strscpy(dst,src,n) memcpy(dst,src,n)
#define pr_err_ratelimited(...) do {} while (0)
#define pr_warn(...) do {} while (0)
#define atomic_set(p,n) atomic_store(p,n)
#define spin_lock_irqsave(lock,flags) ((flags)=0)
#define spin_unlock_irqrestore(lock,flags) ((void)(flags))
#define schedule_work(...) do {} while (0)
#define oplus_wired_sample(...) do {} while (0)
#define handle_notification(...) do {} while (0)
#define BATTERY_DIGEST_LEN 32
#define BIT(n) (1UL << (n))
#define clamp_t(type, val, lo, hi) \
	((type)(val) < (type)(lo) ? (type)(lo) : ((type)(val) > (type)(hi) ? (type)(hi) : (type)(val)))
#define upper_32_bits(x) ((u32)((x) >> 32))
#define lower_32_bits(x) ((u32)(x))
#define pr_debug(...) do {} while (0)
#define pr_err(...) do {} while (0)
#define msecs_to_jiffies(n) (n)
#define atomic_read(p) atomic_load(p)
#define atomic64_read(p) atomic_load(p)
#define atomic64_set(p, n) atomic_store(p, n)
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define PTR_ERR(p) ((long)(intptr_t)(p))
#define ERR_PTR(n) ((void *)(intptr_t)(n))
#define dev_warn(...) (++warnings)
typedef uint32_t u32;
typedef int32_t s32;
typedef uint64_t u64;
typedef _Atomic u64 atomic64_t;
typedef uint8_t u8;
typedef int64_t ktime_t;
/* WIRE_TYPES */
struct thermal_zone_device { struct battery_chg_dev *bcdev; };
#define thermal_zone_device_priv(tzd) ((struct power_supply *)(tzd))
#define power_supply_get_drvdata(psy) (((struct thermal_zone_device *)(psy))->bcdev)
struct class { int live; };
struct device { void *data; };
struct device_attribute;
struct battery_chg_dev {
	struct device *dev, *oplus_battery_dev, *oplus_usb_dev, *oplus_common_dev;
	struct class *oplus_battery_class;
	struct psy_state psy_list[PSY_TYPE_MAX];
	int state_sem, rw_lock, ack, thermal_ack, thermal_sample, thermal_reply;
	int fw_buf_ack, fw_update_ack, wls_fw_version, oplus_wired_seen, oplus_wired_pending;
	bool panel_blank[2], support_soc_update, wls_fw_update_reqd, oplus_wired_changed, notify_en;
	void *digest, *ss_auth_data, *wls_debug_data, *batt_sn_data;
	enum xm_temp_state thermal_state;
	ktime_t thermal_sample_until;
	_Atomic int state;
	atomic64_t oplus_battery_reply, oplus_usb_reply;
	bool initialized, debug_battery_detected, block_tx, error_prop;
	void *client;
};
static struct battery_chg_dev *target;
static u32 sent_property, sent_opcode, response_value;
enum transport { OK, WRONG_PROPERTY, OTHER_COMPLETION, OTHER_OPCODE, SEND_ERROR, TIMEOUT, REMOTE_ERROR, FOLLOWED_BY_OTHER_OPCODE, DOWN_IN_FLIGHT, LATE_XM, RX_AT_TIMEOUT, TIMEOUT_XM_ONLY };
static enum transport mode;
static int txs;
static void oplus_chg_capture_reply(struct battery_chg_dev *,
				 const struct battery_charger_resp_msg *, size_t);
static void down_read(int *p) { assert(!*p); ++*p; }
static void up_read(int *p) { assert(*p == 1); --*p; }
static void down_write(int *p) { down_read(p); }
static void up_write(int *p) { up_read(p); }
static int battery_chg_callback(void *, void *, size_t);
static void battery_chg_state_cb(void *, enum pmic_glink_state);
static void inject_xm(u32 value, u32 error)
{
	struct battery_charger_resp_msg late = {
		.hdr = { MSG_OWNER_BC, MSG_TYPE_REQ_RESP, BC_XM_STATUS_GET },
		.property_id = XM_PROP_THERMAL_TEMP, .value = value, .ret_code = error,
	};
	assert(!battery_chg_callback(target, &late, sizeof(late)));
}
static void mutex_lock(int *p) { down_read(p); }
static void mutex_unlock(int *p) { up_read(p); }
static void reinit_completion(int *p) { *p = 0; }
static int pmic_glink_write(void *client, const void *data, int len)
{
	const struct battery_charger_req_msg *req = data;
	struct battery_charger_resp_msg reply = { .hdr= req->hdr, .property_id= req->property_id,
						 .value= response_value };
	assert(target->rw_lock == 1 && !target->state_sem);
	assert(client == target->client && len == sizeof(*req));
	assert(req->hdr.owner == MSG_OWNER_BC && req->hdr.type == MSG_TYPE_REQ_RESP);
	assert(req->hdr.opcode == BC_BATTERY_STATUS_GET || req->hdr.opcode == BC_XM_STATUS_GET);
	assert(!req->battery_id && !req->value);
	sent_property = req->property_id;
	sent_opcode = req->hdr.opcode;
	++txs;
	switch (mode) {
	case WRONG_PROPERTY:
		reply.property_id = req->property_id == BATT_SOH ? BATT_CYCLE_COUNT : BATT_SOH;
		break;
	case OTHER_COMPLETION:
		complete(&target->ack);
		return 0;
	case OTHER_OPCODE:
		break;
	case SEND_ERROR:
		return -EIO;
	case TIMEOUT:
		return 0;
	case TIMEOUT_XM_ONLY:
		if (req->hdr.opcode == BC_XM_STATUS_GET &&
		    req->property_id == XM_PROP_THERMAL_TEMP)
			return 0;
		break;
	case REMOTE_ERROR:
		reply.ret_code = 1;
		break;
	case DOWN_IN_FLIGHT:
		battery_chg_state_cb(target, PMIC_GLINK_STATE_DOWN);
		return 0;
	case LATE_XM:
		assert(req->hdr.opcode == BC_BATTERY_STATUS_GET && req->property_id == BATT_TEMP);
		inject_xm(210, 0);
		assert(!target->ack && !target->error_prop);
		break;
	case FOLLOWED_BY_OTHER_OPCODE:
		assert(!battery_chg_callback(target, &reply, sizeof(reply)));
		break;
	case OK:
	case RX_AT_TIMEOUT:
		break;
	}
	if (mode == OTHER_OPCODE || mode == FOLLOWED_BY_OTHER_OPCODE) {
		if (req->hdr.opcode == BC_XM_STATUS_GET) {
			reply.hdr.opcode = BC_BATTERY_STATUS_GET;
			reply.property_id = BATT_SOH;
			reply.value = 93;
		} else {
			reply.hdr.opcode = BC_XM_STATUS_GET;
			reply.property_id = XM_PROP_CC_ORIENTATION;
			reply.value = 2;
		}
	}
	return battery_chg_callback(target, &reply, sizeof(reply));
}
static int wait_for_completion_timeout(int *p, int t)
{
	assert(t == BC_WAIT_TIME_MS);
	return mode == RX_AT_TIMEOUT ? 0 : *p;
}
static int class_failure, battery_failure, usb_failure, common_failure, warnings, live_devices, unbound[3], unbind_count;
static struct class object;
static struct device battery_child, usb_child, common_child;
static void *oplus_battery_groups = &battery_child, *oplus_usb_groups = &usb_child, *oplus_common_groups = &common_child;
static struct class *class_create(const char *name)
{
	assert(!strcmp(name, "oplus_chg") && !object.live);
	if (class_failure)
		return ERR_PTR(-EEXIST);
	object.live = 1;
	return &object;
}
static void class_destroy(struct class *class)
{
	assert(class == &object && object.live && !live_devices);
	object.live = 0;
}
static struct device *device_create_with_groups(const struct class *class, struct device *parent,
					 u64 devt, void *data, void *groups, const char *name)
{
	struct device *d;
	assert(class == &object && object.live && parent == target->dev);
	assert(!devt && data == target);
	if (!strcmp(name,"battery")) {
		assert(groups == oplus_battery_groups && live_devices == 0);
		if (battery_failure)
			return ERR_PTR(-ENOMEM);
		d=&battery_child;
	} else if (!strcmp(name,"usb")) {
		assert(groups == oplus_usb_groups && live_devices == 1);
		if (usb_failure)
			return ERR_PTR(-EEXIST);
		d=&usb_child;
	} else {
		assert(!strcmp(name,"common") && groups == oplus_common_groups && live_devices >= 1);
		if (common_failure)
			return ERR_PTR(-EEXIST);
		d=&common_child;
	}
	++live_devices;
	d->data = data;
	return d;
}
static void device_unregister(struct device *device)
{
	assert((device == &battery_child || device == &usb_child || device == &common_child) &&
	       object.live && target->initialized);
	assert(live_devices > 0 && unbind_count < 3);
	unbound[unbind_count++] = device == &common_child ? 2 : (device == &usb_child ? 1 : 0);
	--live_devices;
}
static void *dev_get_drvdata(struct device *device) { return device->data; }
static int sysfs_emit(char *buf, const char *format, int value)
{
	return snprintf(buf, 64, format, value);
}
'''
tests=r'''
static void expect_orientation(char *out,int expected)
{
	char want[64];
	int n=snprintf(want,sizeof(want),"%d\n",expected);
	memset(out,0x55,64);
	assert(typec_cc_orientation_show(&usb_child,NULL,out)==n && !strcmp(out,want));
}

int main(void)
{
	u32 battery[BATT_PROP_MAX] = {}, xm_props[XM_PROP_MAX] = {};
	struct device parent={};
	struct battery_chg_dev provider={
		.dev=&parent,.initialized=true,.state=1,
		.psy_list={
			[PSY_TYPE_BATTERY]={.prop=battery,.prop_count=BATT_PROP_MAX,.opcode_get=BC_BATTERY_STATUS_GET},
			[PSY_TYPE_XM]={.prop=xm_props,.prop_count=XM_PROP_CC_ORIENTATION+1,.opcode_get=BC_XM_STATUS_GET}
		}
	};
	target=&provider;
	struct psy_state *b=&provider.psy_list[PSY_TYPE_BATTERY];
	struct psy_state *xm=&provider.psy_list[PSY_TYPE_XM];
	char out[64];

	class_failure=1;
	oplus_battery_register(&provider);
	assert(warnings==1 && !object.live && live_devices==0 && !provider.oplus_usb_dev && !txs);
	class_failure=0; battery_failure=1;
	oplus_battery_register(&provider);
	assert(warnings==2 && !object.live && live_devices==0 && !provider.oplus_battery_dev && !txs);
	battery_failure=0; usb_failure=1; common_failure=1;
	oplus_battery_register(&provider);
	assert(warnings==4 && object.live && live_devices==1 && provider.oplus_battery_dev==&battery_child);
	assert(!provider.oplus_usb_dev && !provider.oplus_common_dev && !txs);
	oplus_battery_unregister(&provider);
	assert(!object.live && live_devices==0 && unbind_count==1 && unbound[0]==0);
	provider.oplus_battery_dev=NULL;
	unbind_count=0; usb_failure=0; common_failure=0;
	oplus_battery_register(&provider);
	assert(object.live && live_devices==3 && provider.oplus_usb_dev==&usb_child &&
	       provider.oplus_common_dev==&common_child && !txs);

	const u32 raw[]={0,1,2,INT_MAX,1U<<31,UINT32_MAX};
	for (unsigned i=0; i<sizeof(raw)/sizeof(raw[0]); ++i) {
		response_value=raw[i];
		expect_orientation(out,(s32)raw[i]);
		assert(sent_opcode==BC_XM_STATUS_GET && sent_property==XM_PROP_CC_ORIENTATION);
	}
	const int errors[]={-ENODATA,-ENODATA,-ENODATA,-EIO,-ETIMEDOUT,-ENODATA};
	for (mode=WRONG_PROPERTY; mode<=REMOTE_ERROR; ++mode) {
		/* An old, formerly successful read cannot make a new missing response succeed. */
		atomic_store(&provider.oplus_usb_reply,
			     ((u64)(BIT(31) | (XM_PROP_CC_ORIENTATION + 1)) << 32) | 1);
		expect_orientation(out,errors[mode-1]);
		assert(!provider.rw_lock && !provider.state_sem);
		memset(out,0x55,sizeof(out));
		assert(oplus_battery_metric(&battery_child,BATT_SOH,out)==errors[mode-1] && out[0]==0x55);
		memset(out,0x55,sizeof(out));
		assert(battery_fcc_show(&battery_child,NULL,out)==errors[mode-1] && out[0]==0x55);
	}
	mode=OK;
	int before=txs;
	provider.state=0;
	assert(oplus_battery_metric(&battery_child,BATT_SOH,out)==-ENOTCONN && txs==before);
	assert(battery_fcc_show(&battery_child,NULL,out)==-ENOTCONN && txs==before);
	expect_orientation(out,-ENOTCONN);
	assert(read_property_id(&provider,b,BATT_SOH)==0 && txs==before);
	provider.state=1; provider.initialized=false;
	assert(oplus_battery_metric(&battery_child,BATT_SOH,out)==-ENOTCONN && txs==before);
	expect_orientation(out,-ENOTCONN);
	provider.initialized=true; provider.debug_battery_detected=provider.block_tx=true;
	assert(oplus_battery_metric(&battery_child,BATT_SOH,out)==-EAGAIN && txs==before);
	assert(battery_fcc_show(&battery_child,NULL,out)==-EAGAIN && txs==before);
	expect_orientation(out,-EAGAIN);
	assert(read_property_id(&provider,b,BATT_SOH)==0 && txs==before);
	provider.debug_battery_detected=provider.block_tx=false;
	xm->prop_count=XM_PROP_CC_ORIENTATION;
	expect_orientation(out,-EOPNOTSUPP);
	assert(txs==before);
	xm->prop_count=XM_PROP_CC_ORIENTATION+1;

	b->prop_count=BATT_SOH;
	assert(oplus_battery_metric(&battery_child,BATT_SOH,out)==-EOPNOTSUPP && txs==before);
	b->prop_count=BATT_CHG_FULL;
	assert(battery_fcc_show(&battery_child,NULL,out)==-EOPNOTSUPP && txs==before);
	b->prop_count=BATT_PROP_MAX;

	response_value=93;
	assert(oplus_battery_metric(&battery_child,BATT_SOH,out)==3 && !strcmp(out,"93\n"));
	assert(sent_opcode==BC_BATTERY_STATUS_GET && sent_property==BATT_SOH);
	response_value=0;
	assert(oplus_battery_metric(&battery_child,BATT_CYCLE_COUNT,out)==2 && !strcmp(out,"0\n"));
	response_value=4999999;
	assert(oplus_battery_metric(&battery_child,BATT_CHG_FULL_DESIGN,out)==5 && !strcmp(out,"4999\n"));
	response_value=4687999;
	assert(battery_fcc_show(&battery_child,NULL,out)==5 && !strcmp(out,"4687\n"));
	for (u32 i=0; i<8192; ++i)
		assert(oplus_battery_decode(BATT_CHG_FULL,i)==(i<1000?-ENODATA:(int)(i/1000)));
	assert(oplus_battery_decode(BATT_CHG_FULL, INT_MAX)==INT_MAX/1000);
	assert(oplus_battery_decode(BATT_CHG_FULL, INT_MAX+1U)==-ENODATA);
	assert(oplus_battery_decode(BATT_CHG_FULL, UINT32_MAX)==-ENODATA);

	/* Keep all prior SOH, cycle-count, and design-capacity validation. */
	const u32 battery_limits[]={0, 1, 100, 101, INT_MAX, INT_MAX+1U, UINT32_MAX};
	for (unsigned i=0; i<sizeof(battery_limits)/sizeof(battery_limits[0]); ++i) {
		u32 n=battery_limits[i];
		assert(oplus_battery_decode(BATT_SOH,n)==(n>0 && n<=100?(int)n:-ENODATA));
		assert(oplus_battery_decode(BATT_CYCLE_COUNT,n)==(n<=INT_MAX?(int)n:-ENODATA));
		assert(oplus_battery_decode(BATT_CHG_FULL_DESIGN,n)==
			(n>=1000 && n<=INT_MAX?(int)(n/1000):-ENODATA));
	}
	assert(oplus_battery_decode(BATT_CHG_FULL_DESIGN,999)==-ENODATA);
	assert(oplus_battery_decode(BATT_CHG_FULL_DESIGN,1000)==1);
	assert(oplus_battery_decode(BATT_PRESENT,1)==-EINVAL);
	response_value=2;
	expect_orientation(out,2);
	mode=FOLLOWED_BY_OTHER_OPCODE;
	response_value=1;
	expect_orientation(out,1);
	response_value=97;
	assert(oplus_battery_metric(&battery_child,BATT_SOH,out)==3 && !strcmp(out,"97\n"));
	mode=OK;

	/* Only a battery status reading for the actual single-cell voltage is accepted. */
	const u32 uv_edges[]={1000,1999,1000000,3349999,3350000,3870999,3999999,
			      4450000,INT_MAX,INT_MAX+1U,UINT32_MAX};
	for (u32 uv=0; uv<8192; ++uv)
		assert(oplus_battery_decode(BATT_VOLT_NOW,uv)==(uv<1000?-ENODATA:(int)(uv/1000)));
	for (unsigned i=0; i<sizeof(uv_edges)/sizeof(uv_edges[0]); ++i) {
		u32 uv=uv_edges[i];
		int n;
		char expected[32];
		response_value=uv;
		before=txs;
		memset(out,0x55,sizeof(out));
		n=gauge_vbat_show(&battery_child,NULL,out);
		assert(txs==before+1 && sent_opcode==BC_BATTERY_STATUS_GET && sent_property==BATT_VOLT_NOW);
		if (uv>INT_MAX) {
			assert(n==-ENODATA && out[0]==0x55);
		} else {
			assert(n==snprintf(expected,sizeof(expected),"%d\n",(int)(uv/1000)));
			assert(!strcmp(out,expected));
		}
	}
	for (mode=WRONG_PROPERTY; mode<=REMOTE_ERROR; ++mode) {
		/* The previous reading is not used as a fallback. */
		atomic_store(&provider.oplus_battery_reply,((u64)(BATT_VOLT_NOW+1)<<32)|3849000);
		memset(out,0x55,sizeof(out));
		assert(gauge_vbat_show(&battery_child,NULL,out)==errors[mode-1] && out[0]==0x55);
		assert(!provider.rw_lock && !provider.state_sem);
	}
	mode=OK;
	response_value=0;
	memset(out,0x55,sizeof(out));
	assert(gauge_vbat_show(&battery_child,NULL,out)==-ENODATA && out[0]==0x55);
	response_value=999;
	assert(gauge_vbat_show(&battery_child,NULL,out)==-ENODATA && out[0]==0x55);
	before=txs;
	provider.state=0;
	assert(gauge_vbat_show(&battery_child,NULL,out)==-ENOTCONN && txs==before);
	provider.state=1; provider.initialized=false;
	assert(gauge_vbat_show(&battery_child,NULL,out)==-ENOTCONN && txs==before);
	provider.initialized=true; provider.debug_battery_detected=provider.block_tx=true;
	assert(gauge_vbat_show(&battery_child,NULL,out)==-EAGAIN && txs==before);
	provider.debug_battery_detected=provider.block_tx=false;
	b->prop_count=BATT_VOLT_NOW;
	assert(gauge_vbat_show(&battery_child,NULL,out)==-EOPNOTSUPP && txs==before);
	b->prop_count=BATT_PROP_MAX;
	mode=FOLLOWED_BY_OTHER_OPCODE;
	response_value=3885999;
	assert(gauge_vbat_show(&battery_child,NULL,out)==5 && !strcmp(out,"3885\n"));
	mode=OK;

	/* An offline, blocked, timed-out or unrelated reply cannot renew a sample. */
	int temp = -1;
	xm->prop_count = XM_PROP_MAX;
	provider.support_soc_update = true;
	assert(!xm_batt_cached_temp(&provider, &temp) && temp == -1);
	response_value = 0; /* zero is a valid sample only after a real response */
	assert(!read_property_id(&provider, xm, XM_PROP_THERMAL_TEMP));
	assert(xm_batt_cached_temp(&provider, &temp) && temp == 0);
	ktime_t deadline = provider.thermal_sample_until;
	simulated_ms = deadline;
	for (mode = WRONG_PROPERTY; mode <= REMOTE_ERROR; ++mode) {
		assert(read_property_id(&provider, xm, XM_PROP_THERMAL_TEMP) < 0);
		assert(!provider.state_sem && !provider.rw_lock);
		if (mode == WRONG_PROPERTY || mode == OTHER_COMPLETION || mode == OTHER_OPCODE || mode == TIMEOUT) {
			assert(provider.thermal_state == XM_TEMP_DRAIN);
			before = txs;
			assert(read_property_id(&provider, xm, XM_PROP_THERMAL_TEMP) == -EINPROGRESS);
			assert(txs == before);
			inject_xm(210, mode == WRONG_PROPERTY);
		}
		assert(provider.thermal_state == XM_TEMP_IDLE && !xm_props[XM_PROP_THERMAL_TEMP]);
		assert(!xm_batt_cached_temp(&provider, &temp) && provider.thermal_sample_until == deadline);
	}
	mode = OK;
	provider.state = PMIC_GLINK_STATE_DOWN;
	before = txs;
	assert(read_property_id(&provider, xm, XM_PROP_THERMAL_TEMP) == -ENOTCONN);
	provider.state = PMIC_GLINK_STATE_UP;
	provider.debug_battery_detected = provider.block_tx = true;
	assert(read_property_id(&provider, xm, XM_PROP_THERMAL_TEMP) == -EAGAIN && txs == before);
	provider.debug_battery_detected = provider.block_tx = false;
	inject_xm(31, 0); /* unsolicited */
	struct thermal_zone_device zone = { &provider };
	response_value = INT_MAX;
	assert(read_property_id(&provider, xm, XM_PROP_THERMAL_TEMP) == -ERANGE);
	assert(provider.thermal_sample_until == deadline);
	mode = RX_AT_TIMEOUT;
	response_value = 210;
	assert(read_property_id(&provider, xm, XM_PROP_THERMAL_TEMP) == -ETIMEDOUT);
	assert(provider.thermal_state == XM_TEMP_IDLE && !xm_props[XM_PROP_THERMAL_TEMP]);
	mode = TIMEOUT_XM_ONLY;
	response_value = 3150;
	temp = -1;
	assert(!power_supply_read_temp(&zone, &temp) && temp == 31500);
	assert(provider.thermal_state == XM_TEMP_DRAIN && !xm_props[XM_PROP_THERMAL_TEMP] &&
	       provider.thermal_sample_until == deadline);
	/* The second read cannot arm a fresh XM request. Even an old response
	 * during a typed BQ gauge fallback must not supply its value or ACK. */
	mode = REMOTE_ERROR;
	assert(power_supply_read_temp(&zone, &temp) == -EAGAIN);
	assert(provider.thermal_state == XM_TEMP_DRAIN && provider.thermal_sample_until == deadline);
	mode = LATE_XM;
	response_value = 3200;
	assert(!power_supply_read_temp(&zone, &temp) && temp == 32000);
	assert(!xm_props[XM_PROP_THERMAL_TEMP] && provider.thermal_sample_until == deadline);
	/* If both XM and the BQ fallback time out, report -EAGAIN and stay draining. */
	mode = TIMEOUT;
	temp = -1;
	assert(power_supply_read_temp(&zone, &temp) == -EAGAIN && temp == -1);
	assert(provider.thermal_state == XM_TEMP_DRAIN && provider.thermal_sample_until == deadline);
	inject_xm(210, 0);
	assert(provider.thermal_state == XM_TEMP_IDLE);
	mode = DOWN_IN_FLIGHT;
	assert(read_property_id(&provider, xm, XM_PROP_THERMAL_TEMP) < 0);
	assert(!provider.thermal_sample_until && provider.thermal_state == XM_TEMP_IDLE);
	battery_chg_state_cb(&provider, PMIC_GLINK_STATE_UP);
	mode = TIMEOUT;
	assert(read_property_id(&provider, xm, XM_PROP_THERMAL_TEMP) == -ETIMEDOUT);
	battery_chg_state_cb(&provider, PMIC_GLINK_STATE_DOWN);
	battery_chg_state_cb(&provider, PMIC_GLINK_STATE_UP);
	assert(provider.thermal_state == XM_TEMP_IDLE);
	mode = OK;
	assert(!xm_batt_cached_temp(&provider, &temp));
	provider.panel_blank[0] = provider.panel_blank[1] = true;
	response_value = 321;
	assert(!read_property_id(&provider, xm, XM_PROP_THERMAL_TEMP));
	assert(xm_batt_cached_temp(&provider, &temp) && temp == 32100);
	assert(provider.thermal_sample_until == simulated_ms + 20000 + BC_WAIT_TIME_MS);
	puts("PASS: production battery RX, XM drain, gauge fallback, timeout race, unrelated ACK and link reset");
	oplus_battery_unregister(&provider);
	assert(!object.live && live_devices==0 && unbind_count==3 &&
	       unbound[0]==2 && unbound[1]==1 && unbound[2]==0);
	puts("PASS: 18 live-read/error cases, isolated cross-opcode replies, USB/common failure and unregister order; battery metrics, frozen error/limit checks and 8195 FCC + 8192 gauge_vbat checks preserved");
	return 0;
}
'''
header += "\n" + "\n".join(grab(r'^#define '+key+r'\s+[^\n]+') for key in
                           ("BATT_UPDATE_PERIOD_10S", "BATT_UPDATE_PERIOD_20S"))
shim=shim.replace("/* WIRE_TYPES */",wire_types)
order=("xm_batt_update_period","xm_batt_temp_invalidate","xm_batt_temp_reply","xm_batt_temp_xfer","xm_batt_cached_temp",
       "oplus_chg_reply_key","oplus_chg_reply_slot","oplus_chg_capture_reply","validate_message","handle_message",
       "battery_chg_callback","battery_chg_state_cb","battery_chg_xfer","battery_read_property",
       "read_property_id","power_supply_read_temp","oplus_battery_decode","oplus_battery_metric","battery_fcc_show","gauge_vbat_show",
       "typec_cc_orientation_show","oplus_battery_register","oplus_battery_unregister")
func=lambda name: grab(r'^[^\n]+\b'+name+r'\([^;{}]*?\n\{.*?^\}')
with tempfile.TemporaryDirectory(prefix="oplus-cc-orientation-") as tmp:
    tmp=Path(tmp); f=tmp/'fixture.c'; exe=tmp/'check'
    f.write_text(header+"\n"+shim+"\n"+"\n".join(map(func,order))+"\n"+tests)
    flags=["-std=gnu11","-O2","-g","-Wall","-Wextra","-Werror","-Wno-unused-parameter",
           "-Wno-missing-field-initializers","-fsanitize=undefined","-fno-sanitize-recover=all"]
    subprocess.run(shlex.split(os.environ.get("CC","cc"))+flags+[str(f),"-o",str(exe)],check=True)
    subprocess.run([str(exe)],check=True)
