// SPDX-License-Identifier: GPL-2.0-only
/*
 * QTI CE device driver: buffer mapping interface.
 *
 * Copyright (c) 2010-2021, The Linux Foundation. All rights reserved.
 *
 * Reduced from the msm-5.4 qcedev driver. Userspace (libcpion, on behalf of
 * liboemcrypto) opens /dev/qce to have dma-bufs mapped in the SMMU context
 * banks of the crypto engine and passes the resulting addresses to its TA,
 * which programs the engine from the secure side. Only that part is kept: the
 * cipher and hash ioctls drove the engine from HLOS through the SPS BAM driver,
 * have no user on this platform, and return -ENOTTY.
 */

#define pr_fmt(fmt) "qcedev: %s: " fmt, __func__

#include <linux/compat.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/list.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/qcom-dma-mapping.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include <uapi/linux/msm_ion.h>
#include <uapi/linux/qcedev.h>

struct qcedev_context_bank {
	struct list_head list;
	struct device *dev;
	bool is_secure;
};

struct qcedev_mapping {
	struct list_head list;
	struct dma_buf *buf;
	struct dma_buf_attachment *attach;
	struct sg_table *table;
	dma_addr_t iova;
	size_t size;
	unsigned int users;
	int fd;
};

struct qcedev_handle {
	/* protects mappings */
	struct mutex lock;
	struct list_head mappings;
};

/* protects qcedev_context_banks; entries are never removed */
static DEFINE_MUTEX(qcedev_cb_lock);
static LIST_HEAD(qcedev_context_banks);

static struct device *qcedev_get_context_bank(bool is_secure)
{
	struct qcedev_context_bank *cb;
	struct device *dev = NULL;

	mutex_lock(&qcedev_cb_lock);
	list_for_each_entry(cb, &qcedev_context_banks, list) {
		if (cb->is_secure == is_secure) {
			dev = cb->dev;
			break;
		}
	}
	mutex_unlock(&qcedev_cb_lock);

	return dev;
}

static struct qcedev_mapping *qcedev_find_mapping(struct qcedev_handle *handle,
						  int fd)
{
	struct qcedev_mapping *map;

	list_for_each_entry(map, &handle->mappings, list) {
		if (map->fd == fd)
			return map;
	}

	return NULL;
}

static struct qcedev_mapping *qcedev_create_mapping(int fd, size_t size)
{
	struct qcedev_mapping *map;
	unsigned long flags = 0;
	struct device *dev;
	int rc;

	map = kzalloc(sizeof(*map), GFP_KERNEL);
	if (!map)
		return ERR_PTR(-ENOMEM);

	map->fd = fd;
	map->buf = dma_buf_get(fd);
	if (IS_ERR(map->buf)) {
		rc = PTR_ERR(map->buf);
		goto err_free;
	}

	rc = dma_buf_get_flags(map->buf, &flags);
	if (rc) {
		pr_err("failed to get buffer flags: %d\n", rc);
		goto err_put;
	}

	dev = qcedev_get_context_bank(flags & ION_FLAG_SECURE);
	if (!dev) {
		pr_err("no %ssecure context bank\n",
		       flags & ION_FLAG_SECURE ? "" : "non-");
		rc = -EIO;
		goto err_put;
	}

	map->attach = dma_buf_attach(map->buf, dev);
	if (IS_ERR(map->attach)) {
		rc = PTR_ERR(map->attach);
		pr_err("failed to attach dma-buf: %d\n", rc);
		goto err_put;
	}

	map->attach->dma_map_attrs |= DMA_ATTR_DELAYED_UNMAP;
	map->table = dma_buf_map_attachment_unlocked(map->attach,
						     DMA_BIDIRECTIONAL);
	if (IS_ERR(map->table)) {
		rc = PTR_ERR(map->table);
		pr_err("failed to map dma-buf: %d\n", rc);
		goto err_detach;
	}

	/* The TA is given a single address, so the IOVA must be contiguous */
	map->iova = sg_dma_address(map->table->sgl);
	map->size = sg_dma_len(map->table->sgl);
	if (map->size < size) {
		pr_err("mapped %zu bytes, need %zu\n", map->size, size);
		rc = -ENOMEM;
		goto err_unmap;
	}

	return map;

err_unmap:
	dma_buf_unmap_attachment_unlocked(map->attach, map->table,
					  DMA_BIDIRECTIONAL);
err_detach:
	dma_buf_detach(map->buf, map->attach);
err_put:
	dma_buf_put(map->buf);
err_free:
	kfree(map);
	return ERR_PTR(rc);
}

static void qcedev_destroy_mapping(struct qcedev_mapping *map)
{
	dma_buf_unmap_attachment_unlocked(map->attach, map->table,
					  DMA_BIDIRECTIONAL);
	dma_buf_detach(map->buf, map->attach);
	dma_buf_put(map->buf);
	kfree(map);
}

static int qcedev_map_fd(struct qcedev_handle *handle, int fd, u32 offset,
			 u32 size, __u64 *vaddr)
{
	struct qcedev_mapping *map;
	int rc = 0;

	if (fd < 0 || offset >= size)
		return -EINVAL;

	mutex_lock(&handle->lock);
	map = qcedev_find_mapping(handle, fd);
	if (!map) {
		map = qcedev_create_mapping(fd, size);
		if (IS_ERR(map)) {
			rc = PTR_ERR(map);
			goto unlock;
		}
		list_add_tail(&map->list, &handle->mappings);
	} else if (offset >= map->size) {
		pr_err("offset %u exceeds mapped size %zu\n", offset,
		       map->size);
		rc = -ERANGE;
		goto unlock;
	}

	map->users++;
	*vaddr = map->iova + offset;
unlock:
	mutex_unlock(&handle->lock);
	return rc;
}

