# SPDX-License-Identifier: GPL-2.0
obj-m += tcp_elastic_fec.o

# Probe target kernel headers directly instead of relying solely on
# LINUX_VERSION_CODE, accurately supporting mainline Linux 4.19..7.0+,
# LTS stable backports (e.g. 6.6.90+ SKB_CLOCK_MONOTONIC), and
# BBRv3-patched trees (e.g. XanMod / CachyOS).
EFEC_INC := $(srctree)/include
ccflags-y += -DEFEC_KBUILD_PROBED=1

ifneq ($(shell grep -q 'SKB_CLOCK_MONOTONIC' $(EFEC_INC)/linux/skbuff.h 2>/dev/null && echo y),)
	ccflags-y += -DEFEC_HAS_SKB_CLOCK_MONO=1
else ifneq ($(shell grep -q 'skb_set_delivery_time' $(EFEC_INC)/linux/skbuff.h 2>/dev/null && echo y),)
	ccflags-y += -DEFEC_HAS_SKB_SET_DELIVERY_BOOL=1
endif

ifneq ($(shell grep -q 'cong_control.*u32 ack' $(EFEC_INC)/net/tcp.h 2>/dev/null && echo y),)
	ccflags-y += -DEFEC_HAS_CONG_CONTROL_4ARG=1
endif

ifneq ($(shell grep -qE '\*tso_segs[^_]' $(EFEC_INC)/net/tcp.h 2>/dev/null && echo y),)
	ccflags-y += -DEFEC_HAS_TSO_SEGS=1
endif

ifneq ($(shell grep -q 'tcp_tso_autosize' $(EFEC_INC)/net/tcp.h 2>/dev/null && echo y),)
	ccflags-y += -DEFEC_HAS_TCP_TSO_AUTOSIZE=1
endif

ifneq ($(shell grep -q 'delivered_ce;' $(EFEC_INC)/net/tcp.h 2>/dev/null && echo y),)
	ccflags-y += -DEFEC_HAS_RS_DELIVERED_CE=1
endif

ifneq ($(shell grep -q 'bbr_version' $(EFEC_INC)/uapi/linux/inet_diag.h 2>/dev/null && echo y),)
	ccflags-y += -DEFEC_HAS_BBR_INFO_V3=1
endif

ifneq ($(shell grep -q 'nf_reset_ct' $(EFEC_INC)/linux/skbuff.h 2>/dev/null && echo y),)
	ccflags-y += -DEFEC_HAS_NF_RESET_CT=1
endif

ifneq ($(shell grep -q 'sysfs_emit' $(EFEC_INC)/linux/sysfs.h 2>/dev/null && echo y),)
	ccflags-y += -DEFEC_HAS_SYSFS_EMIT=1
endif
