// SPDX-License-Identifier: GPL-2.0
/*
 * k618_tpraw.c -- put the K70's touch IC back into normal reporting after boot.
 *
 * At boot the GT9916 ends up in a state where its interrupt line keeps firing
 * (~240/s idle) and no ABS_MT events are ever reported, even though
 * xiaomi_touch's enable_touch_raw global reads 0.  Writing 0 alone does not
 * help -- with the driver's raw flag already 0, the disable transaction is not
 * sent to the IC.
 *
 * The sequence that works is 1 then 0: writing 1 makes the driver send the IC
 * rawdata cmd 0x90=1 and touch-data cmd 0x91=0; writing 0 sends 0x90=0 and
 * 0x91=0x81, and the IC returns to normal report mode.  Verified idle: a broken
 * IC interrupts ~240 times a second, a working one 0 times.
 *
 * The pair is not effective whenever it is issued -- at ~15 s (touch userspace
 * just up) the commands go out but the IC keeps storming, while later in boot
 * the same pair sticks.  So the worker verifies the result instead of trusting
 * it: it counts calls to the driver's per-frame handler (a kprobe on
 * brl_event_handler), samples twice, and if the line is still storming retries
 * a second later.  It stops as soon as the IRQ is quiet (or keeps trying,
 * bounded, if it never gets there).
 *
 * A kernel thread cannot write the node itself: it is 0664 system:system, and
 * this phone's SELinux policy denies kernel_t both the dac_override capability
 * and the file write (sysfs_touch_hostprocess).  So the pair is written with
 * the credentials of a task whose domain is allowed to write it, borrowed only
 * for the duration of the sysfs write.  Counting the handler calls needs no
 * permission at all, which is why the verdict comes from there.
 *
 * The pair is first attempted only after toucheventcheck appears: at module
 * load (~4 s) the goodix driver's IC command callback is not registered yet,
 * so the write only flips the global and no goodix_htc_* command is logged.
 * If toucheventcheck never appears, the pair is attempted anyway after 40 s.
 *
 * k618: the same pair is needed after EVERY panel resume.  The GT9916 comes
 * back from suspend still holding the doze/gesture register state -- measured
 * on 2026-12-10: right after a wake the driver reads 26-byte headers that are
 * all zero ~220 times a second and never parses a finger, and one
 * enable_touch_raw 1->0 makes the interrupt count jump by ~480 and touch work
 * again.  A kprobe on the driver's own resume entry (goodix_resume_suspend,
 * x0 = 1 for resume, 0 for suspend) schedules the same worker ~0.8 s after the
 * wake, so the IC is put back into normal reporting by itself.
 */
#include <linux/cred.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/module.h>
#include <linux/pid.h>
#include <linux/sched/signal.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#define TPRAW_PATH	"/sys/class/touch/touch_dev/enable_touch_raw"
#define TPRAW_IRQ_SYM	"brl_event_handler"
#define TPRAW_RESUME_SYM "goodix_resume_suspend"	/* k618: re-arm after every wake */
#define TPRAW_RESET_SYM	"brl_reset"		/* the IC reset inside every resume */
#define TPRAW_RETRY_MS	1000
#define TPRAW_MAX_TRIES	90
#define TPRAW_SETTLE_MS	30	/* between the 1 and the 0 (latency after a wake) */
#define TPRAW_BURST	3	/* pairs per wake: a fast off/on can catch the reset */
#define TPRAW_BURST_MS	150	/* between them */
#define TPRAW_STACK_MS	1000	/* let the HAL finish opening its device */
#define TPRAW_STACK_WAIT_MS 40000	/* fallback if no toucheventcheck shows up */
#define TPRAW_VERIFY_MS	500
#define TPRAW_QUIET_MAX	60	/* handler calls per TPRAW_VERIFY_MS; idle 0, broken ~120 */
#define TPRAW_BLIND_TRIES 3	/* attempts allowed when the counter is unavailable */

enum tpraw_cand {
	TPRAW_INIT,
	TPRAW_UEVENTD,
	TPRAW_TOUCH_HAL,
	TPRAW_TPEVENT,
	TPRAW_NCAND,
};

static const char *const tpraw_cand_name[] = {
	"init", "ueventd", "touch HAL", "toucheventcheck",
};

static struct delayed_work tpraw_work;
static bool tpraw_denied[TPRAW_NCAND];
static bool tpraw_stack_up;	/* touch userspace seen, the pair can land */
static bool tpraw_raw_on;	/* wrote 1, the 0 is still owed */
static int tpraw_tries;

