/*
 * CPQ (Custom Priority Queue) I/O scheduler, rewritten for the 4.4
 * single-queue elevator.
 *
 * Based on the blk-mq version of CPQ, Copyright (C) 2025 Rasenkai.
 * All state is protected by q->queue_lock, held by the block core.
 *
 * Not carried over: async depth limiting (needs blk-mq tags) and the
 * unused request hash and cpq_log tunable.
 */
#include <linux/kernel.h>
#include <linux/blkdev.h>
#include <linux/elevator.h>
#include <linux/bio.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/init.h>
#include <linux/rbtree.h>
#include <linux/ioprio.h>
#include <linux/iocontext.h>
#include <linux/jiffies.h>

enum { CPQ_PRIO_RT, CPQ_PRIO_BE, CPQ_PRIO_IDLE, CPQ_PRIO_LEVELS };
enum { CPQ_GROUP_FG, CPQ_GROUP_BG, CPQ_GROUPS };

static const int read_expire = HZ / 8;
static const int write_expire = 2 * HZ;
static const int writes_starved = 4;
static const int prio_aging_expire = 10 * HZ;
static const int fifo_batch = 8;

#define CPQ_FORE_TIMEOUT	(2 * HZ)
#define CPQ_BACK_TIMEOUT	(HZ / 8)
#define CPQ_SLICE_IDLE_MS	4
#define CPQ_IO_THRESHOLD_MS	3

struct cpq_queue {
	struct rb_root sort_list[2];
	struct list_head fifo_list[2];
	struct request *next_rq[2];
	unsigned long last_issue;
};

struct cpq_data {
	struct cpq_queue queue[CPQ_GROUPS][CPQ_PRIO_LEVELS];

	unsigned int batching;
	unsigned int starved;
	int last_dir;
	unsigned int active_group;
	unsigned long group_switch_time;
	unsigned long dir_switch_time;

	/* tunables, times in jiffies */
	int fifo_expire[2];
	int group_timeout[CPQ_GROUPS];
	int fifo_batch;
	int writes_starved;
	int front_merges;
	int prio_aging_expire;
	int slice_idle;
	int io_threshold;
};

struct cpq_rq {
	struct cpq_queue *cq;
	unsigned long issue_time;
};

#define RQ_CPQ(rq)	((struct cpq_rq *)(rq)->elv.priv[0])

static void cpq_remove_request(struct request_queue *q, struct request *rq)
{
	struct cpq_queue *cq = RQ_CPQ(rq)->cq;
	const int dir = rq_data_dir(rq);

	if (cq->next_rq[dir] == rq)
		cq->next_rq[dir] = elv_rb_latter_request(q, rq);

	rq_fifo_clear(rq);
	elv_rb_del(&cq->sort_list[dir], rq);
}

static void cpq_add_request(struct request_queue *q, struct request *rq)
{
	struct cpq_data *cd = q->elevator->elevator_data;
	struct cpq_rq *crq = RQ_CPQ(rq);
	const int dir = rq_data_dir(rq);

	crq->issue_time = jiffies;
	elv_rb_add(&crq->cq->sort_list[dir], rq);
	rq->fifo_time = jiffies + cd->fifo_expire[dir];
	list_add_tail(&rq->queuelist, &crq->cq->fifo_list[dir]);
}

