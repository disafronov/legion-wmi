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
- Handles legacy 611D and mainline 911D WMI events (Fn+Q and AC/battery
  transitions) and notifies `platform_profile` so userspace re-reads the
  effective mode without polling.
- After a successful profile write, reads the effective mode back through
  `0x37` and queues a `platform_profile` notification when firmware kept a
  different mode (or readback failed), so userspace reconciles silent
  firmware fallback (for example, performance on battery). A successful procfs
  write always queues a notification.
- Never issues compensating WMI writes on AC/battery transitions; firmware
  manages PABD fallback and restoration itself.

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

The manual Makefile targets do not manage the packaged lifecycle: `make install`
does not unload an already-loaded module and does not restart
`power-profiles-daemon`. For a managed install, upgrade and removal use the
Debian package below, or reload the module and restart PPD manually after
`make install`:

```bash
sudo modprobe -r legion-wmi-power
sudo modprobe legion-wmi-power
if systemctl is-active --quiet power-profiles-daemon.service; then
	sudo systemctl restart power-profiles-daemon.service
fi
```

## Debian package (DKMS)

The `legion-wmi-power-dkms` Debian package installs the DKMS sources and uses
the generated `dh_dkms` maintainer-script blocks to add, build, install and
remove the module through DKMS. The package's own maintainer-script logic owns
live module activation/deactivation and `power-profiles-daemon` (PPD) refresh;
it does not call `dkms` or replay `common.postinst`, matching the upstream
DKMS packaging contract.

Package lifecycle behavior:

- `configure` (fresh install or upgrade): the generated `dh_dkms` configure
  step builds/installs the module through DKMS. The package then unloads any
  still-loaded module (including upgrades from versions whose prerm did not
  unload it and repeated configure attempts) and loads the newly installed
  module for the running kernel. PPD is restarted only after this attempt,
  including after a failed load, so it does not keep a stale provider.
- `remove`: the loaded module is unloaded before the generated `dh_dkms` prerm
  removes its DKMS files, then PPD is restarted after the `platform_profile`
  provider is gone.
- DKMS skips for the running kernel (kernel older than 6.14, required kernel
  configuration disabled, missing kernel headers, or disabled autoinstall):
  `common.postinst` exits successfully without installing a module. Configure
  emits a notice, skips module activation and still refreshes PPD. A DKMS
  build/install failure makes the generated configure step exit nonzero and
  fails configure; a `modprobe` failure is reported explicitly and also fails
  configure. (If a distribution configures `common.postinst` to ignore build
  errors, it also returns success without a module and is consequently
  reported as a skip notice rather than a second failure.)
- A busy module is never force-unloaded. If unload fails, the package operation
  aborts with an error and leaves the loaded module and DKMS state unchanged;
  close processes using `/proc/acpi/legion_power_call` or the `platform_profile`
  device and retry.
- dpkg error unwind (`abort-upgrade`, `abort-remove`, `abort-deconfigure`):
  if prerm failed before unloading, the live module and PPD are left untouched.
  If prerm had unloaded the module and its file is still installed, the abort
  handler reloads it and refreshes PPD. If the generated `dh_dkms` prerm
  already removed the module file and DKMS registration, the abort handler
  refreshes PPD so it drops the stale provider and exits with an explicit
  error; run `dpkg --configure legion-wmi-power-dkms` to rebuild and reload
  the module through the normal configure path. A failed `prerm upgrade`
  exits nonzero in `failed-upgrade` so dpkg performs this error unwind
  instead of continuing an upgrade with partial state.
- Rollback limitations: the generated `dh_dkms` autoscripts have no `abort-*`
  hooks, and upstream `PACKAGING.md` delegates the DKMS lifecycle to `dh_dkms`
  and advises package maintainer scripts not to call `dkms`. This package
  therefore does not replay DKMS commands during rollback. Upgrades from
  released v0.2.6 or older run the old package's `postinst` during dpkg error
  unwind, so the new rollback handlers cannot run there; the old package also
  leaves the loaded module untouched, so the live provider remains active, but
  its generated `dh_dkms` prerm may have removed DKMS registration. Reinstall
  or reconfigure the package (`dpkg-reconfigure legion-wmi-power-dkms`) to
  restore DKMS registration.
- Failures are reported explicitly instead of being silently ignored:
  - A module that is not installed for the running kernel after a successful
    generated `dh_dkms` configure step is reported as a DKMS skip notice; the
    package does not claim a build failure that `common.postinst` did not
    report.
  - Explicit Secure Boot signature rejection (`Key was rejected by service` or
    `Required key not available`): configure fails and reports the kernel
    rejection with signing guidance (see the next section). A generic
    `Operation not permitted` (EPERM) is reported as ambiguous and includes
    conditional Secure Boot/lockdown guidance instead of being classified as
    a definite signature rejection.
  - `power-profiles-daemon` restart failure: configure fails with the command
    output and a manual restart hint; during removal a warning is printed
    because the package files are already gone.

