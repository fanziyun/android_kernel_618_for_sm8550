// SPDX-License-Identifier: GPL-2.0-only
#include <linux/bitmap.h>
#include <linux/build_bug.h>
#include <linux/cred.h>
#include <linux/dcache.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/jiffies.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pid.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/sched/signal.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/user_namespace.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <trace/hooks/mm.h>

#include "iorap2_v3.h"

#define IORAP2_SESSIONS		8
#define IORAP2_RECORDS		16
#define IORAP2_FILES		128
#define IORAP2_EVENTS		4096
#define IORAP2_FILE_PAGES	65536U
#define IORAP2_RECORD_BYTES	(2U * 1024U * 1024U)
#define IORAP2_SESSION_TTL	(30 * HZ)
#define IORAP2_SIZE_BYTES	offsetof(struct iorap2_v3_query, file_count)

static_assert(PAGE_SHIFT == IORAP2_V3_PAGE_SHIFT);
static_assert(sizeof(struct iorap2_v3_collect) == 0x108);
static_assert(IORAP2_SIZE_BYTES == 0x118);
static_assert(sizeof(struct iorap2_v3_query) == 0x130);
static_assert(offsetof(struct iorap2_v3_seq_file, bitmap) == 0x128);
static_assert(sizeof(struct iorap2_v3_range) == 0xc);
static_assert(sizeof(struct iorap2_legacy_key) == 0x108);
static_assert(sizeof(struct iorap2_legacy_size) == 0x110);
static_assert(sizeof(struct iorap2_legacy_record) == 0x118);
static_assert(sizeof(struct iorap2_legacy_seq_file) == sizeof(struct iorap2_v3_seq_file));

struct iorap2_key {
	kuid_t uid;
	char package[IORAP2_V3_NAME_BYTES];
};

struct iorap2_source {
	struct file *file;
	char path[IORAP2_V3_NAME_BYTES];
	time64_t mtime;
	u32 end_page;
	u32 seq_offset;
	u32 legacy_offset;
	int wire_index;
};

struct iorap2_event {
	u32 first;
	u32 end;
	u16 file;
};

struct iorap2_capture {
	struct iorap2_key key;
	struct pid *pid;
	unsigned long expires;
	unsigned int nr_files;
	unsigned int nr_events;
	struct iorap2_source files[IORAP2_FILES];
	struct iorap2_event events[IORAP2_EVENTS];
};

struct iorap2_legacy {
	size_t size;
	struct iorap2_legacy_record *wire;
	time64_t *mtimes;
};

struct iorap2_record {
	u64 generation;
	size_t size;
	struct iorap2_v3_query *wire;
	struct iorap2_legacy legacy;
};

struct iorap2_client {
	u64 generation;
	bool legacy;
};

static void iorap2_expire_captures(struct work_struct *work);
static DECLARE_DELAYED_WORK(iorap2_expiry, iorap2_expire_captures);

static DEFINE_MUTEX(iorap2_ioctl_lock);
static DEFINE_SPINLOCK(iorap2_capture_lock);
static struct iorap2_capture *iorap2_active[IORAP2_SESSIONS];
static struct iorap2_record iorap2_records[IORAP2_RECORDS];
static unsigned int iorap2_nr_active;
static u64 iorap2_generation;
static u64 iorap2_starts;
static u64 iorap2_published;
static u64 iorap2_served;
static struct proc_dir_entry *iorap2_proc;
static bool lb_real_timing_supported;
module_param(lb_real_timing_supported, bool, 0600);

static bool iorap2_authorized(void)
{
	kuid_t uid = current_euid();

	return uid_eq(uid, GLOBAL_ROOT_UID) || uid_eq(uid, KUIDT_INIT(1000));
}

static bool iorap2_key_matches(const struct iorap2_key *key, kuid_t uid,
			      const char *package)
{
	return uid_eq(key->uid, uid) && !strcmp(key->package, package);
}

