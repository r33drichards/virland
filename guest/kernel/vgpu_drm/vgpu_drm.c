// SPDX-License-Identifier: GPL-2.0
/*
 * vgpu_drm.ko - Hypervisor-decoupled virtual GPU DRM Render Node driver.
 *
 * Supports two hypervisor-decoupled shared-memory backends:
 *   1. PCI ivshmem-plain (0x1af4:0x1110, BAR2) when available in QEMU.
 *   2. ACPI NVDIMM / Persistent Memory (-device nvdimm,memdev=vgpu_shm) for
 *      stock macOS UTM/QEMU builds where ivshmem-plain is not compiled in.
 *      (Can also be overridden via shm_phys= / shm_size= module parameters.)
 *
 * Exposes a standard DRM render-only node (/dev/dri/renderD*), manages Direct
 * SHM and Host GPU GEM objects, supports DRM PRIME dma-buf export/import, and
 * submits GPU commands to the lock-free SPSC command ring.
 */

#include <linux/module.h>
#include <linux/version.h>
#include <linux/pci.h>
#include <linux/platform_device.h>
#include <linux/ioport.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/atomic.h>
#include <linux/wait.h>
#include <linux/jiffies.h>
#include <linux/dma-buf.h>
#include <linux/iosys-map.h>

#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_mm.h>
#include <drm/drm_prime.h>

#include "../../../common/protocol.h"

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 13, 0)
MODULE_IMPORT_NS("DMA_BUF");
#else
MODULE_IMPORT_NS(DMA_BUF);
#endif

static bool map_wc;
module_param(map_wc, bool, 0444);
MODULE_PARM_DESC(map_wc, "Map shared memory as write-combining instead of Normal WB");

static unsigned long shm_phys;
module_param(shm_phys, ulong, 0444);
MODULE_PARM_DESC(shm_phys, "Optional manual physical base address of shared memory (nvdimm)");

static unsigned long shm_size;
module_param(shm_size, ulong, 0444);
MODULE_PARM_DESC(shm_size, "Optional manual size in bytes of shared memory (nvdimm)");

struct vgpu_drm_device {
	struct drm_device drm;
	struct pci_dev *pdev;

	resource_size_t shm_phys;
	resource_size_t shm_len;
	void *shm_base;
	bool is_wc;

	struct vgpu_shm_header *hdr;
	struct vgpu_cmd *cmd_ring;

	/* Direct Buffer Pool allocator */
	struct mutex pool_lock;
	struct drm_mm pool_mm;
	uint64_t pool_alloc_bytes;
	uint64_t pool_alloc_count;

	/* GPU command ring producer lock + doorbell waitqueue */
	struct mutex ring_lock;
	wait_queue_head_t doorbell_wq;
	atomic64_t doorbell_seq;
	atomic64_t next_resource_id;
	atomic64_t next_fence_id;
};

struct vgpu_gem_object {
	struct drm_gem_object base;
	uint32_t flags;
	uint64_t shm_offset;
	uint64_t host_resource_id;
	uint32_t width;
	uint32_t height;
	uint32_t format;
	uint32_t stride;

	struct drm_mm_node mm_node;
	bool has_mm_node;
};

static bool g_pci_probed;
static struct platform_device *g_plat_dev;
static struct vgpu_drm_device *g_plat_vdev;

static inline struct vgpu_drm_device *to_vgpu_dev(struct drm_device *drm)
{
	return container_of(drm, struct vgpu_drm_device, drm);
}

static inline struct vgpu_gem_object *to_vgpu_bo(struct drm_gem_object *obj)
{
	return container_of(obj, struct vgpu_gem_object, base);
}

/* ============================================================================
 * GPU Command Ring Submission (Lock-free SPSC producer side)
 * ============================================================================ */

