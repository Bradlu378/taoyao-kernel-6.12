// SPDX-License-Identifier: GPL-2.0-only
/*
 * Vendor services start and hold remote processors through /dev/subsys_<name> and read them in
 * /sys/bus/msm_subsys: give that interface to the remote processors listed in the device tree.
 *
 * A child may fix its subsysN with qcom,subsys-id, so the device lands where msm-5.4 put it
 * (/sys/devices/platform/soc/<PIL node>/subsysN): the vendor SELinux policy labels the name,
 * restart_level and wakeup files by those paths. The attributes and the "ssr(<name>)" wakeup
 * source are the ones msm-5.4's subsystem_restart gave each subsystem.
 */

#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/idr.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/panic.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/remoteproc.h>
#include <linux/remoteproc/qcom_rproc.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>

enum msm_subsys_state {
	SUBSYS_OFFLINING,
	SUBSYS_OFFLINE,
	SUBSYS_ONLINE,
};

static const char * const subsys_states[] = {
	[SUBSYS_OFFLINING] = "OFFLINING",
	[SUBSYS_OFFLINE] = "OFFLINE",
	[SUBSYS_ONLINE] = "ONLINE",
};

struct msm_subsys {
	struct device dev;
	struct device chardev;
	struct cdev cdev;
	struct rproc *rproc;
	const char *name;
	struct notifier_block ssr_nb;
	void *ssr_cookie;
	struct wakeup_source *ws;
	int state;
	int id;
	bool system_debug;
};

struct msm_subsys_group {
	dev_t devt;
	int nr;
	int count;
	struct msm_subsys *subsys[] __counted_by(nr);
};

static DEFINE_IDA(subsys_ida);

#define to_msm_subsys(d) container_of(d, struct msm_subsys, dev)

/* How long the "ssr(<name>)" wakeup source holds the system for one restart at most */
#define MSM_SUBSYS_SSR_WAKE_MS	30000

static ssize_t name_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", to_msm_subsys(dev)->name);
}
static DEVICE_ATTR_RO(name);

static ssize_t state_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", subsys_states[READ_ONCE(to_msm_subsys(dev)->state)]);
}
static DEVICE_ATTR_RO(state);

static bool restart_level_is(const char *buf, size_t count, const char *level)
{
	size_t len = strlen(level);

	if (count && buf[count - 1] == '\n')
		count--;
	return count == len && !strncasecmp(buf, level, len);
}

static ssize_t crash_count_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(to_msm_subsys(dev)->rproc->crash_cnt));
}
static DEVICE_ATTR_RO(crash_count);

/* SYSTEM: a crash of the processor restarts the phone, RELATED: only the processor restarts */
static ssize_t restart_level_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", to_msm_subsys(dev)->rproc->recovery_disabled ?
			  "SYSTEM" : "RELATED");
}

static ssize_t restart_level_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct rproc *rproc = to_msm_subsys(dev)->rproc;
	bool disabled;

	if (restart_level_is(buf, count, "SYSTEM"))
		disabled = true;
	else if (restart_level_is(buf, count, "RELATED"))
		disabled = false;
	else
		return -EPERM;

	mutex_lock(&rproc->lock);
	rproc->recovery_disabled = disabled;
	mutex_unlock(&rproc->lock);

	return count;
}
static DEVICE_ATTR_RW(restart_level);

/* msm-5.4 named the image without directory and extension: "modem" for modem.mdt */
static ssize_t firmware_name_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct rproc *rproc = to_msm_subsys(dev)->rproc;
	const char *base, *ext;
	ssize_t ret;

	mutex_lock(&rproc->lock);
	base = kbasename(rproc->firmware ?: "");
	ext = strrchr(base, '.');
	ret = sysfs_emit(buf, "%.*s\n", ext ? (int)(ext - base) : (int)strlen(base), base);
	mutex_unlock(&rproc->lock);

	return ret;
}

/* A bare name keeps the directory and extension of the current image; it loads on the next boot */
static ssize_t firmware_name_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct rproc *rproc = to_msm_subsys(dev)->rproc;
	size_t len = strcspn(buf, "\n");
	const char *cur, *base, *ext;
	char *name;
	int ret;

	if (!len)
		return -EINVAL;

	mutex_lock(&rproc->lock);
	cur = rproc->firmware ?: "";
	base = kbasename(cur);
	ext = strrchr(base, '.');
	if (memchr(buf, '/', len))
		base = cur;
	if (memchr(buf, '.', len))
		ext = NULL;
	name = kasprintf(GFP_KERNEL, "%.*s%.*s%s", (int)(base - cur), cur, (int)len, buf,
			 ext ?: "");
	mutex_unlock(&rproc->lock);
	if (!name)
		return -ENOMEM;

	ret = rproc_set_firmware(rproc, name);
	kfree(name);

	return ret ? ret : count;
}
static DEVICE_ATTR_RW(firmware_name);

