// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus OEM QMI client bridge using Marble's native qmi_helpers.ko.
 * Performs deferred/non-blocking QRTR lookup for UIM (0x0B) and OEM (0xE4)
 * services; gracefully returns -ENODEV when an OEM service is absent.
 */

#include <linux/debugfs.h>
#include <linux/kernel.h>
#include <linux/kref.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/rwsem.h>
#include <linux/net.h>
#include <linux/platform_device.h>
#include <linux/qrtr.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/soc/qcom/qmi.h>
#include <linux/string.h>

#define OEM_QMI_SERVICE_ID		0xE4
#define OEM_QMI_SERVICE_VERSION		1
#define OEM_COMMON_REQ_MAX_LEN_V01	1024
#define QMI_OEM_COMMON_REQ_V01		0x000B
#define QMI_OEM_COMMON_REQ_MAX_MSG_LEN	(3 + sizeof(u32) + sizeof(u16) + \
					 OEM_COMMON_REQ_MAX_LEN_V01)
#define QMI_OEM_TLV_TYPE1		0x01
#define QMI_OEM_TLV_TYPE2		0x02
#define QMI_OEM_OPT_TLV_TYPE1		0x10
#define QMI_OEM_OPT_TLV_TYPE2		0x11

#define UIM_QMI_SERVICE_ID		0x0B
#define UIM_QMI_SERVICE_VERSION		1
#define QMI_UIM_POWER_DOWN_REQ_V01	0x0030
#define QMI_UIM_POWER_UP_REQ_V01	0x0031
#define UIM_POWER_UP_REQ_MAX_MSG_LEN	12
#define UIM_POWER_DOWN_REQ_MAX_MSG_LEN	4

struct qmi_oem_common_msg_v01 {
	u32 cmd_type;
	u32 data_len;
	u8 data[OEM_COMMON_REQ_MAX_LEN_V01];
};

struct qmi_oem_common_req_v01 {
	struct qmi_oem_common_msg_v01 oem_common_req;
};

struct qmi_oem_common_resp_v01 {
	struct qmi_response_type_v01 resp;
	u8 oem_common_req_resp_valid;
	struct qmi_oem_common_msg_v01 oem_common_req_resp;
};

struct uim_power_up_req_v01 {
	u8 slot;
	u8 ignore_hotswap_switch_valid;
	u8 ignore_hotswap_switch;
	u8 card_mode_valid;
	u8 card_mode;
};

struct uim_power_up_resp_v01 {
	struct qmi_response_type_v01 resp;
};

struct uim_power_down_req_v01 {
	u8 slot;
};

struct uim_power_down_resp_v01 {
	struct qmi_response_type_v01 resp;
};

static const struct qmi_elem_info qmi_oem_common_msg_ei[] = {
	{
		.data_type	= QMI_UNSIGNED_4_BYTE,
		.elem_len	= 1,
		.elem_size	= sizeof(u32),
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
		.offset		= offsetof(struct qmi_oem_common_msg_v01,
					   cmd_type),
	},
	{
		.data_type	= QMI_DATA_LEN,
		.elem_len	= 1,
		.elem_size	= sizeof(u16),
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
		.offset		= offsetof(struct qmi_oem_common_msg_v01,
					   data_len),
	},
	{
		.data_type	= QMI_UNSIGNED_1_BYTE,
		.elem_len	= OEM_COMMON_REQ_MAX_LEN_V01,
		.elem_size	= sizeof(u8),
		.array_type	= VAR_LEN_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
		.offset		= offsetof(struct qmi_oem_common_msg_v01,
					   data),
	},
	{
		.data_type	= QMI_EOTI,
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
	},
};

static const struct qmi_elem_info qmi_oem_common_req_ei[] = {
	{
		.data_type	= QMI_STRUCT,
		.elem_len	= 1,
		.elem_size	= sizeof(struct qmi_oem_common_msg_v01),
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_OEM_TLV_TYPE1,
		.offset		= offsetof(struct qmi_oem_common_req_v01,
					   oem_common_req),
		.ei_array	= (struct qmi_elem_info *)qmi_oem_common_msg_ei,
	},
	{
		.data_type	= QMI_EOTI,
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
	},
};

