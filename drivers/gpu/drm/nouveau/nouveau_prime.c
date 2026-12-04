/*
 * Copyright 2011 Red Hat Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors: Dave Airlie
 */

#include <linux/dma-buf.h>
#include <drm/ttm/ttm_tt.h>

#include "nouveau_drv.h"
#include "nouveau_gem.h"

struct sg_table *nouveau_gem_prime_get_sg_table(struct drm_gem_object *obj)
{
	struct nouveau_bo *nvbo = nouveau_gem_object(obj);

	return drm_prime_pages_to_sg(obj->dev, nvbo->bo.ttm->pages,
				     nvbo->bo.ttm->num_pages);
}

struct drm_gem_object *nouveau_gem_prime_import_sg_table(struct drm_device *dev,
							 struct dma_buf_attachment *attach,
							 struct sg_table *sg)
{
	struct nouveau_drm *drm = nouveau_drm(dev);
	struct drm_gem_object *obj;
	struct nouveau_bo *nvbo;
	struct dma_resv *robj = attach->dmabuf->resv;
	u64 size = attach->dmabuf->size;
	int align = 0;
	int ret;

	dma_resv_lock(robj, NULL);
	nvbo = nouveau_bo_alloc(&drm->client, &size, &align,
				NOUVEAU_GEM_DOMAIN_GART, 0, 0, true);
	if (IS_ERR(nvbo)) {
		obj = ERR_CAST(nvbo);
		goto unlock;
	}

	nvbo->valid_domains = NOUVEAU_GEM_DOMAIN_GART;

	nvbo->bo.base.funcs = &nouveau_gem_object_funcs;

	/* Initialize the embedded gem-object. We return a single gem-reference
	 * to the caller, instead of a normal nouveau_bo ttm reference. */
	ret = drm_gem_object_init(dev, &nvbo->bo.base, size);
	if (ret) {
		drm_gem_object_release(&nvbo->bo.base);
		kfree(nvbo);
		obj = ERR_PTR(-ENOMEM);
		goto unlock;
	}

	ret = nouveau_bo_init(nvbo, size, align, NOUVEAU_GEM_DOMAIN_GART,
			      sg, robj);
	if (ret) {
		obj = ERR_PTR(ret);
		goto unlock;
	}

	obj = &nvbo->bo.base;

unlock:
	dma_resv_unlock(robj);
	return obj;
}

int nouveau_gem_prime_pin(struct drm_gem_object *obj)
{
	struct nouveau_bo *nvbo = nouveau_gem_object(obj);
	int ret;

	/* pin buffer into GTT */
	ret = nouveau_bo_pin_locked(nvbo, NOUVEAU_GEM_DOMAIN_GART, false);
	if (ret)
		ret = -EINVAL;

	return ret;
}

void nouveau_gem_prime_unpin(struct drm_gem_object *obj)
{
	struct nouveau_bo *nvbo = nouveau_gem_object(obj);

	nouveau_bo_unpin_locked(nvbo);
}

/*
 * Where the device does not see the CPU caches (Tegra), what an importer's
 * device or the GPU wrote into a buffer is only visible through a CPU mapping
 * of its dma-buf once the cache has been invalidated, and CPU writes reach the
 * devices once it has been cleaned. Users bracket their access with
 * DMA_BUF_IOCTL_SYNC; without these hooks that did nothing. Coherent buffers
 * and coherent platforms return early in the sync helpers.
 */
static int nouveau_gem_prime_begin_cpu_access(struct dma_buf *dma_buf,
					      enum dma_data_direction dir)
{
	struct drm_gem_object *obj = dma_buf->priv;

	if (dir != DMA_TO_DEVICE)
		nouveau_bo_sync_for_cpu(nouveau_gem_object(obj));
	return 0;
}

static int nouveau_gem_prime_end_cpu_access(struct dma_buf *dma_buf,
					    enum dma_data_direction dir)
{
	struct drm_gem_object *obj = dma_buf->priv;

	if (dir != DMA_FROM_DEVICE)
		nouveau_bo_sync_for_device(nouveau_gem_object(obj));
	return 0;
}

/* the DRM core's dma-buf operations, plus the two above */
static const struct dma_buf_ops nouveau_gem_prime_dmabuf_ops = {
	.attach = drm_gem_map_attach,
	.detach = drm_gem_map_detach,
	.map_dma_buf = drm_gem_map_dma_buf,
	.unmap_dma_buf = drm_gem_unmap_dma_buf,
	.release = drm_gem_dmabuf_release,
	.begin_cpu_access = nouveau_gem_prime_begin_cpu_access,
	.end_cpu_access = nouveau_gem_prime_end_cpu_access,
	.mmap = drm_gem_dmabuf_mmap,
	.vmap = drm_gem_dmabuf_vmap,
	.vunmap = drm_gem_dmabuf_vunmap,
};

/*
 * With operations of our own the core no longer recognises a dma-buf this
 * device exported: take the object behind it instead of wrapping its pages in
 * a second one.
 */
struct drm_gem_object *nouveau_gem_prime_import(struct drm_device *dev,
						struct dma_buf *dma_buf)
{
	if (dma_buf->ops == &nouveau_gem_prime_dmabuf_ops) {
		struct drm_gem_object *obj = dma_buf->priv;

		if (obj->dev == dev) {
			drm_gem_object_get(obj);
			return obj;
		}
	}

	return drm_gem_prime_import(dev, dma_buf);
}

struct dma_buf *nouveau_gem_prime_export(struct drm_gem_object *gobj,
					 int flags)
{
	struct nouveau_bo *nvbo = nouveau_gem_object(gobj);
	struct drm_device *dev = gobj->dev;
	struct dma_buf_export_info exp_info = {
		.exp_name = KBUILD_MODNAME,
		.owner = dev->driver->fops->owner,
		.ops = &nouveau_gem_prime_dmabuf_ops,
		.size = gobj->size,
		.flags = flags,
		.priv = gobj,
		.resv = gobj->resv,
	};
	struct ttm_operation_ctx ctx = {
		.interruptible = true,
		.no_wait_gpu = true,
		/* We opt to avoid OOM on system pages allocations */
		.gfp_retry_mayfail = true,
		.allow_res_evict = false,
	};
	int ret;

	if (nvbo->no_share)
		return ERR_PTR(-EPERM);

	ret = ttm_bo_setup_export(&nvbo->bo, &ctx);
	if (ret)
		return ERR_PTR(ret);

	return drm_gem_dmabuf_export(dev, &exp_info);
}