Recovery after a failed configure or upgrade: resolve the reported cause
(close users of the module, install the matching kernel headers, or enroll a
MOK key) and rerun:

```bash
sudo dpkg --configure -a
# or retry the apt operation
```

The maintainer scripts are idempotent: a retried configure reloads the module
and restarts PPD again; removal after a failed load still removes the DKMS
registration and restarts PPD to settle the provider state.

## Secure Boot and MOK signing

With UEFI Secure Boot enabled, the kernel loads only modules signed by a key
trusted by the firmware or an enrolled Machine Owner Key (MOK). Explicit
signature rejection errors such as `Key was rejected by service` or
`Required key not available` are reported as Secure Boot signature
verification failures with signing guidance and fail configuration instead of
silently leaving the module unloaded. A generic `Operation not permitted`
(EPERM) during module loading is ambiguous: it may come from Secure Boot or
kernel lockdown signature enforcement, or from another kernel module-loading
restriction. The package reports it as EPERM with conditional guidance to
check Secure Boot state and `dmesg` before assuming a signing problem.

DKMS signs modules during `dkms build`/`dkms install` when the kernel was
built with module signature support. Signing is configured in
`/etc/dkms/framework.conf` or `/etc/dkms/framework.conf.d/*.conf`:

```ini
# Optional; defaults to the kernel's scripts/sign-file or kmodsign.
# sign_file="/usr/src/linux-headers-$kernelver/scripts/sign-file"
mok_signing_key="/var/lib/dkms/mok.key"
mok_certificate="/var/lib/dkms/mok.pub"
```

On Debian (DKMS 3.2.2), if no key is configured, DKMS creates a self-signed
key/certificate under `/var/lib/dkms/mok.key` and `/var/lib/dkms/mok.pub` when
signing a module for a kernel built with module signing support. On Ubuntu/Mint,
DKMS uses `/var/lib/shim-signed/mok/MOK.priv` and
`/var/lib/shim-signed/mok/MOK.der` and can invoke `update-secureboot-policy`
for enrollment. Check the actual paths in the `dkms build` output
(`Signing key`, `Public certificate (MOK)`, `Sign command`).

The signing certificate must also be enrolled in the firmware MOK list; DKMS
signing alone is not enough. Inspect Secure Boot state, enroll the public
certificate and confirm it in the MOK Manager after reboot:

```bash
sudo mokutil --sb-state
sudo mokutil --import /var/lib/dkms/mok.pub   # or MOK.der on Ubuntu/Mint
sudo reboot
```

Verify the signer and loaded module after enrollment and reboot:

```bash
modinfo -F signer legion-wmi-power
modinfo -F version legion-wmi-power
lsmod | grep '^legion_wmi_power '
dmesg | grep -i 'legion\|module verification'
sudo mokutil --list-enrolled
cat /sys/class/platform-profile/platform-profile-*/name
```

If loading still reports a signature rejection, confirm that
`mokutil --list-enrolled` contains the certificate matching `mok_certificate`
and that Secure Boot is active (`mokutil --sb-state`), then rerun:

```bash
sudo dpkg --configure -a
```

Actual Secure Boot/MOK verification requires the target machine with Secure
Boot enabled and cannot be completed in a container.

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
  not enforce AC/battery policy. After a successful write it reads `0x37`
  back, logs a mismatch, and queues a `platform_profile` notification when the
  effective mode differs (or readback fails), so `power-profiles-daemon`
  re-reads the effective mode; procfs writes always queue a notification.
  Read `profile` back to observe the actual state.
- WMI notifications listen to both the legacy GameZone Fan Mode event GUID
  `D320289E-8FEA-41E0-86F9-611D83151B5F` and the mainline Thermal Mode event
  `D320289E-8FEA-41E0-86F9-911D83151B5F`. Either GUID may be absent or owned
  by another driver; probe and profile I/O continue, and only notifications
  are unavailable if neither handler can be installed.
- On the available 16ITHG6 DSDTs (H1CN33WW and H1CN58WW), Fn+Q emits both
  611D and 911D, while AC/battery EC queries emit only 911D. Event payloads
  are not authoritative: 611D carries a Package, 911D carries an integer, and
  some firmware emits the event before updating the EC state. The driver
  ignores the payload and queues a notification so readers use the effective
  `0x37` path.