static struct request *cpq_dispatch_from_queue(struct request_queue *q,
					       struct cpq_data *cd,
					       struct cpq_queue *cq,
					       unsigned long now)
{
	struct request *rq;
	int order[2], dir, k;

	/* keep following the sector order of a recently served queue */
	if (cd->io_threshold &&
	    time_before(now, cq->last_issue + cd->io_threshold) &&
	    cd->batching < cd->fifo_batch && cq->next_rq[cd->last_dir]) {
		dir = cd->last_dir;
		rq = cq->next_rq[dir];
		goto found;
	}

	/* reads first, unless writes have been starved for too long */
	if (!list_empty(&cq->fifo_list[WRITE]) &&
	    (list_empty(&cq->fifo_list[READ]) ||
	     (cd->starved >= cd->writes_starved &&
	      time_after_eq(now, cd->dir_switch_time + cd->slice_idle)))) {
		order[0] = WRITE;
		order[1] = READ;
	} else {
		order[0] = READ;
		order[1] = WRITE;
	}

	for (k = 0; k < 2; k++) {
		dir = order[k];
		if (list_empty(&cq->fifo_list[dir]))
			continue;

		rq = rq_entry_fifo(cq->fifo_list[dir].next);
		/* not expired: start a new batch at the lowest sector */
		if (time_before(now, rq->fifo_time))
			rq = rb_entry_rq(rb_first(&cq->sort_list[dir]));
		cd->batching = 0;
		goto found;
	}

	return NULL;

found:
	cq->next_rq[dir] = elv_rb_latter_request(q, rq);
	if (dir == WRITE)
		cd->starved = 0;
	else if (!list_empty(&cq->fifo_list[WRITE]))
		cd->starved++;
	if (dir != cd->last_dir)
		cd->dir_switch_time = now;
	cd->last_dir = dir;
	cq->last_issue = now;
	return rq;
}

/* BE and IDLE requests waiting too long bypass the priority order */
static struct request *cpq_aged_request(struct cpq_data *cd, unsigned long now)
{
	int i, j, dir;

	if (!cd->prio_aging_expire)
		return NULL;

	for (i = 0; i < CPQ_GROUPS; i++) {
		for (j = CPQ_PRIO_BE; j < CPQ_PRIO_LEVELS; j++) {
			for (dir = 0; dir < 2; dir++) {
				struct list_head *fifo = &cd->queue[i][j].fifo_list[dir];
				struct request *rq;

				if (list_empty(fifo))
					continue;
				rq = rq_entry_fifo(fifo->next);
				if (time_after_eq(now, RQ_CPQ(rq)->issue_time +
						  cd->prio_aging_expire))
					return rq;
			}
		}
	}

	return NULL;
}

static bool cpq_group_has_work(struct cpq_data *cd, int group)
{
	int j;

	for (j = 0; j < CPQ_PRIO_LEVELS; j++)
		if (!list_empty(&cd->queue[group][j].fifo_list[READ]) ||
		    !list_empty(&cd->queue[group][j].fifo_list[WRITE]))
			return true;

	return false;
}

static int cpq_dispatch(struct request_queue *q, int force)
{
	struct cpq_data *cd = q->elevator->elevator_data;
	unsigned long now = jiffies;
	unsigned int active = cd->active_group, group;
	struct request *rq;
	int gi, j;

	rq = cpq_aged_request(cd, now);
	if (rq)
		goto dispatch;

	group = active;
	if (time_after_eq(now, cd->group_switch_time +
			  cd->group_timeout[active]) &&
	    cpq_group_has_work(cd, !active))
		group = !active;

	for (gi = 0; gi < CPQ_GROUPS; gi++, group = !group) {
		for (j = 0; j < CPQ_PRIO_LEVELS; j++) {
			rq = cpq_dispatch_from_queue(q, cd, &cd->queue[group][j],
						     now);
			if (!rq)
				continue;
			if (group != cd->active_group) {
				cd->active_group = group;
				cd->group_switch_time = now;
			}
			goto dispatch;
		}
	}

	return 0;

dispatch:
	cd->batching++;
	cpq_remove_request(q, rq);
	elv_dispatch_add_tail(q, rq);
	return 1;
}

static int cpq_merge(struct request_queue *q, struct request **req,
		     struct bio *bio)
{
	struct cpq_data *cd = q->elevator->elevator_data;
	int i, j;

	if (!cd->front_merges)
		return ELEVATOR_NO_MERGE;

	for (i = 0; i < CPQ_GROUPS; i++) {
		for (j = 0; j < CPQ_PRIO_LEVELS; j++) {
			struct request *rq;

			rq = elv_rb_find(&cd->queue[i][j].sort_list[bio_data_dir(bio)],
					 bio_end_sector(bio));
			if (rq && elv_rq_merge_ok(rq, bio)) {
				*req = rq;
				return ELEVATOR_FRONT_MERGE;
			}
		}
	}