static bool iorap2_real_timing(const char *package)
{
	static const char *const real_packages[] = {
		"com.tencent.jkchess", "com.eg.android.AlipayGphone",
		"com.kugou.android", "com.tencent.KiHan",
		"com.tencent.tmgp.supercell.brawlstars", "com.tencent.msgame",
	};
	unsigned int i;

	if (READ_ONCE(lb_real_timing_supported))
		return true;
	for (i = 0; i < ARRAY_SIZE(real_packages); i++)
		if (!strcmp(real_packages[i], package))
			return true;
	return false;
}

static void iorap2_touch(struct file *file, u32 first, u32 end)
{
	struct iorap2_capture *capture = NULL;
	struct iorap2_source *src;
	struct iorap2_event *event;
	struct inode *inode;
	unsigned long flags;
	unsigned int i;

	if (!READ_ONCE(iorap2_nr_active) || first >= end || !file)
		return;
	inode = file_inode(file);
	if (!S_ISREG(inode->i_mode))
		return;
	spin_lock_irqsave(&iorap2_capture_lock, flags);
	for (i = 0; i < ARRAY_SIZE(iorap2_active); i++) {
		capture = iorap2_active[i];
		if (capture && capture->pid == task_tgid(current) &&
		    uid_eq(capture->key.uid, current_uid()) &&
		    time_before(jiffies, capture->expires))
			break;
	}
	if (i == ARRAY_SIZE(iorap2_active))
		goto out;
	if (capture->nr_events) {
		event = &capture->events[capture->nr_events - 1];
		src = &capture->files[event->file];
		if (src->file == file && first <= event->end && end >= event->first) {
			event->first = min(event->first, first);
			event->end = max(event->end, end);
			src->end_page = max(src->end_page, end);
			goto out;
		}
	}
	if (capture->nr_events == IORAP2_EVENTS)
		goto out;
	for (i = 0; i < capture->nr_files; i++) {
		struct file *saved = capture->files[i].file;

		if (saved->f_path.dentry == file->f_path.dentry &&
		    saved->f_path.mnt == file->f_path.mnt)
			break;
	}
	if (i == IORAP2_FILES)
		goto out;
	src = &capture->files[i];
	if (i == capture->nr_files) {
		get_file(file);
		src->file = file;
		src->mtime = inode_get_mtime_sec(inode);
		capture->nr_files++;
	}
	src->end_page = max(src->end_page, end);
	event = &capture->events[capture->nr_events++];
	event->first = first;
	event->end = end;
	event->file = i;
out:
	spin_unlock_irqrestore(&iorap2_capture_lock, flags);
}

static void iorap2_read(void *unused, struct file *file, loff_t pos, size_t size)
{
	u64 bytes = (u64)IORAP2_FILE_PAGES << IORAP2_V3_PAGE_SHIFT;
	loff_t file_size;
	u64 end;

	if (!READ_ONCE(iorap2_nr_active) || !file || pos < 0 || (u64)pos >= bytes || !size)
		return;
	file_size = i_size_read(file_inode(file));
	if (pos >= file_size)
		return;
	bytes = min_t(u64, bytes, file_size);
	end = (u64)pos + min_t(u64, size, bytes - (u64)pos);
	iorap2_touch(file, pos >> IORAP2_V3_PAGE_SHIFT,
		     DIV_ROUND_UP_ULL(end, 1U << IORAP2_V3_PAGE_SHIFT));
}

static void iorap2_map(void *unused, struct file *file, pgoff_t orig_start_pgoff,
		       pgoff_t first, pgoff_t last, vm_fault_t ret)
{
	(void)orig_start_pgoff;
	if ((ret & VM_FAULT_NOPAGE) && first <= last && first < IORAP2_FILE_PAGES)
		iorap2_touch(file, first, min_t(pgoff_t, last, IORAP2_FILE_PAGES - 1) + 1);
}

static struct iorap2_capture *iorap2_detach(unsigned int slot)
{
	struct iorap2_capture *capture;
	unsigned long flags;

