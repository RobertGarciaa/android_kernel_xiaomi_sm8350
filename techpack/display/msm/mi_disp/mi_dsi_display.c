// SPDX-License-Identifier: GPL-2.0-only
#include "mi_dsi_display.h"

int mi_get_disp_id(struct dsi_display *display)
{
	if (!strncmp(display->display_type, "primary", 7))
		return DSI_PRIMARY;
	return DSI_SECONDARY;
}