static int vgpu_ring_enqueue(struct vgpu_drm_device *vdev,
			     const struct vgpu_cmd *in_cmd,
			     uint32_t submit_flags,
			     uint64_t *out_head,
			     uint64_t *out_fence)
{
	struct vgpu_shm_header *hdr = vdev->hdr;
	struct vgpu_cmd cmd = *in_cmd;
	uint64_t head, tail;
	uint32_t slot;
	int ret = 0;

	mutex_lock(&vdev->ring_lock);

	head = READ_ONCE(hdr->cmd_head);
	tail = READ_ONCE(hdr->cmd_tail);
	dma_rmb();

	if ((head - tail) >= VGPU_SHM_CMD_RING_CAPACITY) {
		ret = -EBUSY;
		goto out_unlock;
	}

	if ((submit_flags & VGPU_SUBMIT_ALLOC_FENCE) ||
	    ((cmd.flags & VGPU_CMD_FLAG_SIGNAL_FENCE) && cmd.fence_id == 0)) {
		cmd.fence_id = (uint64_t)atomic64_inc_return(&vdev->next_fence_id);
		cmd.flags |= VGPU_CMD_FLAG_SIGNAL_FENCE;
	}

	slot = (uint32_t)(head & VGPU_SHM_CMD_RING_MASK);
	memcpy(&vdev->cmd_ring[slot], &cmd, sizeof(cmd));

	/* Ensure command payload is globally visible before advancing cmd_head */
	dma_wmb();
	WRITE_ONCE(hdr->cmd_head, head + 1);
	if (cmd.fence_id != 0)
		WRITE_ONCE(hdr->last_submitted_fence, cmd.fence_id);
	dma_wmb();

	if (out_head)
		*out_head = head + 1;
	if (out_fence)
		*out_fence = cmd.fence_id;

	atomic64_inc(&vdev->doorbell_seq);
	wake_up_interruptible_all(&vdev->doorbell_wq);

out_unlock:
	mutex_unlock(&vdev->ring_lock);
	return ret;
}

/* ============================================================================
 * GEM Object Operations & PRIME dma-buf Support
 * ============================================================================ */

static const struct vm_operations_struct vgpu_gem_vm_ops = {
	.open  = drm_gem_vm_open,
	.close = drm_gem_vm_close,
};

static void vgpu_gem_free_object(struct drm_gem_object *obj)
{
	struct vgpu_drm_device *vdev = to_vgpu_dev(obj->dev);
	struct vgpu_gem_object *bo = to_vgpu_bo(obj);

	if (bo->has_mm_node) {
		mutex_lock(&vdev->pool_lock);
		drm_mm_remove_node(&bo->mm_node);
		if (vdev->pool_alloc_bytes >= bo->mm_node.size)
			vdev->pool_alloc_bytes -= bo->mm_node.size;
		if (vdev->pool_alloc_count > 0)
			vdev->pool_alloc_count--;
		if (vdev->hdr) {
			WRITE_ONCE(vdev->hdr->pool_alloc_bytes, vdev->pool_alloc_bytes);
			WRITE_ONCE(vdev->hdr->pool_alloc_count, vdev->pool_alloc_count);
		}
		mutex_unlock(&vdev->pool_lock);
		bo->has_mm_node = false;
	}

	if ((bo->flags & VGPU_BO_HOST_GPU) && bo->host_resource_id != 0 && vdev->hdr) {
		struct vgpu_cmd destroy_cmd = {
			.opcode = VGPU_CMD_DESTROY_RESOURCE,
			.host_resource_id = bo->host_resource_id,
		};
		vgpu_ring_enqueue(vdev, &destroy_cmd, 0, NULL, NULL);
	}

	drm_gem_object_release(obj);
	kfree(bo);
}

static int vgpu_gem_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma)
{
	struct vgpu_drm_device *vdev = to_vgpu_dev(obj->dev);
	struct vgpu_gem_object *bo = to_vgpu_bo(obj);
	unsigned long size = vma->vm_end - vma->vm_start;
	unsigned long pgoff = vma->vm_pgoff;
	unsigned long vma_node_start = drm_vma_node_start(&obj->vma_node);
	unsigned long pfn;
	int ret;

	if (!(bo->flags & VGPU_BO_DIRECT_SHM))
		return -EINVAL;

	if (vma_node_start != 0 && pgoff >= vma_node_start)
		pgoff -= vma_node_start;

	if (((u64)pgoff << PAGE_SHIFT) + size > obj->size)
		return -EINVAL;

	vm_flags_set(vma, VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP);
	vma->vm_ops = &vgpu_gem_vm_ops;

	if (vdev->is_wc)
		vma->vm_page_prot = pgprot_writecombine(vm_get_page_prot(vma->vm_flags));
	else
		vma->vm_page_prot = vm_get_page_prot(vma->vm_flags);

	pfn = (vdev->shm_phys + bo->shm_offset + ((resource_size_t)pgoff << PAGE_SHIFT)) >> PAGE_SHIFT;

	ret = remap_pfn_range(vma, vma->vm_start, pfn, size, vma->vm_page_prot);
	if (ret)
		return ret;

	return 0;
}

