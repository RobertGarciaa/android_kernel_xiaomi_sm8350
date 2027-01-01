// SPDX-License-Identifier: GPL-2.0-only
/*
 * Xiaomi thermal control sysfs interface (/sys/class/thermal/thermal_message/*)
 * Ported to Linux 6.18 thermal_class & cpufreq freq_qos.
 */

#include <linux/atomic.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm_qos.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/thermal.h>
#include <drm/mi_disp_notifier.h>

#include "thermal_core.h"

#define BOOST_BUFFER_SIZE 128

struct mi_cpu_freq_limit {
	struct list_head node;
	unsigned int cpu;
	struct freq_qos_request qos_req;
};

struct mi_thermal_device {
	struct device *dev;
	struct class *class;
	struct notifier_block psy_nb;
	struct notifier_block disp_nb;
	int usb_online;
	int screen_state;
};

static struct mi_thermal_device mi_thermal_dev;
static LIST_HEAD(mi_cpu_limit_list);
static DEFINE_MUTEX(mi_cpu_limit_lock);

static atomic_t switch_mode = ATOMIC_INIT(-1);
static atomic_t temp_state = ATOMIC_INIT(0);
static atomic_t balance_mode = ATOMIC_INIT(0);
static atomic_t charger_mode = ATOMIC_INIT(-1);
static atomic_t modem_limit = ATOMIC_INIT(0);
static atomic_t market_download_limit = ATOMIC_INIT(0);
static atomic_t flash_state = ATOMIC_INIT(0);
static atomic_t wifi_limit = ATOMIC_INIT(0);
static atomic_t poor_modem_limit = ATOMIC_INIT(0);

static char boost_buf[BOOST_BUFFER_SIZE];
static const char *board_sensor;
static char board_sensor_temp[BOOST_BUFFER_SIZE];
static char board_sensor_second_temp[BOOST_BUFFER_SIZE];

static void mi_cpu_limits_set_level(unsigned int cpu, unsigned int max_freq)
{
	struct mi_cpu_freq_limit *entry = NULL, *iter;
	struct cpufreq_policy *policy;
	unsigned int first;
	int ret;

	policy = cpufreq_cpu_get(cpu);
	if (!policy)
		return;

	/* policy->cpu changes when that CPU goes offline */
	first = cpumask_first(policy->related_cpus);

	mutex_lock(&mi_cpu_limit_lock);
	list_for_each_entry(iter, &mi_cpu_limit_list, node) {
		if (iter->cpu == first) {
			entry = iter;
			break;
		}
	}

	if (!entry) {
		entry = kzalloc(sizeof(*entry), GFP_KERNEL);
		if (entry) {
			entry->cpu = first;
			ret = freq_qos_add_request(&policy->constraints,
						   &entry->qos_req,
						   FREQ_QOS_MAX,
						   max_freq);
			if (ret < 0) {
				kfree(entry);
				entry = NULL;
			} else {
				list_add_tail(&entry->node, &mi_cpu_limit_list);
			}
		}
	} else {
		freq_qos_update_request(&entry->qos_req, max_freq);
	}
	mutex_unlock(&mi_cpu_limit_lock);

	cpufreq_cpu_put(policy);
}

#define MI_THERMAL_ATOMIC_RW(name, var) \
static ssize_t name##_show(struct device *dev, \
			   struct device_attribute *attr, char *buf) \
{ \
	return sysfs_emit(buf, "%d\n", atomic_read(&(var))); \
} \
static ssize_t name##_store(struct device *dev, \
			    struct device_attribute *attr, \
			    const char *buf, size_t len) \
{ \
	int val; \
	if (kstrtoint(buf, 10, &val)) \
		return -EINVAL; \
	atomic_set(&(var), val); \
	return len; \
} \
static DEVICE_ATTR_RW(name)