static const struct qmi_elem_info qmi_oem_common_resp_ei[] = {
	{
		.data_type	= QMI_STRUCT,
		.elem_len	= 1,
		.elem_size	= sizeof(struct qmi_response_type_v01),
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_OEM_TLV_TYPE2,
		.offset		= offsetof(struct qmi_oem_common_resp_v01,
					   resp),
		.ei_array	= qmi_response_type_v01_ei,
	},
	{
		.data_type	= QMI_OPT_FLAG,
		.elem_len	= 1,
		.elem_size	= sizeof(u8),
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_OEM_OPT_TLV_TYPE1,
		.offset		= offsetof(struct qmi_oem_common_resp_v01,
					   oem_common_req_resp_valid),
	},
	{
		.data_type	= QMI_STRUCT,
		.elem_len	= 1,
		.elem_size	= sizeof(struct qmi_oem_common_msg_v01),
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_OEM_OPT_TLV_TYPE1,
		.offset		= offsetof(struct qmi_oem_common_resp_v01,
					   oem_common_req_resp),
		.ei_array	= (struct qmi_elem_info *)qmi_oem_common_msg_ei,
	},
	{
		.data_type	= QMI_EOTI,
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
	},
};

static const struct qmi_elem_info uim_power_up_req_ei[] = {
	{
		.data_type	= QMI_UNSIGNED_1_BYTE,
		.elem_len	= 1,
		.elem_size	= sizeof(u8),
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_OEM_TLV_TYPE1,
		.offset		= offsetof(struct uim_power_up_req_v01, slot),
	},
	{
		.data_type	= QMI_OPT_FLAG,
		.elem_len	= 1,
		.elem_size	= sizeof(u8),
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_OEM_OPT_TLV_TYPE1,
		.offset		= offsetof(struct uim_power_up_req_v01,
					   ignore_hotswap_switch_valid),
	},
	{
		.data_type	= QMI_UNSIGNED_1_BYTE,
		.elem_len	= 1,
		.elem_size	= sizeof(u8),
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_OEM_OPT_TLV_TYPE1,
		.offset		= offsetof(struct uim_power_up_req_v01,
					   ignore_hotswap_switch),
	},
	{
		.data_type	= QMI_OPT_FLAG,
		.elem_len	= 1,
		.elem_size	= sizeof(u8),
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_OEM_OPT_TLV_TYPE2,
		.offset		= offsetof(struct uim_power_up_req_v01,
					   card_mode_valid),
	},
	{
		.data_type	= QMI_UNSIGNED_1_BYTE,
		.elem_len	= 1,
		.elem_size	= sizeof(u8),
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_OEM_OPT_TLV_TYPE2,
		.offset		= offsetof(struct uim_power_up_req_v01,
					   card_mode),
	},
	{
		.data_type	= QMI_EOTI,
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
	},
};

static const struct qmi_elem_info uim_power_resp_ei[] = {
	{
		.data_type	= QMI_STRUCT,
		.elem_len	= 1,
		.elem_size	= sizeof(struct qmi_response_type_v01),
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_OEM_TLV_TYPE2,
		.offset		= offsetof(struct uim_power_up_resp_v01, resp),
		.ei_array	= qmi_response_type_v01_ei,
	},
	{
		.data_type	= QMI_EOTI,
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
	},
};

static const struct qmi_elem_info uim_power_down_req_ei[] = {
	{
		.data_type	= QMI_UNSIGNED_1_BYTE,
		.elem_len	= 1,
		.elem_size	= sizeof(u8),
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_OEM_TLV_TYPE1,
		.offset		= offsetof(struct uim_power_down_req_v01, slot),
	},
	{
		.data_type	= QMI_EOTI,
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
	},
};

struct oem_qmi_ctrl {
	struct kref ref;
	struct platform_device *pdev;
	struct qmi_handle oem_qmi;
	struct qmi_handle uim_qmi;
	bool oem_inited;
	bool uim_inited;
	bool oem_connected;
	bool uim_connected;
	struct dentry *de_oem_dir;
	struct dentry *de_uim_dir;
	struct mutex dbg_lock;
	struct rw_semaphore req_rwsem;
};

static struct oem_qmi_ctrl *g_ctrl;
static DEFINE_MUTEX(g_ctrl_lock);

static void oem_qmi_ctrl_release(struct kref *kref)
{
	struct oem_qmi_ctrl *ctrl = container_of(kref, struct oem_qmi_ctrl, ref);

	kfree(ctrl);
}