static int vgpu_gem_vmap(struct drm_gem_object *obj, struct iosys_map *map)
{
	struct vgpu_drm_device *vdev = to_vgpu_dev(obj->dev);
	struct vgpu_gem_object *bo = to_vgpu_bo(obj);

	if (!(bo->flags & VGPU_BO_DIRECT_SHM))
		return -EINVAL;

	if (vdev->is_wc)
		iosys_map_set_vaddr_iomem(map, (void __iomem *)((u8 *)vdev->shm_base + bo->shm_offset));
	else
		iosys_map_set_vaddr(map, (u8 *)vdev->shm_base + bo->shm_offset);
	return 0;
}

static void vgpu_gem_vunmap(struct drm_gem_object *obj, struct iosys_map *map)
{
	iosys_map_clear(map);
}

static const struct drm_gem_object_funcs vgpu_gem_object_funcs = {
	.free   = vgpu_gem_free_object,
	.mmap   = vgpu_gem_mmap,
	.vmap   = vgpu_gem_vmap,
	.vunmap = vgpu_gem_vunmap,
};

/* ============================================================================
 * DRM IOCTLs
 * ============================================================================ */

static int vgpu_ioctl_create_bo(struct drm_device *drm, void *data,
				struct drm_file *file_priv)
{
	struct vgpu_drm_device *vdev = to_vgpu_dev(drm);
	struct drm_vgpu_create_bo *args = data;
	struct vgpu_gem_object *bo;
	uint64_t aligned_size;
	int ret;

	if ((args->flags & (VGPU_BO_DIRECT_SHM | VGPU_BO_HOST_GPU)) == 0 ||
	    (args->flags & (VGPU_BO_DIRECT_SHM | VGPU_BO_HOST_GPU)) ==
		    (VGPU_BO_DIRECT_SHM | VGPU_BO_HOST_GPU))
		return -EINVAL;

	if (args->size == 0) {
		if (args->stride && args->height)
			args->size = (uint64_t)args->stride * args->height;
		else if (args->width && args->height)
			args->size = (uint64_t)args->width * args->height * 4ULL;
		else
			args->size = PAGE_SIZE;
	}

	aligned_size = ALIGN(args->size, VGPU_SHM_PAGE_ALIGN);
	if (aligned_size == 0)
		return -EINVAL;

	bo = kzalloc(sizeof(*bo), GFP_KERNEL);
	if (!bo)
		return -ENOMEM;

	bo->base.funcs = &vgpu_gem_object_funcs;
	bo->flags = args->flags;
	bo->width = args->width;
	bo->height = args->height;
	bo->format = args->format;
	bo->stride = args->stride ? args->stride : (args->width * 4U);

	drm_gem_private_object_init(drm, &bo->base, aligned_size);

	if (args->flags & VGPU_BO_DIRECT_SHM) {
		mutex_lock(&vdev->pool_lock);
		ret = drm_mm_insert_node_generic(&vdev->pool_mm,
						 &bo->mm_node,
						 aligned_size,
						 VGPU_SHM_PAGE_ALIGN,
						 0,
						 DRM_MM_INSERT_BEST);
		if (!ret) {
			bo->has_mm_node = true;
			bo->shm_offset = bo->mm_node.start;
			vdev->pool_alloc_bytes += bo->mm_node.size;
			vdev->pool_alloc_count++;
			WRITE_ONCE(vdev->hdr->pool_alloc_bytes, vdev->pool_alloc_bytes);
			WRITE_ONCE(vdev->hdr->pool_alloc_count, vdev->pool_alloc_count);
		}
		mutex_unlock(&vdev->pool_lock);
		if (ret)
			goto err_release;
	} else {
		if (args->host_resource_id != 0)
			bo->host_resource_id = args->host_resource_id;
		else
			bo->host_resource_id =
				(uint64_t)atomic64_inc_return(&vdev->next_resource_id);
	}