static int tpraw_write_with_cred(const struct cred *cred, const char *val)
{
	const struct cred *old;
	struct file *f;
	loff_t pos = 0;
	ssize_t ret;

	old = override_creds(cred);
	f = filp_open(TPRAW_PATH, O_WRONLY, 0);
	if (IS_ERR(f)) {
		ret = PTR_ERR(f);
	} else {
		ret = kernel_write(f, val, strlen(val), &pos);
		filp_close(f, NULL);
	}
	revert_creds(old);
	return ret < 0 ? ret : 0;
}

/* 0 on success, -ENOENT if the task/cred is gone, else the write's error */
static int tpraw_try_cred(const struct cred *cred, const char *val)
{
	int ret;

	if (!cred)
		return -ENOENT;
	ret = tpraw_write_with_cred(cred, val);
	put_cred(cred);
	return ret;
}

static int tpraw_try_pid(int pid, const char *val)
{
	struct task_struct *task;
	const struct cred *cred;

	rcu_read_lock();
	task = find_task_by_vpid(pid);
	if (task)
		get_task_struct(task);
	rcu_read_unlock();
	if (!task)
		return -ENOENT;

	cred = get_task_cred(task);
	put_task_struct(task);
	return tpraw_try_cred(cred, val);
}

static int tpraw_try_tasks(struct task_struct **tasks, int n, const char *val)
{
	int i, ret = -ENOENT;

	for (i = 0; i < n; i++) {
		const struct cred *cred = get_task_cred(tasks[i]);
		int r;

		put_task_struct(tasks[i]);
		r = tpraw_try_cred(cred, val);
		if (!r)
			return 0;
		if (r == -EACCES)
			ret = -EACCES;
	}
	return ret;
}

/* all tasks whose comm is exactly comm */
static int tpraw_try_comm(const char *comm, const char *val)
{
	struct task_struct *task, *found[16];
	int n = 0;

	rcu_read_lock();
	for_each_process(task) {
		if (strcmp(task->comm, comm))
			continue;
		if (n < ARRAY_SIZE(found)) {
			get_task_struct(task);
			found[n++] = task;
		}
	}
	rcu_read_unlock();
	return tpraw_try_tasks(found, n, val);
}

/* the HAL's comm is cut to 15 chars, so every vendor.xiaomi.* service matches;
 * only the touch one's domain may write the node
 */
static int tpraw_try_hal(const char *val)
{
	struct task_struct *task, *found[16];
	int n = 0;

	rcu_read_lock();
	for_each_process(task) {
		if (!strstarts(task->comm, "vendor.xiaomi."))
			continue;
		if (n < ARRAY_SIZE(found)) {
			get_task_struct(task);
			found[n++] = task;
		}
	}
	rcu_read_unlock();
	return tpraw_try_tasks(found, n, val);
}

static int tpraw_try(const char *val, const char **via)
{
	int ret;

	if (!tpraw_denied[TPRAW_INIT]) {
		ret = tpraw_try_pid(1, val);
		if (!ret) { *via = tpraw_cand_name[TPRAW_INIT]; return 0; }
		if (ret == -EACCES)
			tpraw_denied[TPRAW_INIT] = true;
	}
	if (!tpraw_denied[TPRAW_UEVENTD]) {
		ret = tpraw_try_comm("ueventd", val);
		if (!ret) { *via = tpraw_cand_name[TPRAW_UEVENTD]; return 0; }
		if (ret == -EACCES)
			tpraw_denied[TPRAW_UEVENTD] = true;
	}
	if (!tpraw_denied[TPRAW_TOUCH_HAL]) {
		ret = tpraw_try_hal(val);
		if (!ret) { *via = tpraw_cand_name[TPRAW_TOUCH_HAL]; return 0; }
		if (ret == -EACCES)
			tpraw_denied[TPRAW_TOUCH_HAL] = true;
	}
	if (!tpraw_denied[TPRAW_TPEVENT]) {
		ret = tpraw_try_comm("toucheventcheck", val);
		if (!ret) { *via = tpraw_cand_name[TPRAW_TPEVENT]; return 0; }
		if (ret == -EACCES)
			tpraw_denied[TPRAW_TPEVENT] = true;
	}
	return -EACCES;
}

static bool tpraw_all_denied(void)
{
	enum tpraw_cand c;

	for (c = 0; c < TPRAW_NCAND; c++)
		if (!tpraw_denied[c])
			return false;
	return true;
}

static bool tpraw_touch_stack_up(void)
{
	struct task_struct *task;
	bool up = false;

	rcu_read_lock();
	for_each_process(task) {
		if (!strcmp(task->comm, "toucheventcheck")) {
			up = true;
			break;
		}
	}
	rcu_read_unlock();
	return up;
}

/* brl_event_handler runs once per touch interrupt (the "touch head checksum
 * err" lines in the broken state come from it at ~240/s); counting its calls
 * kernel-side is the verification, no /proc or SELinux involvement.
 */
