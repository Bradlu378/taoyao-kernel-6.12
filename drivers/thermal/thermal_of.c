// SPDX-License-Identifier: GPL-2.0
/*
 *  of-thermal.c - Generic Thermal Management device tree support.
 *
 *  Copyright (C) 2013 Texas Instruments
 *  Copyright (C) 2013 Eduardo Valentin <eduardo.valentin@ti.com>
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/err.h>
#include <linux/export.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/thermal.h>
#include <linux/types.h>
#include <linux/string.h>
#include <trace/hooks/thermal.h>

#include "thermal_core.h"

ANDROID_KABI_DECLONLY(trace_eval_map);

/***   functions parsing device tree nodes   ***/

/*
 * It maps 'enum thermal_trip_type' found in include/linux/thermal.h
 * into the device tree binding of 'trip', property type.
 */
static const char * const trip_types[] = {
	[THERMAL_TRIP_ACTIVE]	= "active",
	[THERMAL_TRIP_PASSIVE]	= "passive",
	[THERMAL_TRIP_HOT]	= "hot",
	[THERMAL_TRIP_CRITICAL]	= "critical",
};

/**
 * thermal_of_get_trip_type - Get phy mode for given device_node
 * @np:	Pointer to the given device_node
 * @type: Pointer to resulting trip type
 *
 * The function gets trip type string from property 'type',
 * and store its index in trip_types table in @type,
 *
 * Return: 0 on success, or errno in error case.
 */
static int thermal_of_get_trip_type(struct device_node *np,
				    enum thermal_trip_type *type)
{
	const char *t;
	int err, i;

	err = of_property_read_string(np, "type", &t);
	if (err < 0)
		return err;

	for (i = 0; i < ARRAY_SIZE(trip_types); i++)
		if (!strcasecmp(t, trip_types[i])) {
			*type = i;
			return 0;
		}

	return -ENODEV;
}

static int thermal_of_populate_trip(struct device_node *np,
				    struct thermal_trip *trip)
{
	int prop;
	int ret;

	ret = of_property_read_u32(np, "temperature", &prop);
	if (ret < 0) {
		pr_err("missing temperature property\n");
		return ret;
	}
	trip->temperature = prop;

	ret = of_property_read_u32(np, "hysteresis", &prop);
	if (ret < 0) {
		pr_err("missing hysteresis property\n");
		return ret;
	}
	trip->hysteresis = prop;

	ret = thermal_of_get_trip_type(np, &trip->type);
	if (ret < 0) {
		pr_err("wrong trip type property\n");
		return ret;
	}

	trip->flags = THERMAL_TRIP_FLAG_RW_TEMP;
#ifdef CONFIG_THERMAL_OF_SHARED_SENSOR_ZONES
	trip->flags |= THERMAL_TRIP_FLAG_RW_HYST;
#endif
	trace_android_vh_update_thermal_trip_flag(trip);

	trip->priv = np;

	return 0;
}

static struct thermal_trip *thermal_of_trips_init(struct device_node *np, int *ntrips)
{
	struct thermal_trip *tt;
	struct device_node *trips;
	int ret, count;

	*ntrips = 0;
	
	trips = of_get_child_by_name(np, "trips");
	if (!trips)
		return NULL;

	count = of_get_child_count(trips);
	if (!count)
		return NULL;

	tt = kzalloc(sizeof(*tt) * count, GFP_KERNEL);
	if (!tt) {
		ret = -ENOMEM;
		goto out_of_node_put;
	}

	*ntrips = count;

	count = 0;
	for_each_child_of_node_scoped(trips, trip) {
		ret = thermal_of_populate_trip(trip, &tt[count++]);
		if (ret)
			goto out_kfree;
	}

	of_node_put(trips);

	return tt;

out_kfree:
	kfree(tt);
out_of_node_put:
	of_node_put(trips);

	return ERR_PTR(ret);
}

static struct device_node *of_thermal_zone_find(struct device_node *sensor, int id)
{
	struct device_node *np, *tz;
	struct of_phandle_args sensor_specs;