MI_THERMAL_ATOMIC_RW(sconfig, switch_mode);
MI_THERMAL_ATOMIC_RW(temp_state, temp_state);
MI_THERMAL_ATOMIC_RW(balance_mode, balance_mode);
MI_THERMAL_ATOMIC_RW(charger_temp, charger_mode);
MI_THERMAL_ATOMIC_RW(modem_limit, modem_limit);
MI_THERMAL_ATOMIC_RW(market_download_limit, market_download_limit);
MI_THERMAL_ATOMIC_RW(flash_state, flash_state);
MI_THERMAL_ATOMIC_RW(wifi_limit, wifi_limit);
MI_THERMAL_ATOMIC_RW(poor_modem_limit, poor_modem_limit);

static ssize_t boost_show(struct device *dev,
			  struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s", boost_buf);
}

static ssize_t boost_store(struct device *dev,
			   struct device_attribute *attr,
			   const char *buf, size_t len)
{
	strscpy(boost_buf, buf, sizeof(boost_buf));
	return len;
}
static DEVICE_ATTR_RW(boost);

static ssize_t cpu_limits_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	return 0;
}

static ssize_t cpu_limits_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t len)
{
	unsigned int cpu, max;

	if (sscanf(buf, "cpu%u %u", &cpu, &max) != 2)
		return -EINVAL;

	mi_cpu_limits_set_level(cpu, max);
	return len;
}
static DEVICE_ATTR_RW(cpu_limits);

static ssize_t board_sensor_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s", board_sensor ? board_sensor : "invalid");
}
static DEVICE_ATTR_RO(board_sensor);

static ssize_t board_sensor_temp_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s", board_sensor_temp);
}

static ssize_t board_sensor_temp_store(struct device *dev,
				       struct device_attribute *attr,
				       const char *buf, size_t len)
{
	strscpy(board_sensor_temp, buf, sizeof(board_sensor_temp));
	return len;
}
static DEVICE_ATTR_RW(board_sensor_temp);

static ssize_t board_sensor_second_temp_show(struct device *dev,
					     struct device_attribute *attr,
					     char *buf)
{
	return sysfs_emit(buf, "%s", board_sensor_second_temp);
}

static ssize_t board_sensor_second_temp_store(struct device *dev,
					      struct device_attribute *attr,
					      const char *buf, size_t len)
{
	strscpy(board_sensor_second_temp, buf, sizeof(board_sensor_second_temp));
	return len;
}
static DEVICE_ATTR_RW(board_sensor_second_temp);

static ssize_t screen_state_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", mi_thermal_dev.screen_state);
}
static DEVICE_ATTR_RO(screen_state);

static ssize_t usb_online_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", mi_thermal_dev.usb_online);
}
static DEVICE_ATTR_RO(usb_online);

static struct attribute *mi_thermal_attrs[] = {
	&dev_attr_sconfig.attr,
	&dev_attr_boost.attr,
	&dev_attr_temp_state.attr,
	&dev_attr_cpu_limits.attr,
	&dev_attr_balance_mode.attr,
	&dev_attr_charger_temp.attr,
	&dev_attr_board_sensor.attr,
	&dev_attr_board_sensor_temp.attr,
	&dev_attr_board_sensor_second_temp.attr,
	&dev_attr_modem_limit.attr,
	&dev_attr_market_download_limit.attr,
	&dev_attr_flash_state.attr,
	&dev_attr_wifi_limit.attr,
	&dev_attr_poor_modem_limit.attr,
	&dev_attr_screen_state.attr,
	&dev_attr_usb_online.attr,
	NULL,
};

static const struct attribute_group mi_thermal_attr_group = {
	.attrs = mi_thermal_attrs,
};

