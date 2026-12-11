# Hardware driver packages

Each package here serves one family of devices and is installed only on
computers that have one. The catalog in enzimos-packages
(`crates/platform/src/hardware_drivers.rs`) matches the kernel modalias of the
device, or a capability probe, to the package and sets its policy:

- **automatic**: free and maintained. The one-time setup after first boot (or
  after the update that introduces the driver) installs it when the device is
  present.
- **offered**: proprietary, beta or community drivers. Settings lists them for
  present hardware; nothing installs them unasked.

A driver the administrator removes, through Settings or plain pacman, is
recorded as removed and never installed again automatically.

| Package | Devices | Policy | Licence |
| --- | --- | --- | --- |
| `enzimos-driver-intel-camera` | Intel IPU6 cameras (automatic), IPU7 (offered, staging kernel driver) | automatic / offered | free |
| `enzimos-driver-broadcom-wl` | Broadcom chips that no in-kernel driver claims | offered | proprietary |
| `enzimos-ipts-dkms` (`packaging/ipts-dkms`) | Surface touchscreens and pens | automatic | free |

## Adding a driver

1. Package it here as `enzimos-driver-<name>`, `arch=(any)` unless it builds
   user-space code. Prefer depending on Arch packages over bundling.
2. Add a catalog entry with its modalias patterns, policy, licence and installed
   size.
3. Add the package to both `87-enzimos-hardware-driver-*.hook` files in native
   policy (a test checks they match the catalog).
4. Add it to `SYSTEM` and `DRIVERS` in `tools/build-os-repo` so it is published
   in `enzimos-os`, which the live update admits for optional packages.

DKMS modules are signed with the machine owner key by the live update's boot
publisher, so they load under Secure Boot.