	spin_lock_irqsave(&iorap2_capture_lock, flags);
	capture = iorap2_active[slot];
	if (capture) {
		iorap2_active[slot] = NULL;
		WRITE_ONCE(iorap2_nr_active, iorap2_nr_active - 1);
	}
	spin_unlock_irqrestore(&iorap2_capture_lock, flags);
	return capture;
}

static void iorap2_free_capture(struct iorap2_capture *capture)
{
	unsigned int i;

	if (!capture)
		return;
	for (i = 0; i < capture->nr_files; i++)
		fput(capture->files[i].file);
	put_pid(capture->pid);
	kvfree(capture);
}

static void iorap2_expire_captures(struct work_struct *work)
{
	unsigned long now, delay = IORAP2_SESSION_TTL;
	unsigned int i;

	mutex_lock(&iorap2_ioctl_lock);
	now = jiffies;
	for (i = 0; i < ARRAY_SIZE(iorap2_active); i++) {
		struct iorap2_capture *capture = iorap2_active[i];

		if (!capture)
			continue;
		if (time_after_eq(now, capture->expires))
			iorap2_free_capture(iorap2_detach(i));
		else
			delay = min(delay, capture->expires - now);
	}
	if (iorap2_nr_active)
		schedule_delayed_work(&iorap2_expiry, delay);
	mutex_unlock(&iorap2_ioctl_lock);
}

static struct iorap2_record *iorap2_find_record(kuid_t uid, const char *package)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(iorap2_records); i++) {
		struct iorap2_v3_query *wire = iorap2_records[i].wire;

		if (wire && from_kuid(&init_user_ns, uid) == le32_to_cpu(wire->uid) &&
		    !strcmp(package, wire->package))
			return &iorap2_records[i];
	}
	return NULL;
}

static void iorap2_free_record(struct iorap2_record *record)
{
	kvfree(record->wire);
	kvfree(record->legacy.wire);
	kfree(record->legacy.mtimes);
	memset(record, 0, sizeof(*record));
}

static void iorap2_legacy_header(struct iorap2_legacy_record *wire, size_t size,
				 const struct iorap2_v3_query *v3)
{
	wire->key.uid = v3->uid;
	strscpy(wire->key.package, v3->package, sizeof(wire->key.package));
	wire->total_bytes = cpu_to_le64(size);
	wire->file_count = v3->file_count;
}

static void iorap2_publish(struct iorap2_capture *capture,
			   struct iorap2_v3_query *wire, size_t size,
			   struct iorap2_legacy legacy)
{
	struct iorap2_record *record, *victim = &iorap2_records[0];
	unsigned int i;

	record = iorap2_find_record(capture->key.uid, capture->key.package);
	if (!record) {
		for (i = 0; i < ARRAY_SIZE(iorap2_records); i++) {
			record = &iorap2_records[i];
			if (!record->wire) {
				victim = record;
				break;
			}
			if (record->generation < victim->generation)
				victim = record;
		}
		record = victim;
	}
	iorap2_free_record(record);
	record->wire = wire;
	record->size = size;
	record->legacy = legacy;
	record->generation = ++iorap2_generation;
	iorap2_published++;
}

