// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2016-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/errno.h>
#include <linux/delay.h>
#include <linux/debugfs.h>
#include <linux/usb/audio.h>
#include <linux/usb/audio-v2.h>
#include <linux/uaccess.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/core.h>
#include <sound/asound.h>
#include <linux/usb.h>
#include <linux/init.h>
#include <linux/usb/hcd.h>
#include <linux/usb/xhci-sideband.h>
#include <linux/soc/qcom/qmi.h>
#include <linux/iommu.h>
#include <linux/dma-mapping.h>
#include <linux/dma-map-ops.h>
#include <linux/platform_device.h>
#include <linux/of_platform.h>
#include <linux/usb/audio-v3.h>
#include <linux/ipc_logging.h>

#include "usbaudio.h"
#include "card.h"
#include "endpoint.h"
#include "helper.h"
#include "pcm.h"
#include "power.h"
#include "usb_audio_qmi_v01.h"

#define BUS_INTERVAL_FULL_SPEED 1000 /* in us */
#define BUS_INTERVAL_HIGHSPEED_AND_ABOVE 125 /* in us */
#define MAX_BINTERVAL_ISOC_EP 16
#define DEV_RELEASE_WAIT_TIMEOUT 10000 /* in ms */

#define SND_PCM_CARD_NUM_MASK 0xffff0000
#define SND_PCM_DEV_NUM_MASK 0xff00
#define SND_PCM_STREAM_DIRECTION 0xff

#define PREPEND_SID_TO_IOVA(iova, sid) ((u64)(((u64)(iova)) | \
					(((u64)sid) << 32)))

/*  event ring iova base address */
#define IOVA_BASE 0x1000

#define IOVA_XFER_RING_BASE (IOVA_BASE + PAGE_SIZE * (SNDRV_CARDS + 1))
#define IOVA_XFER_BUF_BASE (IOVA_XFER_RING_BASE + PAGE_SIZE * SNDRV_CARDS * 32)
#define IOVA_XFER_RING_MAX (IOVA_XFER_BUF_BASE - PAGE_SIZE)
#define IOVA_XFER_BUF_MAX (0xfffff000 - PAGE_SIZE)

#define MAX_XFER_BUFF_LEN (24 * PAGE_SIZE)
#define EP_MASK 0x7F

struct iova_info {
	struct list_head list;
	unsigned long start_iova;
	size_t size;
	bool in_use;
};

/* a stream the DSP has */
struct intf_info {
	struct snd_usb_substream *subs;		/* NULL: unused entry */
	unsigned long data_xfer_ring_va;
	size_t data_xfer_ring_size;
	unsigned long sync_xfer_ring_va;
	size_t sync_xfer_ring_size;
	unsigned long xfer_buf_va;
	size_t xfer_buf_size;
	dma_addr_t xfer_buf_dma;
	u8 *xfer_buf;
	struct usb_host_endpoint *data_ep;
	struct usb_host_endpoint *sync_ep;
};

struct uaudio_dev {
	struct snd_usb_audio *chip;
	struct xhci_sideband *sb;
	unsigned int usb_core_id;

	/* number of streams the DSP has */
	atomic_t in_use;
	wait_queue_head_t disconnect_wq;

	/* one entry for each interface of the device */
	int num_intf;
	struct intf_info *info;
};

static struct uaudio_dev uadev[SNDRV_CARDS];

/* protects uadev[] and uaudio_qdev against the callbacks of USB and QMI */
static DEFINE_MUTEX(uaudio_mutex);

struct uaudio_qmi_dev {
	struct device *dev;
	u32 sid;
	u32 intr_num;
	struct iommu_domain *domain;

	/* list to keep track of available iova */
	struct list_head xfer_ring_list;
	size_t xfer_ring_iova_size;
	unsigned long curr_xfer_ring_iova;
	struct list_head xfer_buf_list;
	size_t xfer_buf_iova_size;
	unsigned long curr_xfer_buf_iova;
	/* indicate event ring mapped or not */
	bool er_mapped;
};

static struct uaudio_qmi_dev *uaudio_qdev;

struct uaudio_qmi_svc {
	struct qmi_handle *uaudio_svc_hdl;
	struct sockaddr_qrtr client_sq;
	bool client_connected;
	void *uaudio_ipc_log;
};

static struct uaudio_qmi_svc *uaudio_svc;
static void handle_uaudio_stream_req(struct qmi_handle *handle,
			struct sockaddr_qrtr *sq,
			struct qmi_txn *txn,
			const void *decoded_msg);

static struct qmi_msg_handler uaudio_stream_req_handlers = {
	.type = QMI_REQUEST,
	.msg_id = QMI_UAUDIO_STREAM_REQ_V01,
	.ei = qmi_uaudio_stream_req_msg_v01_ei,
	.decoded_size = sizeof(struct qmi_uaudio_stream_req_msg_v01),
	.fn = handle_uaudio_stream_req,
};

enum mem_type {
	MEM_EVENT_RING,
	MEM_XFER_RING,
	MEM_XFER_BUF,
};

enum usb_qmi_audio_format {
	USB_QMI_PCM_FORMAT_S8 = 0,
	USB_QMI_PCM_FORMAT_U8,
	USB_QMI_PCM_FORMAT_S16_LE,
	USB_QMI_PCM_FORMAT_S16_BE,
	USB_QMI_PCM_FORMAT_U16_LE,
	USB_QMI_PCM_FORMAT_U16_BE,
	USB_QMI_PCM_FORMAT_S24_LE,
	USB_QMI_PCM_FORMAT_S24_BE,
	USB_QMI_PCM_FORMAT_U24_LE,
	USB_QMI_PCM_FORMAT_U24_BE,
	USB_QMI_PCM_FORMAT_S24_3LE,
	USB_QMI_PCM_FORMAT_S24_3BE,
	USB_QMI_PCM_FORMAT_U24_3LE,
	USB_QMI_PCM_FORMAT_U24_3BE,
	USB_QMI_PCM_FORMAT_S32_LE,
	USB_QMI_PCM_FORMAT_S32_BE,
	USB_QMI_PCM_FORMAT_U32_LE,
	USB_QMI_PCM_FORMAT_U32_BE,
};