static int qcedev_unmap_fd(struct qcedev_handle *handle, int fd)
{
	struct qcedev_mapping *map;
	int rc = 0;

	mutex_lock(&handle->lock);
	map = qcedev_find_mapping(handle, fd);
	if (!map) {
		pr_err("fd %d is not mapped\n", fd);
		rc = -EINVAL;
	} else if (!--map->users) {
		list_del(&map->list);
		qcedev_destroy_mapping(map);
	}
	mutex_unlock(&handle->lock);

	return rc;
}

static int qcedev_ioctl_map(struct qcedev_handle *handle, void __user *arg)
{
	struct qcedev_map_buf_req req;
	int i, rc = 0;

	if (copy_from_user(&req, arg, sizeof(req)))
		return -EFAULT;

	if (req.num_fds > ARRAY_SIZE(req.fd))
		return -EINVAL;

	for (i = 0; i < req.num_fds; i++) {
		rc = qcedev_map_fd(handle, req.fd[i], req.fd_offset[i],
				   req.fd_size[i], &req.buf_vaddr[i]);
		if (rc) {
			pr_err("failed to map fd %d: %d\n", req.fd[i], rc);
			goto unwind;
		}
	}

	if (copy_to_user(arg, &req, sizeof(req))) {
		rc = -EFAULT;
		goto unwind;
	}

	return 0;

unwind:
	while (--i >= 0)
		qcedev_unmap_fd(handle, req.fd[i]);
	return rc;
}

static int qcedev_ioctl_unmap(struct qcedev_handle *handle, void __user *arg)
{
	struct qcedev_unmap_buf_req req;
	int i, rc;

	if (copy_from_user(&req, arg, sizeof(req)))
		return -EFAULT;

	if (req.num_fds > ARRAY_SIZE(req.fd))
		return -EINVAL;

	for (i = 0; i < req.num_fds; i++) {
		rc = qcedev_unmap_fd(handle, req.fd[i]);
		if (rc)
			return rc;
	}

	return 0;
}

static long qcedev_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct qcedev_handle *handle = file->private_data;

	switch (cmd) {
	case QCEDEV_IOCTL_MAP_BUF_REQ:
		return qcedev_ioctl_map(handle, (void __user *)arg);
	case QCEDEV_IOCTL_UNMAP_BUF_REQ:
		return qcedev_ioctl_unmap(handle, (void __user *)arg);
	default:
		return -ENOTTY;
	}
}

static int qcedev_open(struct inode *inode, struct file *file)
{
	struct qcedev_handle *handle;

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;

	mutex_init(&handle->lock);
	INIT_LIST_HEAD(&handle->mappings);
	file->private_data = handle;

	return 0;
}

static int qcedev_release(struct inode *inode, struct file *file)
{
	struct qcedev_handle *handle = file->private_data;
	struct qcedev_mapping *map, *tmp;

	list_for_each_entry_safe(map, tmp, &handle->mappings, list)
		qcedev_destroy_mapping(map);
	kfree(handle);

	return 0;
}

static const struct file_operations qcedev_fops = {
	.owner = THIS_MODULE,
	.open = qcedev_open,
	.release = qcedev_release,
	.unlocked_ioctl = qcedev_ioctl,
	/* both requests have the same layout for 32-bit callers */
	.compat_ioctl = compat_ptr_ioctl,
};

static struct miscdevice qcedev_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "qce",
	.fops = &qcedev_fops,
};

static int qcedev_probe_context_bank(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct qcedev_context_bank *cb;

	cb = devm_kzalloc(dev, sizeof(*cb), GFP_KERNEL);
	if (!cb)
		return -ENOMEM;

	cb->dev = dev;
	cb->is_secure = of_property_read_bool(dev->of_node,
					      "qcom,secure-context-bank");

	/* Let the IOMMU layer merge a whole buffer into one segment */
	dma_set_max_seg_size(dev, UINT_MAX);
	dma_set_seg_boundary(dev, ULONG_MAX);

	mutex_lock(&qcedev_cb_lock);
	list_add_tail(&cb->list, &qcedev_context_banks);
	mutex_unlock(&qcedev_cb_lock);

	return 0;
}

static const struct of_device_id qcedev_match[] = {
	{ .compatible = "qcom,qcedev" },
	{ .compatible = "qcom,qcedev,context-bank" },
	{}
};

static int qcedev_probe(struct platform_device *pdev)
{
	int rc;

	if (of_device_is_compatible(pdev->dev.of_node,
				    "qcom,qcedev,context-bank"))
		return qcedev_probe_context_bank(pdev);

	rc = misc_register(&qcedev_misc);
	if (rc)
		return dev_err_probe(&pdev->dev, rc,
				     "failed to register /dev/qce\n");

	/* Clients cope with failing map requests, but not with a missing node */
	rc = of_platform_populate(pdev->dev.of_node, qcedev_match, NULL,
				  &pdev->dev);
	if (rc)
		dev_err(&pdev->dev, "failed to add context banks: %d\n", rc);

	return 0;
}

static struct platform_driver qcedev_driver = {
	.probe = qcedev_probe,
	.driver = {
		.name = "qce",
		.of_match_table = qcedev_match,
		/* open files hold mappings made through the context banks */
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(qcedev_driver);