	ret = drm_gem_handle_create(file_priv, &bo->base, &args->handle);
	if (ret)
		goto err_release;

	args->size = aligned_size;
	args->shm_offset = bo->shm_offset;
	args->host_resource_id = bo->host_resource_id;
	args->stride = bo->stride;

	drm_gem_object_put(&bo->base);
	return 0;

err_release:
	drm_gem_object_put(&bo->base);
	return ret;
}

static int vgpu_ioctl_map_offset(struct drm_device *drm, void *data,
				 struct drm_file *file_priv)
{
	struct drm_vgpu_map_offset *args = data;
	struct drm_gem_object *obj;
	struct vgpu_gem_object *bo;
	int ret;

	obj = drm_gem_object_lookup(file_priv, args->handle);
	if (!obj)
		return -ENOENT;

	bo = to_vgpu_bo(obj);
	if (!(bo->flags & VGPU_BO_DIRECT_SHM)) {
		ret = -EINVAL;
		goto out_put;
	}

	ret = drm_gem_create_mmap_offset(obj);
	if (ret)
		goto out_put;

	args->offset = drm_vma_node_offset_addr(&obj->vma_node);

out_put:
	drm_gem_object_put(obj);
	return ret;
}

static int vgpu_ioctl_get_info(struct drm_device *drm, void *data,
			       struct drm_file *file_priv)
{
	struct drm_vgpu_get_info *args = data;
	struct drm_gem_object *obj;
	struct vgpu_gem_object *bo;

	obj = drm_gem_object_lookup(file_priv, args->handle);
	if (!obj)
		return -ENOENT;

	bo = to_vgpu_bo(obj);
	args->flags = bo->flags;
	args->size = obj->size;
	args->shm_offset = bo->shm_offset;
	args->host_resource_id = bo->host_resource_id;
	args->width = bo->width;
	args->height = bo->height;
	args->format = bo->format;
	args->stride = bo->stride;

	drm_gem_object_put(obj);
	return 0;
}

static int vgpu_ioctl_submit_cmd(struct drm_device *drm, void *data,
				 struct drm_file *file_priv)
{
	struct vgpu_drm_device *vdev = to_vgpu_dev(drm);
	struct drm_vgpu_submit_cmd *args = data;

	return vgpu_ring_enqueue(vdev, &args->cmd, args->submit_flags,
				 &args->new_head, &args->fence_id);
}

static int vgpu_ioctl_get_shm_info(struct drm_device *drm, void *data,
				   struct drm_file *file_priv)
{
	struct vgpu_drm_device *vdev = to_vgpu_dev(drm);
	struct drm_vgpu_get_shm_info *args = data;
	struct vgpu_shm_header *hdr = vdev->hdr;

	dma_rmb();
	args->total_size = hdr->total_size;
	args->pool_offset = hdr->pool_offset;
	args->pool_size = hdr->pool_size;
	args->cmd_head = READ_ONCE(hdr->cmd_head);
	args->cmd_tail = READ_ONCE(hdr->cmd_tail);
	args->last_completed_fence = READ_ONCE(hdr->last_completed_fence);
	args->doorbell_seq = (uint64_t)atomic64_read(&vdev->doorbell_seq);
	return 0;
}

static int vgpu_ioctl_wait_doorbell(struct drm_device *drm, void *data,
				    struct drm_file *file_priv)
{
	struct vgpu_drm_device *vdev = to_vgpu_dev(drm);
	struct drm_vgpu_wait_doorbell *args = data;
	uint64_t target = args->last_seen_seq;
	long ret;

	if (args->timeout_ms > 0) {
		ret = wait_event_interruptible_timeout(
			vdev->doorbell_wq,
			(uint64_t)atomic64_read(&vdev->doorbell_seq) > target,
			msecs_to_jiffies(args->timeout_ms));
		if (ret < 0)
			return (int)ret;
		args->timed_out = (ret == 0) ? 1U : 0U;
	} else {
		ret = wait_event_interruptible(
			vdev->doorbell_wq,
			(uint64_t)atomic64_read(&vdev->doorbell_seq) > target);
		if (ret < 0)
			return (int)ret;
		args->timed_out = 0U;
	}