/* "set": a crash of the processor panics the phone for a full ramdump, "reset": it does not */
static ssize_t system_debug_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	bool set = READ_ONCE(to_msm_subsys(dev)->system_debug);

	return sysfs_emit(buf, "%s\n", set ? "set" : "reset");
}

static ssize_t system_debug_store(struct device *dev, struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct msm_subsys *subsys = to_msm_subsys(dev);

	if (restart_level_is(buf, count, "set"))
		WRITE_ONCE(subsys->system_debug, true);
	else if (restart_level_is(buf, count, "reset"))
		WRITE_ONCE(subsys->system_debug, false);
	else
		return -EPERM;

	return count;
}
static DEVICE_ATTR_RW(system_debug);

static struct attribute *msm_subsys_attrs[] = {
	&dev_attr_name.attr,
	&dev_attr_state.attr,
	&dev_attr_crash_count.attr,
	&dev_attr_restart_level.attr,
	&dev_attr_firmware_name.attr,
	&dev_attr_system_debug.attr,
	NULL,
};
ATTRIBUTE_GROUPS(msm_subsys);

static const struct bus_type msm_subsys_bus = {
	.name = "msm_subsys",
	.dev_groups = msm_subsys_groups,
};

/* ueventd names the node after this device: /dev/subsys_<name> */
static const struct class subsys_class = {
	.name = "subsys",
};

static int msm_subsys_open(struct inode *inode, struct file *file)
{
	struct msm_subsys *subsys = container_of(inode->i_cdev, struct msm_subsys, cdev);

	return rproc_boot(subsys->rproc);
}

static int msm_subsys_release(struct inode *inode, struct file *file)
{
	struct msm_subsys *subsys = container_of(inode->i_cdev, struct msm_subsys, cdev);
	int ret;

	ret = rproc_shutdown(subsys->rproc);
	if (ret)
		dev_err(&subsys->dev, "%s: dropping the vote failed: %d\n", subsys->name, ret);
	return ret;
}

static const struct file_operations msm_subsys_fops = {
	.owner = THIS_MODULE,
	.open = msm_subsys_open,
	.release = msm_subsys_release,
};

static void msm_subsys_set_state(struct msm_subsys *subsys, int state)
{
	if (READ_ONCE(subsys->state) == state)
		return;
	WRITE_ONCE(subsys->state, state);
	sysfs_notify(&subsys->dev.kobj, NULL, "state");
}

static int msm_subsys_ssr_notify(struct notifier_block *nb, unsigned long event, void *data)
{
	struct msm_subsys *subsys = container_of(nb, struct msm_subsys, ssr_nb);
	struct qcom_ssr_notify_data *notify = data;

	switch (event) {
	case QCOM_SSR_AFTER_POWERUP:
		msm_subsys_set_state(subsys, SUBSYS_ONLINE);
		__pm_relax(READ_ONCE(subsys->ws));
		break;
	case QCOM_SSR_BEFORE_SHUTDOWN:
		/* A normal stop is OFFLINING first, a crash goes to OFFLINE once it is down */
		if (!notify->crashed) {
			msm_subsys_set_state(subsys, SUBSYS_OFFLINING);
			break;
		}
		if (READ_ONCE(subsys->system_debug))
			panic("subsys-restart: %s crashed and system_debug is set", subsys->name);
		/* Held through the restart, as msm-5.4 held ssr(<name>), dropped once it is up */
		pm_wakeup_ws_event(READ_ONCE(subsys->ws), MSM_SUBSYS_SSR_WAKE_MS, false);
		break;
	case QCOM_SSR_AFTER_SHUTDOWN:
		msm_subsys_set_state(subsys, SUBSYS_OFFLINE);
		break;
	default:
		return NOTIFY_DONE;
	}
	return NOTIFY_OK;
}

static void msm_subsys_dev_release(struct device *dev)
{
	struct msm_subsys *subsys = to_msm_subsys(dev);

	rproc_put(subsys->rproc);
	ida_free(&subsys_ida, subsys->id);
	kfree_const(subsys->name);
	kfree(subsys);
}

static void msm_subsys_chardev_release(struct device *dev)
{
	struct msm_subsys *subsys = container_of(dev, struct msm_subsys, chardev);

	put_device(&subsys->dev);
}