static int iorap2_compile(struct iorap2_capture *capture)
{
	bool real = iorap2_real_timing(capture->key.package);
	struct iorap2_legacy legacy = {};
	struct iorap2_v3_query *wire;
	size_t bytes = sizeof(*wire), paths = 1;
	size_t legacy_bytes = sizeof(struct iorap2_legacy_record);
	unsigned int i, files = 0, ranges = 0;
	char name[IORAP2_V3_NAME_BYTES];
	u8 *range_bytes;
	char *path;

	for (i = 0; i < capture->nr_files; i++) {
		size_t seq_bytes;
		struct iorap2_source *src = &capture->files[i];

		src->wire_index = -1;
		if (d_unlinked(src->file->f_path.dentry) ||
	    inode_get_mtime_sec(file_inode(src->file)) != src->mtime)
			continue;
		path = d_path(&src->file->f_path, name, sizeof(name));
		if (IS_ERR(path) || *path != '/')
			continue;
		strscpy(src->path, path, sizeof(src->path));
		src->wire_index = files++;
		seq_bytes = sizeof(struct iorap2_v3_seq_file) +
			    DIV_ROUND_UP(src->end_page, 64) * sizeof(__le64);
		src->legacy_offset = legacy_bytes;
		legacy_bytes += seq_bytes;
		if (real) {
			paths += strlen(src->path) + 1;
		} else {
			src->seq_offset = bytes;
			bytes += seq_bytes;
		}
	}
	if (!files)
		return -ENOENT;
	if (real) {
		for (i = 0; i < capture->nr_events; i++)
			ranges += capture->files[capture->events[i].file].wire_index >= 0;
		bytes += files * sizeof(__le32) + paths + ranges * sizeof(struct iorap2_v3_range);
	}
	if (bytes > IORAP2_RECORD_BYTES)
		return -E2BIG;
	wire = kvzalloc(bytes, GFP_KERNEL);
	if (!wire)
		return -ENOMEM;
	wire->mode = real ? IORAP2_V3_REAL_TIMING : IORAP2_V3_SEQUENTIAL;
	wire->uid = cpu_to_le32(from_kuid(&init_user_ns, capture->key.uid));
	strscpy(wire->package, capture->key.package, sizeof(wire->package));
	wire->total_bytes = cpu_to_le64(bytes);
	wire->file_count = cpu_to_le32(files);
	if (legacy_bytes <= IORAP2_RECORD_BYTES) {
		if (real) {
			legacy.wire = kvzalloc(legacy_bytes, GFP_KERNEL);
			if (legacy.wire)
				iorap2_legacy_header(legacy.wire, legacy_bytes, wire);
		} else {
			legacy.mtimes = kcalloc(files, sizeof(*legacy.mtimes), GFP_KERNEL);
		}
		if (legacy.wire || legacy.mtimes)
			legacy.size = legacy_bytes;
	}
	if (real) {
		wire->mtime_bytes = cpu_to_le32(files * sizeof(__le32));
		wire->path_bytes = cpu_to_le32(paths);
		wire->range_bytes = cpu_to_le32(ranges * sizeof(struct iorap2_v3_range));
		wire->range_count = cpu_to_le32(ranges);
	}
	path = (char *)wire->payload + files * sizeof(__le32);
	range_bytes = (u8 *)path + paths;
	for (i = 0; i < capture->nr_files; i++) {
		struct iorap2_source *src = &capture->files[i];

		if (src->wire_index < 0)
			continue;
		if (legacy.mtimes)
			legacy.mtimes[src->wire_index] = src->mtime;
		if (legacy.wire) {
			struct iorap2_legacy_seq_file *seq = (void *)legacy.wire + src->legacy_offset;

			seq->mtime_sec = cpu_to_le64(src->mtime);
			seq->page_count = cpu_to_le32(src->end_page);
			seq->bitmap_words = cpu_to_le32(DIV_ROUND_UP(src->end_page, 64));
			strscpy(seq->path, src->path, sizeof(seq->path));
		}
		if (real) {
			size_t len = strlen(src->path) + 1;

			((__le32 *)wire->payload)[src->wire_index] = cpu_to_le32(src->mtime);
			memcpy(path, src->path, len);
			path += len;
		} else {
			struct iorap2_v3_seq_file *seq = (void *)wire + src->seq_offset;

			seq->mtime_sec = cpu_to_le32(src->mtime);
			seq->page_count = cpu_to_le32(src->end_page);
			seq->bitmap_words = cpu_to_le32(DIV_ROUND_UP(src->end_page, 64));
			strscpy(seq->path, src->path, sizeof(seq->path));
		}
	}
	for (i = 0; i < capture->nr_events; i++) {
		const struct iorap2_event *event = &capture->events[i];
		const struct iorap2_source *src = &capture->files[event->file];

		if (src->wire_index < 0)
			continue;
		if (legacy.wire) {
			struct iorap2_legacy_seq_file *seq = (void *)legacy.wire + src->legacy_offset;

			bitmap_set((unsigned long *)seq->bitmap, event->first, event->end - event->first);
		}
		if (real) {
			struct iorap2_v3_range range = {
				.file_index = cpu_to_le16(src->wire_index),
				.first_page = cpu_to_le32(event->first),
				.end_page_exclusive = cpu_to_le32(event->end),
			};

			memcpy(range_bytes, &range, sizeof(range));
			range_bytes += sizeof(range);
		} else {
			struct iorap2_v3_seq_file *seq = (void *)wire + src->seq_offset;

			bitmap_set((unsigned long *)seq->bitmap, event->first, event->end - event->first);
		}
	}
	iorap2_publish(capture, wire, bytes, legacy);
	return 0;
}