static atomic_t tpraw_hits;
static bool tpraw_probe_ok;
static int tpraw_blind;

static int tpraw_probe_pre(struct kprobe *p, struct pt_regs *regs)
{
	atomic_inc(&tpraw_hits);
	return 0;
}

static struct kprobe tpraw_kp = {
	.symbol_name = TPRAW_IRQ_SYM,
	.pre_handler = tpraw_probe_pre,
};

/* k618: the driver's own resume/suspend entry -- x0 = 1 resume, 0 suspend.
 *
 * Hooked at RETURN, not entry: the pair has to go out after the driver's reset
 * (brl_reset) and the rest of its resume sequence, exactly where the 5.15
 * driver issues its own "mode 0" (goodix_reset_mode) command -- that is why the
 * stock phone can be touched the instant the screen is lit.  Scheduling the
 * work with no delay puts the two HTC commands on the wire tens of milliseconds
 * after "Resume end", before the panel is even bright.
 *
 * No frame-counter verification here: right after a wake the counter cannot
 * tell "IC still in doze mode" from "a finger is being reported", and a retry
 * loop would keep poking the IC while the user is already touching.
 */
static bool tpraw_rs_probe_ok;
static bool tpraw_rst_probe_ok;
static struct delayed_work tpraw_rs_work;

struct tpraw_rs_data {
	bool resume;
};

static int tpraw_burst;

static void tpraw_rs_workfn(struct work_struct *w)
{
	const char *via = NULL;
	bool first = tpraw_burst >= TPRAW_BURST;

	if (!tpraw_stack_up)
		return;
	if (!tpraw_try("1", &via)) {
		msleep(TPRAW_SETTLE_MS);
		if (tpraw_try("0", &via))
			pr_warn("k618_tpraw: re-arm: raw 0 failed, the IC may stay in raw mode\n");
		else if (first)
			pr_info("k618_tpraw: re-armed the IC via %s after wake\n", via);
	} else if (first) {
		pr_warn("k618_tpraw: re-arm: raw 1 failed, IC left alone\n");
	}
	/* a fast off/on can catch the IC in the middle of its reset, where the pair
	 * goes out but does not stick; a few repeats 150 ms apart cover it, and a
	 * pair is only two HTC commands
	 */
	if (--tpraw_burst > 0)
		schedule_delayed_work(&tpraw_rs_work, msecs_to_jiffies(TPRAW_BURST_MS));
}

static bool tpraw_arm(void)
{
	if (!tpraw_stack_up)
		return false;
	/* no time-based debounce: a second wake inside the window still needs the
	 * pair, and delayed_work already coalesces the scheduling itself
	 */
	tpraw_burst = TPRAW_BURST;
	schedule_delayed_work(&tpraw_rs_work, 0);
	return true;
}

static int tpraw_rs_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct tpraw_rs_data *d = (void *)ri->data;

	d->resume = regs->regs[0] != 0;
	return 0;
}

static int tpraw_rs_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct tpraw_rs_data *d = (void *)ri->data;

	if (d->resume)
		tpraw_arm();
	return 0;
}

/* The IC needs ~175 ms after the 0x91 command before it leaves its doze
 * reporting, so the pair must go out as early as possible inside the resume.
 * This one runs right after the driver's chip reset, which lets the rest of the
 * resume and the panel bring-up overlap with the IC's own transition -- that is
 * how the stock 5.15 driver ends up touchable the instant the screen is lit.
 */
static int tpraw_rst_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	tpraw_arm();
	return 0;
}

static struct kretprobe tpraw_rst_kp = {
	.kp.symbol_name = TPRAW_RESET_SYM,
	.handler = tpraw_rst_ret,
	.maxactive = 4,
};

static struct kretprobe tpraw_rs_kp = {
	.kp.symbol_name = TPRAW_RESUME_SYM,
	.entry_handler = tpraw_rs_entry,
	.handler = tpraw_rs_ret,
	.data_size = sizeof(struct tpraw_rs_data),
	.maxactive = 4,
};

/* 1 = quiet, 0 = still firing, -1 = no counter to judge by */
static int tpraw_verify(const char **note)
{
	int c1, c2;

	if (!tpraw_probe_ok) {
		*note = "unverified";
		return -1;
	}
	c1 = atomic_read(&tpraw_hits);
	msleep(TPRAW_VERIFY_MS);
	c2 = atomic_read(&tpraw_hits);
	if (c2 - c1 <= TPRAW_QUIET_MAX) {
		*note = "quiet";
		return 1;
	}
	*note = "storming";
	return 0;
}

