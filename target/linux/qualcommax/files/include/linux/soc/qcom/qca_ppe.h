/* SPDX-License-Identifier: GPL-2.0-only */
/* What the qca-ppe DSA driver offers the host driver of the NSS firmware,
 * which shares the switch with it.
 */

#ifndef __LINUX_SOC_QCOM_QCA_PPE_H__
#define __LINUX_SOC_QCOM_QCA_PPE_H__

#include <linux/netdevice.h>

struct flow_cls_offload;

enum qca_ppe_fw_flow {
	QCA_PPE_FW_FLOW_NONE,
	QCA_PPE_FW_FLOW_CANDIDATE,
	QCA_PPE_FW_FLOW_INSTALLED,
};

int qca_ppe_fw_booted(struct net_device *conduit);
int qca_ppe_fw_ports_set(struct net_device *conduit);
int qca_ppe_fw_carrier_set(struct net_device *conduit,
			   enum qca_ppe_fw_flow (*takes)(struct flow_cls_offload *f));

#endif /* __LINUX_SOC_QCOM_QCA_PPE_H__ */
