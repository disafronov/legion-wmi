#include <linux/acpi.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/printk.h>
#include <linux/proc_fs.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include <linux/wmi.h>
#include <linux/platform_profile.h>
// procfs stuff
#include "procfs.c"

// #define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

extern struct proc_dir_entry *acpi_root_dir;

#define LEGION_WMI_GAME_ZONE_GUID				"887B54E3-DDDC-4B2C-8B88-68A26A8835D0"
/*
 * Legacy Legion 6/7 fan mode event (611D) and the Thermal Mode event
 * documented by mainline Linux (911D). Both are emitted by the 16ITHG6
 * DSDT on Fn+Q, while AC/battery EC queries emit only 911D. Either event
 * GUID may be absent or already owned by another driver, so both are
 * optional.
 */
#define LEGION_WMI_FAN_MODE_EVENT_GUID			"D320289E-8FEA-41E0-86F9-611D83151B5F"
#define LEGION_WMI_THERMAL_MODE_EVENT_GUID		"D320289E-8FEA-41E0-86F9-911D83151B5F"

static const struct wmi_device_id legion_wmi_id_table[] = {
	{ LEGION_WMI_GAME_ZONE_GUID, NULL },
	// { LEGION_WMI_FAN_MODE_EVENT_GUID, NULL },
	{ }
};

enum legion_wmi_gamezone_method {
	LEGION_WMI_GAMEZONE_METHOD					= 0xAA,	// WMAA, DSDT
};

enum legion_wmi_gamezone_command {
	LEGION_WMI_GAMEZONE_GET_PRODUCT_ID			= 0x30,
	LEGION_WMI_GAMEZONE_GET_REAL_THERMAL_MODE	= 0x37,
	LEGION_WMI_GAMEZONE_SET_KB_LIGHT			= 0x24,
	LEGION_WMI_GAMEZONE_SET_TCHPAD				= 0x19,

	// smart fan mode
	LEGION_WMI_GAMEZONE_SET_SMARTFANMODE 		= 0x2C,
};

struct legion_wmi_args_3i {
	u32 arg1;
	u32 arg2;
	u32 arg3;
};

struct legion_wmi_args_2i {
	u32 arg1;
	u32 arg2;
};

struct legion_wmi_args_1i {
	u32 arg1;
};

/*
 * Per-device state. The driver only supports one active instance because
 * /proc/acpi/legion_power_call is a single global procfs entry, but keeping
 * the device data, work item, profile pointer and per-GUID notification
 * registrations together avoids stale globals on probe failure or unbind.
 */
struct legion_wmi_priv {
	struct wmi_device *wdev;
	struct device *ppdev;
	struct proc_dir_entry *proc_entry;
	struct work_struct notify_work;
	spinlock_t notify_state_lock;
	bool notify_enabled;
	bool fan_mode_notify_installed;
	bool thermal_mode_notify_installed;
};

static DEFINE_MUTEX(legion_proc_lock);
/*
 * legion_owner reserves the single global procfs entry from before
 * proc_create() until teardown has removed it. legion_active is the fully
 * probed instance used by procfs read/write operations.
 */
static struct legion_wmi_priv *legion_owner;
static struct legion_wmi_priv *legion_active;

static void legion_profile_notify_work_fn(struct work_struct *work)
{
	struct legion_wmi_priv *priv =
		container_of(work, struct legion_wmi_priv, notify_work);

	if (priv->ppdev)
		platform_profile_notify(priv->ppdev);
}

/*
 * Queue a platform_profile notification if the provider is still registered.
 * platform_profile_notify() acquires platform_profile's profile_lock, so it
 * must not be called synchronously from profile_set() (which already holds
 * that lock) or from the WMI notify callback. Serializing schedule_work()
 * with the enabled flag lets teardown stop new work before cancel_work_sync().
 */
static void legion_wmi_schedule_notify(struct legion_wmi_priv *priv)
{
	unsigned long flags;

	spin_lock_irqsave(&priv->notify_state_lock, flags);
	if (priv->notify_enabled && priv->ppdev)
		schedule_work(&priv->notify_work);
	spin_unlock_irqrestore(&priv->notify_state_lock, flags);
}

