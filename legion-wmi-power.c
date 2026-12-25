#include <linux/kernel.h>
#include <linux/acpi.h>
#include <linux/printk.h>
#include <linux/module.h>
#include <linux/wmi.h>
#include <linux/workqueue.h>
#include <linux/err.h>
#include <linux/platform_profile.h>
// procfs stuff
#include "procfs.c"

// #define pr_fmt(fmt) KBUILD_MODNAME “: ” fmt

struct wmi_device *legion_device;
static struct device *legion_ppdev;

static void legion_profile_notify_work_fn(struct work_struct *work)
{
	if (legion_ppdev)
		platform_profile_notify(legion_ppdev);
}

static DECLARE_WORK(legion_profile_notify_work, legion_profile_notify_work_fn);

#define LEGION_WMI_GAME_ZONE_GUID				"887B54E3-DDDC-4B2C-8B88-68A26A8835D0"
#define LEGION_WMI_FAN_MODE_EVENT_GUID			"D320289E-8FEA-41E0-86F9-611D83151B5F"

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


static void legion_wmi_notify(union acpi_object *data, void *context)
{
	// wmi notification handler left unimplemented
	// would likely make an ACPI call here

	if (data && data->type == ACPI_TYPE_INTEGER)
		pr_warn("LEGION WMI: something has happened. Value %llu", data->integer.value);
	else
		pr_warn("LEGION WMI: something has happened.");

	/*
	 * Fn+Q changes the thermal mode. Notify platform_profile from a work item
	 * so we do not call potentially sleeping code from the WMI notify context.
	 */
	if (legion_ppdev)
		schedule_work(&legion_profile_notify_work);
}

static int legion_wmi_perform_query(struct wmi_device *wdev,
				      enum legion_wmi_gamezone_method method_id,
				      const struct acpi_buffer *in, struct acpi_buffer *out)
{
	acpi_status ret = wmidev_evaluate_method(wdev, 0x0, method_id, in, out);

	if (ACPI_FAILURE(ret)) {
		dev_warn(&wdev->dev, "WMI query failed with error: %d\n", ret);
		return -EIO;
	}

	return 0;
}

