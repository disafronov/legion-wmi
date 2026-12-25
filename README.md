# legion-wmi-power

Out-of-tree Linux kernel driver for Lenovo Legion power profile control via WMI.

The module exposes Lenovo Legion thermal/power modes through the standard Linux
`platform_profile` interface, so userspace tools such as `power-profiles-daemon`
and desktop environment power controls can read and change the active mode.

## What it does

- Binds to the Lenovo Legion WMI GameZone interface.
- Registers a `platform_profile` provider (`lenovo-legion-wmi-power`).
- Exposes profiles: `low-power` (Lenovo quiet mode), `balanced`, `performance`.
- Reads the current real thermal mode from WMI (`GET_REAL_THERMAL_MODE`,
  method `0x37`).
- Sets thermal mode via WMI (`SET_SMARTFANMODE`, method `0x2C`).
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
PP=$(grep -l '^lenovo-legion-wmi-power$' \
	/sys/class/platform-profile/platform-profile-*/name | xargs dirname)
cat "$PP/choices"
cat "$PP/profile"
echo low-power | sudo tee "$PP/profile"
echo balanced | sudo tee "$PP/profile"
echo performance | sudo tee "$PP/profile"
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

Writes return an error when the WMI call fails or the command is unknown.
A successful procfs write also notifies `platform_profile`.

Earlier driver versions exposed `/proc/acpi/legion_call`; that path was
renamed to `/proc/acpi/legion_power_call`. This procfs file is a manual/debug
interface only. With native `platform_profile` support, userspace should use
the sysfs profile interface instead of writing procfs, and legacy services
such as `legion-power-management` profile bridge units should not be adapted
to the new path.

## Build / install

```bash
make
sudo make install
```

The Makefile installs the module and runs `modprobe`/`depmod` targets as defined.
Build with `make W=1` to enable extra kernel warnings.

## Kernel compatibility

Requires **Linux 6.14 or newer**. The driver uses the per-handler
`platform_profile` API introduced in 6.14:

- `struct platform_profile_ops` with `.probe` and `struct device *` callbacks
- `devm_platform_profile_register()`
- `platform_profile_notify(struct device *)`

These APIs are not present in 6.13 and earlier, so the module does not compile
there. The APIs were checked against upstream headers from 6.14 through 7.4,
and the module was built cleanly with `make W=1` against Linux 7.3.11 headers
(GCC 16.2, no warnings).

DKMS enforces the minimum kernel and required kernel configuration with
`BUILD_EXCLUSIVE_KERNEL_MIN="6.14"` and
`BUILD_EXCLUSIVE_CONFIG="CONFIG_ACPI CONFIG_ACPI_WMI CONFIG_ACPI_PLATFORM_PROFILE"`
in `dkms.conf`. The kernel options may be built in (`=y`) or modular (`=m`).
DKMS skips unsupported kernels and configurations with exit status 77, which
package configure and `dkms autoinstall` handle as a skip rather than a build
failure. The Debian package requires `dkms (>= 3.0.11)`, the first release with
`BUILD_EXCLUSIVE_KERNEL_MIN` support.

Linux 6.17 and newer also include the in-tree `lenovo-wmi-gamezone` driver,
which targets the same GameZone WMI GUID and provides `platform_profile`
support. On some machines (for example Legion 7 16ITHG6) the in-tree driver
may be present but not bind to `887B54E3-DDDC-4B2C-8B88-68A26A8835D0`; in that
case this out-of-tree module is still needed.

If the in-tree driver does bind first, this module cannot claim the same WMI
device. Check which driver owns the GUID:

```bash
readlink -f /sys/bus/wmi/devices/887B54E3-DDDC-4B2C-8B88-68A26A8835D0/driver
```

Use either the in-tree driver or this module. If you need this module on a
machine where in-tree `lenovo-wmi-gamezone` binds, disable or blacklist
`lenovo-wmi-gamezone`. Kernel 6.14+ supports multiple `platform_profile`
providers as separate `platform-profile-N` class devices; the legacy
`/sys/firmware/acpi/platform_profile` interface aggregates them.

## Firmware behavior and limitations