	np = of_find_node_by_name(NULL, "thermal-zones");
	if (!np) {
		pr_debug("No thermal zones description\n");
		return ERR_PTR(-ENODEV);
	}

	/*
	 * Search for each thermal zone, a defined sensor
	 * corresponding to the one passed as parameter
	 */
	for_each_available_child_of_node_scoped(np, child) {

		int count, i;

		count = of_count_phandle_with_args(child, "thermal-sensors",
						   "#thermal-sensor-cells");
		if (count <= 0) {
			pr_err("%pOFn: missing thermal sensor\n", child);
			tz = ERR_PTR(-EINVAL);
			goto out;
		}

		for (i = 0; i < count; i++) {

			int ret;

			ret = of_parse_phandle_with_args(child, "thermal-sensors",
							 "#thermal-sensor-cells",
							 i, &sensor_specs);
			if (ret < 0) {
				pr_err("%pOFn: Failed to read thermal-sensors cells: %d\n", child, ret);
				tz = ERR_PTR(ret);
				goto out;
			}

			of_node_put(sensor_specs.np);
			if ((sensor == sensor_specs.np) && id == (sensor_specs.args_count ?
								  sensor_specs.args[0] : 0)) {
				pr_debug("sensor %pOFn id=%d belongs to %pOFn\n", sensor, id, child);
				tz = no_free_ptr(child);
				goto out;
			}
		}
	}
	tz = ERR_PTR(-ENODEV);
out:
	of_node_put(np);
	return tz;
}

static int thermal_of_monitor_init(struct device_node *np, int *delay, int *pdelay)
{
	int ret;

	ret = of_property_read_u32(np, "polling-delay-passive", pdelay);
	if (ret == -EINVAL) {
		*pdelay = 0;
	} else if (ret < 0) {
		pr_err("%pOFn: Couldn't get polling-delay-passive: %d\n", np, ret);
		return ret;
	}

	ret = of_property_read_u32(np, "polling-delay", delay);
	if (ret == -EINVAL) {
		*delay = 0;
	} else if (ret < 0) {
		pr_err("%pOFn: Couldn't get polling-delay: %d\n", np, ret);
		return ret;
	}

	return 0;
}

static void thermal_of_parameters_init(struct device_node *np,
				       struct thermal_zone_params *tzp)
{
	int coef[2];
	int ncoef = ARRAY_SIZE(coef);
	int prop, ret;

	tzp->no_hwmon = true;

	if (!of_property_read_u32(np, "sustainable-power", &prop))
		tzp->sustainable_power = prop;

	/*
	 * For now, the thermal framework supports only one sensor per
	 * thermal zone. Thus, we are considering only the first two
	 * values as slope and offset.
	 */
	ret = of_property_read_u32_array(np, "coefficients", coef, ncoef);
	if (ret) {
		coef[0] = 1;
		coef[1] = 0;
	}

	tzp->slope = coef[0];
	tzp->offset = coef[1];

#ifdef CONFIG_THERMAL_OF_SHARED_SENSOR_ZONES
	of_property_read_string(np, "thermal-governor", &tzp->governor_name);
#endif
}

static struct device_node *thermal_of_zone_get_by_name(struct thermal_zone_device *tz)
{
	struct device_node *np, *tz_np;

	np = of_find_node_by_name(NULL, "thermal-zones");
	if (!np)
		return ERR_PTR(-ENODEV);

	tz_np = of_get_child_by_name(np, tz->type);

	of_node_put(np);

	if (!tz_np)
		return ERR_PTR(-ENODEV);

	return tz_np;
}

static bool thermal_of_get_cooling_spec(struct device_node *map_np, int index,
					struct thermal_cooling_device *cdev,
					struct cooling_spec *c)
{
	struct of_phandle_args cooling_spec;
	int ret, weight = THERMAL_WEIGHT_DEFAULT;

	of_property_read_u32(map_np, "contribution", &weight);

