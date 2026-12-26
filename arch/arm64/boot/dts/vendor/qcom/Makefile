# SPDX-License-Identifier: GPL-2.0

# The vendor DT is the 5.4 vendor DT built against the 5.4 dt-bindings in
# include/: the drivers here index clocks, interconnects etc. by those numbers.
# Base DTBs (go into vendor_boot) and the board overlays (go into dtbo).
# ABL picks the base by qcom,msm-id and the overlay by qcom,msm-id/board-id.
dtb-$(CONFIG_ARCH_QCOM) += \
	shima.dtb \
	renoir-sm7350-overlay.dtbo

DTC_FLAGS += -@
DTC_INCLUDE := $(src)/include