static struct rproc *msm_subsys_get_rproc(struct device *dev, struct device_node *np)
{
	struct rproc *rproc;
	phandle rproc_ph;

	if (of_property_read_u32(np, "qcom,rproc-handle", &rproc_ph))
		return ERR_PTR(dev_err_probe(dev, -EINVAL, "%pOF: no qcom,rproc-handle\n", np));

	rproc = rproc_get_by_phandle(rproc_ph);
	if (!rproc)
		return ERR_PTR(dev_err_probe(dev, -EPROBE_DEFER, "%pOF: no processor yet\n", np));
	return rproc;
}

static struct msm_subsys *msm_subsys_add(struct device *dev, struct device_node *np, dev_t devt)
{
	struct msm_subsys *subsys;
	struct device *ws_parent;
	const char *ssr_name;
	struct rproc *rproc;
	char ws_name[40];
	u32 fixed_id;
	int ret;

	if (of_property_read_string(np, "qcom,ssr-name", &ssr_name))
		return ERR_PTR(dev_err_probe(dev, -EINVAL, "%pOF: no qcom,ssr-name\n", np));

	rproc = msm_subsys_get_rproc(dev, np);
	if (IS_ERR(rproc))
		return ERR_CAST(rproc);

	subsys = kzalloc(sizeof(*subsys), GFP_KERNEL);
	if (!subsys) {
		ret = -ENOMEM;
		goto put_rproc;
	}

	subsys->name = kstrdup_const(np->name, GFP_KERNEL);
	if (!subsys->name) {
		ret = -ENOMEM;
		goto free_subsys;
	}

	/* qcom,subsys-id keeps the subsysN msm-5.4 gave this processor */
	if (!of_property_read_u32(np, "qcom,subsys-id", &fixed_id)) {
		if (fixed_id > INT_MAX) {
			ret = -EINVAL;
			goto free_name;
		}
		ret = ida_alloc_range(&subsys_ida, fixed_id, fixed_id, GFP_KERNEL);
		if (ret == -ENOSPC)
			dev_err(dev, "%pOF: subsys%u is taken\n", np, fixed_id);
	} else {
		ret = ida_alloc(&subsys_ida, GFP_KERNEL);
	}
	if (ret < 0)
		goto free_name;
	subsys->id = ret;
	subsys->rproc = rproc;

	/* From here on the device release frees everything above */
	device_initialize(&subsys->dev);
	subsys->dev.bus = &msm_subsys_bus;
	subsys->dev.parent = rproc->dev.parent;
	subsys->dev.release = msm_subsys_dev_release;
	ret = dev_set_name(&subsys->dev, "subsys%d", subsys->id);
	if (ret)
		goto put_dev;

	subsys->ssr_nb.notifier_call = msm_subsys_ssr_notify;
	subsys->ssr_cookie = qcom_register_ssr_notifier(ssr_name, &subsys->ssr_nb);
	if (IS_ERR(subsys->ssr_cookie)) {
		ret = PTR_ERR(subsys->ssr_cookie);
		goto put_dev;
	}

	/* The notifier runs under the processor lock, so the state read here is never stale */
	mutex_lock(&rproc->lock);
	subsys->state = rproc->state == RPROC_RUNNING || rproc->state == RPROC_ATTACHED ?
			SUBSYS_ONLINE : SUBSYS_OFFLINE;
	mutex_unlock(&rproc->lock);

	ret = device_add(&subsys->dev);
	if (ret)
		goto unregister_ssr;

	/*
	 * Attach ssr(wpss) wakeup source to the parent wpss platform device
	 * where vendor sepolicy labels sysfs_wakeup.
	 */
	snprintf(ws_name, sizeof(ws_name), "ssr(%s)", subsys->name);
	ws_parent = IS_ENABLED(CONFIG_QCOM_MSM_SUBSYS_WPSS_PARENT_WAKEUP) &&
		    !strcmp(subsys->name, "wpss") ?
		    subsys->dev.parent : &subsys->dev;
	WRITE_ONCE(subsys->ws, wakeup_source_register(ws_parent, ws_name));
	if (!subsys->ws)
		dev_warn(&subsys->dev, "%s: no wakeup source\n", subsys->name);

	/* An open file holds the node, the node holds the device and with it the processor reference */
	device_initialize(&subsys->chardev);
	get_device(&subsys->dev);
	subsys->chardev.class = &subsys_class;
	subsys->chardev.parent = rproc->dev.parent;
	subsys->chardev.devt = devt;
	subsys->chardev.release = msm_subsys_chardev_release;
	cdev_init(&subsys->cdev, &msm_subsys_fops);
	ret = dev_set_name(&subsys->chardev, "subsys_%s", subsys->name);
	if (ret)
		goto put_chardev;
	ret = cdev_device_add(&subsys->cdev, &subsys->chardev);
	if (ret)
		goto put_chardev;