	ret = of_parse_phandle_with_args(map_np, "cooling-device", "#cooling-cells",
					 index, &cooling_spec);

	if (ret < 0) {
		pr_err("Invalid cooling-device entry\n");
		return false;
	}

	of_node_put(cooling_spec.np);

	if (cooling_spec.args_count < 2) {
		pr_err("wrong reference to cooling device, missing limits\n");
		return false;
	}

	if (cooling_spec.np != cdev->np)
		return false;

	c->lower = cooling_spec.args[0];
	c->upper = cooling_spec.args[1];
	c->weight = weight;

	return true;
}

static bool thermal_of_cm_lookup(struct device_node *cm_np,
				 const struct thermal_trip *trip,
				 struct thermal_cooling_device *cdev,
				 struct cooling_spec *c)
{
	for_each_child_of_node_scoped(cm_np, child) {
		int count, i;

		struct device_node *tr_np __free(device_node) =
			of_parse_phandle(child, "trip", 0);
		if (tr_np != trip->priv)
			continue;

		/* The trip has been found, look up the cdev. */
		count = of_count_phandle_with_args(child, "cooling-device",
						   "#cooling-cells");
		if (count <= 0)
			pr_err("Add a cooling_device property with at least one device\n");

		for (i = 0; i < count; i++) {
			if (thermal_of_get_cooling_spec(child, i, cdev, c))
				return true;
		}
	}

	return false;
}

static bool thermal_of_should_bind(struct thermal_zone_device *tz,
				   const struct thermal_trip *trip,
				   struct thermal_cooling_device *cdev,
				   struct cooling_spec *c)
{
	struct device_node *tz_np, *cm_np;
	bool result = false;

	tz_np = thermal_of_zone_get_by_name(tz);
	if (IS_ERR(tz_np)) {
		pr_err("Failed to get node tz by name\n");
		return false;
	}

	cm_np = of_get_child_by_name(tz_np, "cooling-maps");
	if (!cm_np)
		goto out;

	/* Look up the trip and the cdev in the cooling maps. */
	result = thermal_of_cm_lookup(cm_np, trip, cdev, c);

	of_node_put(cm_np);
out:
	of_node_put(tz_np);

	return result;
}

#ifdef CONFIG_THERMAL_OF_SHARED_SENSOR_ZONES
/*
 * Allow secondary user_space "-usr" thermal zones to share a TSENS sensor
 * alongside the primary kernel mitigation zone.
 */
#define THERMAL_OF_MAX_SIBLINGS	3

struct thermal_of_window {
	struct thermal_zone_device *tz;
	int low;
	int high;
};

struct thermal_of_group {
	struct list_head node;
	void *devdata;
	struct thermal_zone_device *primary;
	int (*set_trips)(struct thermal_zone_device *tz, int low, int high);
	int (*change_mode)(struct thermal_zone_device *tz,
			   enum thermal_device_mode mode);
	/* protects siblings[] against thermal_of_zone_update_siblings() */
	struct mutex members_lock;
	unsigned int num_siblings;
	struct thermal_zone_device *siblings[THERMAL_OF_MAX_SIBLINGS];
	/* protects win[] and serializes the sensor's set_trips() */
	struct mutex trips_lock;
	struct thermal_of_window win[THERMAL_OF_MAX_SIBLINGS + 1];
};

static LIST_HEAD(thermal_of_groups);
static DEFINE_SPINLOCK(thermal_of_groups_lock);

/*
 * The sensor data is what the zones of one sensor have in common (and what
 * set_trips() of the sensor driver works on), so it is the lookup key.
 * A group lives as long as its first zone is registered.
 */
static struct thermal_of_group *thermal_of_group_find(const void *devdata)
{
	struct thermal_of_group *grp, *found = NULL;

	spin_lock(&thermal_of_groups_lock);
	list_for_each_entry(grp, &thermal_of_groups, node) {
		if (grp->devdata == devdata) {
			found = grp;
			break;
		}
	}
	spin_unlock(&thermal_of_groups_lock);