static int legion_wmi_query_integer(struct wmi_device *wdev,
						enum legion_wmi_gamezone_method method_id,
						const struct acpi_buffer *in, u32 *res)
{
	union acpi_object *obj;
	struct acpi_buffer result = { ACPI_ALLOCATE_BUFFER, NULL };
	int ret;

	ret = legion_wmi_perform_query(wdev, method_id, in, &result);
	if (ret)
		return ret;
	obj = result.pointer;
	if (obj && obj->type == ACPI_TYPE_INTEGER)
		*res = obj->integer.value;
	else
		ret = -EIO;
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

static int legion_wmi_platform_profile_probe(void *drvdata, unsigned long *choices)
{
	set_bit(PLATFORM_PROFILE_QUIET, choices);
	set_bit(PLATFORM_PROFILE_BALANCED, choices);
	set_bit(PLATFORM_PROFILE_PERFORMANCE, choices);
	return 0;
}

static int legion_wmi_platform_profile_get(struct device *dev,
					   enum platform_profile_option *profile)
{
	struct wmi_device *wdev = dev_get_drvdata(dev);
	u32 mode;
	int ret;

	ret = legion_wmi_get_thermal_mode(wdev, &mode);
	if (ret)
		return ret;

	switch (mode) {
	case 0x1:
		*profile = PLATFORM_PROFILE_QUIET;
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
		dev_warn(&wdev->dev, "Unknown real thermal mode: %u\n", mode);
		return -EINVAL;
	}
}

static int legion_wmi_platform_profile_set(struct device *dev,
					   enum platform_profile_option profile)
{
	struct wmi_device *wdev = dev_get_drvdata(dev);
	struct legion_wmi_args_1i args = {};
	const struct acpi_buffer in = {
		.length = sizeof(args),
		.pointer = &args,
	};
	u32 out;
	int ret;

	switch (profile) {
	case PLATFORM_PROFILE_QUIET:
		args.arg1 = 0x1;
		break;
	case PLATFORM_PROFILE_BALANCED:
		args.arg1 = 0x2;
		break;
	case PLATFORM_PROFILE_PERFORMANCE:
		args.arg1 = 0x3;
		break;
	default:
		return -EOPNOTSUPP;
	}

	ret = legion_wmi_query_integer(wdev, LEGION_WMI_GAMEZONE_SET_SMARTFANMODE,
				       &in, &out);
	if (ret)
		return ret;

	return 0;
}

static const struct platform_profile_ops legion_platform_profile_ops = {
	.probe = legion_wmi_platform_profile_probe,
	.profile_get = legion_wmi_platform_profile_get,
	.profile_set = legion_wmi_platform_profile_set,
};


/** procfs write callback. Called when writing into /proc/acpi/call.
*/
static ssize_t acpi_proc_write( struct file *filp, const char __user *buff,
    size_t len, loff_t *data )
{
    char input[2 * BUFFER_SIZE] = { '\0' };

    if (len > sizeof(input) - 1) {
        printk(KERN_ERR "legion_acpi_call: Input too long! (%lu)\n", len);
        return -ENOSPC;
    }

    if (copy_from_user( input, buff, len )) {
        return -EFAULT;
    }
    input[len] = '\0';
    if (input[len-1] == '\n')
        input[len-1] = '\0';

	pr_warn("legion_acpi_call: procfs write is %s", input);

	if (strcmp(input, "hello") == 0)
	{
		pr_warn("legion_acpi_call: hello.");
	}
	else if (strcmp(input, "quiet") == 0
		|| strcmp(input, "balanced") == 0
		|| strcmp(input, "perf") == 0)
		{

		u32 mode = (strcmp(input, "quiet") == 0)? 0x1:((strcmp(input, "balanced") == 0))? 0x2:0x3;

		struct legion_wmi_args_1i args = {
			.arg1 = mode,
		};

		const struct acpi_buffer in = {
			.length = sizeof(args),
			.pointer = &args,
		};

		u32 prod_id;
		acpi_status ret;

		ret = legion_wmi_query_integer(legion_device, LEGION_WMI_GAMEZONE_SET_SMARTFANMODE, &in, &prod_id);
		if (ret == 0) {
			dev_info(&legion_device->dev, "Integer query result is %d", prod_id);
		} else {
			dev_warn(&legion_device->dev, "Integer query failed with err: %d", ret);
		}
	}

    return len;
}

static ssize_t acpi_proc_read( struct file *filp, char __user *buff,
            size_t count, loff_t *off )
{
    ssize_t ret;
    int len = strlen(result_buffer);

    // output the current result buffer
    ret = simple_read_from_buffer(buff, count, off, result_buffer, len + 1);

    // initialize the result buffer for later
    strcpy(result_buffer, "not called");

    return ret;
}

static const struct proc_ops proc_acpi_operations = {
        .proc_read     = acpi_proc_read,
        .proc_write    = acpi_proc_write,
};

static int legion_wmi_probe(struct wmi_device *wdev, const void *context)
{
	dev_info(&wdev->dev, "Probe is starting.");

	if (!wmi_has_guid(LEGION_WMI_FAN_MODE_EVENT_GUID)) {
		dev_warn(&wdev->dev, "No known FAN MODE EVENT WMI GUID found");
		return -ENODEV;
	}

	if (!wmi_has_guid(LEGION_WMI_GAME_ZONE_GUID)) {
		dev_warn(&wdev->dev, "No known GAMEZONE WMI GUID found");
		return -ENODEV;
	}

	int err;

	err = wmi_install_notify_handler(LEGION_WMI_FAN_MODE_EVENT_GUID,
		legion_wmi_notify, NULL);
	if (ACPI_FAILURE(err)) {
		if (err == AE_ALREADY_ACQUIRED)
			dev_warn(&wdev->dev, "AE_ALREADY_ACQUIRED");

		dev_warn(&wdev->dev, "Unable to setup WMI notify handler. err: %d\n", err);
	} else {
		dev_info(&wdev->dev, "Successfully registered wmi notify handler.\n");
	}

	legion_device = wdev;

	legion_ppdev = devm_platform_profile_register(&wdev->dev,
						      "lenovo-legion-wmi-power",
						      wdev,
						      &legion_platform_profile_ops);
	if (IS_ERR(legion_ppdev)) {
		long reg_err = PTR_ERR(legion_ppdev);

		legion_ppdev = NULL;
		/*
		 * Keep the WMI/procfs driver functional even when platform-profile
		 * registration fails (e.g. another provider already registered).
		 * Users lose native power-profiles-daemon integration, but existing
		 * legion_power_call controls remain available.
		 */
		dev_warn(&wdev->dev,
			 "Failed to register platform profile support, continuing without it: %ld\n",
			 reg_err);
	}

    struct proc_dir_entry *acpi_entry = proc_create("legion_power_call",
                                                    0660,
                                                    acpi_root_dir,
                                                    &proc_acpi_operations);
    strcpy(result_buffer, "not called");

    if (acpi_entry == NULL) {
      dev_warn(&wdev->dev, "Couldn't create procfs entry\n");
      return -ENOMEM;
    }

    dev_info(&wdev->dev, "procfs entry at /proc/acpi/legion_power_call created.\n");

	dev_info(&wdev->dev, "Probe is exiting.\n");

	return 0;
}

static void legion_wmi_remove(struct wmi_device *wdev) {
	int err;

	err = wmi_remove_notify_handler(LEGION_WMI_FAN_MODE_EVENT_GUID);
	if (ACPI_FAILURE(err)) {
		dev_warn(&wdev->dev, "Unable to REMOVE WMI notify handler. err: %d\n", err);
	}

	/* Stop notify work before devm tears down the platform_profile device. */
	cancel_work_sync(&legion_profile_notify_work);
	legion_ppdev = NULL;

	legion_device = NULL;

    remove_proc_entry("legion_power_call", acpi_root_dir);

    dev_info(&wdev->dev, "procfs entry removed\n");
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

MODULE_DESCRIPTION("Lenovo Legion WMI power profile driver");
MODULE_AUTHOR("Adnan Pri <adnan.pri@gmail.com>");
MODULE_LICENSE("GPL v2");
MODULE_VERSION("0.3.0");
