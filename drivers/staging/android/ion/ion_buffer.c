// SPDX-License-Identifier: GPL-2.0
/*
 * ION Memory Allocator - buffer interface
 *
 * Copyright (c) 2019, Google, Inc.
 */

#include <linux/mm.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/dma-mapping.h>
#include <uapi/linux/msm_ion_ids.h>

#include "ion_private.h"

#if ION_STOCK_54_ABI
#include <linux/random.h>
#include <linux/siphash.h>

#define CREATE_TRACE_POINTS
#include "ion_trace.h"

/* Total allocated bytes across live ION buffers */
static atomic_long_t total_heap_bytes;
static siphash_key_t ion_trace_key;

void ion_buffer_stats_init(void)
{
	get_random_bytes(&ion_trace_key, sizeof(ion_trace_key));
}

/* 5.4 printed ptr_to_hashval(sg_table): a keyed 32-bit hash, not the address */
static unsigned int ion_buffer_trace_id(struct ion_buffer *buffer)
{
	return (unsigned int)siphash_1u64((u64)(uintptr_t)buffer->sg_table,
					  &ion_trace_key);
}

static void track_buffer_created(struct ion_buffer *buffer)
{
	long total = atomic_long_add_return(buffer->size, &total_heap_bytes);

	if (trace_ion_stat_enabled())
		trace_ion_stat(ion_buffer_trace_id(buffer), buffer->size, total);
}

static void track_buffer_destroyed(struct ion_buffer *buffer)
{
	long total = atomic_long_sub_return(buffer->size, &total_heap_bytes);

	if (trace_ion_stat_enabled())
		trace_ion_stat(ion_buffer_trace_id(buffer),
			       -(long)buffer->size, total);
}

u64 ion_get_total_heap_bytes(void)
{
	return atomic_long_read(&total_heap_bytes);
}
#else
static inline void track_buffer_created(struct ion_buffer *buffer) {}
static inline void track_buffer_destroyed(struct ion_buffer *buffer) {}
#endif

/* this function should only be called while dev->lock is held */
static struct ion_buffer *ion_buffer_create(struct ion_heap *heap,
					    struct ion_device *dev,
					    unsigned long len,
					    unsigned long flags)
{
	struct ion_buffer *buffer;
	int ret;

	buffer = kzalloc(sizeof(*buffer), GFP_KERNEL);
	if (!buffer)
		return ERR_PTR(-ENOMEM);

	buffer->heap = heap;
	buffer->flags = flags;
	buffer->size = len;

	ret = heap->ops->allocate(heap, buffer, len, flags);

	if (ret) {
		if (!(heap->flags & ION_HEAP_FLAG_DEFER_FREE))
			goto err2;

		ion_heap_freelist_drain(heap, 0);
		ret = heap->ops->allocate(heap, buffer, len, flags);
		if (ret)
			goto err2;
	}

	if (!buffer->sg_table) {
		WARN_ONCE(1, "This heap needs to set the sgtable");
		ret = -EINVAL;
		goto err1;
	}

	INIT_LIST_HEAD(&buffer->attachments);
	mutex_init(&buffer->lock);
	track_buffer_created(buffer);
	return buffer;

err1:
	heap->ops->free(buffer);
err2:
	kfree(buffer);
	return ERR_PTR(ret);
}

#ifdef CONFIG_HIGHMEM
static int ion_clear_pages(struct page **pages, int num, pgprot_t pgprot)
{
	void *addr;
	int i;

	if (pgprot_val(pgprot) == pgprot_val(PAGE_KERNEL)) {
		for (i = 0; i < num; i++)
			clear_page(page_address(pages[i]));
		return 0;
	}

	addr = vmap(pages, num, VM_MAP, pgprot);
	if (!addr)
		return -ENOMEM;
	memset(addr, 0, PAGE_SIZE * num);
	vunmap(addr);

	return 0;
}

static int ion_sglist_zero(struct scatterlist *sgl, unsigned int nents,
			   pgprot_t pgprot)
{
	int p = 0;
	int ret = 0;
	struct sg_page_iter piter;
	struct page *pages[32];

	for_each_sg_page(sgl, &piter, nents, 0) {
		pages[p++] = sg_page_iter_page(&piter);
		if (p == ARRAY_SIZE(pages)) {
			ret = ion_clear_pages(pages, p, pgprot);
			if (ret)
				return ret;
			p = 0;
		}
	}
	if (p)
		ret = ion_clear_pages(pages, p, pgprot);

	return ret;
}
#endif

