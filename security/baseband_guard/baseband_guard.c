// SPDX-License-Identifier: GPL-2.0-only
/*
 * Baseband Guard LSM - block partition write protection for Android
 *
 * Based on Baseband-guard by vc-teahouse / showdo, cleaned up for
 * mainline Linux 6.12 LSM static-call and RCU infrastructure.
 */

#define pr_fmt(fmt) "baseband_guard: " fmt

#include <asm/barrier.h>
#include <linux/atomic.h>
#include <linux/binfmts.h>
#include <linux/blk_types.h>
#include <linux/blkdev.h>
#ifdef CONFIG_BOOT_CONFIG
#include <linux/bootconfig.h>
#endif
#include <linux/cred.h>
#include <linux/dcache.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/gfp.h>
#include <linux/hashtable.h>
#include <linux/init.h>
#include <linux/lsm_hooks.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/namei.h>
#include <linux/notifier.h>
#include <linux/pid.h>
#include <linux/preempt.h>
#include <linux/ratelimit.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/security.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uidgid.h>
#include <scsi/scsi_ioctl.h>
#include <scsi/sg.h>
#include <uapi/linux/blkpg.h>
#include <uapi/linux/cdrom.h>
#include <uapi/linux/fs.h>
#include <uapi/linux/mount.h>

/* Internal LSM ID outside UAPI LSM_ID_* range (include/uapi/linux/lsm.h) */
#define LSM_ID_BASEBAND_GUARD	995
#define BBG_MAX_CACHED_DEVS	128

struct bbg_cred_security {
	u8 untrusted;
};

struct bbg_dev_node {
	dev_t dev;
	struct hlist_node node;
	struct rcu_head rcu;
};

static struct lsm_blob_sizes bbg_blob_sizes __ro_after_init = {
	.lbs_cred = sizeof(struct bbg_cred_security),
};

static const struct lsm_id bbg_lsmid = {
	.name = "baseband_guard",
	.id = LSM_ID_BASEBAND_GUARD,
};

static DEFINE_HASHTABLE(allowed_devs, 7);
static DEFINE_SPINLOCK(allowed_devs_lock);
static atomic_t allowed_devs_count = ATOMIC_INIT(0);

static u32 bbg_kernel_sid __read_mostly;
static u32 bbg_init_sid __read_mostly;
static bool bbg_policy_ready __read_mostly;

static u32 bbg_su_sid __read_mostly;
static u32 bbg_ksu_sid __read_mostly;
static u32 bbg_magisk_sid __read_mostly;

static const char *bbg_cached_slot_suffix __ro_after_init;

static const char * const bbg_allowlist_partitions[] = {
#ifndef CONFIG_BBG_BLOCK_BOOT
	"boot",
	"init_boot",
	"vendor_boot",
	"vendor_kernel_boot",
#endif
	"dtbo",
	"userdata",
	"cache",
	"metadata",
	"misc",
	"vbmeta",
	"vbmeta_system",
	"vbmeta_vendor",
#ifndef CONFIG_BBG_BLOCK_RECOVERY
	"recovery",
#endif
};

static const char * const bbg_virtual_disk_prefixes[] = {
	"zram",
	"loop",
	"dm-",
	"ram",
};

static inline struct bbg_cred_security *bbg_cred(const struct cred *cred)
{
	if (unlikely(!cred || !cred->security))
		return NULL;
	return cred->security + bbg_blob_sizes.lbs_cred;
}

static void bbg_resolve_single_sid(const char *ctx, u32 ksid, u32 isid,
				   u32 *cached_sid)
{
	u32 sid = 0;

	if (!security_secctx_to_secid(ctx, strlen(ctx), &sid) &&
	    sid && sid != ksid && sid != isid)
		WRITE_ONCE(*cached_sid, sid);
	else
		WRITE_ONCE(*cached_sid, 0);
}

/*
 * Refresh cached SELinux SIDs whenever userspace loads or reloads /sepolicy.
 * KernelSU / SukiSU-Nova may also inject u:r:ksu:s0 directly into policydb
 * after /sepolicy load without firing LSM_POLICY_CHANGE, so sleepable task
 * hooks retain a lazy fallback in bbg_try_resolve_sid() for unresolved SIDs.
 */
