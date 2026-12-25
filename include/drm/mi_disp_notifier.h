/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2019, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 */

#ifndef _MI_DRM_NOTIFIER_H_
#define _MI_DRM_NOTIFIER_H_

#include <linux/notifier.h>

#define MI_DISP_DPMS_EVENT             0x01
#define MI_DISP_DPMS_EARLY_EVENT       0x02
#define MI_DISP_FPS_CHANGE_EVENT       0xF628

enum {
	MI_DISP_DPMS_ON        = 0,
	MI_DISP_DPMS_LP1       = 1,
	MI_DISP_DPMS_LP2       = 2,
	MI_DISP_DPMS_STANDBY   = 3,
	MI_DISP_DPMS_SUSPEND   = 4,
	MI_DISP_DPMS_POWERDOWN = 5,
};

enum mi_disp_id {
	MI_DISPLAY_PRIMARY = 0,
	MI_DISPLAY_SECONDARY,
	MI_DISPLAY_MAX,
};

struct mi_disp_notifier {
	int disp_id;
	void *data;
};

#if IS_ENABLED(CONFIG_QTI_DISPLAY_LAHAINA)
int mi_disp_register_client(struct notifier_block *nb);
int mi_disp_unregister_client(struct notifier_block *nb);
int mi_disp_notifier_call_chain(unsigned long val, void *v);
#else
static inline int mi_disp_register_client(struct notifier_block *nb) { return 0; }
static inline int mi_disp_unregister_client(struct notifier_block *nb) { return 0; }
static inline int mi_disp_notifier_call_chain(unsigned long val, void *v) { return 0; }
#endif

#endif /* _MI_DRM_NOTIFIER_H_ */