	return ELEVATOR_NO_MERGE;
}

static void cpq_merged_request(struct request_queue *q, struct request *rq,
			       int type)
{
	/* a front merge changes the start sector: reposition in the tree */
	if (type == ELEVATOR_FRONT_MERGE) {
		struct rb_root *root = &RQ_CPQ(rq)->cq->sort_list[rq_data_dir(rq)];

		elv_rb_del(root, rq);
		elv_rb_add(root, rq);
	}
}

static void cpq_merged_requests(struct request_queue *q, struct request *rq,
				struct request *next)
{
	cpq_remove_request(q, next);
}

static int cpq_set_request(struct request_queue *q, struct request *rq,
			   struct bio *bio, gfp_t gfp_mask)
{
	struct cpq_data *cd = q->elevator->elevator_data;
	struct io_context *ioc = current->io_context;
	int ioprio = bio ? bio_prio(bio) : 0;
	int group = CPQ_GROUP_FG, prio = CPQ_PRIO_BE;
	struct cpq_rq *crq;

	crq = kzalloc_node(sizeof(*crq), gfp_mask, q->node);
	if (!crq)
		return -ENOMEM;

	/* 4.4 does not copy the task's ionice value into the bio */
	if (!ioprio_valid(ioprio) && ioc)
		ioprio = ioc->ioprio;

	switch (IOPRIO_PRIO_CLASS(ioprio)) {
	case IOPRIO_CLASS_RT:
		prio = CPQ_PRIO_RT;
		break;
	case IOPRIO_CLASS_IDLE:
		prio = CPQ_PRIO_IDLE;
		group = CPQ_GROUP_BG;
		break;
	}

	crq->cq = &cd->queue[group][prio];
	rq->elv.priv[0] = crq;
	return 0;
}

static void cpq_put_request(struct request *rq)
{
	kfree(RQ_CPQ(rq));
	rq->elv.priv[0] = NULL;
}

static int cpq_init_queue(struct request_queue *q, struct elevator_type *e)
{
	struct cpq_data *cd;
	struct elevator_queue *eq;
	int i, j, dir;

	eq = elevator_alloc(q, e);
	if (!eq)
		return -ENOMEM;

	cd = kzalloc_node(sizeof(*cd), GFP_KERNEL, q->node);
	if (!cd) {
		kobject_put(&eq->kobj);
		return -ENOMEM;
	}
	eq->elevator_data = cd;

	for (i = 0; i < CPQ_GROUPS; i++) {
		for (j = 0; j < CPQ_PRIO_LEVELS; j++) {
			struct cpq_queue *cq = &cd->queue[i][j];

			for (dir = 0; dir < 2; dir++) {
				cq->sort_list[dir] = RB_ROOT;
				INIT_LIST_HEAD(&cq->fifo_list[dir]);
			}
			cq->last_issue = jiffies;
		}
	}

	cd->fifo_expire[READ] = read_expire;
	cd->fifo_expire[WRITE] = write_expire;
	cd->group_timeout[CPQ_GROUP_FG] = CPQ_FORE_TIMEOUT;
	cd->group_timeout[CPQ_GROUP_BG] = CPQ_BACK_TIMEOUT;
	cd->writes_starved = writes_starved;
	cd->front_merges = 1;
	cd->fifo_batch = fifo_batch;
	cd->prio_aging_expire = prio_aging_expire;
	cd->slice_idle = msecs_to_jiffies(CPQ_SLICE_IDLE_MS);
	cd->io_threshold = msecs_to_jiffies(CPQ_IO_THRESHOLD_MS);
	cd->last_dir = WRITE;
	cd->group_switch_time = jiffies;
	cd->dir_switch_time = jiffies;

	spin_lock_irq(q->queue_lock);
	q->elevator = eq;
	spin_unlock_irq(q->queue_lock);
	return 0;
}

static void cpq_exit_queue(struct elevator_queue *e)
{
	struct cpq_data *cd = e->elevator_data;
	int i;

	for (i = 0; i < CPQ_GROUPS; i++)
		WARN_ON(cpq_group_has_work(cd, i));

	kfree(cd);
}