static int bbg_lsm_policy_notifier(struct notifier_block *nb,
				   unsigned long event, void *data)
{
	u32 ksid = 0, isid = 0;

	if (event != LSM_POLICY_CHANGE)
		return NOTIFY_DONE;

	if (security_secctx_to_secid("u:r:kernel:s0",
				     strlen("u:r:kernel:s0"), &ksid) || !ksid)
		return NOTIFY_OK;

	if (security_secctx_to_secid("u:r:init:s0",
				     strlen("u:r:init:s0"), &isid) || !isid)
		return NOTIFY_OK;

	if (ksid == isid)
		return NOTIFY_OK;

	WRITE_ONCE(bbg_kernel_sid, ksid);
	WRITE_ONCE(bbg_init_sid, isid);
	bbg_resolve_single_sid("u:r:su:s0", ksid, isid, &bbg_su_sid);
	bbg_resolve_single_sid("u:r:ksu:s0", ksid, isid, &bbg_ksu_sid);
	bbg_resolve_single_sid("u:r:magisk:s0", ksid, isid, &bbg_magisk_sid);
	smp_store_release(&bbg_policy_ready, true);

	return NOTIFY_OK;
}

static struct notifier_block bbg_lsm_nb = {
	.notifier_call = bbg_lsm_policy_notifier,
};

/*
 * Before SELinux loads /sepolicy (!selinux_initialized()),
 * security_secctx_to_secid() returns 0 with *sid = SECINITSID_KERNEL (1)
 * for every non-initial context string.  Probe two distinct mandatory
 * domains ("u:r:kernel:s0" and "u:r:init:s0") and treat policy as ready
 * only once both resolve to non-zero, distinct SIDs.
 */
static bool bbg_selinux_policy_ready(bool may_resolve)
{
	u32 ksid = 0, isid = 0;

	if (likely(smp_load_acquire(&bbg_policy_ready)))
		return true;

	if (!may_resolve || !in_task())
		return false;

	if (security_secctx_to_secid("u:r:kernel:s0",
				     strlen("u:r:kernel:s0"), &ksid) || !ksid)
		return false;

	if (security_secctx_to_secid("u:r:init:s0",
				     strlen("u:r:init:s0"), &isid) || !isid)
		return false;

	if (ksid == isid)
		return false;

	WRITE_ONCE(bbg_kernel_sid, ksid);
	WRITE_ONCE(bbg_init_sid, isid);
	smp_store_release(&bbg_policy_ready, true);
	return true;
}

static void bbg_try_resolve_sid(const char *ctx, u32 *cached_sid)
{
	u32 sid = 0;

	if (likely(READ_ONCE(*cached_sid)))
		return;

	if (!in_task())
		return;

	if (!security_secctx_to_secid(ctx, strlen(ctx), &sid) &&
	    sid &&
	    sid != READ_ONCE(bbg_kernel_sid) &&
	    sid != READ_ONCE(bbg_init_sid))
		WRITE_ONCE(*cached_sid, sid);
}

static bool bbg_sid_is_untrusted(u32 sid, bool may_resolve)
{
	u32 su_sid, ksu_sid, magisk_sid;

	if (!sid || !bbg_selinux_policy_ready(may_resolve))
		return false;

	if (sid == READ_ONCE(bbg_kernel_sid) ||
	    sid == READ_ONCE(bbg_init_sid))
		return false;

	su_sid = READ_ONCE(bbg_su_sid);
	ksu_sid = READ_ONCE(bbg_ksu_sid);
	magisk_sid = READ_ONCE(bbg_magisk_sid);

	if ((su_sid && sid == su_sid) ||
	    (ksu_sid && sid == ksu_sid) ||
	    (magisk_sid && sid == magisk_sid))
		return true;

	if (!may_resolve || !in_task())
		return false;

	if (!su_sid)
		bbg_try_resolve_sid("u:r:su:s0", &bbg_su_sid);
	if (!ksu_sid)
		bbg_try_resolve_sid("u:r:ksu:s0", &bbg_ksu_sid);
	if (!magisk_sid)
		bbg_try_resolve_sid("u:r:magisk:s0", &bbg_magisk_sid);

	su_sid = READ_ONCE(bbg_su_sid);
	ksu_sid = READ_ONCE(bbg_ksu_sid);
	magisk_sid = READ_ONCE(bbg_magisk_sid);

	return (su_sid && sid == su_sid) ||
	       (ksu_sid && sid == ksu_sid) ||
	       (magisk_sid && sid == magisk_sid);
}