#define uaudio_print(level, fmt, ...) do { \
	if (uaudio_svc && uaudio_svc->uaudio_ipc_log) \
		ipc_log_string(uaudio_svc->uaudio_ipc_log, "%s%s: " fmt, "", __func__,\
				##__VA_ARGS__); \
	printk("%s%s: " fmt, level, __func__, ##__VA_ARGS__); \
	} while (0)

#ifdef CONFIG_DYNAMIC_DEBUG
#define uaudio_dbg(fmt, ...) do { \
	if (uaudio_svc && uaudio_svc->uaudio_ipc_log) \
		ipc_log_string(uaudio_svc->uaudio_ipc_log, "%s: " fmt, __func__,\
				##__VA_ARGS__); \
	dynamic_pr_debug("%s: " fmt, __func__, ##__VA_ARGS__); \
	} while (0)
#else
#define uaudio_dbg(fmt, ...) uaudio_print(KERN_DEBUG, fmt, ##__VA_ARGS__)
#endif

#define uaudio_info(fmt, ...) uaudio_print(KERN_INFO, fmt, ##__VA_ARGS__)
#define uaudio_err(fmt, ...) uaudio_print(KERN_ERR, fmt, ##__VA_ARGS__)

#define NUM_LOG_PAGES		10

static void uaudio_iommu_unmap(enum mem_type mtype, unsigned long va,
	size_t iova_size, size_t mapped_iova_size);

static enum usb_audio_device_speed_enum_v01
get_speed_info(enum usb_device_speed udev_speed)
{
	switch (udev_speed) {
	case USB_SPEED_LOW:
		return USB_AUDIO_DEVICE_SPEED_LOW_V01;
	case USB_SPEED_FULL:
		return USB_AUDIO_DEVICE_SPEED_FULL_V01;
	case USB_SPEED_HIGH:
		return USB_AUDIO_DEVICE_SPEED_HIGH_V01;
	case USB_SPEED_SUPER:
		return USB_AUDIO_DEVICE_SPEED_SUPER_V01;
	case USB_SPEED_SUPER_PLUS:
		return USB_AUDIO_DEVICE_SPEED_SUPER_PLUS_V01;
	default:
		uaudio_err("udev speed %d\n", udev_speed);
		return USB_AUDIO_DEVICE_SPEED_INVALID_V01;
	}
}

static unsigned long uaudio_get_iova(unsigned long *curr_iova,
	size_t *curr_iova_size, struct list_head *head, size_t size)
{
	struct iova_info *info, *new_info = NULL;
	struct list_head *curr_head;
	unsigned long va = 0;
	size_t tmp_size = size;
	bool found = false;

	if (size % PAGE_SIZE) {
		uaudio_err("size %zu is not page size multiple\n", size);
		goto done;
	}

	if (size > *curr_iova_size) {
		uaudio_err("size %zu > curr size %zu\n", size, *curr_iova_size);
		goto done;
	}
	if (*curr_iova_size == 0) {
		uaudio_err("iova mapping is full\n");
		goto done;
	}

	list_for_each_entry(info, head, list) {
		/* exact size iova_info */
		if (!info->in_use && info->size == size) {
			info->in_use = true;
			va = info->start_iova;
			*curr_iova_size -= size;
			found = true;
			uaudio_dbg("exact size: %zu found\n", size);
			goto done;
		} else if (!info->in_use && tmp_size >= info->size) {
			if (!new_info)
				new_info = info;
			uaudio_dbg("partial size: %zu found\n", info->size);
			tmp_size -= info->size;
			if (tmp_size)
				continue;

			va = new_info->start_iova;
			for (curr_head = &new_info->list; curr_head !=
			&info->list; curr_head = curr_head->next) {
				new_info = list_entry(curr_head, struct
						iova_info, list);
				new_info->in_use = true;
			}
			info->in_use = true;
			*curr_iova_size -= size;
			found = true;
			goto done;
		} else {
			/* iova region in use */
			new_info = NULL;
			tmp_size = size;
		}
	}

	info = kzalloc(sizeof(struct iova_info), GFP_KERNEL);
	if (!info) {
		va = 0;
		goto done;
	}

	va = info->start_iova = *curr_iova;
	info->size = size;
	info->in_use = true;
	*curr_iova += size;
	*curr_iova_size -= size;
	found = true;
	list_add_tail(&info->list, head);

done:
	if (!found)
		uaudio_err("unable to find %zu size iova\n", size);
	else
		uaudio_dbg("va:0x%08lx curr_iova:0x%08lx curr_iova_size:%zu\n",
				va, *curr_iova, *curr_iova_size);

	return va;
}

static unsigned long uaudio_iommu_map(enum mem_type mtype, bool dma_coherent,
		phys_addr_t pa, size_t size, struct sg_table *sgt)
{
	unsigned long va_sg, va = 0;
	bool map = true;
	int i, ret;
	size_t sg_len, total_len = 0;
	struct scatterlist *sg;
	phys_addr_t pa_sg;
	int prot = IOMMU_READ | IOMMU_WRITE;

	if (dma_coherent)
		prot |= IOMMU_CACHE;

	switch (mtype) {
	case MEM_EVENT_RING:
		va = IOVA_BASE;
		/* er already mapped */
		if (uaudio_qdev->er_mapped)
			map = false;
		break;
	case MEM_XFER_RING:
		va = uaudio_get_iova(&uaudio_qdev->curr_xfer_ring_iova,
		&uaudio_qdev->xfer_ring_iova_size, &uaudio_qdev->xfer_ring_list,
		size);
		break;
	case MEM_XFER_BUF:
		va = uaudio_get_iova(&uaudio_qdev->curr_xfer_buf_iova,
		&uaudio_qdev->xfer_buf_iova_size, &uaudio_qdev->xfer_buf_list,
		size);
		break;
	default:
		uaudio_err("unknown mem type %d\n", mtype);
	}

	if (!va || !map)
		goto done;

	if (!sgt)
		goto skip_sgt_map;

	va_sg = va;
	for_each_sg(sgt->sgl, sg, sgt->nents, i) {
		sg_len = PAGE_ALIGN(sg->offset + sg->length);
		pa_sg = page_to_phys(sg_page(sg));
		ret = iommu_map(uaudio_qdev->domain, va_sg, pa_sg, sg_len,
						prot, GFP_KERNEL);
		if (ret) {
			uaudio_err("mapping failed ret%d\n", ret);
			uaudio_err("type:%d, pa:%pa iova:0x%08lx sg_len:%zu\n",
				mtype, &pa_sg, va_sg, sg_len);
			uaudio_iommu_unmap(MEM_XFER_BUF, va, size, total_len);
			va = 0;
			goto done;
		}
		uaudio_dbg("type:%d map pa:%pa to iova:0x%08lx len:%zu offset:%u\n",
				mtype, &pa_sg, va_sg, sg_len, sg->offset);
		va_sg += sg_len;
		total_len += sg_len;
	}

	if (size != total_len) {
		uaudio_err("iova size %zu != mapped iova size %zu\n", size,
				total_len);
		uaudio_iommu_unmap(MEM_XFER_BUF, va, size, total_len);
		va = 0;
	}
	return va;

skip_sgt_map:
	uaudio_dbg("type:%d map pa:%pa to iova:0x%08lx size:%zu\n", mtype, &pa,
			va, size);

	ret = iommu_map(uaudio_qdev->domain, va, pa, size, prot, GFP_KERNEL);
	if (ret) {
		uaudio_err("failed to map pa:%pa iova:0x%lx type:%d ret:%d\n",
				&pa, va, mtype, ret);
		uaudio_iommu_unmap(mtype, va, size, 0);
		va = 0;
	}
done:
	return va;
}

static void uaudio_put_iova(unsigned long va, size_t size, struct list_head
	*head, size_t *curr_iova_size)
{
	struct iova_info *info;
	size_t tmp_size = size;
	bool found = false;

	list_for_each_entry(info, head, list) {
		if (info->start_iova == va) {
			if (!info->in_use) {
				uaudio_err("va %lu is not in use\n", va);
				return;
			}
			found = true;
			info->in_use = false;
			if (info->size == size)
				goto done;
		}

		if (found && tmp_size >= info->size) {
			info->in_use = false;
			tmp_size -= info->size;
			if (!tmp_size)
				goto done;
		}
	}

	if (!found) {
		uaudio_err("unable to find the va %lu\n", va);
		return;
	}
done:
	*curr_iova_size += size;
	uaudio_dbg("curr_iova_size %zu\n", *curr_iova_size);
}

static void uaudio_iommu_unmap(enum mem_type mtype, unsigned long va,
	size_t iova_size, size_t mapped_iova_size)
{
	size_t umap_size;
	bool unmap = true;

	if (!va || !iova_size)
		return;

	switch (mtype) {
	case MEM_EVENT_RING:
		if (uaudio_qdev->er_mapped)
			uaudio_qdev->er_mapped = false;
		else
			unmap = false;
		break;

	case MEM_XFER_RING:
		uaudio_put_iova(va, iova_size, &uaudio_qdev->xfer_ring_list,
		&uaudio_qdev->xfer_ring_iova_size);
		break;
	case MEM_XFER_BUF:
		uaudio_put_iova(va, iova_size, &uaudio_qdev->xfer_buf_list,
		&uaudio_qdev->xfer_buf_iova_size);
		break;
	default:
		uaudio_err("unknown mem type %d\n", mtype);
		unmap = false;
	}

	if (!unmap || !mapped_iova_size)
		return;

	uaudio_dbg("type %d: unmap iova 0x%08lx size %zu\n", mtype, va,
			mapped_iova_size);

	umap_size = iommu_unmap(uaudio_qdev->domain, va, mapped_iova_size);
	if (umap_size != mapped_iova_size)
		uaudio_err("unmapped size %zu for iova 0x%08lx of mapped size %zu\n",
				umap_size, va, mapped_iova_size);
}

/* looks up alias, if any, for controller DT node and returns the index */
static int usb_get_controller_id(struct usb_device *udev)
{
	if (udev->bus->sysdev && udev->bus->sysdev->of_node)
		return of_alias_get_id(udev->bus->sysdev->of_node, "usb");

	return -ENODEV;
}

static void *find_csint_desc(unsigned char *descstart, int desclen, u8 dsubtype)
{
	u8 *p, *end, *next;

	p = descstart;
	end = p + desclen;
	while (p < end) {
		if (p[0] < 2)
			return NULL;
		next = p + p[0];
		if (next > end)
			return NULL;
		if (p[1] == USB_DT_CS_INTERFACE && p[2] == dsubtype)
			return p;
		p = next;
	}
	return NULL;
}

/**
 * uaudio_populate_uac_desc() - parse UAC parameters and populate QMI resp
 * @subs: usb substream
 * @resp: QMI response buffer
 *
 * Parses information specified within UAC descriptors which explain the
 * sample parameters that the device expects.  This information is populated
 * to the QMI response sent back to the audio DSP.
 *
 */
static int uaudio_populate_uac_desc(struct snd_usb_substream *subs,
				    struct qmi_uaudio_stream_resp_msg_v01 *resp)
{
	struct usb_host_interface *ctrl_intf = subs->stream->chip->ctrl_intf;
	struct usb_host_interface *alts;
	struct usb_interface_descriptor *altsd;
	struct usb_interface *iface;
	struct usb_interface_assoc_descriptor *assoc;
	struct uac_format_type_i_continuous_descriptor *fmt;
	struct uac_format_type_i_discrete_descriptor *fmt_v1;
	struct uac_format_type_i_ext_descriptor *fmt_v2;
	struct uac1_as_header_descriptor *as;
	void *hdr_ptr;
	int protocol;

	iface = usb_ifnum_to_if(subs->dev, subs->cur_audiofmt->iface);
	if (!iface) {
		dev_err(&subs->dev->dev, "interface # %d does not exist\n",
			subs->cur_audiofmt->iface);
		return -ENODEV;
	}

	assoc = iface->intf_assoc;
	alts = &iface->altsetting[subs->cur_audiofmt->altset_idx];
	altsd = get_iface_desc(alts);
	protocol = altsd->bInterfaceProtocol;

	/* get format type */
	if (protocol != UAC_VERSION_3) {
		fmt = find_csint_desc(alts->extra, alts->extralen,
				UAC_FORMAT_TYPE);
		if (!fmt) {
			uaudio_err("%u:%d : no UAC_FORMAT_TYPE desc\n",
					subs->cur_audiofmt->iface,
					subs->cur_audiofmt->altset_idx);
			return -ENODEV;
		}
	}

	if (!ctrl_intf) {
		uaudio_err("no audio control interface\n");
		return -ENODEV;
	}

	if (protocol != UAC_VERSION_3) {
		hdr_ptr = find_csint_desc(ctrl_intf->extra,
				ctrl_intf->extralen, UAC_HEADER);
		if (!hdr_ptr) {
			uaudio_err("no UAC_HEADER desc\n");
			return -ENODEV;
		}
	}

	if (protocol == UAC_VERSION_1) {
		struct uac1_ac_header_descriptor *uac1_hdr = hdr_ptr;

		as = find_csint_desc(alts->extra, alts->extralen,
			UAC_AS_GENERAL);
		if (!as) {
			uaudio_err("%u:%d : no UAC_AS_GENERAL desc\n",
					subs->cur_audiofmt->iface,
					subs->cur_audiofmt->altset_idx);
			return -ENODEV;
		}
		resp->data_path_delay = as->bDelay;
		resp->data_path_delay_valid = 1;
		fmt_v1 = (struct uac_format_type_i_discrete_descriptor *)fmt;
		resp->usb_audio_subslot_size = fmt_v1->bSubframeSize;
		resp->usb_audio_subslot_size_valid = 1;

		resp->usb_audio_spec_revision = le16_to_cpu(uac1_hdr->bcdADC);
		resp->usb_audio_spec_revision_valid = 1;
	} else if (protocol == UAC_VERSION_2) {
		struct uac2_ac_header_descriptor *uac2_hdr = hdr_ptr;

		fmt_v2 = (struct uac_format_type_i_ext_descriptor *)fmt;
		resp->usb_audio_subslot_size = fmt_v2->bSubslotSize;
		resp->usb_audio_subslot_size_valid = 1;

		resp->usb_audio_spec_revision = le16_to_cpu(uac2_hdr->bcdADC);
		resp->usb_audio_spec_revision_valid = 1;
	} else if (protocol == UAC_VERSION_3) {
		if (!assoc || assoc->bFunctionSubClass ==
					UAC3_FUNCTION_SUBCLASS_FULL_ADC_3_0) {
			uaudio_err("full adc is not supported\n");
			return -EINVAL;
		}

		switch (le16_to_cpu(get_endpoint(alts, 0)->wMaxPacketSize)) {
		case UAC3_BADD_EP_MAXPSIZE_SYNC_MONO_16:
		case UAC3_BADD_EP_MAXPSIZE_SYNC_STEREO_16:
		case UAC3_BADD_EP_MAXPSIZE_ASYNC_MONO_16:
		case UAC3_BADD_EP_MAXPSIZE_ASYNC_STEREO_16: {
			resp->usb_audio_subslot_size = 0x2;
			break;
		}

		case UAC3_BADD_EP_MAXPSIZE_SYNC_MONO_24:
		case UAC3_BADD_EP_MAXPSIZE_SYNC_STEREO_24:
		case UAC3_BADD_EP_MAXPSIZE_ASYNC_MONO_24:
		case UAC3_BADD_EP_MAXPSIZE_ASYNC_STEREO_24: {
			resp->usb_audio_subslot_size = 0x3;
			break;
		}

		default:
			uaudio_err("%d: %u: Invalid wMaxPacketSize\n",
					subs->cur_audiofmt->iface,
					subs->cur_audiofmt->altset_idx);
			return -EINVAL;
		}
		resp->usb_audio_subslot_size_valid = 1;
	} else {
		uaudio_err("unknown protocol version %x\n", protocol);
		return -ENODEV;
	}

	resp->slot_id = subs->dev->slot_id;
	resp->slot_id_valid = 1;

	memcpy(&resp->std_as_opr_intf_desc, &alts->desc, sizeof(alts->desc));
	resp->std_as_opr_intf_desc_valid = 1;

	return 0;
}

/* reserve an endpoint for the DSP and look up its transfer ring */
static int uaudio_get_xfer_ring(struct xhci_sideband *sb,
				struct usb_host_endpoint *ep,
				phys_addr_t *pa, u64 *dma)
{
	struct sg_table *sgt;
	int ret;

	ret = xhci_sideband_add_endpoint(sb, ep);
	if (ret < 0) {
		uaudio_err("ep 0x%x is not available, ret %d\n",
				ep->desc.bEndpointAddress, ret);
		return ret;
	}

	sgt = xhci_sideband_get_endpoint_buffer(sb, ep);
	if (!sgt) {
		uaudio_err("no transfer ring for ep 0x%x\n",
				ep->desc.bEndpointAddress);
		xhci_sideband_remove_endpoint(sb, ep);
		return -ENODEV;
	}

	*pa = page_to_phys(sg_page(sgt->sgl));
	*dma = sg_dma_address(sgt->sgl);
	sg_free_table(sgt);
	kfree(sgt);

	return 0;
}

/* the stream the DSP has on a substream, or an unused entry for NULL */
static struct intf_info *uaudio_find_info(struct uaudio_dev *dev,
				struct snd_usb_substream *subs)
{
	int i;

	for (i = 0; i < dev->num_intf; i++)
		if (dev->info[i].subs == subs)
			return &dev->info[i];

	return NULL;
}

static int prepare_qmi_response(struct uaudio_dev *dev,
		struct snd_usb_substream *subs,
		struct qmi_uaudio_stream_req_msg_v01 *req_msg,
		struct qmi_uaudio_stream_resp_msg_v01 *resp)
{
	struct usb_host_endpoint *data_ep, *sync_ep = NULL;
	struct intf_info *info;
	int ret;
	u8 *xfer_buf;
	u32 len, xfer_buf_len;
	unsigned long va, tr_data_va = 0, tr_sync_va = 0;
	phys_addr_t er_pa, tr_data_pa = 0, tr_sync_pa = 0;
	dma_addr_t xfer_buf_dma;
	struct sg_table *sgt;
	struct sg_table xfer_buf_sgt;
	bool dma_coherent, new_er;

	info = uaudio_find_info(dev, NULL);
	if (!info) {
		uaudio_err("all interfaces are in use\n");
		return -EBUSY;
	}

	xfer_buf_len = req_msg->xfer_buff_size;

	resp->speed_info = get_speed_info(subs->dev->speed);
	if (resp->speed_info == USB_AUDIO_DEVICE_SPEED_INVALID_V01)
		return -ENODEV;
	resp->speed_info_valid = 1;

	ret = uaudio_populate_uac_desc(subs, resp);
	if (ret < 0)
		return ret;

	data_ep = usb_pipe_endpoint(subs->dev, subs->data_endpoint->pipe);
	if (!data_ep) {
		uaudio_err("data ep # %d context is null\n",
				subs->data_endpoint->ep_num);
		return -ENODEV;
	}
	memcpy(&resp->std_as_data_ep_desc, &data_ep->desc,
			sizeof(data_ep->desc));
	resp->std_as_data_ep_desc_valid = 1;

	ret = uaudio_get_xfer_ring(dev->sb, data_ep, &tr_data_pa,
			&resp->xhci_mem_info.tr_data.pa);
	if (ret < 0)
		return ret;

	if (subs->sync_endpoint)
		sync_ep = usb_pipe_endpoint(subs->dev,
				subs->sync_endpoint->pipe);
	if (sync_ep) {
		memcpy(&resp->std_as_sync_ep_desc, &sync_ep->desc,
				sizeof(sync_ep->desc));
		resp->std_as_sync_ep_desc_valid = 1;

		ret = uaudio_get_xfer_ring(dev->sb, sync_ep, &tr_sync_pa,
				&resp->xhci_mem_info.tr_sync.pa);
		if (ret < 0)
			goto drop_data_ep;
	}

	resp->interrupter_num = uaudio_qdev->intr_num;
	resp->interrupter_num_valid = 1;
	resp->controller_num_valid = 0;
	ret = usb_get_controller_id(subs->dev);
	if (ret >= 0) {
		resp->controller_num = ret;
		resp->controller_num_valid = 1;
	}

	/* map xhci data structures PA memory to iova */
	dma_coherent = dev_is_dma_coherent(subs->dev->bus->sysdev);

	/* event ring, the streams of a device use the same one */
	ret = xhci_sideband_create_interrupter(dev->sb, 1, false, 0,
						uaudio_qdev->intr_num);
	if (ret < 0 && ret != -EBUSY) {
		uaudio_err("failed to set up interrupter %u, ret %d\n",
				uaudio_qdev->intr_num, ret);
		goto drop_sync_ep;
	}
	new_er = !ret;

	sgt = xhci_sideband_get_event_buffer(dev->sb);
	if (!sgt) {
		uaudio_err("failed to get event ring address\n");
		ret = -ENODEV;
		goto free_er;
	}

	er_pa = page_to_phys(sg_page(sgt->sgl));
	resp->xhci_mem_info.evt_ring.pa = sg_dma_address(sgt->sgl);
	sg_free_table(sgt);
	kfree(sgt);

	va = uaudio_iommu_map(MEM_EVENT_RING, dma_coherent, er_pa, PAGE_SIZE,
			NULL);
	if (!va) {
		ret = -ENOMEM;
		goto free_er;
	}

	resp->xhci_mem_info.evt_ring.va = PREPEND_SID_TO_IOVA(va,
						uaudio_qdev->sid);
	resp->xhci_mem_info.evt_ring.size = PAGE_SIZE;
	uaudio_qdev->er_mapped = true;

	/* data transfer ring */
	va = uaudio_iommu_map(MEM_XFER_RING, dma_coherent, tr_data_pa,
			PAGE_SIZE, NULL);
	if (!va) {
		ret = -ENOMEM;
		goto unmap_er;
	}

	tr_data_va = va;
	resp->xhci_mem_info.tr_data.va = PREPEND_SID_TO_IOVA(va,
						uaudio_qdev->sid);
	resp->xhci_mem_info.tr_data.size = PAGE_SIZE;

	/* sync transfer ring */
	if (sync_ep) {
		va = uaudio_iommu_map(MEM_XFER_RING, dma_coherent, tr_sync_pa,
				PAGE_SIZE, NULL);
		if (!va) {
			ret = -ENOMEM;
			goto unmap_data;
		}

		tr_sync_va = va;
		resp->xhci_mem_info.tr_sync.va = PREPEND_SID_TO_IOVA(va,
							uaudio_qdev->sid);
		resp->xhci_mem_info.tr_sync.size = PAGE_SIZE;
	}

	/* xfer buffer, multiple of 4K only */
	len = MAX_XFER_BUFF_LEN;
	if (xfer_buf_len <= MAX_XFER_BUFF_LEN)
		len = PAGE_ALIGN(xfer_buf_len ? xfer_buf_len : 1);
	else
		uaudio_err("req buf len %u > max buf len %u\n", xfer_buf_len,
				len);

	xfer_buf = usb_alloc_coherent(subs->dev, len, GFP_KERNEL,
			&xfer_buf_dma);
	if (!xfer_buf) {
		ret = -ENOMEM;
		goto unmap_sync;
	}

	ret = dma_get_sgtable(subs->dev->bus->sysdev, &xfer_buf_sgt, xfer_buf,
			xfer_buf_dma, len);
	if (ret < 0) {
		uaudio_err("failed to get pages of the xfer buf, ret %d\n",
				ret);
		goto free_xfer_buf;
	}

	va = uaudio_iommu_map(MEM_XFER_BUF, dma_coherent, 0, len,
			&xfer_buf_sgt);
	sg_free_table(&xfer_buf_sgt);
	if (!va) {
		ret = -ENOMEM;
		goto free_xfer_buf;
	}

	resp->xhci_mem_info.xfer_buff.pa = xfer_buf_dma;
	resp->xhci_mem_info.xfer_buff.size = len;

	resp->xhci_mem_info.xfer_buff.va = PREPEND_SID_TO_IOVA(va,
						uaudio_qdev->sid);

	resp->xhci_mem_info_valid = 1;

	dev->usb_core_id = resp->controller_num;

	/* needed to take the stream back */
	info->data_xfer_ring_va = tr_data_va;
	info->data_xfer_ring_size = PAGE_SIZE;
	info->sync_xfer_ring_va = tr_sync_va;
	info->sync_xfer_ring_size = PAGE_SIZE;
	info->xfer_buf_va = va;
	info->xfer_buf_dma = xfer_buf_dma;
	info->xfer_buf_size = len;
	info->xfer_buf = xfer_buf;
	info->data_ep = data_ep;
	info->sync_ep = sync_ep;
	info->subs = subs;
	atomic_inc(&dev->in_use);

	return 0;

free_xfer_buf:
	usb_free_coherent(subs->dev, len, xfer_buf, xfer_buf_dma);
unmap_sync:
	uaudio_iommu_unmap(MEM_XFER_RING, tr_sync_va, PAGE_SIZE, PAGE_SIZE);
unmap_data:
	uaudio_iommu_unmap(MEM_XFER_RING, tr_data_va, PAGE_SIZE, PAGE_SIZE);
unmap_er:
	if (new_er)
		uaudio_iommu_unmap(MEM_EVENT_RING, IOVA_BASE, PAGE_SIZE,
			PAGE_SIZE);
free_er:
	if (new_er)
		xhci_sideband_remove_interrupter(dev->sb);
drop_sync_ep:
	if (sync_ep)
		xhci_sideband_remove_endpoint(dev->sb, sync_ep);
drop_data_ep:
	xhci_sideband_remove_endpoint(dev->sb, data_ep);

	return ret;
}

static void disable_audio_stream(struct snd_usb_substream *subs)
{
	struct snd_usb_audio *chip = subs->stream->chip;

	snd_usb_offload_stop(subs);
	snd_usb_autosuspend(chip);
}

/* take a stream back from the DSP */
static void uaudio_stop_stream(struct uaudio_dev *dev, struct intf_info *info)
{
	struct snd_usb_substream *subs = info->subs;

	/* stops the endpoints, too */
	xhci_sideband_remove_endpoint(dev->sb, info->data_ep);
	if (info->sync_ep)
		xhci_sideband_remove_endpoint(dev->sb, info->sync_ep);

	/* the DSP loses its access before the memory is freed */
	uaudio_iommu_unmap(MEM_XFER_RING, info->data_xfer_ring_va,
		info->data_xfer_ring_size, info->data_xfer_ring_size);
	uaudio_iommu_unmap(MEM_XFER_RING, info->sync_xfer_ring_va,
		info->sync_xfer_ring_size, info->sync_xfer_ring_size);
	uaudio_iommu_unmap(MEM_XFER_BUF, info->xfer_buf_va,
		info->xfer_buf_size, info->xfer_buf_size);
	usb_free_coherent(subs->dev, info->xfer_buf_size, info->xfer_buf,
		info->xfer_buf_dma);
	memset(info, 0, sizeof(*info));

	disable_audio_stream(subs);

	if (atomic_dec_and_test(&dev->in_use)) {
		uaudio_iommu_unmap(MEM_EVENT_RING, IOVA_BASE, PAGE_SIZE,
			PAGE_SIZE);
		xhci_sideband_remove_interrupter(dev->sb);
		wake_up(&dev->disconnect_wq);
	}
}

static void uaudio_stop_all_streams(struct uaudio_dev *dev)
{
	int i;

	for (i = 0; i < dev->num_intf; i++)
		if (dev->info[i].subs)
			uaudio_stop_stream(dev, &dev->info[i]);
}

/*
 * Tells the DSP that the device goes away and waits until it has given back
 * its streams. Called with uaudio_mutex held, drops it while waiting.
 */
static void uaudio_send_disconnect_ind(struct uaudio_dev *dev)
{
	struct qmi_uaudio_stream_ind_msg_v01 disconnect_ind = {0};
	struct uaudio_qmi_svc *svc = uaudio_svc;
	struct sockaddr_qrtr sq;
	long ret;

	if (!atomic_read(&dev->in_use))
		return;

	uaudio_dbg("sending qmi indication disconnect\n");
	uaudio_dbg("sq->sq_family:%x sq->sq_node:%x sq->sq_port:%x\n",
			svc->client_sq.sq_family,
			svc->client_sq.sq_node, svc->client_sq.sq_port);
	disconnect_ind.dev_event = USB_AUDIO_DEV_DISCONNECT_V01;
	disconnect_ind.slot_id = dev->chip->dev->slot_id;
	disconnect_ind.controller_num = dev->usb_core_id;
	disconnect_ind.controller_num_valid = 1;
	sq = svc->client_sq;
	mutex_unlock(&uaudio_mutex);

	ret = qmi_send_indication(svc->uaudio_svc_hdl, &sq,
				  QMI_UAUDIO_STREAM_IND_V01,
				  QMI_UAUDIO_STREAM_IND_MSG_V01_MAX_MSG_LEN,
				  qmi_uaudio_stream_ind_msg_v01_ei,
				  &disconnect_ind);
	if (ret < 0)
		uaudio_err("qmi send failed with err: %ld\n", ret);

	ret = wait_event_interruptible_timeout(dev->disconnect_wq,
			!atomic_read(&dev->in_use),
			msecs_to_jiffies(DEV_RELEASE_WAIT_TIMEOUT));
	if (!ret)
		uaudio_err("timeout while waiting for dev_release\n");
	else if (ret < 0)
		uaudio_err("failed with ret %ld\n", ret);

	mutex_lock(&uaudio_mutex);
}

static unsigned int uaudio_ep_index_to_address(unsigned int ep_index)
{
	unsigned int ep_num = (ep_index + 1) / 2;
	unsigned int direction = (ep_index % 2) ? USB_DIR_OUT : USB_DIR_IN;

	return direction | ep_num;
}

/**
 * uaudio_sb_notifier() - xHCI sideband event handler
 * @intf: USB interface handle
 * @evt: xHCI sideband event type
 *
 * This callback is executed when the xHCI sideband encounters a sequence
 * that requires the sideband clients to take action.  An example, is when
 * xHCI frees the transfer ring, so the client has to ensure that the
 * offload path is halted.
 *
 */
static int uaudio_sb_notifier(struct usb_interface *intf,
				struct xhci_sideband_event *evt)
{
	struct snd_usb_audio *chip;
	struct uaudio_dev *dev;
	struct intf_info *info;
	unsigned int ep_addr;
	int i;

	if (!intf || !evt || evt->type != XHCI_SIDEBAND_XFER_RING_FREE)
		return 0;

	chip = usb_get_intfdata(intf);
	if (!chip)
		return 0;

	ep_addr = uaudio_ep_index_to_address(*(unsigned int *)evt->evt_data);

	guard(mutex)(&uaudio_mutex);
	dev = &uadev[chip->card->number];
	if (dev->chip != chip)
		return 0;

	for (i = 0; i < dev->num_intf; i++) {
		info = &dev->info[i];
		if (!info->subs)
			continue;
		if (info->data_ep->desc.bEndpointAddress == ep_addr ||
		    (info->sync_ep &&
		     info->sync_ep->desc.bEndpointAddress == ep_addr)) {
			uaudio_send_disconnect_ind(dev);
			break;
		}
	}

	return 0;
}

static void uaudio_connect(struct snd_usb_audio *chip)
{
	struct uaudio_dev *dev;
	struct usb_interface *intf;

	if (chip->card->number >= SNDRV_CARDS) {
		uaudio_err("Invalid card number\n");
		return;
	}

	guard(mutex)(&uaudio_mutex);
	dev = &uadev[chip->card->number];

	/* called for each audio function of the device */
	if (dev->chip)
		return;

	dev->num_intf = chip->dev->config->desc.bNumInterfaces;
	dev->info = kcalloc(dev->num_intf, sizeof(*dev->info), GFP_KERNEL);
	if (!dev->info)
		goto err;

	intf = chip->intf[chip->num_interfaces - 1];
	dev->sb = xhci_sideband_register(intf, XHCI_SIDEBAND_VENDOR,
						 uaudio_sb_notifier);
	if (!dev->sb)
		goto free_info;

	dev->chip = chip;
	return;

free_info:
	kfree(dev->info);
	dev->info = NULL;
err:
	dev->num_intf = 0;
}

static void uaudio_disconnect(struct snd_usb_audio *chip)
{
	struct uaudio_dev *dev;

	if (chip->card->number >= SNDRV_CARDS) {
		uaudio_err("invalid card number\n");
		return;
	}

	guard(mutex)(&uaudio_mutex);
	dev = &uadev[chip->card->number];
	if (dev->chip != chip)
		return;

	uaudio_send_disconnect_ind(dev);

	/* only has something to do when the DSP did not answer */
	uaudio_stop_all_streams(dev);

	xhci_sideband_unregister(dev->sb);
	dev->sb = NULL;
	kfree(dev->info);
	dev->info = NULL;
	dev->num_intf = 0;
	dev->chip = NULL;
}

/* maps audio format received over QMI to asound.h based pcm format */
static snd_pcm_format_t map_pcm_format(enum usb_qmi_audio_format fmt_received)
{
	switch (fmt_received) {
	case USB_QMI_PCM_FORMAT_S8:
		return SNDRV_PCM_FORMAT_S8;
	case USB_QMI_PCM_FORMAT_U8:
		return SNDRV_PCM_FORMAT_U8;
	case USB_QMI_PCM_FORMAT_S16_LE:
		return SNDRV_PCM_FORMAT_S16_LE;
	case USB_QMI_PCM_FORMAT_S16_BE:
		return SNDRV_PCM_FORMAT_S16_BE;
	case USB_QMI_PCM_FORMAT_U16_LE:
		return SNDRV_PCM_FORMAT_U16_LE;
	case USB_QMI_PCM_FORMAT_U16_BE:
		return SNDRV_PCM_FORMAT_U16_BE;
	case USB_QMI_PCM_FORMAT_S24_LE:
		return SNDRV_PCM_FORMAT_S24_LE;
	case USB_QMI_PCM_FORMAT_S24_BE:
		return SNDRV_PCM_FORMAT_S24_BE;
	case USB_QMI_PCM_FORMAT_U24_LE:
		return SNDRV_PCM_FORMAT_U24_LE;
	case USB_QMI_PCM_FORMAT_U24_BE:
		return SNDRV_PCM_FORMAT_U24_BE;
	case USB_QMI_PCM_FORMAT_S24_3LE:
		return SNDRV_PCM_FORMAT_S24_3LE;
	case USB_QMI_PCM_FORMAT_S24_3BE:
		return SNDRV_PCM_FORMAT_S24_3BE;
	case USB_QMI_PCM_FORMAT_U24_3LE:
		return SNDRV_PCM_FORMAT_U24_3LE;
	case USB_QMI_PCM_FORMAT_U24_3BE:
		return SNDRV_PCM_FORMAT_U24_3BE;
	case USB_QMI_PCM_FORMAT_S32_LE:
		return SNDRV_PCM_FORMAT_S32_LE;
	case USB_QMI_PCM_FORMAT_S32_BE:
		return SNDRV_PCM_FORMAT_S32_BE;
	case USB_QMI_PCM_FORMAT_U32_LE:
		return SNDRV_PCM_FORMAT_U32_LE;
	case USB_QMI_PCM_FORMAT_U32_BE:
		return SNDRV_PCM_FORMAT_U32_BE;
	default:
		/*
		 * We expect the caller to do input validation so we should
		 * never hit this. But we do have to return a proper
		 * snd_pcm_format_t value due to the __bitwise attribute; so
		 * just return the equivalent of 0 in case of bad input.
		 */
		return SNDRV_PCM_FORMAT_S8;
	}
}

static int get_data_interval_from_si(struct snd_usb_substream *subs,
	u32 service_interval)
{
	unsigned int bus_intval, bus_intval_mult, binterval;

	if (subs->dev->speed >= USB_SPEED_HIGH)
		bus_intval = BUS_INTERVAL_HIGHSPEED_AND_ABOVE;
	else
		bus_intval = BUS_INTERVAL_FULL_SPEED;

	if (service_interval % bus_intval)
		return -EINVAL;

	bus_intval_mult = service_interval / bus_intval;
	binterval = ffs(bus_intval_mult);
	if (!binterval || binterval > MAX_BINTERVAL_ISOC_EP)
		return -EINVAL;

	/* check if another bit is set then bail out */
	bus_intval_mult = bus_intval_mult >> binterval;
	if (bus_intval_mult)
		return -EINVAL;

	return (binterval - 1);
}

static struct snd_usb_substream *find_substream(u32 usb_token)
{
	unsigned int card_num = (usb_token & SND_PCM_CARD_NUM_MASK) >> 16;
	unsigned int pcm_idx = (usb_token & SND_PCM_DEV_NUM_MASK) >> 8;
	unsigned int direction = usb_token & SND_PCM_STREAM_DIRECTION;
	struct snd_usb_stream *as;
	struct snd_usb_audio *chip;

	if (card_num >= SNDRV_CARDS || direction > SNDRV_PCM_STREAM_CAPTURE)
		return NULL;

	chip = uadev[card_num].chip;
	if (!chip || atomic_read(&chip->shutdown))
		return NULL;

	list_for_each_entry(as, &chip->pcm_list, list)
		if (as->pcm_index == pcm_idx && as->pcm)
			return &as->substream[direction];

	return NULL;
}

static int enable_audio_stream(struct snd_usb_substream *subs,
				snd_pcm_format_t pcm_format,
				unsigned int channels, unsigned int cur_rate)
{
	struct snd_usb_audio *chip = subs->stream->chip;
	struct snd_pcm_hw_params params;
	struct snd_mask *m;
	struct snd_interval *i;
	int ret;

	_snd_pcm_hw_params_any(&params);

	m = hw_param_mask(&params, SNDRV_PCM_HW_PARAM_FORMAT);
	snd_mask_leave(m, pcm_format);

	i = hw_param_interval(&params, SNDRV_PCM_HW_PARAM_CHANNELS);
	snd_interval_setinteger(i);
	i->min = i->max = channels;

	i = hw_param_interval(&params, SNDRV_PCM_HW_PARAM_RATE);
	snd_interval_setinteger(i);
	i->min = i->max = cur_rate;

	if (!chip->intf[0])
		return -ENODEV;

	pm_runtime_barrier(&chip->intf[0]->dev);
	ret = snd_usb_autoresume(chip);
	if (ret < 0)
		return ret;

	ret = snd_usb_offload_start(subs, &params);
	if (ret < 0) {
		snd_usb_autosuspend(chip);
		return ret;
	}

	uaudio_info("selected %s iface:%d altsetting:%d datainterval:%dus\n",
		subs->direction ? "capture" : "playback",
		subs->cur_audiofmt->iface, subs->cur_audiofmt->altsetting,
		(1 << subs->cur_audiofmt->datainterval) *
		(subs->dev->speed >= USB_SPEED_HIGH ?
		BUS_INTERVAL_HIGHSPEED_AND_ABOVE :
		BUS_INTERVAL_FULL_SPEED));

	return 0;
}

/*
 * The DSP names the USB card with the token that the audio HAL writes into the
 * USB_AUDIO_RX/TX dev_token controls when a headset is connected. A HAL that
 * leaves USB devices to the generic USB HAL does not do that, the token stays 0
 * and the DSP asks for card 0, the sound card of the phone. Use the connected
 * USB audio device then, if there is exactly one.
 */
static u32 uaudio_fixup_usb_token(u32 token)
{
	unsigned int card = (token & SND_PCM_CARD_NUM_MASK) >> 16;
	int i, found = -1;

	if (card < SNDRV_CARDS && uadev[card].chip)
		return token;

	for (i = 0; i < SNDRV_CARDS; i++) {
		if (!uadev[i].chip || atomic_read(&uadev[i].chip->shutdown))
			continue;
		if (found >= 0)
			return token;
		found = i;
	}

	if (found < 0)
		return token;

	uaudio_dbg("card %u is not a USB device, using card %d\n", card, found);
	return (token & ~SND_PCM_CARD_NUM_MASK) | ((u32)found << 16);
}

static int uaudio_start_stream(struct uaudio_dev *dev,
			struct snd_usb_substream *subs,
			struct qmi_uaudio_stream_req_msg_v01 *req_msg,
			struct qmi_uaudio_stream_resp_msg_v01 *resp)
{
	int ret;

	if (!req_msg->audio_format_valid || !req_msg->bit_rate_valid ||
	    !req_msg->number_of_ch_valid || !req_msg->xfer_buff_size_valid) {
		uaudio_err("invalid request msg\n");
		return -EINVAL;
	}

	if (req_msg->audio_format > USB_QMI_PCM_FORMAT_U32_BE) {
		uaudio_err("unsupported pcm format received %d\n",
				req_msg->audio_format);
		return -EINVAL;
	}

	if (req_msg->service_interval_valid) {
		ret = get_data_interval_from_si(subs,
						req_msg->service_interval);
		if (ret < 0) {
			uaudio_err("invalid service interval %u\n",
					req_msg->service_interval);
			return ret;
		}
	}

	ret = enable_audio_stream(subs, map_pcm_format(req_msg->audio_format),
				req_msg->number_of_ch, req_msg->bit_rate);
	if (ret) {
		uaudio_err("enable_audio_stream failed %d\n", ret);
		return ret;
	}

	ret = prepare_qmi_response(dev, subs, req_msg, resp);
	if (ret) {
		uaudio_err("prepare_qmi_response failed %d\n", ret);
		disable_audio_stream(subs);
	}

	return ret;
}

static void handle_uaudio_stream_req(struct qmi_handle *handle,
			struct sockaddr_qrtr *sq,
			struct qmi_txn *txn,
			const void *decoded_msg)
{
	struct qmi_uaudio_stream_req_msg_v01 *req_msg;
	struct qmi_uaudio_stream_resp_msg_v01 resp = {{0}, 0};
	struct uaudio_qmi_svc *svc = uaudio_svc;
	struct snd_usb_substream *subs;
	struct uaudio_dev *dev;
	struct intf_info *info;
	ktime_t t_request_recvd = ktime_get();
	u32 token;
	int ret = 0;

	guard(mutex)(&uaudio_mutex);

	if (!svc->client_connected) {
		svc->client_sq = *sq;
		svc->client_connected = true;
	}

	req_msg = (struct qmi_uaudio_stream_req_msg_v01 *)decoded_msg;
	token = uaudio_fixup_usb_token(req_msg->usb_token);

	uaudio_info("card#:%d dev#:%d dir:%d en:%d fmt:%d rate:%d #ch:%d\n",
			(token & SND_PCM_CARD_NUM_MASK) >> 16,
			(token & SND_PCM_DEV_NUM_MASK) >> 8,
			token & SND_PCM_STREAM_DIRECTION, req_msg->enable,
			req_msg->audio_format, req_msg->bit_rate,
			req_msg->number_of_ch);

	subs = find_substream(token);
	if (!subs) {
		uaudio_err("no substream for token 0x%x\n", token);
		ret = -ENODEV;
		goto response;
	}

	/* also when the DSP starts a stream again without a stop before */
	dev = &uadev[(token & SND_PCM_CARD_NUM_MASK) >> 16];
	info = uaudio_find_info(dev, subs);
	if (info)
		uaudio_stop_stream(dev, info);

	if (req_msg->enable)
		ret = uaudio_start_stream(dev, subs, req_msg, &resp);

response:
	resp.usb_token = req_msg->usb_token;
	resp.usb_token_valid = 1;
	resp.internal_status = ret;
	resp.internal_status_valid = 1;
	resp.status = ret ? USB_AUDIO_STREAM_REQ_FAILURE_V01 : ret;
	resp.status_valid = 1;
	ret = qmi_send_response(svc->uaudio_svc_hdl, sq, txn,
			QMI_UAUDIO_STREAM_RESP_V01,
			QMI_UAUDIO_STREAM_RESP_MSG_V01_MAX_MSG_LEN,
			qmi_uaudio_stream_resp_msg_v01_ei, &resp);

	uaudio_dbg("ret %d: qmi response latency %lld ms\n", ret,
		ktime_to_ms(ktime_sub(ktime_get(), t_request_recvd)));
}

/* the DSP is gone, take back everything it had */
static void uaudio_qmi_disconnect(struct uaudio_qmi_svc *svc)
{
	int i;

	for (i = 0; i < SNDRV_CARDS; i++)
		uaudio_stop_all_streams(&uadev[i]);

	memset(&svc->client_sq, 0, sizeof(svc->client_sq));
	svc->client_connected = false;
}

static void uaudio_qmi_bye_cb(struct qmi_handle *handle, unsigned int node)
{
	struct uaudio_qmi_svc *svc = uaudio_svc;

	if (!svc || svc->uaudio_svc_hdl != handle)
		return;

	guard(mutex)(&uaudio_mutex);
	if (svc->client_connected && svc->client_sq.sq_node == node) {
		uaudio_dbg("node: %d\n", node);
		uaudio_qmi_disconnect(svc);
	}
}

static void uaudio_qmi_svc_disconnect_cb(struct qmi_handle *handle,
				  unsigned int node, unsigned int port)
{
	struct uaudio_qmi_svc *svc = uaudio_svc;

	if (!svc || svc->uaudio_svc_hdl != handle)
		return;

	guard(mutex)(&uaudio_mutex);
	if (svc->client_connected && svc->client_sq.sq_node == node &&
			svc->client_sq.sq_port == port) {
		uaudio_dbg("client node:%x port:%x\n", node, port);
		uaudio_qmi_disconnect(svc);
	}
}

static struct qmi_ops uaudio_svc_ops_options = {
	.bye = uaudio_qmi_bye_cb,
	.del_client = uaudio_qmi_svc_disconnect_cb,
};

static int uaudio_qmi_svc_init(void);

static struct snd_usb_platform_ops offload_ops = {
	.connect_cb = uaudio_connect,
	.disconnect_cb = uaudio_disconnect,
};

static int uaudio_qmi_plat_probe(struct platform_device *pdev)
{
	int ret;
	struct device_node *node = pdev->dev.of_node;

	if (!uaudio_svc) {
		ret = uaudio_qmi_svc_init();
		if (ret)
			return ret;
	}

	uaudio_qdev = devm_kzalloc(&pdev->dev, sizeof(struct uaudio_qmi_dev),
		GFP_KERNEL);
	if (!uaudio_qdev)
		return -ENOMEM;

	uaudio_qdev->dev = &pdev->dev;

	ret = of_property_read_u32(node, "qcom,usb-audio-stream-id",
				&uaudio_qdev->sid);
	if (ret) {
		dev_err(&pdev->dev, "failed to read sid.\n");
		return -ENODEV;
	}

	ret = of_property_read_u32(node, "qcom,usb-audio-intr-num",
				&uaudio_qdev->intr_num);
	if (ret) {
		dev_err(&pdev->dev, "failed to read intr num.\n");
		return -ENODEV;
	}

	uaudio_qdev->domain = iommu_paging_domain_alloc(&pdev->dev);
	if (IS_ERR(uaudio_qdev->domain)) {
		dev_err(&pdev->dev, "failed to allocate iommu domain: %ld\n",
			PTR_ERR(uaudio_qdev->domain));
		return -ENODEV;
	}

	/* attach to external processor iommu */
	ret = iommu_attach_device(uaudio_qdev->domain, &pdev->dev);
	if (ret) {
		dev_err(&pdev->dev, "failed to attach device ret = %d\n", ret);
		goto free_domain;
	}

	/* initialize xfer ring and xfer buf iova list */
	INIT_LIST_HEAD(&uaudio_qdev->xfer_ring_list);
	uaudio_qdev->curr_xfer_ring_iova = IOVA_XFER_RING_BASE;
	uaudio_qdev->xfer_ring_iova_size =
			IOVA_XFER_RING_MAX - IOVA_XFER_RING_BASE;

	INIT_LIST_HEAD(&uaudio_qdev->xfer_buf_list);
	uaudio_qdev->curr_xfer_buf_iova = IOVA_XFER_BUF_BASE;
	uaudio_qdev->xfer_buf_iova_size =
		IOVA_XFER_BUF_MAX - IOVA_XFER_BUF_BASE;

	ret = snd_usb_register_platform_ops(&offload_ops);
	if (ret < 0)
		goto detach_device;

	/* devices that were connected before */
	snd_usb_rediscover_devices();

	return 0;

detach_device:
	iommu_detach_device(uaudio_qdev->domain, &pdev->dev);
free_domain:
	iommu_domain_free(uaudio_qdev->domain);
	return ret;
}

static void uaudio_qmi_plat_remove(struct platform_device *pdev)
{
	snd_usb_unregister_platform_ops();
	iommu_detach_device(uaudio_qdev->domain, &pdev->dev);
	iommu_domain_free(uaudio_qdev->domain);
	uaudio_qdev->domain = NULL;
}

static const struct of_device_id of_uaudio_matach[] = {
	{
		.compatible = "qcom,usb-audio-qmi-dev",
	},
	{ },
};
MODULE_DEVICE_TABLE(of, of_uaudio_matach);

static struct platform_driver uaudio_qmi_driver = {
	.probe		= uaudio_qmi_plat_probe,
	.remove		= uaudio_qmi_plat_remove,
	.driver		= {
		.name	= "uaudio-qmi",
		.of_match_table	= of_uaudio_matach,
	},
};

static int uaudio_qmi_svc_init(void)
{
	int ret;
	struct uaudio_qmi_svc *svc;

	svc = kzalloc(sizeof(struct uaudio_qmi_svc), GFP_KERNEL);
	if (!svc)
		return -ENOMEM;

	svc->uaudio_svc_hdl = kzalloc(sizeof(struct qmi_handle), GFP_KERNEL);
	if (!svc->uaudio_svc_hdl) {
		ret = -ENOMEM;
		goto free_svc;
	}

	ret = qmi_handle_init(svc->uaudio_svc_hdl,
				QMI_UAUDIO_STREAM_REQ_MSG_V01_MAX_MSG_LEN,
				&uaudio_svc_ops_options,
				&uaudio_stream_req_handlers);
	if (ret < 0) {
		pr_err("%s:Error registering uaudio svc %d\n", __func__, ret);
		goto free_svc_hdl;
	}

	uaudio_svc = svc;
	ret = qmi_add_server(svc->uaudio_svc_hdl, UAUDIO_STREAM_SERVICE_ID_V01,
					UAUDIO_STREAM_SERVICE_VERS_V01, 0);
	if (ret < 0) {
		pr_err("%s: failed to add uaudio svc server :%d\n",
							__func__, ret);
		goto release_uaudio_svs_hdl;
	}

	svc->uaudio_ipc_log = ipc_log_context_create(NUM_LOG_PAGES, "usb_audio",
			0);

	return 0;

release_uaudio_svs_hdl:
	qmi_handle_release(svc->uaudio_svc_hdl);
	uaudio_svc = NULL;
free_svc_hdl:
	kfree(svc->uaudio_svc_hdl);
free_svc:
	kfree(svc);
	return ret;
}

static void uaudio_qmi_svc_exit(void)
{
	struct uaudio_qmi_svc *svc = uaudio_svc;

	if (!svc)
		return;

	qmi_handle_release(svc->uaudio_svc_hdl);
	kfree(svc->uaudio_svc_hdl);
	ipc_log_context_destroy(svc->uaudio_ipc_log);
	kfree(svc);
	uaudio_svc = NULL;
}

static int __init uaudio_qmi_plat_init(void)
{
	int i;

	for (i = 0; i < SNDRV_CARDS; i++)
		init_waitqueue_head(&uadev[i].disconnect_wq);

	return platform_driver_register(&uaudio_qmi_driver);
}

static void __exit uaudio_qmi_plat_exit(void)
{
	platform_driver_unregister(&uaudio_qmi_driver);
	uaudio_qmi_svc_exit();
}

module_init(uaudio_qmi_plat_init);
module_exit(uaudio_qmi_plat_exit);

MODULE_DESCRIPTION("USB AUDIO QMI Service Driver");
MODULE_LICENSE("GPL");