	return subsys;

put_chardev:
	put_device(&subsys->chardev);
	qcom_unregister_ssr_notifier(subsys->ssr_cookie, &subsys->ssr_nb);
	wakeup_source_unregister(subsys->ws);
	device_del(&subsys->dev);
	put_device(&subsys->dev);
	return ERR_PTR(ret);
unregister_ssr:
	qcom_unregister_ssr_notifier(subsys->ssr_cookie, &subsys->ssr_nb);
put_dev:
	put_device(&subsys->dev);
	return ERR_PTR(ret);

free_name:
	kfree_const(subsys->name);
free_subsys:
	kfree(subsys);
put_rproc:
	rproc_put(rproc);
	return ERR_PTR(ret);
}

static void msm_subsys_del(struct msm_subsys *subsys)
{
	cdev_device_del(&subsys->cdev, &subsys->chardev);
	put_device(&subsys->chardev);
	qcom_unregister_ssr_notifier(subsys->ssr_cookie, &subsys->ssr_nb);
	wakeup_source_unregister(subsys->ws);
	device_unregister(&subsys->dev);
}

static void msm_subsys_del_all(struct msm_subsys_group *group)
{
	while (group->count)
		msm_subsys_del(group->subsys[--group->count]);
	unregister_chrdev_region(group->devt, group->nr);
}

static int msm_subsys_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct msm_subsys_group *group;
	struct msm_subsys *subsys;
	struct rproc *rproc;
	int nr, pass, ret;

	nr = of_get_available_child_count(dev->of_node);
	if (!nr)
		return dev_err_probe(dev, -ENODEV, "no remote processors listed\n");

	/* Wait for every listed processor first, so no entry appears and goes away again */
	for_each_available_child_of_node_scoped(dev->of_node, np) {
		rproc = msm_subsys_get_rproc(dev, np);
		if (IS_ERR(rproc))
			return PTR_ERR(rproc);
		rproc_put(rproc);
	}

	group = devm_kzalloc(dev, struct_size(group, subsys, nr), GFP_KERNEL);
	if (!group)
		return -ENOMEM;
	group->nr = nr;

	ret = alloc_chrdev_region(&group->devt, 0, nr, "subsys");
	if (ret)
		return ret;

	/* Fixed numbers first, so a processor without one cannot take a number listed for another */
	for (pass = 0; pass < 2; pass++) {
		for_each_available_child_of_node_scoped(dev->of_node, np) {
			if (of_property_present(np, "qcom,subsys-id") != !pass)
				continue;
			subsys = msm_subsys_add(dev, np, group->devt + group->count);
			if (IS_ERR(subsys)) {
				msm_subsys_del_all(group);
				return PTR_ERR(subsys);
			}
			group->subsys[group->count++] = subsys;
		}
	}

	platform_set_drvdata(pdev, group);
	return 0;
}

static void msm_subsys_remove(struct platform_device *pdev)
{
	msm_subsys_del_all(platform_get_drvdata(pdev));
}

static const struct of_device_id msm_subsys_of_match[] = {
	{ .compatible = "qcom,msm-subsys" },
	{ }
};
MODULE_DEVICE_TABLE(of, msm_subsys_of_match);

static struct platform_driver msm_subsys_driver = {
	.probe = msm_subsys_probe,
	.remove = msm_subsys_remove,
	.driver = {
		.name = "qcom-msm-subsys",
		.of_match_table = msm_subsys_of_match,
	},
};

static int __init msm_subsys_init(void)
{
	int ret;

	ret = bus_register(&msm_subsys_bus);
	if (ret)
		return ret;

	ret = class_register(&subsys_class);
	if (ret)
		goto unregister_bus;

	ret = platform_driver_register(&msm_subsys_driver);
	if (ret)
		goto unregister_class;

	return 0;

unregister_class:
	class_unregister(&subsys_class);
unregister_bus:
	bus_unregister(&msm_subsys_bus);
	return ret;
}
module_init(msm_subsys_init);

static void __exit msm_subsys_exit(void)
{
	platform_driver_unregister(&msm_subsys_driver);
	class_unregister(&subsys_class);
	bus_unregister(&msm_subsys_bus);
}
module_exit(msm_subsys_exit);

MODULE_DESCRIPTION("msm_subsys interface for Qualcomm remote processors");
MODULE_LICENSE("GPL");
