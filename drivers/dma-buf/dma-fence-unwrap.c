/*-
 * Copyright (c) 2026 Beckhoff Automation GmbH & Co. KG
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include <linux/dma-fence.h>
#include <linux/dma-fence-array.h>
#include <linux/dma-fence-chain.h>
#include <linux/dma-fence-unwrap.h>
#include <linux/slab.h>
#include <linux/export.h>

#include <sys/libkern.h>

static struct dma_fence *
__dma_fence_unwrap_array(struct dma_fence_unwrap *cursor)
{

	cursor->array = dma_fence_chain_contained(cursor->chain);
	cursor->index = 0;
	return dma_fence_array_first(cursor->array);
}

struct dma_fence *
dma_fence_unwrap_first(struct dma_fence *head,
    struct dma_fence_unwrap *cursor)
{

	cursor->chain = dma_fence_get(head);
	return __dma_fence_unwrap_array(cursor);
}

struct dma_fence *
dma_fence_unwrap_next(struct dma_fence_unwrap *cursor)
{
	struct dma_fence *tmp;

	++cursor->index;
	tmp = dma_fence_array_next(cursor->array, cursor->index);
	if (tmp)
		return tmp;

	cursor->chain = dma_fence_chain_walk(cursor->chain);
	return __dma_fence_unwrap_array(cursor);
}

/*
 * Order by context, and for one context the latest fence first, so that the
 * first fence seen for a context is the one that decides it.
 */
static int
fence_cmp(const void *_a, const void *_b)
{
	const struct dma_fence *a = *(struct dma_fence * const *)_a;
	const struct dma_fence *b = *(struct dma_fence * const *)_b;

	if (a->context != b->context)
		return (a->context < b->context ? -1 : 1);
	if (a->seqno == b->seqno)
		return (0);
	return (dma_fence_is_later(__DECONST(struct dma_fence *, b),
	    __DECONST(struct dma_fence *, a)) ? 1 : -1);
}

struct fence_set {
	struct dma_fence **v;
	unsigned int n;
	unsigned int cap;
};

static void
fence_set_release(struct fence_set *set)
{
	unsigned int i;

	for (i = 0; i < set->n; i++)
		dma_fence_put(set->v[i]);
	kfree(set->v);
	set->v = NULL;
	set->n = set->cap = 0;
}

/* Take a reference on f and keep it. */
static int
fence_set_add(struct fence_set *set, struct dma_fence *f)
{
	struct dma_fence **nv;
	unsigned int ncap;

	if (set->n == set->cap) {
		ncap = set->cap == 0 ? 8 : set->cap * 2;
		nv = kmalloc_array(ncap, sizeof(*nv), GFP_KERNEL);
		if (nv == NULL)
			return (-ENOMEM);
		if (set->n > 0)
			memcpy(nv, set->v, set->n * sizeof(*nv));
		kfree(set->v);
		set->v = nv;
		set->cap = ncap;
	}
	set->v[set->n++] = dma_fence_get(f);
	return (0);
}

/* Keep the first fence of each context (the latest one, after the sort). */
static void
fence_set_one_per_context(struct fence_set *set)
{
	unsigned int i, out;

	if (set->n < 2)
		return;
	qsort(set->v, set->n, sizeof(*set->v), fence_cmp);
	for (out = 1, i = 1; i < set->n; i++) {
		if (set->v[i]->context == set->v[out - 1]->context)
			dma_fence_put(set->v[i]);
		else
			set->v[out++] = set->v[i];
	}
	set->n = out;
}

struct dma_fence *
__dma_fence_unwrap_merge(unsigned int num_fences, struct dma_fence **fences,
    struct dma_fence_unwrap *iter)
{
	struct fence_set set = { NULL, 0, 0 };
	struct dma_fence_array *array;
	struct dma_fence *f, *res;
	ktime_t newest, t;
	unsigned int i;
	int err = 0;

	/*
	 * One pass only: a fence can signal while we look, and a second
	 * pass could then disagree with the first about how many there are.
	 */
	newest = ns_to_ktime(0);
	for (i = 0; i < num_fences; i++) {
		dma_fence_unwrap_for_each(f, &iter[i], fences[i]) {
			if (dma_fence_is_signaled(f)) {
				t = dma_fence_timestamp(f);
				if (ktime_after(t, newest))
					newest = t;
			} else if (err == 0) {
				err = fence_set_add(&set, f);
			}
		}
	}
	/* The walks are finished (they drop their references at the end). */
	if (err != 0) {
		fence_set_release(&set);
		return (NULL);
	}

	fence_set_one_per_context(&set);

	if (set.n == 0)
		return (dma_fence_allocate_private_stub(newest));
	if (set.n == 1) {
		res = set.v[0];
		kfree(set.v);
		return (res);
	}

	/* The array takes over the references and the vector. */
	array = dma_fence_array_create(set.n, set.v,
	    dma_fence_context_alloc(1), 1, false);
	if (array == NULL) {
		fence_set_release(&set);
		return (NULL);
	}
	return (&array->base);
}