static int screen_state_for_thermal_callback(struct notifier_block *nb,
					     unsigned long val, void *data)
{
	struct mi_disp_notifier *evdata = data;
	unsigned int blank;

	if (val != MI_DISP_DPMS_EVENT || !evdata || !evdata->data)
		return NOTIFY_OK;

	blank = *(int *)(evdata->data);
	switch (blank) {
	case MI_DISP_DPMS_ON:
		mi_thermal_dev.screen_state = 1;
		break;
	case MI_DISP_DPMS_LP1:
	case MI_DISP_DPMS_LP2:
	case MI_DISP_DPMS_STANDBY:
	case MI_DISP_DPMS_SUSPEND:
	case MI_DISP_DPMS_POWERDOWN:
		mi_thermal_dev.screen_state = 0;
		break;
	default:
		break;
	}

	if (mi_thermal_dev.dev)
		sysfs_notify(&mi_thermal_dev.dev->kobj, NULL, "screen_state");

	return NOTIFY_OK;
}

static int usb_online_callback(struct notifier_block *nb,
			       unsigned long val, void *data)
{
	static struct power_supply *usb_psy;
	struct power_supply *psy = data;
	union power_supply_propval ret = { 0 };
	int err;

	if (!psy || !psy->desc || strcmp(psy->desc->name, "usb"))
		return NOTIFY_OK;

	if (!usb_psy)
		usb_psy = power_supply_get_by_name("usb");
	if (usb_psy) {
		err = power_supply_get_property(usb_psy,
						POWER_SUPPLY_PROP_ONLINE, &ret);
		if (!err) {
			mi_thermal_dev.usb_online = ret.intval;
			if (mi_thermal_dev.dev)
				sysfs_notify(&mi_thermal_dev.dev->kobj, NULL,
					     "usb_online");
		}
	}

	return NOTIFY_OK;
}

static void of_parse_thermal_message(void)
{
	struct device_node *np = of_find_node_by_name(NULL, "thermal-message");

	if (!np)
		return;

	of_property_read_string(np, "board-sensor", &board_sensor);
	of_node_put(np);
}

static int __init mi_thermal_interface_init(void)
{
	int ret;

	mi_thermal_dev.class = thermal_class_get();
	if (!mi_thermal_dev.class) {
		pr_err("mi_thermal: thermal_class not initialized\n");
		return -ENODEV;
	}

	of_parse_thermal_message();

	mi_thermal_dev.dev = device_create(mi_thermal_dev.class, NULL, 0,
					   NULL, "thermal_message");
	if (IS_ERR(mi_thermal_dev.dev)) {
		ret = PTR_ERR(mi_thermal_dev.dev);
		mi_thermal_dev.dev = NULL;
		return ret;
	}

	ret = sysfs_create_group(&mi_thermal_dev.dev->kobj,
				 &mi_thermal_attr_group);
	if (ret) {
		device_unregister(mi_thermal_dev.dev);
		mi_thermal_dev.dev = NULL;
		return ret;
	}

	mi_thermal_dev.disp_nb.notifier_call = screen_state_for_thermal_callback;
	mi_disp_register_client(&mi_thermal_dev.disp_nb);

	mi_thermal_dev.psy_nb.notifier_call = usb_online_callback;
	power_supply_reg_notifier(&mi_thermal_dev.psy_nb);

	return 0;
}

static void __exit mi_thermal_interface_exit(void)
{
	struct mi_cpu_freq_limit *iter, *tmp;

	power_supply_unreg_notifier(&mi_thermal_dev.psy_nb);
	mi_disp_unregister_client(&mi_thermal_dev.disp_nb);

	if (mi_thermal_dev.dev) {
		sysfs_remove_group(&mi_thermal_dev.dev->kobj,
				   &mi_thermal_attr_group);
		device_unregister(mi_thermal_dev.dev);
		mi_thermal_dev.dev = NULL;
	}

	mutex_lock(&mi_cpu_limit_lock);
	list_for_each_entry_safe(iter, tmp, &mi_cpu_limit_list, node) {
		freq_qos_remove_request(&iter->qos_req);
		list_del(&iter->node);
		kfree(iter);
	}
	mutex_unlock(&mi_cpu_limit_lock);
}

late_initcall(mi_thermal_interface_init);
module_exit(mi_thermal_interface_exit);

MODULE_DESCRIPTION("Xiaomi thermal control interface");
MODULE_LICENSE("GPL v2");