static struct oem_qmi_ctrl *oem_qmi_ctrl_get(void)
{
	struct oem_qmi_ctrl *ctrl;

	mutex_lock(&g_ctrl_lock);
	ctrl = g_ctrl;
	if (ctrl)
		kref_get(&ctrl->ref);
	mutex_unlock(&g_ctrl_lock);
	return ctrl;
}
static struct dentry *g_qmi_debug_dir;

int uim_qmi_power_up_req(u8 slot_id);
int uim_qmi_power_down_req(u8 slot_id);
int oem_qmi_common_req(u32 cmd_type, const char *req_data, u32 req_len,
		       char *resp_data, u32 resp_len);

int uim_qmi_power_up_req(u8 slot_id)
{
	struct uim_power_up_resp_v01 *resp;
	struct uim_power_up_req_v01 *req;
	struct oem_qmi_ctrl *ctrl;
	struct qmi_txn txn;
	int ret;

	if (slot_id != 1 && slot_id != 2)
		return -EINVAL;
	req = kzalloc(sizeof(*req), GFP_KERNEL);
	resp = kzalloc(sizeof(*resp), GFP_KERNEL);
	if (!req || !resp) {
		kfree(resp);
		kfree(req);
		return -ENOMEM;
	}

	ctrl = oem_qmi_ctrl_get();
	if (!ctrl) {
		kfree(resp);
		kfree(req);
		return -ENODEV;
	}
	down_read(&ctrl->req_rwsem);

	if (!READ_ONCE(ctrl->uim_connected)) {
		ret = -ENODEV;
		goto out;
	}
	req->slot = slot_id;
	ret = qmi_txn_init(&ctrl->uim_qmi, &txn,
			   (struct qmi_elem_info *)uim_power_resp_ei, resp);
	if (ret < 0)
		goto out;
	ret = qmi_send_request(&ctrl->uim_qmi, NULL, &txn,
			       QMI_UIM_POWER_UP_REQ_V01,
			       UIM_POWER_UP_REQ_MAX_MSG_LEN,
			       (struct qmi_elem_info *)uim_power_up_req_ei,
			       req);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		goto out;
	}
	ret = qmi_txn_wait(&txn, 5 * HZ);
	if (ret >= 0 && resp->resp.result != QMI_RESULT_SUCCESS_V01)
		ret = -EIO;
out:
	up_read(&ctrl->req_rwsem);
	kref_put(&ctrl->ref, oem_qmi_ctrl_release);
	kfree(resp);
	kfree(req);
	return ret;
}
EXPORT_SYMBOL_GPL(uim_qmi_power_up_req);

int uim_qmi_power_down_req(u8 slot_id)
{
	struct uim_power_down_resp_v01 *resp;
	struct uim_power_down_req_v01 *req;
	struct oem_qmi_ctrl *ctrl;
	struct qmi_txn txn;
	int ret;

	if (slot_id != 1 && slot_id != 2)
		return -EINVAL;
	req = kzalloc(sizeof(*req), GFP_KERNEL);
	resp = kzalloc(sizeof(*resp), GFP_KERNEL);
	if (!req || !resp) {
		kfree(resp);
		kfree(req);
		return -ENOMEM;
	}

	ctrl = oem_qmi_ctrl_get();
	if (!ctrl) {
		kfree(resp);
		kfree(req);
		return -ENODEV;
	}
	down_read(&ctrl->req_rwsem);

	if (!READ_ONCE(ctrl->uim_connected)) {
		ret = -ENODEV;
		goto out;
	}
	req->slot = slot_id;
	ret = qmi_txn_init(&ctrl->uim_qmi, &txn,
			   (struct qmi_elem_info *)uim_power_resp_ei, resp);
	if (ret < 0)
		goto out;
	ret = qmi_send_request(&ctrl->uim_qmi, NULL, &txn,
			       QMI_UIM_POWER_DOWN_REQ_V01,
			       UIM_POWER_DOWN_REQ_MAX_MSG_LEN,
			       (struct qmi_elem_info *)uim_power_down_req_ei,
			       req);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		goto out;
	}
	ret = qmi_txn_wait(&txn, 5 * HZ);
	if (ret >= 0 && resp->resp.result != QMI_RESULT_SUCCESS_V01)
		ret = -EIO;