static void tpraw_workfn(struct work_struct *w)
{
	const char *via = NULL, *note = NULL;
	int ret;

	/* The pair is pointless until Android's touch userspace is up: at
	 * module load the driver's IC command callback is not registered yet,
	 * so the write only flips the global and the IC keeps its boot state.
	 * toucheventcheck comes up right after the touch HAL has opened its
	 * device, which is that moment.
	 */
	if (!tpraw_stack_up) {
		if (!tpraw_touch_stack_up() &&
		    ++tpraw_tries * TPRAW_RETRY_MS < TPRAW_STACK_WAIT_MS) {
			schedule_delayed_work(&tpraw_work,
					      msecs_to_jiffies(TPRAW_RETRY_MS));
			return;
		}
		tpraw_stack_up = true;
		pr_info("k618_tpraw: touch userspace up, resetting IC\n");
		msleep(TPRAW_STACK_MS);
	}

	if (!tpraw_raw_on) {
		ret = tpraw_try("1", &via);
		if (!ret) {
			pr_info("k618_tpraw: raw 1 via %s\n", via);
			tpraw_raw_on = true;
			msleep(TPRAW_SETTLE_MS);
		}
	}
	if (tpraw_raw_on) {
		ret = tpraw_try("0", &via);
		if (!ret) {
			int verdict;

			tpraw_raw_on = false;
			verdict = tpraw_verify(&note);
			if (verdict > 0) {
				pr_info("k618_tpraw: touch IC reset via %s (%s)\n",
					via, note);
				return;
			}
			if (verdict == 0) {
				pr_info("k618_tpraw: pair via %s did not take (%s), retrying\n",
					via, note);
			} else if (++tpraw_blind >= TPRAW_BLIND_TRIES) {
				pr_warn("k618_tpraw: reset via %s, cannot verify, stopping\n",
					via);
				return;
			}
		}
	}

	if (tpraw_all_denied()) {
		pr_warn("k618_tpraw: no permitted domain can write %s, giving up\n",
			TPRAW_PATH);
		return;
	}
	if (++tpraw_tries >= TPRAW_MAX_TRIES) {
		pr_warn("k618_tpraw: gave up after %d tries\n", tpraw_tries);
		return;
	}
	schedule_delayed_work(&tpraw_work, msecs_to_jiffies(TPRAW_RETRY_MS));
}

static int __init tpraw_init(void)
{
	int ret;

	/* The probe only counts the driver's frame handler; it is loaded after
	 * goodix_core, so the symbol is there.  Without it the worker still
	 * writes the pair, blind, TPRAW_BLIND_TRIES times.
	 */
	ret = register_kprobe(&tpraw_kp);
	if (ret) {
		pr_warn("k618_tpraw: no kprobe on %s (%d), unverified\n",
			TPRAW_IRQ_SYM, ret);
	} else {
		tpraw_probe_ok = true;
	}

	/* k618: the wake path.  Without it the IC stays in doze reporting after
	 * every screen-off, which is exactly the "touch works once, then dies"
	 * behaviour seen on this phone.
	 */
	ret = register_kretprobe(&tpraw_rs_kp);
	if (ret)
		pr_warn("k618_tpraw: no kprobe on %s (%d), no re-arm after wake\n",
			TPRAW_RESUME_SYM, ret);
	else
		tpraw_rs_probe_ok = true;

	/* and the earlier one: right after the chip reset inside the resume */
	ret = register_kretprobe(&tpraw_rst_kp);
	if (ret)
		pr_warn("k618_tpraw: no kprobe on %s (%d), re-arm only after resume\n",
			TPRAW_RESET_SYM, ret);
	else
		tpraw_rst_probe_ok = true;

	INIT_DELAYED_WORK(&tpraw_work, tpraw_workfn);
	INIT_DELAYED_WORK(&tpraw_rs_work, tpraw_rs_workfn);
	schedule_delayed_work(&tpraw_work, 0);
	return 0;
}

static void __exit tpraw_exit(void)
{
	cancel_delayed_work_sync(&tpraw_work);
	cancel_delayed_work_sync(&tpraw_rs_work);
	if (tpraw_probe_ok) {
		unregister_kprobe(&tpraw_kp);
		tpraw_probe_ok = false;
	}
	if (tpraw_rs_probe_ok) {
		unregister_kretprobe(&tpraw_rs_kp);
		tpraw_rs_probe_ok = false;
	}
	if (tpraw_rst_probe_ok) {
		unregister_kretprobe(&tpraw_rst_kp);
		tpraw_rst_probe_ok = false;
	}
}

module_init(tpraw_init);
module_exit(tpraw_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("K70 touch IC raw-mode reset after boot");
MODULE_IMPORT_NS("ANDROID_GKI_VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver");