static bool bbg_current_is_untrusted(bool may_resolve)
{
	const struct cred *cred;
	const struct bbg_cred_security *tsec;
	u32 sid = 0;

	if (unlikely(is_global_init(current)))
		return false;

	cred = current_cred();
	tsec = bbg_cred(cred);
	if (tsec && tsec->untrusted)
		return true;

	if (!uid_eq(cred->uid, GLOBAL_ROOT_UID) &&
	    !uid_eq(cred->euid, GLOBAL_ROOT_UID))
		return false;

	security_cred_getsecid(cred, &sid);
	return bbg_sid_is_untrusted(sid, may_resolve);
}

static bool bbg_allow_cache_has(dev_t dev)
{
	struct bbg_dev_node *entry;
	bool found = false;

	rcu_read_lock();
	hash_for_each_possible_rcu(allowed_devs, entry, node, (u64)dev) {
		if (entry->dev == dev) {
			found = true;
			break;
		}
	}
	rcu_read_unlock();

	return found;
}

static void bbg_allow_cache_add(dev_t dev)
{
	struct bbg_dev_node *entry, *cur;
	unsigned long flags;

	if (!dev || atomic_read(&allowed_devs_count) >= BBG_MAX_CACHED_DEVS ||
	    bbg_allow_cache_has(dev))
		return;

	entry = kmalloc(sizeof(*entry), GFP_ATOMIC);
	if (!entry)
		return;
	entry->dev = dev;

	spin_lock_irqsave(&allowed_devs_lock, flags);
	if (atomic_read(&allowed_devs_count) >= BBG_MAX_CACHED_DEVS) {
		spin_unlock_irqrestore(&allowed_devs_lock, flags);
		kfree(entry);
		return;
	}
	hash_for_each_possible(allowed_devs, cur, node, (u64)dev) {
		if (cur->dev == dev) {
			spin_unlock_irqrestore(&allowed_devs_lock, flags);
			kfree(entry);
			return;
		}
	}
	atomic_inc(&allowed_devs_count);
	hash_add_rcu(allowed_devs, &entry->node, (u64)dev);
	spin_unlock_irqrestore(&allowed_devs_lock, flags);
}

static const char * __init bbg_parse_slot_suffix_val(const char *val)
{
	if (!val)
		return NULL;
	if (val[0] == '_' && (val[1] == 'a' || val[1] == 'b') &&
	    (val[2] == '\0' || val[2] == ' ' || val[2] == '\n'))
		return (val[1] == 'a') ? "_a" : "_b";
	return NULL;
}

static void __init bbg_detect_slot_suffix(void)
{
	static const char key[] = "androidboot.slot_suffix=";
	const char *p;

#ifdef CONFIG_BOOT_CONFIG
	p = xbc_find_value("androidboot.slot_suffix", NULL);
	if (p) {
		bbg_cached_slot_suffix = bbg_parse_slot_suffix_val(p);
		if (bbg_cached_slot_suffix)
			return;
	}
#endif
	p = saved_command_line;
	while (p && *p) {
		if ((p == saved_command_line || p[-1] == ' ') &&
		    !strncmp(p, key, sizeof(key) - 1)) {
			bbg_cached_slot_suffix =
				bbg_parse_slot_suffix_val(p + sizeof(key) - 1);
			if (bbg_cached_slot_suffix)
				return;
		}
		p = strchr(p, ' ');
		if (p)
			p++;
	}
}

static bool bbg_name_matches_with_suffix(const char *part, size_t part_len,
					 const char *base, const char *suffix)
{
	size_t base_len = strlen(base);
	size_t suffix_len = strlen(suffix);

	if (part_len != base_len + suffix_len)
		return false;

	return !memcmp(part, base, base_len) &&
	       !memcmp(part + base_len, suffix, suffix_len);
}