static void legion_wmi_notify(union acpi_object *data, void *context)
{
	struct legion_wmi_priv *priv = context;

	if (data && data->type == ACPI_TYPE_INTEGER)
		pr_warn("LEGION WMI: something has happened. Value %llu\n",
			(unsigned long long)data->integer.value);
	else
		pr_warn("LEGION WMI: something has happened.\n");

	/*
	 * 611D carries a Package payload while 911D carries an integer; neither
	 * payload is authoritative because some firmware emits events before
	 * updating the EC state. Notify from a work item so readers re-read the
	 * effective mode through the 0x37 profile_get path.
	 */
	if (priv)
		legion_wmi_schedule_notify(priv);
}

static int legion_wmi_perform_query(struct wmi_device *wdev, u32 method_id,
				      const struct acpi_buffer *in,
				      struct acpi_buffer *out)
{
	acpi_status status = wmidev_evaluate_method(wdev, 0x0, method_id, in, out);

	if (ACPI_FAILURE(status)) {
		dev_err(&wdev->dev, "WMI method 0x%02x failed: %s (%u)\n",
			method_id, acpi_format_exception(status), (u32)status);
		return -EIO;
	}

	return 0;
}

static int legion_wmi_query_integer(struct wmi_device *wdev, u32 method_id,
				    const struct acpi_buffer *in, u32 *res)
{
	union acpi_object *obj;
	struct acpi_buffer result = { ACPI_ALLOCATE_BUFFER, NULL };
	int ret;

	ret = legion_wmi_perform_query(wdev, method_id, in, &result);
	if (ret)
		return ret;
	obj = result.pointer;

	if (!obj) {
		dev_err(&wdev->dev, "WMI method 0x%02x returned no data\n",
			method_id);
		ret = -EIO;
		goto out;
	}

	if (obj->type != ACPI_TYPE_INTEGER) {
		dev_err(&wdev->dev,
			"WMI method 0x%02x returned ACPI type %u, expected integer\n",
			method_id, (u32)obj->type);
		ret = -EIO;
		goto out;
	}

	*res = (u32)obj->integer.value;

out:
	kfree(result.pointer);
	return ret;
}

static int legion_wmi_get_thermal_mode(struct wmi_device *wdev, u32 *mode)
{
	struct acpi_buffer in = { 0, NULL };

	return legion_wmi_query_integer(wdev,
					LEGION_WMI_GAMEZONE_GET_REAL_THERMAL_MODE,
					&in, mode);
}

/*
 * SET_SMARTFANMODE is a WMI void method: firmware returns no integer
 * status. Pass a NULL output buffer and treat only ACPI evaluation failure
 * as an error.
 */
static int legion_wmi_set_thermal_mode(struct wmi_device *wdev, u32 mode)
{
	struct legion_wmi_args_1i args = {
		.arg1 = mode,
	};
	const struct acpi_buffer in = {
		.length = sizeof(args),
		.pointer = &args,
	};

	return legion_wmi_perform_query(wdev,
					LEGION_WMI_GAMEZONE_SET_SMARTFANMODE,
					&in, NULL);
}

/*
 * SET_SMARTFANMODE is a void WMI method, so success only means the firmware
 * accepted the ACPI call; on battery firmware may silently keep the previous
 * effective mode. Read the effective mode back through 0x37 and log a
 * mismatch. Queue a platform_profile notification when firmware kept a
 * different mode, when readback fails, or when the caller asks unconditionally
 * (procfs writes bypass power-profiles-daemon's own cache update). Never issue
 * a compensating write here: firmware manages its own PABD restoration on
 * AC/battery transitions.
 */
static void legion_wmi_reconcile_after_write(struct legion_wmi_priv *priv,
					     u32 requested_mode,
					     bool force_notify)
{
	u32 effective_mode;
	bool notify = force_notify;
	int ret;

	ret = legion_wmi_get_thermal_mode(priv->wdev, &effective_mode);
	if (ret) {
		dev_warn(&priv->wdev->dev,
			 "Failed to read back effective thermal mode after setting %u: %d\n",
			 requested_mode, ret);
		notify = true;
	} else if (effective_mode != requested_mode) {
		dev_info(&priv->wdev->dev,
			 "Requested thermal mode %u, effective thermal mode is %u\n",
			 requested_mode, effective_mode);
		notify = true;
	}

	if (notify)
		legion_wmi_schedule_notify(priv);
}