	dma_rmb();
	args->last_seen_seq = (uint64_t)atomic64_read(&vdev->doorbell_seq);
	args->cmd_head = READ_ONCE(vdev->hdr->cmd_head);
	args->latest_fence = READ_ONCE(vdev->hdr->last_submitted_fence);
	return 0;
}

static const struct drm_ioctl_desc vgpu_drm_ioctls[] = {
	DRM_IOCTL_DEF_DRV(VGPU_CREATE_BO,     vgpu_ioctl_create_bo,     DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VGPU_MAP_OFFSET,    vgpu_ioctl_map_offset,    DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VGPU_GET_INFO,      vgpu_ioctl_get_info,      DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VGPU_SUBMIT_CMD,    vgpu_ioctl_submit_cmd,    DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VGPU_GET_SHM_INFO,  vgpu_ioctl_get_shm_info,  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VGPU_WAIT_DOORBELL, vgpu_ioctl_wait_doorbell, DRM_RENDER_ALLOW),
};

DEFINE_DRM_GEM_FOPS(vgpu_drm_fops);

static const struct drm_driver vgpu_drm_driver = {
	.driver_features    = DRIVER_GEM | DRIVER_RENDER,
	.fops               = &vgpu_drm_fops,
	.ioctls             = vgpu_drm_ioctls,
	.num_ioctls         = ARRAY_SIZE(vgpu_drm_ioctls),
	.prime_handle_to_fd = drm_gem_prime_handle_to_fd,
	.prime_fd_to_handle = drm_gem_prime_fd_to_handle,
	.gem_prime_import   = drm_gem_prime_import,
	.name               = VGPU_DRM_DRIVER_NAME,
	.desc               = "Hypervisor-decoupled Virtual GPU (ivshmem / nvdimm)",
	.major              = 1,
	.minor              = 0,
	.patchlevel         = 0,
};

/* ============================================================================
 * Shared Region Initialization & DRM Registration
 * ============================================================================ */

static void vgpu_init_shm_header(struct vgpu_drm_device *vdev)
{
	struct vgpu_shm_header *hdr = vdev->hdr;
	uint64_t pool_size;
	uint64_t prev_gen = 0;

	if (hdr->magic == VGPU_SHM_MAGIC && hdr->version == VGPU_SHM_VERSION)
		prev_gen = READ_ONCE(hdr->guest_generation);

	memset(hdr, 0, sizeof(*hdr));
	pool_size = (uint64_t)vdev->shm_len - VGPU_SHM_POOL_OFFSET;
	pool_size &= ~(VGPU_SHM_PAGE_ALIGN - 1ULL);

	hdr->version           = VGPU_SHM_VERSION;
	hdr->total_size        = (uint64_t)vdev->shm_len;
	hdr->cmd_ring_offset   = VGPU_SHM_CMD_RING_OFFSET;
	hdr->cmd_ring_size     = VGPU_SHM_CMD_RING_SIZE;
	hdr->cmd_ring_capacity = VGPU_SHM_CMD_RING_CAPACITY;
	hdr->cmd_slot_size     = VGPU_SHM_CMD_SLOT_SIZE;
	hdr->pool_offset       = VGPU_SHM_POOL_OFFSET;
	hdr->pool_size         = pool_size;
	hdr->pool_align        = VGPU_SHM_PAGE_ALIGN;
	hdr->guest_generation  = prev_gen + 1ULL;

	dma_wmb();
	WRITE_ONCE(hdr->magic, VGPU_SHM_MAGIC);
	WRITE_ONCE(hdr->flags, VGPU_SHM_FLAG_GUEST_READY);
	dma_wmb();
}

static int vgpu_register_shm_device(struct device *parent,
				    struct pci_dev *pdev,
				    const char *backend_name,
				    resource_size_t phys,
				    resource_size_t len,
				    struct vgpu_drm_device **out_vdev)
{
	struct vgpu_drm_device *vdev;
	uint64_t pool_size;
	int ret;