/* all time values are exposed in milliseconds */
#define CPQ_ATTR_FUNCS(name, field, min, max, is_time)			\
static ssize_t cpq_##name##_show(struct elevator_queue *e, char *page)	\
{									\
	struct cpq_data *cd = e->elevator_data;				\
	int val = cd->field;						\
									\
	if (is_time)							\
		val = jiffies_to_msecs(val);				\
	return sprintf(page, "%d\n", val);				\
}									\
static ssize_t cpq_##name##_store(struct elevator_queue *e,		\
				  const char *page, size_t count)	\
{									\
	struct cpq_data *cd = e->elevator_data;				\
	int val, ret = kstrtoint(page, 0, &val);			\
									\
	if (ret)							\
		return ret;						\
	val = clamp_t(int, val, min, max);				\
	cd->field = is_time ? msecs_to_jiffies(val) : val;		\
	return count;							\
}

CPQ_ATTR_FUNCS(read_expire, fifo_expire[READ], 0, INT_MAX, 1)
CPQ_ATTR_FUNCS(write_expire, fifo_expire[WRITE], 0, INT_MAX, 1)
CPQ_ATTR_FUNCS(fore_timeout, group_timeout[CPQ_GROUP_FG], 0, INT_MAX, 1)
CPQ_ATTR_FUNCS(back_timeout, group_timeout[CPQ_GROUP_BG], 0, INT_MAX, 1)
CPQ_ATTR_FUNCS(writes_starved, writes_starved, 0, INT_MAX, 0)
CPQ_ATTR_FUNCS(front_merges, front_merges, 0, 1, 0)
CPQ_ATTR_FUNCS(fifo_batch, fifo_batch, 0, INT_MAX, 0)
CPQ_ATTR_FUNCS(prio_aging_expire, prio_aging_expire, 0, INT_MAX, 1)
CPQ_ATTR_FUNCS(slice_idle, slice_idle, 0, INT_MAX, 1)
CPQ_ATTR_FUNCS(io_threshold, io_threshold, 0, INT_MAX, 1)

#define CPQ_ATTR(name) \
	__ATTR(name, S_IRUGO | S_IWUSR, cpq_##name##_show, cpq_##name##_store)

static struct elv_fs_entry cpq_attrs[] = {
	CPQ_ATTR(read_expire),
	CPQ_ATTR(write_expire),
	CPQ_ATTR(fore_timeout),
	CPQ_ATTR(back_timeout),
	CPQ_ATTR(writes_starved),
	CPQ_ATTR(front_merges),
	CPQ_ATTR(fifo_batch),
	CPQ_ATTR(prio_aging_expire),
	CPQ_ATTR(slice_idle),
	CPQ_ATTR(io_threshold),
	__ATTR_NULL
};

static struct elevator_type iosched_cpq = {
	.ops = {
		.elevator_merge_fn		= cpq_merge,
		.elevator_merged_fn		= cpq_merged_request,
		.elevator_merge_req_fn		= cpq_merged_requests,
		.elevator_dispatch_fn		= cpq_dispatch,
		.elevator_add_req_fn		= cpq_add_request,
		.elevator_former_req_fn		= elv_rb_former_request,
		.elevator_latter_req_fn		= elv_rb_latter_request,
		.elevator_set_req_fn		= cpq_set_request,
		.elevator_put_req_fn		= cpq_put_request,
		.elevator_init_fn		= cpq_init_queue,
		.elevator_exit_fn		= cpq_exit_queue,
	},
	.elevator_attrs = cpq_attrs,
	.elevator_name = "cpq",
	.elevator_owner = THIS_MODULE,
};

static int __init cpq_init(void)
{
	return elv_register(&iosched_cpq);
}

static void __exit cpq_exit(void)
{
	elv_unregister(&iosched_cpq);
}

module_init(cpq_init);
module_exit(cpq_exit);

MODULE_AUTHOR("Rasenkai");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("CPQ I/O scheduler for the legacy block layer");