static int iorap2_control(unsigned int cmd, void __user *arg)
{
	struct iorap2_v3_collect request;
	struct iorap2_capture *capture, *old;
	struct iorap2_record *record;
	unsigned int i, free_slot = IORAP2_SESSIONS;
	unsigned long flags;
	struct pid *pid;
	bool live;
	kuid_t uid;
	u32 nr;
	int ret;

	if (copy_from_user(&request, arg, sizeof(request)))
		return -EFAULT;
	if (!request.package[0] || !memchr(request.package, '\0', sizeof(request.package)))
		return -EINVAL;
	uid = make_kuid(&init_user_ns, le32_to_cpu(request.uid));
	if (!uid_valid(uid))
		return -EINVAL;
	nr = le32_to_cpu(request.pid);
	for (i = 0; i < ARRAY_SIZE(iorap2_active); i++) {
		capture = iorap2_active[i];
		if (capture && time_after_eq(jiffies, capture->expires)) {
			iorap2_free_capture(iorap2_detach(i));
			capture = NULL;
		}
		if (!capture) {
			free_slot = i;
			continue;
		}
		if (!iorap2_key_matches(&capture->key, uid, request.package))
			continue;
		if (cmd == IORAP2_V3_START) {
			free_slot = i;
			break;
		}
		if (cmd == IORAP2_V3_FINISH && nr && pid_vnr(capture->pid) != nr)
			return 0;
		capture = iorap2_detach(i);
		if (cmd == IORAP2_V3_FINISH) {
			ret = iorap2_compile(capture);
			iorap2_free_capture(capture);
			return ret == -ENOENT ? 0 : ret;
		}
		iorap2_free_capture(capture);
	}
	if (cmd == IORAP2_V3_CLEAR) {
		record = iorap2_find_record(uid, request.package);
		if (record)
			iorap2_free_record(record);
		return 0;
	}
	if (cmd == IORAP2_V3_FINISH)
		return 0;
	if (free_slot == IORAP2_SESSIONS)
		return -EBUSY;
	if (!nr || nr > INT_MAX)
		return -EINVAL;
	pid = find_get_pid(nr);
	if (!pid)
		return -ESRCH;
	rcu_read_lock();
	live = pid_task(pid, PIDTYPE_TGID) != NULL;
	rcu_read_unlock();
	if (!live) {
		put_pid(pid);
		return -ESRCH;
	}
	capture = kvzalloc(sizeof(*capture), GFP_KERNEL);
	if (!capture) {
		put_pid(pid);
		return -ENOMEM;
	}
	capture->pid = pid;
	capture->expires = jiffies + IORAP2_SESSION_TTL;
	capture->key.uid = uid;
	strscpy(capture->key.package, request.package, sizeof(capture->key.package));
	spin_lock_irqsave(&iorap2_capture_lock, flags);
	old = iorap2_active[free_slot];
	iorap2_active[free_slot] = capture;
	if (!old)
		WRITE_ONCE(iorap2_nr_active, iorap2_nr_active + 1);
	spin_unlock_irqrestore(&iorap2_capture_lock, flags);
	if (!old && iorap2_nr_active == 1)
		schedule_delayed_work(&iorap2_expiry, IORAP2_SESSION_TTL);
	iorap2_free_capture(old);
	iorap2_starts++;
	return 0;
}