- `GET_REAL_THERMAL_MODE` returns an integer: `1` quiet, `2` balanced,
  `3` performance. `custom` (`0xFF`) and `extreme` (`0xE0`) are not exposed by
  this driver; an unexpected value makes `profile` reads fail with `-EINVAL`
  rather than guessing.
- `SET_SMARTFANMODE` is a WMI void method: firmware returns no status value.
  The driver reports errors only when the ACPI/WMI call itself fails. Firmware
  may still ignore a mode change (for example, the Lenovo Legion 7 16ITHG6
  manual says performance mode is not available on battery); the driver does
  not enforce AC/battery policy. Read `profile` back to observe the actual
  state.
- Fn+Q notifications use the legacy GameZone Smart Fan mode change event GUID
  `D320289E-8FEA-41E0-86F9-611D83151B5F`. Mainline documentation also lists the
  Thermal Mode event `...-911D...`; firmware variants differ, and the event can
  arrive before the EC updates its mode, so consumers should tolerate an
  initially stale read. Validate event delivery on the target machine.
- Changing the thermal mode through this driver only issues the GameZone WMI
  call. Do not assume CPU/GPU power limits or GPU TGP change as a result;
  measure those independently.

## Validation on Legion 7 16ITHG6

Run on the physical laptop (these checks cannot be completed in a container or
CI without the hardware). Confirm that the in-tree `lenovo-wmi-gamezone` driver
is not bound to the GameZone GUID on this machine; if it is bound, unload or
blacklist it before testing this module.

```bash
# 1. Build and check warnings
make W=1
sudo make install
sudo dmesg | tail -n 50

# 2. Profile read/write (AC power first)
PP=$(grep -l '^lenovo-legion-wmi-power$' \
	/sys/class/platform-profile/platform-profile-*/name | xargs dirname)
cat "$PP/name" "$PP/choices" "$PP/profile"
for mode in low-power balanced performance; do
	echo "$mode" | sudo tee "$PP/profile"
	cat "$PP/profile"
done

# Expected: profile reads back the written mode; LED follows the firmware
# mode (upstream GameZone docs: low-power blue, balanced white,
# performance red). Also observe fan noise and actual power behavior.

# 3. Procfs debug interface and error propagation
sudo sh -c 'echo quiet > /proc/acpi/legion_power_call'; echo "rc=$?"
sudo sh -c 'echo balanced > /proc/acpi/legion_power_call'; echo "rc=$?"
sudo sh -c 'echo perf > /proc/acpi/legion_power_call'; echo "rc=$?"
sudo sh -c 'echo invalid > /proc/acpi/legion_power_call'; echo "rc=$?"
# Expected: valid commands return rc=0 and change profile; invalid returns
# a non-zero shell error and an error in dmesg.

# 4. Fn+Q notification (test every cycle and the first press after boot)
cat "$PP/profile"
# Press Fn+Q, then immediately re-read; repeat for all three modes.
# Also watch dmesg and udev events while pressing Fn+Q:
dmesg -w | grep -i 'LEGION WMI'
```

Hardware validation items that require the physical laptop and cannot be
verified here:

- Write/read-back for all three profiles on AC, including LED color and fan
  behavior; verify the actual EC mode (not only cached driver state).
- Fn+Q in both directions and first press after boot; verify
  `platform_profile_notify` wakes consumers and that the reported profile
  matches the LED/EC state.
- Battery behavior: writing `performance` on battery. The vendor manual says
  performance mode is unavailable on battery; record whether WMI returns an
  error or the firmware silently keeps the previous mode.
- If another `platform_profile` provider is active (for example from a desktop
  or vendor driver), verify both class devices report correctly and the
  intended provider is selected by userspace.
- GPU TGP/CPU power-limit changes are outside this driver's WMI call; verify
  them independently if needed.

## Notes

- This module is focused on internal power/thermal profile control only.
- No userspace polling scripts or udev rules are required for Fn+Q
  synchronization when `platform_profile` notifications are delivered.
- Use at your own risk.

## Acknowledgements

The driver includes procfs/ACPI helper code based on:

- https://github.com/mkottman/acpi_call/blob/master/acpi_call.c
- https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/drivers/platform/x86/gigabyte-wmi.c
