// SPDX-License-Identifier: GPL-2.0
/*
 * /proc/perflock_records: ring buffer of the last MAX_RECORD_NUM perf lock
 * messages written by the vendor perf HAL, each stamped with the wall-clock
 * time it was written. Ported from the Xiaomi msm-5.4 kernel.
 */

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/time.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>

#define MAX_RECORD_NUM		2048
#define MAX_ONE_RECORD_SIZE	128

struct perflock_records_buff {
	char msg[MAX_ONE_RECORD_SIZE];
	time64_t key_time;
};

static DEFINE_SPINLOCK(plr_lock);
static struct perflock_records_buff plr_buff[MAX_RECORD_NUM];
static u32 plr_num;
static u32 index_head;
static u32 index_tail;
static u32 index_next;

static void perflock_record(const char *perflock_msg)
{
	struct timespec64 ts;

	if (!perflock_msg)
		return;

	if (!spin_trylock(&plr_lock))
		return;

	ktime_get_real_ts64(&ts);
	index_tail = index_next;
	plr_buff[index_next].key_time = ts.tv_sec;
	strscpy(plr_buff[index_next].msg, perflock_msg, MAX_ONE_RECORD_SIZE);

	if (++index_next >= MAX_RECORD_NUM)
		index_next = 0;

	plr_num++;
	if (plr_num >= MAX_RECORD_NUM) {
		plr_num = MAX_RECORD_NUM;
		index_head = index_tail + 1;
		if (index_head >= MAX_RECORD_NUM)
			index_head = 0;
	}

	spin_unlock(&plr_lock);
}

static void perflock_show_one(struct seq_file *seq, u32 i)
{
	struct tm tm;

	time64_to_tm(plr_buff[i].key_time, 0, &tm);
	seq_printf(seq, "%ld-%02d-%02d %02d:%02d:%02d UTC { %s }\n",
		   tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
		   tm.tm_hour, tm.tm_min, tm.tm_sec, plr_buff[i].msg);
}

static int perflock_records_show(struct seq_file *seq, void *v)
{
	u32 i;

	spin_lock(&plr_lock);
	if (plr_num < MAX_RECORD_NUM) {
		for (i = 0; i < plr_num; i++)
			perflock_show_one(seq, i);
	} else {
		for (i = index_head; i < MAX_RECORD_NUM; i++)
			perflock_show_one(seq, i);

		if (index_head > index_tail) {
			for (i = 0; i <= index_tail; i++)
				perflock_show_one(seq, i);
		}
	}
	spin_unlock(&plr_lock);

	return 0;
}

static int perflock_records_open(struct inode *inode, struct file *file)
{
	return single_open(file, perflock_records_show, NULL);
}

static ssize_t perflock_records_write(struct file *file,
				      const char __user *userbuf,
				      size_t count, loff_t *data)
{
	char buf[MAX_ONE_RECORD_SIZE + 1] = {0};

	if (count > MAX_ONE_RECORD_SIZE)
		return -EINVAL;

	if (copy_from_user(buf, userbuf, count))
		return -EFAULT;

	perflock_record(buf);

	return count;
}

static const struct proc_ops perflock_records_ops = {
	.proc_open	= perflock_records_open,
	.proc_read	= seq_read,
	.proc_write	= perflock_records_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int __init perf_helper_init(void)
{
	if (!proc_create("perflock_records", 0660, NULL, &perflock_records_ops))
		pr_err("%s: create perflock_records node failed\n", __func__);

	return 0;
}

static void __exit perf_helper_exit(void)
{
	remove_proc_entry("perflock_records", NULL);
}

module_init(perf_helper_init);
module_exit(perf_helper_exit);

MODULE_DESCRIPTION("Xiaomi perf lock records");
MODULE_LICENSE("GPL");