	return found;
}

/* Called with grp->trips_lock held. */
static int thermal_of_group_program(struct thermal_of_group *grp,
				    struct thermal_zone_device *tz)
{
	int low = -INT_MAX, high = INT_MAX;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(grp->win); i++) {
		if (!grp->win[i].tz)
			continue;
		low = max(low, grp->win[i].low);
		high = min(high, grp->win[i].high);
	}

	/*
	 * The zones read the sensor one after the other, so the windows may
	 * miss each other for a moment (low > high). The temperature is then
	 * outside the programmed thresholds, the sensor interrupts at once and
	 * every zone is evaluated again with one fresh reading each.
	 */
	return grp->set_trips(tz, low, high);
}

/* Called with grp->trips_lock held. */
static struct thermal_of_window *thermal_of_group_window(struct thermal_of_group *grp,
							 struct thermal_zone_device *tz)
{
	struct thermal_of_window *unused = NULL;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(grp->win); i++) {
		if (grp->win[i].tz == tz)
			return &grp->win[i];
		if (!grp->win[i].tz && !unused)
			unused = &grp->win[i];
	}

	if (unused)
		unused->tz = tz;

	return unused;
}

/* Drop the window of tz (disabled or going away). */
static void thermal_of_group_forget(struct thermal_of_group *grp,
				    struct thermal_zone_device *tz,
				    bool reprogram)
{
	unsigned int i;

	mutex_lock(&grp->trips_lock);
	for (i = 0; i < ARRAY_SIZE(grp->win); i++) {
		if (grp->win[i].tz != tz)
			continue;

		grp->win[i].tz = NULL;
		if (reprogram && grp->set_trips)
			thermal_of_group_program(grp, tz);
		break;
	}
	mutex_unlock(&grp->trips_lock);
}

/* .set_trips of every zone of a sensor with several zones */
static int thermal_of_group_set_trips(struct thermal_zone_device *tz,
				      int low, int high)
{
	struct thermal_of_group *grp;
	struct thermal_of_window *win;
	int ret;

	grp = thermal_of_group_find(thermal_zone_device_priv(tz));
	if (!grp)
		return -ENODEV;

	mutex_lock(&grp->trips_lock);
	win = thermal_of_group_window(grp, tz);
	if (win) {
		win->low = low;
		win->high = high;
	}
	ret = thermal_of_group_program(grp, tz);
	mutex_unlock(&grp->trips_lock);

	return ret;
}

/* .change_mode of every zone of a sensor with several zones */
static int thermal_of_group_change_mode(struct thermal_zone_device *tz,
					enum thermal_device_mode mode)
{
	struct thermal_of_group *grp;
	int ret;

	grp = thermal_of_group_find(thermal_zone_device_priv(tz));
	if (!grp)
		return 0;

	if (grp->change_mode) {
		ret = grp->change_mode(tz, mode);
		if (ret)
			return ret;
	}

	if (mode == THERMAL_DEVICE_DISABLED) {
		/*
		 * A disabled zone is no longer evaluated, so its last window
		 * must not narrow the thresholds of the others. The next
		 * enable must program the window again (tz->lock is held).
		 */
		thermal_of_group_forget(grp, tz, true);
		tz->prev_low_trip = -INT_MAX;
		tz->prev_high_trip = INT_MAX;
	}

	return 0;
}

/*
 * Called by thermal_zone_device_update() after it has evaluated tz: when
 * tz is the first zone of a sensor with several zones, evaluate the other
 * zones of the sensor too. The sensor driver reports to the first zone only.
 */
void thermal_of_zone_update_siblings(struct thermal_zone_device *tz,
				     enum thermal_notify_event event)
{
	struct thermal_of_group *grp;
	unsigned int i;

	grp = thermal_of_group_find(thermal_zone_device_priv(tz));
	if (!grp || READ_ONCE(grp->primary) != tz)
		return;