- Notification ordering: H1CN33WW emits 911D after updating SPMO/PABD on AC
  transitions, while H1CN58WW `_Q37`/`_Q38` emit 911D before updating
  SPMO/PABD in the same EC query. The driver queues work without an artificial
  delay, so an early H1CN58WW event can still read the previous effective
  mode; validate AC unplug/replug on the installed BIOS. Do not expect exactly
  one notification per Fn+Q: both event GUIDs fire, and queued work is
  coalesced but a work item that has already started can result in a second
  notification.
- `platform_profile_notify()` takes the kernel `platform_profile` mutex, which
  is held while `profile_set` runs, so write and event notifications are
  queued to a work item and delivered asynchronously after the write or event
  callback returns. `power-profiles-daemon` blocks its sysfs monitor during
  its own write and updates its cache on success, then re-reads the effective
  profile when the notification arrives.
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

# 4. WMI event availability and Fn+Q notification (test every cycle and the
# first press after boot)
ls /sys/bus/wmi/devices/ | grep -Ei \
	'887B54E3-DDDC-4B2C-8B88-68A26A8835D0|D320289E-8FEA-41E0-86F9-(611D|911D)83151B5F'
cat "$PP/profile"
# In a second terminal, watch driver and userspace notification activity:
dmesg -w | grep -E 'LEGION WMI|lenovo-legion-wmi-power'
# Optional: watch sysfs/udev notifications instead of dmesg:
# udevadm monitor --kernel --udev | grep -i platform_profile
# Press Fn+Q, then immediately re-read; repeat for all three modes in both
# directions and with rapid presses. Expected: profile changes, notifications
# are delivered (one or more; both 611D and 911D may fire per press), and no
# module reload is needed. Also confirm that probe succeeds if one event GUID
# is absent or owned by another driver (dmesg reports which handlers were
# installed).

# 5. AC fallback and firmware restoration (with platform_profile/PPD active)
echo performance | sudo tee "$PP/profile"
cat "$PP/profile"; powerprofilesctl get
# Unplug AC and wait for the EC query to finish:
sleep 1
cat "$PP/profile"; powerprofilesctl get
# Expected on 16ITHG6: the effective profile and PPD report balanced after
# unplug from performance (firmware clears SPMO, sets PABD and emits 911D).
# Re-plug AC and wait:
sleep 1
cat "$PP/profile"; powerprofilesctl get
# Expected: when firmware restores performance from PABD/SPMO, profile and
# PPD report performance again without any driver compensating write. Check
# H1CN58WW early-event ordering on the installed BIOS; if the reported profile
# stays stale, record the BIOS version, dmesg and whether the event arrived
# before the EC update instead of assuming a fixed delay.

# 6. Silent firmware fallback on battery (write/readback)
# Run on battery. The write may succeed while firmware keeps balanced:
echo performance | sudo tee "$PP/profile"; echo "rc=$?"
cat "$PP/profile"
powerprofilesctl set performance; powerprofilesctl get
# Expected on firmware that rejects performance on battery: write returns
# success (or the firmware's error), dmesg logs the requested/effective
# mismatch when readback differs, and the effective profile plus PPD
# (after the queued notification arrives) report balanced rather than
# performance. Repeat for low-power and balanced.

# 7. Event/readback races
# Alternate writes, reads and Fn+Q/AC transitions:
for i in 1 2 3 4 5; do
	echo low-power | sudo tee "$PP/profile" >/dev/null
	cat "$PP/profile"
	echo performance | sudo tee "$PP/profile" >/dev/null
	cat "$PP/profile"
done
# Expected: after each write and after the final event, profile/PPD match the
# actual effective mode (cat "$PP/profile"), with no driver errors in dmesg.
```

Hardware validation items that require the physical laptop and cannot be
verified here:

- Write/read-back for all three profiles on AC, including LED color and fan
  behavior; verify the actual EC mode (not only cached driver state).
- Fn+Q in both directions and first press after boot; verify
  `platform_profile_notify` wakes consumers and that the reported profile
  matches the LED/EC state. Verify duplicate notifications are harmless to
  PPD when both 611D and 911D fire for one press.
- Battery behavior and write/readback: writing `performance` on battery. The
  vendor manual says performance mode is unavailable on battery; record
  whether WMI returns an error or the firmware silently keeps the previous
  mode, and verify both `cat "$PP/profile"` and PPD reconcile to the effective
  mode after the queued notification.
- AC unplug/replug from performance (and from balanced): verify 911D delivery,
  firmware fallback/restoration, PPD state, and the installed BIOS ordering
  (H1CN33WW vs H1CN58WW evidence). Confirm no compensating WMI set is issued
  on the event path.
- Event handler ownership/availability: if the in-tree `lenovo-wmi-events`
  driver or another driver owns 911D, or if 611D is absent, verify probe still
  succeeds, profile I/O works, and dmesg reports the missing/occupied GUID.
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