static int legion_wmi_platform_profile_probe(void *drvdata, unsigned long *choices)
{
	set_bit(PLATFORM_PROFILE_LOW_POWER, choices);
	set_bit(PLATFORM_PROFILE_BALANCED, choices);
	set_bit(PLATFORM_PROFILE_PERFORMANCE, choices);
	return 0;
}

static int legion_wmi_platform_profile_get(struct device *dev,
					   enum platform_profile_option *profile)
{
	struct legion_wmi_priv *priv = dev_get_drvdata(dev);
	u32 mode;
	int ret;

	if (!priv)
		return -ENODEV;

	ret = legion_wmi_get_thermal_mode(priv->wdev, &mode);
	if (ret) {
		dev_err(&priv->wdev->dev,
			"Failed to read real thermal mode via WMI: %d\n", ret);
		return ret;
	}

	switch (mode) {
	case 0x1:
		*profile = PLATFORM_PROFILE_LOW_POWER;
		return 0;
	case 0x2:
		*profile = PLATFORM_PROFILE_BALANCED;
		return 0;
	case 0x3:
		*profile = PLATFORM_PROFILE_PERFORMANCE;
		return 0;
	default:
		/*
		 * Firmware reports an unknown thermal mode. Fail explicitly
		 * instead of guessing, so unexpected values are visible.
		 */
		dev_err(&priv->wdev->dev,
			"Unknown real thermal mode from WMI: %u\n", mode);
		return -EINVAL;
	}
}

static int legion_wmi_platform_profile_set(struct device *dev,
					   enum platform_profile_option profile)
{
	struct legion_wmi_priv *priv = dev_get_drvdata(dev);
	u32 mode;
	int ret;

	if (!priv)
		return -ENODEV;

	switch (profile) {
	case PLATFORM_PROFILE_LOW_POWER:
		mode = 0x1;
		break;
	case PLATFORM_PROFILE_BALANCED:
		mode = 0x2;
		break;
	case PLATFORM_PROFILE_PERFORMANCE:
		mode = 0x3;
		break;
	default:
		return -EOPNOTSUPP;
	}

	ret = legion_wmi_set_thermal_mode(priv->wdev, mode);
	if (ret) {
		dev_err(&priv->wdev->dev,
			"Failed to set thermal mode %u via WMI: %d\n", mode, ret);
		return ret;
	}

	legion_wmi_reconcile_after_write(priv, mode, false);
	return 0;
}

static const struct platform_profile_ops legion_platform_profile_ops = {
	.probe = legion_wmi_platform_profile_probe,
	.profile_get = legion_wmi_platform_profile_get,
	.profile_set = legion_wmi_platform_profile_set,
};


/** procfs write callback. Called when writing into /proc/acpi/legion_power_call.
 */
static ssize_t acpi_proc_write(struct file *filp, const char __user *buff,
	size_t len, loff_t *data)
{
	char input[2 * BUFFER_SIZE] = { '\0' };
	struct legion_wmi_priv *priv;
	int ret = 0;

	if (len == 0 || len > sizeof(input) - 1) {
		if (len > sizeof(input) - 1) {
			pr_err("legion_acpi_call: Input too long! (%zu)\n", len);
			return -ENOSPC;
		}
		return -EINVAL;
	}

	if (copy_from_user(input, buff, len))
		return -EFAULT;
	input[len] = '\0';
	if (input[len - 1] == '\n')
		input[len - 1] = '\0';

	pr_warn("legion_acpi_call: procfs write is %s\n", input);

	mutex_lock(&legion_proc_lock);
	priv = legion_active;
	if (!priv) {
		ret = -ENODEV;
		goto out;
	}

	if (strcmp(input, "hello") == 0) {
		pr_warn("legion_acpi_call: hello.\n");
	} else if (strcmp(input, "quiet") == 0
		|| strcmp(input, "balanced") == 0
		|| strcmp(input, "perf") == 0) {
		u32 mode = (strcmp(input, "quiet") == 0) ? 0x1 :
			   ((strcmp(input, "balanced") == 0) ? 0x2 : 0x3);

		ret = legion_wmi_set_thermal_mode(priv->wdev, mode);
		if (ret) {
			dev_err(&priv->wdev->dev,
				"Thermal mode set via procfs failed: %d\n", ret);
		} else {
			dev_info(&priv->wdev->dev,
				 "Thermal mode set request completed, WMI mode: %u\n",
				 mode);
			legion_wmi_reconcile_after_write(priv, mode, true);
		}
	} else {
		ret = -EINVAL;
	}

out:
	mutex_unlock(&legion_proc_lock);
	return ret ? ret : (ssize_t)len;
}

