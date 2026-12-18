# Hardware driver packages

Drivers are downloaded after installation, only on computers that have the
device. Generic installation media carry none of them. A lapis-only image built
with `build_iso.py --lapis-fingerprint` includes the Google FPMCU driver and
its private TOD loader.

The catalog in
enzimos-packages (`crates/platform/src/hardware_drivers.rs`) matches the kernel
modalias of the device, or a capability probe, to a driver and sets its policy:

- **automatic**: free and maintained. A background service installs it when the
  device is present and the computer is online. On a metered connection it waits
  unless the download is small (25 MiB or less).
- **offered**: proprietary, beta or community drivers. Settings > Updates >
  Additional drivers lists them, and a notification says they are available.
  Nothing installs them unasked.

A driver the administrator removes, through Settings or plain pacman, is
recorded as removed and never installed again automatically.

## Where each driver comes from

Each catalog entry lists its sources in order of preference:

1. **An Arch package built for the installed kernel** (`Source::Prebuilt`), for
   example `nvidia-open` for `linux` and `nvidia-open-lts` for `linux-lts`. It is
   used only when every installed kernel has one, because a prebuilt package and
   its DKMS counterpart conflict.
2. **An Arch DKMS package** (`Source::Dkms`, repository `Arch`), which builds on
   the computer for whatever kernels are installed, including `linux-zen` or a
   custom kernel.
3. **Our own package** (repository `Enzimos`), only when Arch has neither.

For a DKMS driver the install adds `dkms` (which pulls `gcc` and `make`) and
`<pkgbase>-headers` for each installed kernel that lacks them, and nothing for
kernels that are not installed. When a kernel is installed later, a package hook
starts the background service, which adds that kernel's headers; DKMS's own hook
then builds the module. A failed build never fails the transaction: the DKMS
hook always exits 0, and Settings shows "Build failed for kernel X" with Retry.

Secure Boot: the live update signs every module under `updates/dkms` of the
`linux` and `linux-lts` kernels with the machine owner key whenever a
transaction changes `/usr/src` or a kernel, which covers driver installs, kernel
updates and plain `pacman -Syu`. Retry signs the rebuilt module the same way.

| Driver | Package | Source | Policy | Badge | Why this source |
| --- | --- | --- | --- | --- | --- |
| Intel IPU6 / IPU7 camera | `enzimos-driver-intel-camera` (this directory) | ours | automatic (IPU6), offered (IPU7) | free | Arch ships `libcamera`, `libcamera-ipa` and `pipewire-libcamera`; the package depends on them and adds the WirePlumber rule that hides the raw IPU nodes. |
| Broadcom STA Wi-Fi | `broadcom-wl` if Arch publishes it for every installed kernel, else `broadcom-wl-dkms` | Arch | offered, unless another kernel driver already gives the chip a Wi-Fi interface | proprietary | Arch has `broadcom-wl-dkms` in `extra`; it no longer publishes a prebuilt `broadcom-wl`. |
| Surface touch and pen | `enzimos-driver-ipts` (`packaging/ipts-dkms`) | ours, DKMS | automatic | free | Arch has no IPTS package; the source comes from the Linux Surface kernel patches. |
| Broadcom ControlVault 3 fingerprint | `enzimos-driver-cv3-tod` (`packaging/drivers/cv3-tod`) | ours | offered | community | Arch's `libfprint` has no TOD loader and no CV3 driver. |
| Google FPMCU fingerprint | `enzimos-driver-fpmcu-tod` (`packaging/drivers/fpmcu-tod`) | ours | offered | community | USB 18d1:5403 with the vendor fingerprint interface and version 4 templates. |
| Face unlock (infrared camera) | `howdy-enzimos` (`packaging/drivers/face-unlock`) | ours | offered | community | Howdy is not in the Arch repositories (only the AUR). |

Community fingerprint drivers are libfprint TOD plugins. They depend on
`libfprint-tod-enzimos` (`packaging/libfprint-tod`): Arch's libfprint release
with the TOD loader merged in. It never replaces Arch's `libfprint`. Its
libraries live in `/usr/lib/libfprint-tod-enzimos`, and a drop-in points only
fprintd at them, so a plain `pacman -Syu` never pulls it in. Removing the driver
removes it as an unneeded dependency, and fprintd uses Arch's library again.
Rebuild it for every Arch `libfprint` release; the Arch testing watch reports
when the two differ.

Face unlock is Howdy Next built from source with its two face models bundled
and pinned by digest, so nothing downloads at runtime. Qt is needed only to link
the test programs; the polkit agent helper keeps its sandbox. The package ships
the engine only: the desktop runtime carries the integration (Settings, the lock
screen and greeter PAM services, the authorized helper), which stays inert until
the engine is installed. Cameras are queried for the GREY format only while the
package is installed or published, and only USB video class nodes are opened.

Catalog rows appear in Settings as soon as `enzimos-os` publishes the package
names; until then the entries stay hidden.

## Catalog entry format

```rust
Driver {
    // Stable id: Settings text, records and requests use it.
    id: "face-unlock",
    // Most preferred first. The last source names the driver in records and
    // requests, so it must work on every kernel (not Prebuilt).
    sources: &[Source::Package {
        package: "howdy-enzimos",
        repository: Repository::Enzimos,
    }],
    policy: Policy::Offered,       // Automatic only for Licence::Free
    licence: Licence::Community,   // Free, Community or Proprietary
    condition: Condition::CaptureFormat(b"GREY"), // or Modalias(&["usb:v0A5Cp5843*"])
    unserved_only: false,          // true: only devices without another driver's network interface
}
```

A DKMS source names the DKMS module (`PACKAGE_NAME` in `dkms.conf`) and the
kernel module it builds:

```rust
Source::Dkms { package: "broadcom-wl-dkms", repository: Repository::Arch, name: "broadcom-wl", module: "wl" }
```

## Adding a driver

1. Check the Arch repositories first (`pacman -Ss`), and use a prebuilt or DKMS
   package from `core` or `extra` when one exists.
2. Only otherwise, package it here as `enzimos-driver-<name>`, `arch=(any)`
   unless it builds user-space code. Depend on Arch packages rather than
   bundling. A DKMS package depends on `dkms` only, never on kernel headers.
3. Add a catalog entry with its sources, modalias patterns, policy and licence.
4. Add every package of the entry to both `87-enzimos-hardware-driver-*.hook`
   files in native policy (a test checks they match the catalog).
5. Add each package of ours to `SYSTEM` and `DRIVERS` in `tools/build-os-repo`
   so it is published in `enzimos-os`.
6. Add the driver's name and description to the Shell's Additional drivers page
   (`shell/src/hardware_drivers.rs`).