static bool bbg_partition_in_allowlist(const char *name, size_t max_len)
{
	const char *slot_suffix = bbg_cached_slot_suffix;
	size_t name_len;
	size_t i;

	if (!name || !max_len)
		return false;

	name_len = strnlen(name, max_len);
	if (!name_len || name_len == max_len)
		return false;

	for (i = 0; i < ARRAY_SIZE(bbg_allowlist_partitions); i++) {
		const char *allowed = bbg_allowlist_partitions[i];
		size_t allowed_len = strlen(allowed);

		if (name_len == allowed_len &&
		    !memcmp(name, allowed, name_len))
			return true;

		if (slot_suffix) {
			if (bbg_name_matches_with_suffix(name, name_len,
							 allowed, slot_suffix))
				return true;
			continue;
		}

		if (bbg_name_matches_with_suffix(name, name_len, allowed, "_a") ||
		    bbg_name_matches_with_suffix(name, name_len, allowed, "_b"))
			return true;
	}

	return false;
}

static bool bbg_dev_is_allowed(dev_t dev)
{
	const struct partition_meta_info *info;
	struct block_device *bdev;
	bool allowed = false;
	size_t i;

	if (!dev)
		return false;

	if (bbg_allow_cache_has(dev))
		return true;

	bdev = blkdev_get_no_open(dev);
	if (IS_ERR_OR_NULL(bdev))
		return false;

	if (bdev->bd_disk) {
		const char *disk_name = bdev->bd_disk->disk_name;

		for (i = 0; i < ARRAY_SIZE(bbg_virtual_disk_prefixes); i++) {
			const char *pfx = bbg_virtual_disk_prefixes[i];

			if (!strncmp(disk_name, pfx, strlen(pfx))) {
				allowed = true;
				break;
			}
		}
	}

	if (!allowed) {
		info = READ_ONCE(bdev->bd_meta_info);
		if (info)
			allowed = bbg_partition_in_allowlist(info->volname,
							     sizeof(info->volname));
	}

	blkdev_put_no_open(bdev);

	if (allowed)
		bbg_allow_cache_add(dev);

	return allowed;
}

/*
 * Never call get_cmdline() here: bbg_file_mprotect() runs with current->mm's
 * mmap_write_lock held, where get_cmdline()'s mmap_read_lock_killable() would
 * self-deadlock on the RWSEM.
 */
static int bbg_deny(const char *why, struct file *file, dev_t dev,
		    unsigned int cmd)
{
	const int buflen = 256;
	char *pathbuf = kmalloc(buflen, GFP_NOWAIT);
	const char *path = "?";

	if (file && pathbuf) {
		char *p = d_path(&file->f_path, pathbuf, buflen);

		if (!IS_ERR(p))
			path = p;
	}

	if (cmd)
		pr_warn_ratelimited("deny %s cmd=0x%x dev=%u:%u path=%s pid=%d comm=%s\n",
				    why, cmd, MAJOR(dev), MINOR(dev), path,
				    current->pid, current->comm);
	else
		pr_warn_ratelimited("deny %s dev=%u:%u path=%s pid=%d comm=%s\n",
				    why, MAJOR(dev), MINOR(dev), path,
				    current->pid, current->comm);

	kfree(pathbuf);
	return -EPERM;
}

static int bbg_file_open(struct file *file)
{
	struct inode *inode;

	if (!file || !(file->f_mode & FMODE_WRITE))
		return 0;

	inode = file_inode(file);
	if (likely(!inode || !S_ISBLK(inode->i_mode)))
		return 0;

	if (likely(!bbg_current_is_untrusted(true)))
		return 0;

	if (bbg_dev_is_allowed(inode->i_rdev))
		return 0;

	return bbg_deny("writable open on protected partition", file,
			inode->i_rdev, 0);
}

static int bbg_file_permission(struct file *file, int mask)
{
	struct inode *inode;

	if (!(mask & MAY_WRITE) || !file)
		return 0;

	inode = file_inode(file);
	if (likely(!S_ISBLK(inode->i_mode)))
		return 0;

	if (likely(!bbg_current_is_untrusted(true)))
		return 0;

	if (bbg_dev_is_allowed(inode->i_rdev))
		return 0;

	return bbg_deny("write to protected partition", file,
			inode->i_rdev, 0);
}

static int bbg_inode_setattr(struct mnt_idmap *idmap, struct dentry *dentry,
			     struct iattr *iattr)
{
	struct inode *inode = d_backing_inode(dentry);

	if (likely(!inode || !S_ISBLK(inode->i_mode)))
		return 0;

	if (likely(!bbg_current_is_untrusted(true)))
		return 0;