static int iorap2_copy_legacy(const struct iorap2_record *record, void __user *arg)
{
	struct iorap2_legacy_record *wire = record->legacy.wire;
	size_t size = record->legacy.size;
	struct iorap2_legacy_seq_file *seq;
	unsigned int i;
	int ret;

	if (wire)
		return copy_to_user(arg, wire, size) ? -EFAULT : 0;
	wire = kvzalloc(size, GFP_KERNEL);
	if (!wire)
		return -ENOMEM;
	iorap2_legacy_header(wire, size, record->wire);
	memcpy(wire->payload, record->wire->payload, size - sizeof(*wire));
	seq = (void *)wire->payload;
	for (i = 0; i < le32_to_cpu(wire->file_count); i++) {
		seq->mtime_sec = cpu_to_le64(record->legacy.mtimes[i]);
		seq = (void *)(seq->bitmap + le32_to_cpu(seq->bitmap_words));
	}
	ret = copy_to_user(arg, wire, size) ? -EFAULT : 0;
	kvfree(wire);
	return ret;
}

static int iorap2_query(struct iorap2_client *client, unsigned int cmd, void __user *arg)
{
	union {
		struct iorap2_legacy_key key;
		struct iorap2_legacy_record old;
		struct iorap2_v3_query v3;
	} request;
	const bool sizing = cmd == IORAP2_V3_GET_SIZE;
	struct iorap2_record *record;
	const char *package;
	bool legacy;
	kuid_t uid;
	size_t size;
	__le64 capacity;
	int ret;

	if (sizing) {
		const size_t key_bytes = offsetof(struct iorap2_v3_query, reserved2);

		client->generation = 0;
		if (copy_from_user(&request, arg, key_bytes))
			return -EFAULT;
		legacy = !request.key.reserved && request.key.package[0];
		/* Prefer a matching V3 key if its full request is readable. */
		if (!legacy || (memchr(request.v3.package, '\0', sizeof(request.v3.package)) &&
				iorap2_find_record(GLOBAL_ROOT_UID, request.v3.package))) {
			if (!copy_from_user((u8 *)&request + key_bytes, (u8 __user *)arg + key_bytes,
					    IORAP2_SIZE_BYTES - key_bytes))
				legacy = false;
			else if (!legacy)
				return -EFAULT;
		}
	} else {
		if (!client->generation)
			return -EAGAIN;
		legacy = client->legacy;
		if (copy_from_user(&request, arg, IORAP2_SIZE_BYTES))
			return -EFAULT;
	}
	if (legacy) {
		uid = make_kuid(&init_user_ns, le32_to_cpu(request.key.uid));
		package = request.key.package;
	} else {
		uid = make_kuid(&init_user_ns, le32_to_cpu(request.v3.uid));
		package = request.v3.package;
	}
	if (!uid_valid(uid) || !package[0] || !memchr(package, '\0', IORAP2_V3_NAME_BYTES))
		return -EINVAL;
	record = iorap2_find_record(uid, package);
	size = record ? (legacy ? record->legacy.size : record->size) : 0;
	if (sizing) {
		if (!size)
			return -ENOENT;
		if (legacy) {
			struct iorap2_legacy_size __user *reply = arg;

			if (put_user(cpu_to_le64(size), &reply->total_bytes))
				return -EFAULT;
		} else {
			request.v3.total_bytes = cpu_to_le64(size);
			if (copy_to_user(arg, &request.v3, IORAP2_SIZE_BYTES))
				return -EFAULT;
		}
		client->legacy = legacy;
		client->generation = record->generation;
		return 0;
	}
	capacity = legacy ? request.old.total_bytes : request.v3.total_bytes;
	if (!size || client->generation != record->generation || le64_to_cpu(capacity) != size)
		return -EAGAIN;
	if (legacy)
		ret = iorap2_copy_legacy(record, arg);
	else
		ret = copy_to_user(arg, record->wire, size) ? -EFAULT : 0;
	if (ret)
		return ret;
	client->generation = 0;
	iorap2_served++;
	return 0;
}

