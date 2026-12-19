/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_SOC_QCOM_IPQ_WIFI_H
#define _LINUX_SOC_QCOM_IPQ_WIFI_H

#include <linux/of.h>
#include <linux/sprintf.h>
#include <linux/string.h>

static inline bool ipq_wifi_node_available(struct device_node *node)
{
	struct device_node *parent;

	for (parent = of_node_get(node); parent;
	     parent = of_get_next_parent(parent)) {
		if (!of_device_is_available(parent)) {
			of_node_put(parent);
			return false;
		}
	}

	return true;
}

/*
 * Rank enabled slots, including those whose firmware has not started.
 * Different controllers can have identical leaf names (wifi@0,0). Compare
 * the complete OF paths, independent of probe order and PCI enumeration.
 */
static inline int ipq_wifi_pci_index(struct device_node *node, const char *compat)
{
	struct device_node *other;
	char path[128], candidate[128];
	int index = 0;

	if (!of_device_is_compatible(node, compat) || !ipq_wifi_node_available(node))
		return -ENODEV;
	if (snprintf(path, sizeof(path), "%pOF", node) >= sizeof(path))
		return -ENAMETOOLONG;

	for_each_compatible_node(other, NULL, compat) {
		if (other == node || !ipq_wifi_node_available(other))
			continue;
		if (snprintf(candidate, sizeof(candidate), "%pOF", other) >= sizeof(candidate)) {
			of_node_put(other);
			return -ENAMETOOLONG;
		}
		if (strcmp(candidate, path) < 0)
			index++;
	}

	return index;
}
#endif