static ssize_t acpi_proc_read(struct file *filp, char __user *buff,
			      size_t count, loff_t *off)
{
	ssize_t ret;
	size_t len;

	mutex_lock(&legion_proc_lock);
	len = strnlen(result_buffer, sizeof(result_buffer));

	// output the current result buffer
	ret = simple_read_from_buffer(buff, count, off, result_buffer, len);

	// initialize the result buffer for later
	strscpy(result_buffer, "not called", sizeof(result_buffer));
	mutex_unlock(&legion_proc_lock);

	return ret;
}

static const struct proc_ops proc_acpi_operations = {
	.proc_read	= acpi_proc_read,
	.proc_write	= acpi_proc_write,
};

static void legion_wmi_install_notify(struct legion_wmi_priv *priv,
				      const char *guid, bool *installed)
{
	acpi_status status;

	if (!wmi_has_guid(guid)) {
		dev_info(&priv->wdev->dev,
			 "WMI notify GUID %s is not available; continuing without it\n",
			 guid);
		return;
	}

	status = wmi_install_notify_handler(guid, legion_wmi_notify, priv);
	if (ACPI_FAILURE(status)) {
		dev_warn(&priv->wdev->dev,
			 "Unable to setup WMI notify handler (GUID %s): %s (%u)%s\n",
			 guid, acpi_format_exception(status), (u32)status,
			 status == AE_ALREADY_ACQUIRED ?
				" - GUID already acquired by another driver" : "");
		return;
	}

	*installed = true;
	dev_info(&priv->wdev->dev,
		 "Successfully registered wmi notify handler for GUID %s.\n", guid);
}

static void legion_wmi_remove_notify(struct legion_wmi_priv *priv,
				     const char *guid, bool *installed)
{
	acpi_status status;

	if (!*installed)
		return;

	status = wmi_remove_notify_handler(guid);
	if (ACPI_FAILURE(status)) {
		/*
		 * wmi_remove_notify_handler() returns AE_OK after clearing
		 * handler/handler_data under notify_lock, which serializes
		 * with in-flight notify callbacks. It returns AE_NULL_ENTRY
		 * when no handler is installed, and AE_ERROR only when the
		 * GUID lookup fails before touching the handler (no WMI
		 * device remains to dispatch to priv). A failure of the WMI
		 * core's disable call is ignored and does not keep the handler
		 * installed.
		 */
		dev_warn(&priv->wdev->dev,
			 "Unable to REMOVE WMI notify handler (GUID %s): %s (%u)\n",
			 guid, acpi_format_exception(status), (u32)status);
	}
	*installed = false;
}

static void legion_wmi_teardown(struct legion_wmi_priv *priv)
{
	unsigned long flags;

	legion_wmi_remove_notify(priv, LEGION_WMI_FAN_MODE_EVENT_GUID,
				 &priv->fan_mode_notify_installed);
	legion_wmi_remove_notify(priv, LEGION_WMI_THERMAL_MODE_EVENT_GUID,
				 &priv->thermal_mode_notify_installed);

	/*
	 * Prevent new work from profile_set()/procfs after this point, then
	 * wait for any queued notification before devm removes ppdev.
	 */
	spin_lock_irqsave(&priv->notify_state_lock, flags);
	priv->notify_enabled = false;
	spin_unlock_irqrestore(&priv->notify_state_lock, flags);
	cancel_work_sync(&priv->notify_work);

	mutex_lock(&legion_proc_lock);
	if (legion_active == priv)
		legion_active = NULL;
	mutex_unlock(&legion_proc_lock);

	if (priv->proc_entry) {
		proc_remove(priv->proc_entry);
		priv->proc_entry = NULL;
	}

	mutex_lock(&legion_proc_lock);
	if (legion_owner == priv)
		legion_owner = NULL;
	mutex_unlock(&legion_proc_lock);
}