	if (bbg_dev_is_allowed(inode->i_rdev))
		return 0;

	return bbg_deny("setattr on protected partition", NULL,
			inode->i_rdev, 0);
}

static bool bbg_is_destructive_ioctl(unsigned int cmd)
{
	switch (cmd) {
	case BLKDISCARD:
	case BLKSECDISCARD:
	case BLKZEROOUT:
	case BLKPG:
	case BLKRRPART:
	case BLKROSET:
	case SG_IO:
	case SCSI_IOCTL_SEND_COMMAND:
	case CDROM_SEND_PACKET:
		return true;
	default:
		return false;
	}
}

static int bbg_file_ioctl(struct file *file, unsigned int cmd,
			  unsigned long arg)
{
	struct inode *inode;

	if (!file)
		return 0;

	inode = file_inode(file);
	if (likely(!S_ISBLK(inode->i_mode)))
		return 0;

	if (!bbg_is_destructive_ioctl(cmd))
		return 0;

	if (likely(!bbg_current_is_untrusted(true)))
		return 0;

	if (bbg_dev_is_allowed(inode->i_rdev))
		return 0;

	return bbg_deny("destructive ioctl on protected partition", file,
			inode->i_rdev, cmd);
}

static int bbg_file_ioctl_compat(struct file *file, unsigned int cmd,
				 unsigned long arg)
{
	return bbg_file_ioctl(file, cmd, arg);
}

static int bbg_mmap_file(struct file *file, unsigned long reqprot,
			 unsigned long prot, unsigned long flags)
{
	unsigned long map_type = flags & MAP_TYPE;
	struct inode *inode;

	if (likely(!file || !(prot & PROT_WRITE)))
		return 0;

	if (map_type != MAP_SHARED && map_type != MAP_SHARED_VALIDATE)
		return 0;

	inode = file_inode(file);
	if (likely(!S_ISBLK(inode->i_mode)))
		return 0;

	if (likely(!bbg_current_is_untrusted(true)))
		return 0;

	if (bbg_dev_is_allowed(inode->i_rdev))
		return 0;

	return bbg_deny("shared writable mmap on protected partition",
			file, inode->i_rdev, 0);
}

static int bbg_file_mprotect(struct vm_area_struct *vma,
			     unsigned long reqprot, unsigned long prot)
{
	struct inode *inode;

	if (likely(!vma || !(prot & PROT_WRITE) ||
		   !(vma->vm_flags & VM_SHARED) || !vma->vm_file))
		return 0;

	inode = file_inode(vma->vm_file);
	if (likely(!S_ISBLK(inode->i_mode)))
		return 0;

	if (likely(!bbg_current_is_untrusted(false)))
		return 0;

	if (bbg_dev_is_allowed(inode->i_rdev))
		return 0;

	return bbg_deny("shared writable mprotect on protected partition",
			vma->vm_file, inode->i_rdev, 0);
}

static int bbg_sb_mount(const char *dev_name, const struct path *path,
			const char *type, unsigned long flags, void *data)
{
	struct path dev_path;
	struct inode *inode;
	int ret = 0;

	if (flags & MS_RDONLY)
		return 0;

	if (flags & (MS_BIND | MS_MOVE | MS_SHARED |
		     MS_PRIVATE | MS_SLAVE | MS_UNBINDABLE))
		return 0;

	if (flags & MS_REMOUNT) {
		struct super_block *sb;

		if (!path || !path->mnt || !path->mnt->mnt_sb)
			return 0;
		sb = path->mnt->mnt_sb;
		if (!sb->s_bdev)
			return 0;
		if (likely(!bbg_current_is_untrusted(true)))
			return 0;
		if (bbg_dev_is_allowed(sb->s_bdev->bd_dev))
			return 0;
		return bbg_deny("rw remount of protected partition", NULL,
				sb->s_bdev->bd_dev, 0);
	}

	if (!dev_name || !*dev_name)
		return 0;

	if (likely(!bbg_current_is_untrusted(true)))
		return 0;

	if (kern_path(dev_name, LOOKUP_FOLLOW, &dev_path))
		return 0;

	inode = d_backing_inode(dev_path.dentry);
	if (inode && S_ISBLK(inode->i_mode) && !bbg_dev_is_allowed(inode->i_rdev))
		ret = bbg_deny("rw mount of protected partition", NULL,
			       inode->i_rdev, 0);

	path_put(&dev_path);
	return ret;
}