struct ion_buffer *ion_buffer_alloc(struct ion_device *dev, size_t len,
				    unsigned int heap_id_mask,
				    unsigned int flags)
{
	struct ion_buffer *buffer = NULL;
	struct ion_heap *heap;
	char task_comm[TASK_COMM_LEN];

	if (!dev || !len) {
		return ERR_PTR(-EINVAL);
	}

	if (heap_id_mask & ION_HEAP_SYSTEM) {
		if (test_bit(__ffs(ION_SYSTEM_HEAP_ID), dev->heap_ids)) {
			heap_id_mask |= ION_SYSTEM_HEAP_ID;
		} else {
			get_task_comm(task_comm, current->group_leader);
			pr_warn_ratelimited("%s: Detected allocation from generic sys heap for task %s-%d\n",
					    __func__, task_comm, current->tgid);
		}
	}

	/*
	 * traverse the list of heaps available in this system in priority
	 * order.  If the heap type is supported by the client, and matches the
	 * request of the caller allocate from it.  Repeat until allocate has
	 * succeeded or all heaps have been tried
	 */
	len = PAGE_ALIGN(len);
	if (!len)
		return ERR_PTR(-EINVAL);

	down_read(&dev->lock);
	plist_for_each_entry(heap, &dev->heaps, node) {
		/* if the caller didn't specify this heap id */
		if (!(BIT(heap->id) & heap_id_mask))
			continue;
		buffer = ion_buffer_create(heap, dev, len, flags);
		if (!IS_ERR(buffer))
			break;
	}
	up_read(&dev->lock);

	if (!buffer)
		return ERR_PTR(-ENODEV);

	if (IS_ERR(buffer))
		return ERR_CAST(buffer);

	return buffer;
}

void ion_buffer_prep_noncached(struct ion_buffer *buffer)
{
	struct sg_table *table;

	if (WARN_ONCE(!buffer || !buffer->sg_table,
		      "%s needs a buffer and a sg_table", __func__) ||
	    buffer->flags & ION_FLAG_CACHED)
		return;

	table = buffer->sg_table;

	/* map + unmap both ways = clean and invalidate the buffer's lines, as arch_dma_prep_coherent() did */
	if (!dma_map_sgtable(ion_dma_dev, table, DMA_BIDIRECTIONAL, 0))
		dma_unmap_sgtable(ion_dma_dev, table, DMA_BIDIRECTIONAL, 0);
}
EXPORT_SYMBOL_GPL(ion_buffer_prep_noncached);

int ion_buffer_zero(struct ion_buffer *buffer)
{
	struct sg_table *table;
#ifdef CONFIG_HIGHMEM
	pgprot_t pgprot;
#else
	struct sg_page_iter piter;
#endif

	if (!buffer)
		return -EINVAL;

	table = buffer->sg_table;
#ifdef CONFIG_HIGHMEM
	if (buffer->flags & ION_FLAG_CACHED)
		pgprot = PAGE_KERNEL;
	else
		pgprot = pgprot_writecombine(PAGE_KERNEL);

	return ion_sglist_zero(table->sgl, table->nents, pgprot);
#else
	for_each_sgtable_page(table, &piter, 0)
		clear_page(page_address(sg_page_iter_page(&piter)));

	if (!(buffer->flags & ION_FLAG_CACHED))
		ion_buffer_prep_noncached(buffer);

	return 0;
#endif
}
EXPORT_SYMBOL_GPL(ion_buffer_zero);

void ion_buffer_release(struct ion_buffer *buffer)
{
	if (buffer->kmap_cnt > 0) {
		pr_warn_once("%s: buffer still mapped in the kernel\n",
			     __func__);
		ion_heap_unmap_kernel(buffer->heap, buffer);
	}
	buffer->heap->ops->free(buffer);

	kfree(buffer);
}

int ion_buffer_destroy(struct ion_device *dev, struct ion_buffer *buffer)
{
	struct ion_heap *heap;

	if (!dev || !buffer) {
		pr_warn("%s: invalid argument\n", __func__);
		return -EINVAL;
	}

	heap = buffer->heap;
	track_buffer_destroyed(buffer);

	if (heap->flags & ION_HEAP_FLAG_DEFER_FREE)
		ion_heap_freelist_add(heap, buffer);
	else
		ion_buffer_release(buffer);

	return 0;
}

void *ion_buffer_kmap_get(struct ion_buffer *buffer)
{
	void *vaddr;

	if (buffer->kmap_cnt) {
		if (buffer->kmap_cnt == INT_MAX)
			return ERR_PTR(-EOVERFLOW);

		buffer->kmap_cnt++;
		return buffer->vaddr;
	}
	vaddr = ion_heap_map_kernel(buffer->heap, buffer);
	if (WARN_ONCE(!vaddr,
		      "heap->ops->map_kernel should return ERR_PTR on error"))
		return ERR_PTR(-EINVAL);
	if (IS_ERR(vaddr))
		return vaddr;
	buffer->vaddr = vaddr;
	buffer->kmap_cnt++;
	return vaddr;
}

void ion_buffer_kmap_put(struct ion_buffer *buffer)
{
	buffer->kmap_cnt--;
	if (!buffer->kmap_cnt) {
		ion_heap_unmap_kernel(buffer->heap, buffer);
		buffer->vaddr = NULL;
	}
}
