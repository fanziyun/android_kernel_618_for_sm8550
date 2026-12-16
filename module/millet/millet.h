/* SPDX-License-Identifier: GPL-2.0 */
#ifndef VERMEER_MILLET_H
#define VERMEER_MILLET_H

#include <linux/sched.h>
#include <linux/cgroup.h>
#include <linux/freezer.h>
#include <linux/time64.h>

enum millet_type {
	MILLET_SIG = 1,
	MILLET_BINDER,
	MILLET_BINDER_ST,
	MILLET_MEM,
	MILLET_PKG,
	MILLET_HS,
	MILLET_COUNT,
};

enum millet_command { MILLET_REGISTER = 1, MILLET_EVENT, MILLET_REQUEST };

/* ARM64 wire layout from vermeer millet_userconf and millet_data BTF.
 * Kernel-private pointer slots are reserved and always sent as zero.
 */
struct millet_request {
	u32 type, command;
	u64 source, destination;
	u8 reserved[48];
	union {
		u32 binder_uid;
		struct { u32 operation, uid; } pkg;
	};
};

struct millet_message {
	u32 type, channel, command, padding;
	u64 source, destination;
	u32 uid, reserved;
	struct timespec64 timestamp;
	u32 binder_event;
	u8 private[44];
	union {
		struct { u64 reserved[2]; u32 pid, reason; } signal;
		struct {
			u64 reserved[2];
			u32 caller_uid, caller_pid, caller_tid, target_pid;
			u32 oneway, code;
		} transaction;
		struct { u64 reserved; u32 pid, tid, busy; } status;
		struct { u32 uid, pid; } pkg;
	};
};

static_assert(sizeof(struct millet_request) == 80);
static_assert(offsetof(struct millet_request, pkg) == 72);
static_assert(sizeof(struct millet_message) == 144);
static_assert(offsetof(struct millet_message, binder_event) == 56);
static_assert(offsetof(struct millet_message, transaction) == 104);

static inline bool millet_frozen(struct task_struct *task)
{
	bool requested;

	if (freezing(task) || (READ_ONCE(task->__state) & TASK_FROZEN) ||
	    cgroup_task_frozen(task))
		return true;
	/* A v2 freeze request can precede the task entering the freezer. */
	rcu_read_lock();
	requested = test_bit(CGRP_FREEZE, &task_dfl_cgroup(task)->flags);
	rcu_read_unlock();
	return requested;
}

bool millet_listening(enum millet_type type);
int millet_send(struct millet_message *message);
int millet_events_init(void);
void millet_events_exit(void);
void millet_pkg_command(u32 operation, u32 uid);
int millet_binder_init(void);
void millet_binder_exit(void);
void millet_binder_query(u32 uid);

#endif