	mutex_lock(&grp->members_lock);
	for (i = 0; i < grp->num_siblings; i++) {
		struct thermal_zone_device *sib = grp->siblings[i];

		mutex_lock(&sib->lock);
		if (!list_empty(&sib->node))
			__thermal_zone_device_update(sib, event);
		mutex_unlock(&sib->lock);
	}
	mutex_unlock(&grp->members_lock);
}

/*
 * Find the other available zones of (sensor, id) after the first one, np.
 * Returns how many were stored in sib_np[] (with a reference each).
 */
static unsigned int thermal_of_zone_find_siblings(struct device_node *sensor, int id,
						  struct device_node *np,
						  struct device_node **sib_np)
{
	struct of_phandle_args sensor_specs;
	struct device_node *tzs;
	unsigned int nr = 0;

	tzs = of_find_node_by_name(NULL, "thermal-zones");
	if (!tzs)
		return 0;

	for_each_available_child_of_node_scoped(tzs, child) {
		int count, i;

		if (child == np)
			continue;

		count = of_count_phandle_with_args(child, "thermal-sensors",
						   "#thermal-sensor-cells");
		for (i = 0; i < count; i++) {
			if (of_parse_phandle_with_args(child, "thermal-sensors",
						       "#thermal-sensor-cells",
						       i, &sensor_specs))
				break;

			of_node_put(sensor_specs.np);
			if (sensor != sensor_specs.np ||
			    id != (sensor_specs.args_count ? sensor_specs.args[0] : 0))
				continue;

			if (nr == THERMAL_OF_MAX_SIBLINGS) {
				pr_warn("%pOFn: more than %d zones for %pOFn id=%d, ignored\n",
					child, THERMAL_OF_MAX_SIBLINGS + 1, sensor, id);
				break;
			}

			sib_np[nr++] = of_node_get(child);
			break;
		}
	}

	of_node_put(tzs);

	return nr;
}

/*
 * Before the first zone of (sensor, id) is registered: when the sensor has
 * more zones, set up their group and make ops use the group callbacks.
 * Returns NULL when there is nothing to group.
 */
static struct thermal_of_group *thermal_of_group_create(void *data,
							struct thermal_zone_device_ops *ops)
{
	struct thermal_of_group *grp;

	if (!data) {
		pr_warn("sensor without private data, extra zones ignored\n");
		return NULL;
	}

	if (thermal_of_group_find(data)) {
		pr_warn("sensor data %p already has a zone group, extra zones ignored\n",
			data);
		return NULL;
	}

	grp = kzalloc(sizeof(*grp), GFP_KERNEL);
	if (!grp)
		return NULL;

	grp->devdata = data;
	grp->set_trips = ops->set_trips;
	grp->change_mode = ops->change_mode;
	mutex_init(&grp->members_lock);
	mutex_init(&grp->trips_lock);

	if (ops->set_trips) {
		ops->set_trips = thermal_of_group_set_trips;
		ops->change_mode = thermal_of_group_change_mode;
	}

	spin_lock(&thermal_of_groups_lock);
	list_add_tail(&grp->node, &thermal_of_groups);
	spin_unlock(&thermal_of_groups_lock);

	return grp;
}

static void thermal_of_group_destroy(struct thermal_of_group *grp)
{
	spin_lock(&thermal_of_groups_lock);
	list_del(&grp->node);
	spin_unlock(&thermal_of_groups_lock);

	mutex_destroy(&grp->members_lock);
	mutex_destroy(&grp->trips_lock);
	kfree(grp);
}
#endif /* CONFIG_THERMAL_OF_SHARED_SENSOR_ZONES */

/**
 * thermal_of_zone_unregister - Cleanup the specific allocated ressources
 *
 * This function disables the thermal zone and frees the different
 * ressources allocated specific to the thermal OF.
 *
 * @tz: a pointer to the thermal zone structure
 */