static int bbg_cred_prepare(struct cred *new, const struct cred *old,
			    gfp_t gfp)
{
	struct bbg_cred_security *new_tsec = bbg_cred(new);
	const struct bbg_cred_security *old_tsec = bbg_cred(old);

	if (likely(new_tsec && old_tsec)) {
		*new_tsec = *old_tsec;
		if (!new_tsec->untrusted && !is_global_init(current) &&
		    (uid_eq(old->uid, GLOBAL_ROOT_UID) ||
		     uid_eq(old->euid, GLOBAL_ROOT_UID))) {
			bool may_resolve = gfpflags_allow_blocking(gfp) && in_task();
			u32 old_sid = 0;

			security_cred_getsecid(old, &old_sid);
			if (unlikely(bbg_sid_is_untrusted(old_sid, may_resolve)))
				new_tsec->untrusted = 1;
		}
	}
	return 0;
}

static void bbg_cred_transfer(struct cred *new, const struct cred *old)
{
	struct bbg_cred_security *new_tsec = bbg_cred(new);
	const struct bbg_cred_security *old_tsec = bbg_cred(old);

	if (likely(new_tsec && old_tsec))
		*new_tsec = *old_tsec;
}

static int bbg_bprm_creds_for_exec(struct linux_binprm *bprm)
{
	const struct cred *old_cred = current_cred();
	const struct bbg_cred_security *old_tsec = bbg_cred(old_cred);
	struct bbg_cred_security *new_tsec = bbg_cred(bprm->cred);
	u32 old_sid = 0, new_sid = 0;

	if (unlikely(!new_tsec))
		return 0;

	if (unlikely(is_global_init(current))) {
		new_tsec->untrusted = 0;
		return 0;
	}

	new_tsec->untrusted = old_tsec ? old_tsec->untrusted : 0;
	if (new_tsec->untrusted)
		return 0;

	/* Only root transitions can originate from or enter su/ksu/magisk */
	if (!uid_eq(old_cred->uid, GLOBAL_ROOT_UID) &&
	    !uid_eq(old_cred->euid, GLOBAL_ROOT_UID) &&
	    !uid_eq(bprm->cred->uid, GLOBAL_ROOT_UID) &&
	    !uid_eq(bprm->cred->euid, GLOBAL_ROOT_UID))
		return 0;

	if (!bbg_selinux_policy_ready(true))
		return 0;

	security_cred_getsecid(old_cred, &old_sid);
	security_cred_getsecid(bprm->cred, &new_sid);

	if (unlikely(bbg_sid_is_untrusted(old_sid, true) ||
		     bbg_sid_is_untrusted(new_sid, true)))
		new_tsec->untrusted = 1;

	return 0;
}

static struct security_hook_list bbg_hooks[] __ro_after_init = {
	LSM_HOOK_INIT(file_open, bbg_file_open),
	LSM_HOOK_INIT(file_permission, bbg_file_permission),
	LSM_HOOK_INIT(file_ioctl, bbg_file_ioctl),
	LSM_HOOK_INIT(file_ioctl_compat, bbg_file_ioctl_compat),
	LSM_HOOK_INIT(mmap_file, bbg_mmap_file),
	LSM_HOOK_INIT(file_mprotect, bbg_file_mprotect),
	LSM_HOOK_INIT(inode_setattr, bbg_inode_setattr),
	LSM_HOOK_INIT(sb_mount, bbg_sb_mount),
	LSM_HOOK_INIT(bprm_creds_for_exec, bbg_bprm_creds_for_exec),
	LSM_HOOK_INIT(cred_prepare, bbg_cred_prepare),
	LSM_HOOK_INIT(cred_transfer, bbg_cred_transfer),
};

static int __init bbg_init(void)
{
	bbg_detect_slot_suffix();
	register_blocking_lsm_notifier(&bbg_lsm_nb);
	security_add_hooks(bbg_hooks, ARRAY_SIZE(bbg_hooks), &bbg_lsmid);
	pr_info("initialized block partition write protection\n");
	return 0;
}

DEFINE_LSM(baseband_guard) = {
	.name = "baseband_guard",
	.init = bbg_init,
	.blobs = &bbg_blob_sizes,
};