	if (len < (VGPU_SHM_POOL_OFFSET + VGPU_SHM_PAGE_ALIGN)) {
		dev_err(parent,
			"%s shared memory too small (%llu bytes, need > %llu)\n",
			backend_name,
			(unsigned long long)len,
			(unsigned long long)(VGPU_SHM_POOL_OFFSET + VGPU_SHM_PAGE_ALIGN));
		return -EINVAL;
	}

	vdev = devm_drm_dev_alloc(parent, &vgpu_drm_driver,
				  struct vgpu_drm_device, drm);
	if (IS_ERR(vdev))
		return PTR_ERR(vdev);

	vdev->pdev = pdev;
	vdev->shm_phys = phys;
	vdev->shm_len = len;
	mutex_init(&vdev->pool_lock);
	mutex_init(&vdev->ring_lock);
	init_waitqueue_head(&vdev->doorbell_wq);
	atomic64_set(&vdev->doorbell_seq, 0);
	atomic64_set(&vdev->next_resource_id, 0);
	atomic64_set(&vdev->next_fence_id, 0);

	if (!map_wc) {
		vdev->shm_base = devm_memremap(parent, phys, len, MEMREMAP_WB);
		vdev->is_wc = false;
	}
	if (!vdev->shm_base || IS_ERR(vdev->shm_base)) {
		vdev->shm_base = (__force void *)devm_ioremap_wc(parent, phys, len);
		vdev->is_wc = true;
	}
	if (!vdev->shm_base) {
		dev_err(parent, "failed to map %s shared memory\n", backend_name);
		return -ENOMEM;
	}

	vdev->hdr = (struct vgpu_shm_header *)((u8 *)vdev->shm_base + VGPU_SHM_HEADER_OFFSET);
	vdev->cmd_ring = (struct vgpu_cmd *)((u8 *)vdev->shm_base + VGPU_SHM_CMD_RING_OFFSET);

	vgpu_init_shm_header(vdev);

	pool_size = vdev->hdr->pool_size;
	drm_mm_init(&vdev->pool_mm, VGPU_SHM_POOL_OFFSET, pool_size);

	ret = drm_dev_register(&vdev->drm, 0);
	if (ret) {
		dev_err(parent, "drm_dev_register failed: %d\n", ret);
		drm_mm_takedown(&vdev->pool_mm);
		return ret;
	}

	dev_info(parent,
		 "vgpu_drm registered (%s): phys=0x%llx size=%llu MiB (%s), pool=%llu MiB, renderD%d\n",
		 backend_name,
		 (unsigned long long)phys,
		 (unsigned long long)(len >> 20),
		 vdev->is_wc ? "WC" : "WB",
		 (unsigned long long)(pool_size >> 20),
		 vdev->drm.render ? vdev->drm.render->index : -1);

	*out_vdev = vdev;
	return 0;
}

static void vgpu_unregister_shm_device(struct vgpu_drm_device *vdev)
{
	if (!vdev)
		return;
	drm_dev_unregister(&vdev->drm);
	drm_mm_takedown(&vdev->pool_mm);
}

/* ============================================================================
 * Backend 1: PCI ivshmem-plain (0x1af4:0x1110)
 * ============================================================================ */

static int vgpu_pci_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct vgpu_drm_device *vdev = NULL;
	resource_size_t bar2_phys, bar2_len;
	int ret;

	ret = pcim_enable_device(pdev);
	if (ret) {
		dev_err(&pdev->dev, "failed to enable PCI device: %d\n", ret);
		return ret;
	}

	ret = pci_request_region(pdev, 2, "vgpu_ivshmem_bar2");
	if (ret) {
		dev_err(&pdev->dev, "failed to request BAR2: %d\n", ret);
		return ret;
	}

	bar2_phys = pci_resource_start(pdev, 2);
	bar2_len = pci_resource_len(pdev, 2);

	ret = vgpu_register_shm_device(&pdev->dev, pdev, "ivshmem-plain",
				       bar2_phys, bar2_len, &vdev);
	if (ret) {
		pci_release_region(pdev, 2);
		return ret;
	}

	pci_set_drvdata(pdev, vdev);
	g_pci_probed = true;
	return 0;
}