static void thermal_of_zone_unregister(struct thermal_zone_device *tz)
{
#ifdef CONFIG_THERMAL_OF_SHARED_SENSOR_ZONES
	struct thermal_zone_device *sib[THERMAL_OF_MAX_SIBLINGS];
	struct thermal_of_group *grp;
	unsigned int i, nr = 0;

	grp = thermal_of_group_find(thermal_zone_device_priv(tz));
	if (grp && READ_ONCE(grp->primary) == tz) {
		/* the other zones of the sensor go first, then the group */
		mutex_lock(&grp->members_lock);
		nr = grp->num_siblings;
		memcpy(sib, grp->siblings, nr * sizeof(*sib));
		grp->num_siblings = 0;
		mutex_unlock(&grp->members_lock);

		for (i = 0; i < nr; i++) {
			thermal_zone_device_disable(sib[i]);
			thermal_of_group_forget(grp, sib[i], false);
			thermal_zone_device_unregister(sib[i]);
		}
	} else if (grp) {
		/* a sibling whose registration failed, or not grouped */
		thermal_zone_device_disable(tz);
		thermal_of_group_forget(grp, tz, false);
		thermal_zone_device_unregister(tz);
		return;
	}

	thermal_zone_device_disable(tz);
	thermal_zone_device_unregister(tz);

	if (grp)
		thermal_of_group_destroy(grp);
#else
	thermal_zone_device_disable(tz);
	thermal_zone_device_unregister(tz);
#endif
}

/**
 * thermal_of_zone_register - Register a thermal zone with device node
 * sensor
 *
 * The thermal_of_zone_register() parses a device tree given a device
 * node sensor and identifier. It searches for the thermal zone
 * associated to the couple sensor/id and retrieves all the thermal
 * zone properties and registers new thermal zone with those
 * properties.
 *
 * @sensor: A device node pointer corresponding to the sensor in the device tree
 * @id: An integer as sensor identifier
 * @data: A private data to be stored in the thermal zone dedicated private area
 * @ops: A set of thermal sensor ops
 *
 * Return: a valid thermal zone structure pointer on success.
 *	- EINVAL: if the device tree thermal description is malformed
 *	- ENOMEM: if one structure can not be allocated
 *	- Other negative errors are returned by the underlying called functions
 */
#ifdef CONFIG_THERMAL_OF_SHARED_SENSOR_ZONES
static struct thermal_zone_device *thermal_of_zone_register_np(struct device_node *np,
							       struct device_node *sensor,
							       int id, void *data,
							       const struct thermal_zone_device_ops *ops);

static struct thermal_zone_device *thermal_of_zone_register(struct device_node *sensor, int id, void *data,
							    const struct thermal_zone_device_ops *ops)
{
	struct device_node *sib_np[THERMAL_OF_MAX_SIBLINGS];
	struct thermal_zone_device_ops of_ops = *ops;
	struct thermal_of_group *grp = NULL;
	struct thermal_zone_device *tz;
	struct device_node *np;
	unsigned int i, nr;

	np = of_thermal_zone_find(sensor, id);
	if (IS_ERR(np)) {
		if (PTR_ERR(np) != -ENODEV)
			pr_err("Failed to find thermal zone for %pOFn id=%d\n", sensor, id);
		return ERR_CAST(np);
	}

	nr = thermal_of_zone_find_siblings(sensor, id, np, sib_np);
	if (nr) {
		grp = thermal_of_group_create(data, &of_ops);
		if (!grp) {
			for (i = 0; i < nr; i++)
				of_node_put(sib_np[i]);
			nr = 0;
		}
	}

	tz = thermal_of_zone_register_np(np, sensor, id, data, &of_ops);
	of_node_put(np);
	if (IS_ERR(tz)) {
		for (i = 0; i < nr; i++)
			of_node_put(sib_np[i]);
		if (grp)
			thermal_of_group_destroy(grp);
		return tz;
	}

	if (!grp)
		return tz;

	WRITE_ONCE(grp->primary, tz);

	for (i = 0; i < nr; i++) {
		struct thermal_zone_device *sib;

		sib = thermal_of_zone_register_np(sib_np[i], sensor, id, data, &of_ops);
		if (IS_ERR(sib)) {
			pr_err("%pOFn: failed to register the extra zone of %pOFn id=%d: %ld\n",
			       sib_np[i], sensor, id, PTR_ERR(sib));
		} else {
			mutex_lock(&grp->members_lock);
			grp->siblings[grp->num_siblings++] = sib;
			mutex_unlock(&grp->members_lock);
			pr_debug("%s: extra zone of %pOFn id=%d (first zone %s)\n",
				 sib->type, sensor, id, tz->type);
		}
		of_node_put(sib_np[i]);
	}

	return tz;
}