static long iorap2_ioctl(struct file *file, unsigned int cmd, unsigned long param)
{
	void __user *arg = (void __user *)param;
	int ret;

	if (!iorap2_authorized())
		return -EACCES;
	if (cmd == IORAP2_V3_GET_VERSION)
		return put_user(cpu_to_le32(IORAP2_V3_VERSION), (__le32 __user *)arg);
	ret = mutex_lock_interruptible(&iorap2_ioctl_lock);
	if (ret)
		return ret;
	switch (cmd) {
	case IORAP2_V3_START:
	case IORAP2_V3_CLEAR:
	case IORAP2_V3_FINISH:
		ret = iorap2_control(cmd, arg);
		break;
	case IORAP2_V3_GET_SIZE:
	case IORAP2_V3_GET_RECORD:
		ret = iorap2_query(file->private_data, cmd, arg);
		break;
	default:
		ret = -ENOTTY;
		break;
	}
	mutex_unlock(&iorap2_ioctl_lock);
	return ret;
}

static int iorap2_open(struct inode *inode, struct file *file)
{
	struct iorap2_client *client;

	if (!iorap2_authorized())
		return -EACCES;
	client = kzalloc(sizeof(*client), GFP_KERNEL);
	if (!client)
		return -ENOMEM;
	file->private_data = client;
	return 0;
}

static int iorap2_release(struct inode *inode, struct file *file)
{
	kfree(file->private_data);
	return 0;
}

static const struct file_operations iorap2_fops = {
	.owner = THIS_MODULE,
	.open = iorap2_open,
	.release = iorap2_release,
	.unlocked_ioctl = iorap2_ioctl,
	.llseek = noop_llseek,
};

static struct miscdevice iorap2_device = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "iorap_dev",
	.fops = &iorap2_fops,
	.mode = 0660,
};

static int iorap2_show(struct seq_file *m, void *unused)
{
	seq_puts(m, "iorap version: 3.0.0\n");
	mutex_lock(&iorap2_ioctl_lock);
	seq_printf(m, "sailboat_iorap2 starts: %llu records: %llu served: %llu\n",
		   iorap2_starts, iorap2_published, iorap2_served);
	mutex_unlock(&iorap2_ioctl_lock);
	return 0;
}

static int __init iorap2_init(void)
{
	struct proc_dir_entry *collect;
	int ret;

	iorap2_proc = proc_mkdir("iorap_node", NULL);
	if (!iorap2_proc)
		return -ENOMEM;
	collect = proc_create_single("collect", 0444, iorap2_proc, iorap2_show);
	if (!collect) {
		ret = -ENOMEM;
		goto remove_proc;
	}
	ret = register_trace_android_vh_filemap_read(iorap2_read, NULL);
	if (ret)
		goto remove_proc;
	ret = register_trace_android_vh_filemap_map_pages(iorap2_map, NULL);
	if (ret)
		goto unregister_read;
	ret = misc_register(&iorap2_device);
	if (!ret)
		return 0;
	unregister_trace_android_vh_filemap_map_pages(iorap2_map, NULL);
unregister_read:
	unregister_trace_android_vh_filemap_read(iorap2_read, NULL);
	tracepoint_synchronize_unregister();
remove_proc:
	proc_remove(iorap2_proc);
	return ret;
}

static void __exit iorap2_exit(void)
{
	unsigned int i;

	misc_deregister(&iorap2_device);
	proc_remove(iorap2_proc);
	unregister_trace_android_vh_filemap_map_pages(iorap2_map, NULL);
	unregister_trace_android_vh_filemap_read(iorap2_read, NULL);
	tracepoint_synchronize_unregister();
	cancel_delayed_work_sync(&iorap2_expiry);
	for (i = 0; i < ARRAY_SIZE(iorap2_active); i++)
		iorap2_free_capture(iorap2_detach(i));
	for (i = 0; i < ARRAY_SIZE(iorap2_records); i++)
		iorap2_free_record(&iorap2_records[i]);
}

module_init(iorap2_init);
module_exit(iorap2_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Sailboat HyperOS iorap2 V3 launch recorder");