static int legion_wmi_probe(struct wmi_device *wdev, const void *context)
{
	struct legion_wmi_priv *priv;
	int err;

	dev_info(&wdev->dev, "Probe is starting.\n");

	if (!wmi_has_guid(LEGION_WMI_GAME_ZONE_GUID)) {
		dev_warn(&wdev->dev, "No known GAMEZONE WMI GUID found\n");
		return -ENODEV;
	}

	priv = devm_kzalloc(&wdev->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->wdev = wdev;
	spin_lock_init(&priv->notify_state_lock);
	priv->notify_enabled = true;
	INIT_WORK(&priv->notify_work, legion_profile_notify_work_fn);

	mutex_lock(&legion_proc_lock);
	if (legion_owner) {
		mutex_unlock(&legion_proc_lock);
		dev_warn(&wdev->dev,
			 "Another legion-wmi-power device is already active\n");
		return -EBUSY;
	}
	legion_owner = priv;
	strscpy(result_buffer, "not called", sizeof(result_buffer));
	mutex_unlock(&legion_proc_lock);

	priv->proc_entry = proc_create("legion_power_call", 0660,
				       acpi_root_dir, &proc_acpi_operations);
	if (!priv->proc_entry) {
		dev_warn(&wdev->dev, "Couldn't create procfs entry\n");
		err = -ENOMEM;
		goto err_teardown;
	}

	priv->ppdev = devm_platform_profile_register(&wdev->dev,
						     "lenovo-legion-wmi-power",
						     priv,
						     &legion_platform_profile_ops);
	if (IS_ERR(priv->ppdev)) {
		long reg_err = PTR_ERR(priv->ppdev);

		priv->ppdev = NULL;
		/*
		 * Keep the WMI/procfs driver functional even when platform-profile
		 * registration fails. Users lose native power-profiles-daemon
		 * integration, but existing legion_power_call controls remain
		 * available.
		 */
		dev_warn(&wdev->dev,
			 "Failed to register platform profile support, continuing without it: %ld\n",
			 reg_err);
	}

	legion_wmi_install_notify(priv, LEGION_WMI_FAN_MODE_EVENT_GUID,
				  &priv->fan_mode_notify_installed);
	legion_wmi_install_notify(priv, LEGION_WMI_THERMAL_MODE_EVENT_GUID,
				  &priv->thermal_mode_notify_installed);
	if (!priv->fan_mode_notify_installed &&
	    !priv->thermal_mode_notify_installed)
		dev_warn(&wdev->dev,
			 "No WMI notify handler installed; profile notifications are disabled\n");

	mutex_lock(&legion_proc_lock);
	legion_active = priv;
	mutex_unlock(&legion_proc_lock);
	dev_set_drvdata(&wdev->dev, priv);

	dev_info(&wdev->dev,
		 "procfs entry at /proc/acpi/legion_power_call created.\n");
	dev_info(&wdev->dev, "Probe is exiting.\n");

	return 0;

err_teardown:
	legion_wmi_teardown(priv);
	return err;
}

static void legion_wmi_remove(struct wmi_device *wdev)
{
	struct legion_wmi_priv *priv = dev_get_drvdata(&wdev->dev);

	if (priv) {
		legion_wmi_teardown(priv);
		dev_set_drvdata(&wdev->dev, NULL);
	}

	dev_info(&wdev->dev, "Removed legion-wmi-power interface\n");
}

static struct wmi_driver legion_wmi_driver = {
	.driver = {
		.name = "legion-wmi-power",
	},
	.id_table = legion_wmi_id_table,
	.probe = legion_wmi_probe,
	.remove = legion_wmi_remove
};

module_wmi_driver(legion_wmi_driver);

MODULE_DEVICE_TABLE(wmi, legion_wmi_id_table);

/*
 * The Makefile derives the module version from the Debian release metadata
 * (debian/changelog or the substituted dkms.conf) and passes it here.
 */
#ifndef LEGION_WMI_POWER_VERSION
#error "LEGION_WMI_POWER_VERSION must be defined by the build system"
#endif

MODULE_DESCRIPTION("Lenovo Legion WMI power profile driver");
MODULE_AUTHOR("Adnan Pri <adnan.pri@gmail.com>");
MODULE_LICENSE("GPL v2");
MODULE_VERSION(LEGION_WMI_POWER_VERSION);