/*
 * Register and enable the zone described by np (its trips, delays,
 * parameters) for (sensor, id). np is not put.
 */
static struct thermal_zone_device *thermal_of_zone_register_np(struct device_node *np,
							       struct device_node *sensor,
							       int id, void *data,
							       const struct thermal_zone_device_ops *ops)
{
	struct thermal_zone_device_ops of_ops = *ops;
	struct thermal_zone_device *tz;
	struct thermal_trip *trips;
	struct thermal_zone_params tzp = {};
	const char *action;
	int delay, pdelay;
	int ntrips;
	int ret;

	trips = thermal_of_trips_init(np, &ntrips);
	if (IS_ERR(trips)) {
		pr_err("Failed to parse trip points for %pOFn id=%d\n", sensor, id);
		return ERR_CAST(trips);
	}

	if (!trips)
		pr_info("No trip points found for %pOFn id=%d\n", sensor, id);

	ret = thermal_of_monitor_init(np, &delay, &pdelay);
	if (ret) {
		pr_err("Failed to initialize monitoring delays from %pOFn\n", np);
		goto out_kfree_trips;
	}

	thermal_of_parameters_init(np, &tzp);

	of_ops.should_bind = thermal_of_should_bind;

	ret = of_property_read_string(np, "critical-action", &action);
	if (!ret)
		if (!of_ops.critical && !strcasecmp(action, "reboot"))
			of_ops.critical = thermal_zone_device_critical_reboot;

	tz = thermal_zone_device_register_with_trips(np->name, trips, ntrips,
						     data, &of_ops, &tzp,
						     pdelay, delay);
	if (IS_ERR(tz)) {
		ret = PTR_ERR(tz);
		pr_err("Failed to register thermal zone %pOFn: %d\n", np, ret);
		goto out_kfree_trips;
	}

	kfree(trips);

	ret = thermal_zone_device_enable(tz);
	if (ret) {
		pr_err("Failed to enabled thermal zone '%s', id=%d: %d\n",
		       tz->type, tz->id, ret);
		thermal_of_zone_unregister(tz);
		return ERR_PTR(ret);
	}

	return tz;

out_kfree_trips:
	kfree(trips);

	return ERR_PTR(ret);
}
#else /* !CONFIG_THERMAL_OF_SHARED_SENSOR_ZONES */
static struct thermal_zone_device *thermal_of_zone_register(struct device_node *sensor, int id, void *data,
							    const struct thermal_zone_device_ops *ops)
{
	struct thermal_zone_device_ops of_ops = *ops;
	struct thermal_zone_device *tz;
	struct thermal_trip *trips;
	struct thermal_zone_params tzp = {};
	struct device_node *np;
	const char *action;
	int delay, pdelay;
	int ntrips;
	int ret;

	np = of_thermal_zone_find(sensor, id);
	if (IS_ERR(np)) {
		if (PTR_ERR(np) != -ENODEV)
			pr_err("Failed to find thermal zone for %pOFn id=%d\n", sensor, id);
		return ERR_CAST(np);
	}

	trips = thermal_of_trips_init(np, &ntrips);
	if (IS_ERR(trips)) {
		pr_err("Failed to parse trip points for %pOFn id=%d\n", sensor, id);
		ret = PTR_ERR(trips);
		goto out_of_node_put;
	}

	if (!trips)
		pr_info("No trip points found for %pOFn id=%d\n", sensor, id);

	ret = thermal_of_monitor_init(np, &delay, &pdelay);
	if (ret) {
		pr_err("Failed to initialize monitoring delays from %pOFn\n", np);
		goto out_kfree_trips;
	}

	thermal_of_parameters_init(np, &tzp);

	of_ops.should_bind = thermal_of_should_bind;

	ret = of_property_read_string(np, "critical-action", &action);
	if (!ret)
		if (!of_ops.critical && !strcasecmp(action, "reboot"))
			of_ops.critical = thermal_zone_device_critical_reboot;

	tz = thermal_zone_device_register_with_trips(np->name, trips, ntrips,
						     data, &of_ops, &tzp,
						     pdelay, delay);
	if (IS_ERR(tz)) {
		ret = PTR_ERR(tz);
		pr_err("Failed to register thermal zone %pOFn: %d\n", np, ret);
		goto out_kfree_trips;
	}

	of_node_put(np);
	kfree(trips);

	ret = thermal_zone_device_enable(tz);
	if (ret) {
		pr_err("Failed to enabled thermal zone '%s', id=%d: %d\n",
		       tz->type, tz->id, ret);
		thermal_of_zone_unregister(tz);
		return ERR_PTR(ret);
	}

	return tz;

out_kfree_trips:
	kfree(trips);
out_of_node_put:
	of_node_put(np);

	return ERR_PTR(ret);
}
#endif /* CONFIG_THERMAL_OF_SHARED_SENSOR_ZONES */

