# legion-wmi-power

Out-of-tree Linux kernel driver for Lenovo Legion power profile control via WMI.

The module exposes Lenovo Legion thermal/power modes through the standard Linux
`platform_profile` interface, so userspace tools such as `power-profiles-daemon`
and desktop environment power controls can read and change the active mode.

## What it does

- Binds to Lenovo Legion WMI GameZone interface.
- Registers a `platform_profile` provider (`lenovo-legion-wmi-power`).
- Supports profiles: `quiet`, `balanced`, `performance`.
- Reads the current real thermal mode from WMI (`GET_REAL_THERMAL_MODE`).
- Sets thermal mode via WMI (`SET_SMARTFANMODE`).
- Handles Fn+Q WMI events and notifies `platform_profile` so userspace sees
  mode changes without polling.

## Interfaces

### Standard (recommended)

`/sys/class/platform-profile/platform-profile-*/`

- `name` - provider name (`lenovo-legion-wmi-power`)
- `choices` - supported profiles
- `profile` - current profile (read/write)

Example:

```bash
cat /sys/class/platform-profile/platform-profile-*/profile
echo balanced | sudo tee /sys/class/platform-profile/platform-profile-*/profile
```

With `power-profiles-daemon`:

```bash
powerprofilesctl list
powerprofilesctl get
powerprofilesctl set performance
```

### Procfs (manual/debug)

`/proc/acpi/legion_power_call`

Accepted commands:

```bash
echo "quiet" | sudo tee /proc/acpi/legion_power_call
echo "balanced" | sudo tee /proc/acpi/legion_power_call
echo "perf" | sudo tee /proc/acpi/legion_power_call
```

## Build / install

```bash
make
sudo make install
```

The Makefile installs the module and runs `modprobe`/`depmod` targets as defined.

## Notes

- This module is focused on internal power/thermal profile control only.
- No userspace polling scripts or udev rules are required for Fn+Q
  synchronization when `platform_profile` is available.
- Use at your own risk.

## Acknowledgements

The driver includes procfs/ACPI helper code based on:

- https://github.com/mkottman/acpi_call/blob/master/acpi_call.c
- https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/drivers/platform/x86/gigabyte-wmi.c
