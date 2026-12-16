// SPDX-License-Identifier: GPL-2.0
#include <linux/module.h>
#include "binder_internal.h"
#include <trace/hooks/binder.h>
#include "millet.h"

/* binder_preset supplies the driver-wide list and its lifetime lock. */
static struct hlist_head *processes;
static struct mutex *process_lock;

static void binder_preset(void *unused, struct hlist_head *head, struct mutex *lock,
			  struct binder_proc *proc)
{
	WRITE_ONCE(process_lock, lock);
	smp_store_release(&processes, head);
}

/* Queue ownership identifies the receiver before binder_thread_read sets to_thread. */
static bool pending_work(struct list_head *todo)
{
	struct binder_work *work;

	list_for_each_entry(work, todo, entry) {
		struct binder_transaction *t;

		if (work->type != BINDER_WORK_TRANSACTION)
			continue;
		t = container_of(work, struct binder_transaction, work);
		if (!t->is_async && !t->is_reply)
			return true;
	}
	return false;
}

/* proc->inner_lock pins this thread's stack, including nested calls. */
static bool pending_reply(struct binder_thread *thread)
{
	struct binder_transaction *t = thread->transaction_stack;

	while (t) {
		struct binder_transaction *parent;
		bool incoming;

		spin_lock(&t->lock);
		incoming = t->to_thread == thread;
		parent = t->from == thread ? t->from_parent : NULL;
		spin_unlock(&t->lock);
		/* Only synchronous requests are pushed onto the stack. */
		if (incoming)
			return true;
		t = parent;
	}
	return false;
}

static bool binder_busy(struct binder_proc *proc, u32 *busy_tid)
{
	struct rb_node *node;
	struct binder_thread *thread;
	bool busy;

	spin_lock(&proc->inner_lock);
	busy = pending_work(&proc->todo);
	for (node = rb_first(&proc->threads); node && !busy; node = rb_next(node)) {
		thread = rb_entry(node, struct binder_thread, rb_node);
		busy = pending_work(&thread->todo) || pending_reply(thread);
		if (busy)
			*busy_tid = thread->pid;
	}
	spin_unlock(&proc->inner_lock);
	return busy;
}

void millet_binder_query(u32 uid)
{
	struct hlist_head *head = smp_load_acquire(&processes);
	struct mutex *lock = READ_ONCE(process_lock);
	struct binder_proc *proc;
	struct millet_message msg = {
		.type = MILLET_BINDER_ST, .command = MILLET_EVENT, .uid = uid,
	};
	u32 first_pid = 0;

	if (!millet_listening(MILLET_BINDER))
		return;
	if (!head) {
		millet_send(&msg);
		return;
	}
	mutex_lock(lock);
	hlist_for_each_entry(proc, head, proc_node) {
		u32 busy_tid = 0;

		if (__kuid_val(task_uid(proc->tsk)) != uid)
			continue;
		if (!first_pid)
			first_pid = task_pid_nr(proc->tsk);
		msg.status.busy = binder_busy(proc, &busy_tid);
		if (msg.status.busy) {
			msg.status.pid = task_pid_nr(proc->tsk);
			msg.status.tid = busy_tid;
			break;
		}
	}
	if (!msg.status.busy && first_pid)
		msg.status.pid = first_pid;
	mutex_unlock(lock);
	millet_send(&msg);
}

enum binder_event { MILLET_OVERFLOW, MILLET_REPLY, MILLET_TRANS, MILLET_WAIT };

static void binder_event(enum binder_event event, struct task_struct *caller,
			 struct task_struct *target, int tid, u32 flags, u32 code)
{
	struct millet_message msg = { .type = MILLET_BINDER, .command = MILLET_EVENT };
	u32 app_id;