static void devm_thermal_of_zone_release(struct device *dev, void *res)
{
	thermal_of_zone_unregister(*(struct thermal_zone_device **)res);
}

static int devm_thermal_of_zone_match(struct device *dev, void *res,
				      void *data)
{
	struct thermal_zone_device **r = res;

	if (WARN_ON(!r || !*r))
		return 0;

	return *r == data;
}

/**
 * devm_thermal_of_zone_register - register a thermal tied with the sensor life cycle
 *
 * This function is the device version of the thermal_of_zone_register() function.
 *
 * @dev: a device structure pointer to sensor to be tied with the thermal zone OF life cycle
 * @sensor_id: the sensor identifier
 * @data: a pointer to a private data to be stored in the thermal zone 'devdata' field
 * @ops: a pointer to the ops structure associated with the sensor
 */
struct thermal_zone_device *devm_thermal_of_zone_register(struct device *dev, int sensor_id, void *data,
							  const struct thermal_zone_device_ops *ops)
{
	struct thermal_zone_device **ptr, *tzd;

	ptr = devres_alloc(devm_thermal_of_zone_release, sizeof(*ptr),
			   GFP_KERNEL);
	if (!ptr)
		return ERR_PTR(-ENOMEM);

	tzd = thermal_of_zone_register(dev->of_node, sensor_id, data, ops);
	if (IS_ERR(tzd)) {
		devres_free(ptr);
		return tzd;
	}

	*ptr = tzd;
	devres_add(dev, ptr);

	return tzd;
}
EXPORT_SYMBOL_GPL(devm_thermal_of_zone_register);

/**
 * devm_thermal_of_zone_unregister - Resource managed version of
 *				thermal_of_zone_unregister().
 * @dev: Device for which which resource was allocated.
 * @tz: a pointer to struct thermal_zone where the sensor is registered.
 *
 * This function removes the sensor callbacks and private data from the
 * thermal zone device registered with devm_thermal_zone_of_sensor_register()
 * API. It will also silent the zone by remove the .get_temp() and .get_trend()
 * thermal zone device callbacks.
 * Normally this function will not need to be called and the resource
 * management code will ensure that the resource is freed.
 */
void devm_thermal_of_zone_unregister(struct device *dev, struct thermal_zone_device *tz)
{
	WARN_ON(devres_release(dev, devm_thermal_of_zone_release,
			       devm_thermal_of_zone_match, tz));
}
EXPORT_SYMBOL_GPL(devm_thermal_of_zone_unregister);
