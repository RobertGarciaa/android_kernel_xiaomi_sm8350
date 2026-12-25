// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 */

#include <linux/export.h>
#include <linux/notifier.h>
#include <drm/mi_disp_notifier.h>

static BLOCKING_NOTIFIER_HEAD(mi_disp_notifier_list);

int mi_disp_register_client(struct notifier_block *nb)
{
	return blocking_notifier_chain_register(&mi_disp_notifier_list, nb);
}
EXPORT_SYMBOL(mi_disp_register_client);

int mi_disp_unregister_client(struct notifier_block *nb)
{
	return blocking_notifier_chain_unregister(&mi_disp_notifier_list, nb);
}
EXPORT_SYMBOL(mi_disp_unregister_client);

int mi_disp_notifier_call_chain(unsigned long val, void *v)
{
	return blocking_notifier_call_chain(&mi_disp_notifier_list, val, v);
}
EXPORT_SYMBOL(mi_disp_notifier_call_chain);