	if (!millet_listening(MILLET_BINDER))
		return;
	msg.uid = __kuid_val(task_uid(target));
	app_id = msg.uid % 100000;
	/* The stock transaction hook covers apps, reply and wait cover services. */
	if (event != MILLET_OVERFLOW &&
	    (event == MILLET_TRANS) != (app_id >= 10000 && app_id < 20000))
		return;
	if ((event == MILLET_TRANS || event == MILLET_WAIT) && caller == target)
		return;
	if (!millet_frozen(target))
		return;
	msg.binder_event = event;
	msg.transaction.caller_uid = __kuid_val(task_uid(caller));
	msg.transaction.caller_pid = task_pid_nr(caller);
	msg.transaction.caller_tid = tid;
	msg.transaction.target_pid = task_pid_nr(target);
	msg.transaction.oneway = !!(flags & TF_ONE_WAY);
	msg.transaction.code = code;
	millet_send(&msg);
}

static void binder_alloc_event(void *unused, size_t size, size_t *space,
			       int async, bool *should_fail)
{
	struct binder_alloc *alloc;
	struct binder_proc *target;

	if (!async || !millet_listening(MILLET_BINDER))
		return;
	/* Stock reserves headroom for three more buffers or 128 KiB. */
	if (*space >= SZ_128K && *space / 3 >= size + sizeof(struct binder_buffer))
		return;
	alloc = container_of(space, struct binder_alloc, free_async_space);
	target = container_of(alloc, struct binder_proc, alloc);
	binder_event(MILLET_OVERFLOW, current, target->tsk, task_pid_nr(current), 0, 0);
}

static void binder_transaction_event(void *data, struct binder_proc *target,
		struct binder_proc *caller, struct binder_thread *thread,
		struct binder_transaction_data *tr)
{
	binder_event((unsigned long)data, caller->tsk, target->tsk, thread->pid,
		     tr->flags, tr->code);
}

/* The driver holds proc->inner_lock. The peer is protected by t->lock. */
static void binder_wait_event(void *unused, bool do_proc_work,
		struct binder_thread *thread, struct binder_proc *proc)
{
	struct binder_transaction *t = thread->transaction_stack;
	struct task_struct *target;

	if (!t || !millet_listening(MILLET_BINDER))
		return;
	spin_lock(&t->lock);
	target = t->to_proc ? t->to_proc->tsk : NULL;
	if (target)
		get_task_struct(target);
	spin_unlock(&t->lock);
	if (target) {
		binder_event(MILLET_WAIT, proc->tsk, target, thread->pid, t->flags, t->code);
		put_task_struct(target);
	}
}

int millet_binder_init(void)
{
	int ret = register_trace_android_vh_binder_preset(binder_preset, NULL);

	if (ret)
		return ret;
	ret = register_trace_android_vh_binder_trans(binder_transaction_event, (void *)MILLET_TRANS);
	if (ret)
		goto remove_preset;
	ret = register_trace_android_vh_binder_reply(binder_transaction_event, (void *)MILLET_REPLY);
	if (ret)
		goto remove_trans;
	ret = register_trace_android_vh_binder_wait_for_work(binder_wait_event, NULL);
	if (ret)
		goto remove_reply;
	ret = register_trace_android_vh_binder_alloc_new_buf_locked(binder_alloc_event, NULL);
	if (!ret)
		return 0;
	unregister_trace_android_vh_binder_wait_for_work(binder_wait_event, NULL);
remove_reply:
	unregister_trace_android_vh_binder_reply(binder_transaction_event, (void *)MILLET_REPLY);
remove_trans:
	unregister_trace_android_vh_binder_trans(binder_transaction_event, (void *)MILLET_TRANS);
remove_preset:
	unregister_trace_android_vh_binder_preset(binder_preset, NULL);
	tracepoint_synchronize_unregister();
	return ret;
}

void millet_binder_exit(void)
{
	unregister_trace_android_vh_binder_alloc_new_buf_locked(binder_alloc_event, NULL);
	unregister_trace_android_vh_binder_wait_for_work(binder_wait_event, NULL);
	unregister_trace_android_vh_binder_reply(binder_transaction_event, (void *)MILLET_REPLY);
	unregister_trace_android_vh_binder_trans(binder_transaction_event, (void *)MILLET_TRANS);
	unregister_trace_android_vh_binder_preset(binder_preset, NULL);
	tracepoint_synchronize_unregister();
}