static void vgpu_pci_remove(struct pci_dev *pdev)
{
	struct vgpu_drm_device *vdev = pci_get_drvdata(pdev);

	vgpu_unregister_shm_device(vdev);
	pci_release_region(pdev, 2);
	g_pci_probed = false;
	dev_info(&pdev->dev, "vgpu_drm unloaded (ivshmem-plain)\n");
}

static const struct pci_device_id vgpu_pci_ids[] = {
	{ PCI_DEVICE(VGPU_PCI_VENDOR_ID, VGPU_PCI_DEVICE_ID) },
	{ 0, }
};
MODULE_DEVICE_TABLE(pci, vgpu_pci_ids);

static struct pci_driver vgpu_pci_driver = {
	.name     = VGPU_DRM_DRIVER_NAME,
	.id_table = vgpu_pci_ids,
	.probe    = vgpu_pci_probe,
	.remove   = vgpu_pci_remove,
};

/* ============================================================================
 * Backend 2: ACPI NVDIMM / Persistent Memory (-device nvdimm,memdev=vgpu_shm)
 * ============================================================================ */

struct vgpu_pmem_find {
	resource_size_t start;
	resource_size_t len;
	bool found;
};

static int vgpu_pmem_walk_cb(struct resource *res, void *arg)
{
	struct vgpu_pmem_find *ctx = arg;
	resource_size_t sz = resource_size(res);

	if (sz >= (VGPU_SHM_POOL_OFFSET + VGPU_SHM_PAGE_ALIGN)) {
		ctx->start = res->start;
		ctx->len = sz;
		ctx->found = true;
		return 1; /* stop walking */
	}
	return 0;
}

static bool vgpu_find_nvdimm_region(resource_size_t *out_phys, resource_size_t *out_len)
{
	struct vgpu_pmem_find ctx = { 0 };

	if (shm_phys != 0 && shm_size != 0) {
		*out_phys = (resource_size_t)shm_phys;
		*out_len = (resource_size_t)shm_size;
		return true;
	}

	walk_iomem_res_desc(IORES_DESC_PERSISTENT_MEMORY, IORESOURCE_MEM,
			    0, -1, &ctx, vgpu_pmem_walk_cb);
	if (!ctx.found) {
		walk_iomem_res_desc(IORES_DESC_PERSISTENT_MEMORY_LEGACY, IORESOURCE_MEM,
				    0, -1, &ctx, vgpu_pmem_walk_cb);
	}
	if (ctx.found) {
		*out_phys = ctx.start;
		*out_len = ctx.len;
		return true;
	}
	return false;
}

static int __init vgpu_drm_init(void)
{
	resource_size_t phys = 0, len = 0;
	int ret;

	ret = pci_register_driver(&vgpu_pci_driver);
	if (ret)
		return ret;

	if (!g_pci_probed && vgpu_find_nvdimm_region(&phys, &len)) {
		g_plat_dev = platform_device_register_simple("vgpu_drm_nvdimm", -1, NULL, 0);
		if (IS_ERR(g_plat_dev)) {
			ret = PTR_ERR(g_plat_dev);
			g_plat_dev = NULL;
			pci_unregister_driver(&vgpu_pci_driver);
			return ret;
		}
		ret = vgpu_register_shm_device(&g_plat_dev->dev, NULL, "nvdimm",
					       phys, len, &g_plat_vdev);
		if (ret) {
			platform_device_unregister(g_plat_dev);
			g_plat_dev = NULL;
			pci_unregister_driver(&vgpu_pci_driver);
			return ret;
		}
	}

	return 0;
}

static void __exit vgpu_drm_exit(void)
{
	if (g_plat_vdev) {
		vgpu_unregister_shm_device(g_plat_vdev);
		g_plat_vdev = NULL;
	}
	if (g_plat_dev) {
		platform_device_unregister(g_plat_dev);
		g_plat_dev = NULL;
	}
	pci_unregister_driver(&vgpu_pci_driver);
}

module_init(vgpu_drm_init);
module_exit(vgpu_drm_exit);

MODULE_AUTHOR("vgpu-wayland");
MODULE_DESCRIPTION("Hypervisor-decoupled Virtual GPU DRM Render Driver (ivshmem / nvdimm)");
MODULE_LICENSE("GPL");