out:
	up_read(&ctrl->req_rwsem);
	kref_put(&ctrl->ref, oem_qmi_ctrl_release);
	kfree(resp);
	kfree(req);
	return ret;
}
EXPORT_SYMBOL_GPL(uim_qmi_power_down_req);

int oem_qmi_common_req(u32 cmd_type, const char *req_data, u32 req_len,
		       char *resp_data, u32 resp_len)
{
	struct qmi_oem_common_resp_v01 *resp;
	struct qmi_oem_common_req_v01 *req;
	struct oem_qmi_ctrl *ctrl;
	struct qmi_txn txn;
	u32 copy_len;
	int ret;

	if (!resp_data || !resp_len)
		return -EINVAL;
	if (req_len > OEM_COMMON_REQ_MAX_LEN_V01)
		return -E2BIG;

	req = kzalloc(sizeof(*req), GFP_KERNEL);
	resp = kzalloc(sizeof(*resp), GFP_KERNEL);
	if (!req || !resp) {
		kfree(resp);
		kfree(req);
		return -ENOMEM;
	}

	ctrl = oem_qmi_ctrl_get();
	if (!ctrl) {
		kfree(resp);
		kfree(req);
		return -ENODEV;
	}
	down_read(&ctrl->req_rwsem);

	if (!READ_ONCE(ctrl->oem_connected)) {
		ret = -ENODEV;
		goto out;
	}
	req->oem_common_req.cmd_type = cmd_type;
	if (req_len && req_data) {
		req->oem_common_req.data_len = req_len;
		memcpy(req->oem_common_req.data, req_data, req_len);
	}
	ret = qmi_txn_init(&ctrl->oem_qmi, &txn,
			   (struct qmi_elem_info *)qmi_oem_common_resp_ei,
			   resp);
	if (ret < 0)
		goto out;
	ret = qmi_send_request(&ctrl->oem_qmi, NULL, &txn,
			       QMI_OEM_COMMON_REQ_V01,
			       QMI_OEM_COMMON_REQ_MAX_MSG_LEN,
			       (struct qmi_elem_info *)qmi_oem_common_req_ei,
			       req);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		goto out;
	}
	ret = qmi_txn_wait(&txn, 5 * HZ);
	if (ret < 0)
		goto out;
	if (resp->resp.result != QMI_RESULT_SUCCESS_V01 ||
	    !resp->oem_common_req_resp_valid) {
		ret = -EIO;
		goto out;
	}
	copy_len = min_t(u32, resp_len,
			 min_t(u32, resp->oem_common_req_resp.data_len,
			       OEM_COMMON_REQ_MAX_LEN_V01));
	memcpy(resp_data, resp->oem_common_req_resp.data, copy_len);
	ret = 0;
out:
	up_read(&ctrl->req_rwsem);
	kref_put(&ctrl->ref, oem_qmi_ctrl_release);
	kfree(resp);
	kfree(req);
	return ret;
}
EXPORT_SYMBOL_GPL(oem_qmi_common_req);

static int qmi_status_show(struct seq_file *m, void *v)
{
	struct oem_qmi_ctrl *ctrl = m->private;

	seq_printf(m, "oem_service=%u uim_service=%u\n",
		   READ_ONCE(ctrl->oem_connected) ? 1U : 0U,
		   READ_ONCE(ctrl->uim_connected) ? 1U : 0U);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(qmi_status);

static int uim_qmi_new_server(struct qmi_handle *qmi,
			      struct qmi_service *service)
{
	struct sockaddr_qrtr sq = { AF_QIPCRTR, service->node, service->port };
	struct oem_qmi_ctrl *ctrl = container_of(qmi, struct oem_qmi_ctrl,
						 uim_qmi);
	char name[32];
	int ret;

	ret = kernel_connect(qmi->sock, (struct sockaddr *)&sq, sizeof(sq), 0);
	if (ret < 0)
		return ret;

	WRITE_ONCE(ctrl->uim_connected, true);

	mutex_lock(&ctrl->dbg_lock);
	if (g_qmi_debug_dir) {
		debugfs_remove_recursive(ctrl->de_uim_dir);
		snprintf(name, sizeof(name), "uim:%u:%u",
			 sq.sq_node, sq.sq_port);
		ctrl->de_uim_dir = debugfs_create_dir(name, g_qmi_debug_dir);
		if (!IS_ERR_OR_NULL(ctrl->de_uim_dir))
			debugfs_create_file("status", 0400, ctrl->de_uim_dir,
					    ctrl, &qmi_status_fops);
		else
			ctrl->de_uim_dir = NULL;
	}
	mutex_unlock(&ctrl->dbg_lock);
	service->priv = ctrl;
	return 0;
}

static void uim_qmi_del_server(struct qmi_handle *qmi,
			       struct qmi_service *service)
{
	struct oem_qmi_ctrl *ctrl = service->priv;

	if (!ctrl)
		return;
	WRITE_ONCE(ctrl->uim_connected, false);

	mutex_lock(&ctrl->dbg_lock);
	debugfs_remove_recursive(ctrl->de_uim_dir);
	ctrl->de_uim_dir = NULL;
	mutex_unlock(&ctrl->dbg_lock);
}

static int oem_qmi_new_server(struct qmi_handle *qmi,
			      struct qmi_service *service)
{
	struct sockaddr_qrtr sq = { AF_QIPCRTR, service->node, service->port };
	struct oem_qmi_ctrl *ctrl = container_of(qmi, struct oem_qmi_ctrl,
						 oem_qmi);
	char name[32];
	int ret;

	ret = kernel_connect(qmi->sock, (struct sockaddr *)&sq, sizeof(sq), 0);
	if (ret < 0)
		return ret;

	WRITE_ONCE(ctrl->oem_connected, true);

	mutex_lock(&ctrl->dbg_lock);
	if (g_qmi_debug_dir) {
		debugfs_remove_recursive(ctrl->de_oem_dir);
		snprintf(name, sizeof(name), "oem:%u:%u",
			 sq.sq_node, sq.sq_port);
		ctrl->de_oem_dir = debugfs_create_dir(name, g_qmi_debug_dir);
		if (!IS_ERR_OR_NULL(ctrl->de_oem_dir))
			debugfs_create_file("status", 0400, ctrl->de_oem_dir,
					    ctrl, &qmi_status_fops);
		else
			ctrl->de_oem_dir = NULL;
	}
	mutex_unlock(&ctrl->dbg_lock);
	service->priv = ctrl;
	return 0;
}

static void oem_qmi_del_server(struct qmi_handle *qmi,
			       struct qmi_service *service)
{
	struct oem_qmi_ctrl *ctrl = service->priv;

	if (!ctrl)
		return;
	WRITE_ONCE(ctrl->oem_connected, false);

	mutex_lock(&ctrl->dbg_lock);
	debugfs_remove_recursive(ctrl->de_oem_dir);
	ctrl->de_oem_dir = NULL;
	mutex_unlock(&ctrl->dbg_lock);
}

static struct qmi_ops uim_lookup_ops = {
	.new_server = uim_qmi_new_server,
	.del_server = uim_qmi_del_server,
};

static struct qmi_ops oem_lookup_ops = {
	.new_server = oem_qmi_new_server,
	.del_server = oem_qmi_del_server,
};

static int oem_qmi_probe(struct platform_device *pdev)
{
	struct oem_qmi_ctrl *ctrl = platform_get_drvdata(pdev);
	int ret;

	if (!ctrl)
		return -EINVAL;

	ret = qmi_handle_init(&ctrl->uim_qmi,
			      max_t(size_t, sizeof(struct uim_power_up_req_v01), 64),
			      &uim_lookup_ops, NULL);
	if (ret == -EPROBE_DEFER)
		return -EPROBE_DEFER;
	if (!ret) {
		ctrl->uim_inited = true;
		ret = qmi_add_lookup(&ctrl->uim_qmi, UIM_QMI_SERVICE_ID,
				     UIM_QMI_SERVICE_VERSION, 0);
		if (ret)
			pr_info("oem_qmi: UIM lookup deferred (%d)\n", ret);
	}

	ret = qmi_handle_init(&ctrl->oem_qmi,
			      sizeof(struct qmi_oem_common_resp_v01),
			      &oem_lookup_ops, NULL);
	if (ret == -EPROBE_DEFER) {
		if (ctrl->uim_inited) {
			qmi_handle_release(&ctrl->uim_qmi);
			ctrl->uim_inited = false;
		}
		return -EPROBE_DEFER;
	}
	if (!ret) {
		ctrl->oem_inited = true;
		ret = qmi_add_lookup(&ctrl->oem_qmi, OEM_QMI_SERVICE_ID,
				     OEM_QMI_SERVICE_VERSION, 0);
		if (ret)
			pr_info("oem_qmi: OEM lookup deferred (%d)\n", ret);
	}

	if (g_qmi_debug_dir)
		debugfs_create_file("status", 0400, g_qmi_debug_dir, ctrl,
				    &qmi_status_fops);
	return 0;
}

static int oem_qmi_remove(struct platform_device *pdev)
{
	struct oem_qmi_ctrl *ctrl = platform_get_drvdata(pdev);

	if (!ctrl)
		return 0;
	WRITE_ONCE(ctrl->oem_connected, false);
	WRITE_ONCE(ctrl->uim_connected, false);

	down_write(&ctrl->req_rwsem);
	if (ctrl->oem_inited) {
		qmi_handle_release(&ctrl->oem_qmi);
		ctrl->oem_inited = false;
	}
	if (ctrl->uim_inited) {
		qmi_handle_release(&ctrl->uim_qmi);
		ctrl->uim_inited = false;
	}
	up_write(&ctrl->req_rwsem);

	mutex_lock(&ctrl->dbg_lock);
	debugfs_remove_recursive(ctrl->de_oem_dir);
	debugfs_remove_recursive(ctrl->de_uim_dir);
	ctrl->de_oem_dir = NULL;
	ctrl->de_uim_dir = NULL;
	mutex_unlock(&ctrl->dbg_lock);
	return 0;
}

static struct platform_driver oem_qmi_driver = {
	.probe = oem_qmi_probe,
	.remove = oem_qmi_remove,
	.driver = {
		.name = "oem_qmi_client",
	},
};

static int __init oem_qmi_init(void)
{
	struct platform_device *pdev;
	struct oem_qmi_ctrl *ctrl;
	int ret;

#ifdef CONFIG_DEBUG_FS
	g_qmi_debug_dir = debugfs_create_dir("oem_qmi", NULL);
	if (IS_ERR(g_qmi_debug_dir))
		g_qmi_debug_dir = NULL;
#endif
	ctrl = kzalloc(sizeof(*ctrl), GFP_KERNEL);
	if (!ctrl) {
		ret = -ENOMEM;
		goto err_dbg;
	}
	kref_init(&ctrl->ref);
	mutex_init(&ctrl->dbg_lock);
	init_rwsem(&ctrl->req_rwsem);

	ret = platform_driver_register(&oem_qmi_driver);
	if (ret)
		goto err_ctrl;

	pdev = platform_device_alloc("oem_qmi_client", PLATFORM_DEVID_AUTO);
	if (!pdev) {
		ret = -ENOMEM;
		goto err_drv;
	}
	ctrl->pdev = pdev;
	platform_set_drvdata(pdev, ctrl);

	mutex_lock(&g_ctrl_lock);
	g_ctrl = ctrl;
	mutex_unlock(&g_ctrl_lock);

	ret = platform_device_add(pdev);
	if (ret)
		goto err_dev;
	return 0;

err_dev:
	mutex_lock(&g_ctrl_lock);
	g_ctrl = NULL;
	mutex_unlock(&g_ctrl_lock);
	platform_device_put(pdev);
err_drv:
	platform_driver_unregister(&oem_qmi_driver);
err_ctrl:
	kref_put(&ctrl->ref, oem_qmi_ctrl_release);
err_dbg:
	debugfs_remove_recursive(g_qmi_debug_dir);
	g_qmi_debug_dir = NULL;
	return ret;
}

static void __exit oem_qmi_exit(void)
{
	struct oem_qmi_ctrl *ctrl;

	mutex_lock(&g_ctrl_lock);
	ctrl = g_ctrl;
	g_ctrl = NULL;
	mutex_unlock(&g_ctrl_lock);

	if (ctrl && ctrl->pdev) {
		platform_device_unregister(ctrl->pdev);
		ctrl->pdev = NULL;
	}
	platform_driver_unregister(&oem_qmi_driver);
	debugfs_remove_recursive(g_qmi_debug_dir);
	g_qmi_debug_dir = NULL;
	if (ctrl)
		kref_put(&ctrl->ref, oem_qmi_ctrl_release);
}

module_init(oem_qmi_init);
module_exit(oem_qmi_exit);
MODULE_SOFTDEP("pre: qrtr");
MODULE_DESCRIPTION("OPlus OEM QMI client bridge (deferred QRTR lookup)");
MODULE_LICENSE("GPL v2");
