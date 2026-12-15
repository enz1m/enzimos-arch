# enzimOS on Arch

Add an enzUI session to an existing Arch Linux installation. Choose it from
your current login manager alongside your usual desktop. Pacman continues to
manage system updates. Each signed repository build must match the library
versions available on its target distribution.

<p align="center">
  <a href="docs/screenshots/desktop.webp"><img src="docs/screenshots/desktop.webp" width="800" alt="The enzUI desktop session in Frame mode with Files and Text open"></a>
  <br><sub>The enzUI desktop session</sub>
</p>

## Use

A fresh install uses the signed repository at `packages.enzim.dev` and verifies
its public key against the pinned production fingerprint. For a lab repository,
set `ENZIMOS_REPO_URL`, `ENZIMOS_KEY_FILE` and `ENZIMOS_KEY_FINGERPRINT` to
the matching test values. See the [VM testing guide](test/README.md).

```sh
sudo ./enzimos-try install              # desktop: session, Settings, Files, Terminal, Store
sudo ./enzimos-try install --apps       # plus Text and Task Manager
sudo ./enzimos-try install --ai         # plus the on-device assistant and voice typing
sudo ./enzimos-try install --models     # plus LFM3-VL-2B (default), MiniCPM5 1B and Whisper base (about 2 GB)
sudo ./enzimos-try install --flatpak-apps   # plus the enzim Apps Flatpak apps
sudo ./enzimos-try install --greeter    # plus the enzimOS login screen (greetd), from the next boot
sudo ./enzimos-try install --replace-flatpaks   # uninstall Flatpak copies of Files, Text, ... (data kept)
sudo ./enzimos-try status
sudo ./enzimos-try remove
sudo ./enzimos-try remove --purge-user-data   # also delete the settings and data of enzUI and its apps
```

Settings › Updates uses `enzimos-host-updates`: checking resolves a full
upgrade against private copies of the sync databases, and installing asks for
an administrator and runs the host's own `pacman -Syu` only when the result
still matches the reviewed package set. Restore points are not offered here.

`install` adds the `[enzimos]` pacman repository and its key, requires signed
package and database files, completes
`pacman -Syu`, and then installs the chosen meta-packages from the same
repository snapshot. `remove` removes packages added by the add-on transaction, then
its own repository configuration and signing key. Pre-existing packages,
including unused dependencies, and settings in your home folder stay. If a
package installed later needs an enzimOS dependency, normal pacman dependency
checks retain it and keep the repository/journal for a later retry; no forced
removal or package replacement is used. The shared Flatpak runtime and its
required dependencies stay, so apps independently installed through Store
continue to work after removing the desktop.
The installer removes only the Flatpaks it installed with `--flatpak-apps`
that still come from the enzimOS remote. Independently installed Flatpaks stay.
`--replace-flatpaks` applies only to apps available in the selected or already
installed native package set.

The existing Secret Service provider (GNOME Keyring, KWallet or oo7) stays in
place. The compatibility repository excludes the enzimOS keyring provider and
packages declaring replacements or conflicts, so a whole-system upgrade cannot
replace GNOME Keyring through that repository.
Default installation adds an enzUI session without changing SDDM/GDM or their
PAM configuration. Only `--greeter` opts into changing the login manager.
The `--flatpak-apps` option installs the stable apps currently available from the
signed enzim Apps Flatpak remote at `flatpak.enzim.dev`. Installations of the same
apps that are already present are preserved.

If a fresh install fails before adding packages (for example an unreachable
repository), it removes its newly added repository/key automatically. A completed
Arch system upgrade is not rolled back. An attempt that did add packages keeps
its journal so removal can account for them.

Before changing anything, `install` resolves the full upgrade together with the
selected packages against private copies of the sync databases. If the
system's repositories do not offer the library versions the packages need, it
stops and takes back its repository and key. Manjaro and CachyOS are refused
outright: they ship or rebuild core libraries such as glibc and Mesa on their
own schedule, so a later enzimOS update could stop their system upgrades.
EndeavourOS uses the Arch repositories and is treated like Arch.

If a later `pacman -Syu` reports that an enzimOS package needs a library
version Arch has moved past, run `sudo enzimos-try remove` (removal needs no
dependencies) or wait for the rebuilt packages, then upgrade again.

The enzimOS apps never become another desktop's default app: `enzimos-desktop`
installs `/etc/xdg/mimeapps.list`, which removes their file associations, and
`/etc/xdg/enzui-mimeapps.list`, which keeps them as enzUI's defaults. In
sessions without their own MIME lists, such as Sway or i3, `xdg-open` takes the
first app in the MIME cache, so a pacman hook lists the system's apps before
the enzimOS apps there. If the system already has either file,
`enzimos-try install` stops before any change. Store's background Flatpak
updates stay off until someone turns them on in Store, so the host's own
software tools remain in charge of updates.

`--greeter` replaces the login manager from the next boot. If the enzimOS login
screen does not appear, switch to a text console (Ctrl+Alt+F3), sign in and run
`sudo enzimos-try remove`, or `sudo systemctl disable greetd` and re-enable the
previous login manager (`sddm`, `gdm`, ...). GNOME locks the screen only under
GDM, so GNOME sessions started from the enzimOS login screen have no screen
lock; enzUI sessions use their own.

`remove` also takes out dependencies that later enzimOS updates pulled in, once
nothing needs them, but keeps any the system had before installation.

Older journals from the combined upgrade and install are limited to enzimOS
repository packages on removal. Installations without an ownership journal, or
with an interrupted journal, require manual review.

The add-on leaves the host's power policy alone. Its bus-activated animation
boost raises the CPU energy-performance preference for about 1.5 s while enzUI
animates, then restores the previous value unless power-profiles-daemon,
tuned, TLP or another tool changed it meanwhile. It does nothing on processors
without that preference (acpi-cpufreq), under a performance or power-saver
profile, while auto-cpufreq or auto-epp runs, or for other desktops' sessions.

Phone Link is included as an optional service. Open Settings > Phone Link to
turn it on and pair the Android app. It remains off until enabled, and streaming
is suspended when the graphical session locks. Existing phone pairings are kept.

## Layout

| Path | What |
|---|---|
| `enzimos-try` | the install / remove tool |
| `packaging/PKGBUILD` | meta-packages: `enzimos-desktop`, `enzimos-apps`, `enzimos-ai`, `enzim-flatpak-remote` |
| `tools/build-desktop-package` | packages the enzUI session and optional greeter separately |
| `tools/build-repo` | collects the component packages from the enzimOS build, signs everything, writes the repository |
| `tools/build-os-repo` | adds the `enzimos-os` system repository that the installation media builder reads |
| `tools/check-sonames` | checks a distribution still provides the library versions the packages need |
| `test/` | a local repository server and a VM script for testing on a real distribution |

## Build a repository

See the [host-service build recipes](packaging/host-services/README.md) and
[desktop app source pins](packaging/native-apps/sources.json) for native CI.
Verify a completed app build with `tools/fetch-build-artifacts native-apps RUN_ID OUTPUT`.

Use a build machine that matches the target distribution's package libraries.
Build the desktop export from the public Shell checkout using its pinned
compositor, release and export scripts. The
[Shell build guide](https://github.com/enz1m/enzimos-shell#xwayland-companion)
lists the Xwayland build dependencies. The Shell build fetches and checks
the public X.Org archive and applies the patch from the pinned fork.
The desktop packager needs an enzUI desktop export and the enzimOS workspace's
packaging and export-validation helpers. The repository builder takes component
packages and their SHA-256 build reports from the enzimOS build.

```sh
mkdir -p "$PWD/out/meta"
tools/build-desktop-package /path/to/desktop-export out/desktop \
    --build-tools /path/to/enzimos-workspace/tools
meta_output="$PWD/out/meta"
(cd packaging && PKGDEST="$meta_output" makepkg --nodeps)
tools/build-repo --reports /path/to/component-build-reports \
    --desktop out/desktop --meta out/meta \
    --signer /path/to/signing-keyring --output out/repo
```

The desktop packager verifies the producer's file and link inventory and
requires the recorded Xwayland binary and license. The companion is installed
beside the compositor under `/usr/lib/enzui/compositor/`.
The repository builder checks component archives against their build reports
before signing. Keep private signing keys outside the checkout. See
[`test/README.md`](test/README.md) to try a build in a VM.
For older build reports with workspace-relative archive paths, pass
`--workspace /path/to/enzimos-workspace` to `tools/build-repo`.

Pass `--profile desktop` to build a smaller repository with the session,
native apps and required services. The default `full` profile adds the
optional AI packages. Use `tools/check-sonames` with the target
distribution's sync databases before publishing a build.

A daily workflow runs `tools/check-arch-testing` against the published
`enzimos` and `enzimos-os` databases and Arch's stable, testing and staging
repositories. It opens an issue when an update there would leave a library
soname, exact pin or version floor of our packages unsatisfied, so the
packages can be rebuilt before the update reaches stable.

## System repository

The [ISO builder](https://github.com/enz1m/enzimos-build) also reads the
signed `enzimos-os` repository at `packages.enzim.dev/enzimos-os/x86_64`. It
holds the installer, recovery and update runtimes, system policy, the
greetd, keyring and portal replacements, the local AI packages, the recovery
environment, the managed desktop runtime and data for the live installer
layout. The desktop package carries the matching Xwayland binary, license and
export manifest from the Shell build. Arch systems never configure this
repository.

```sh
tools/build-os-repo --reports /path/to/build-report.json ... \
    --runtime-layout /path/to/runtime-layout \
    --release N --signer /path/to/gnupg --output /tmp/enzimos-os
python3 ../enzimos-arch-release/tools/repo_release.py bundle --signer /path/to/gnupg \
    --key 66CEB56F3018F39D2491A3B24C558611AFC55399 --parent ACTIVE_RELEASE \
    --repository /tmp/enzimos-os --published-db /tmp/enzimos-os/enzimos.db \
    --published-db PUBLISHED_ENZIMOS_OS_DB --output repository.tar.gz
```

Applications that are also in the add-on repository go into the system
repository only when their build is newer. The ISO builder takes the newest
version of each package across both repositories.

## Tests

```sh
tests/test-pacman-conf
tests/test-display-manager
tests/test-safeguards
tests/test-added-dependencies
tests/test-flatpak-auto-update
tests/test-first-login-updates
tests/test-mimeapps
tests/test-generic-mimeapps
tests/test-check-arch-testing
```

## License

MIT

### Voice Typing packages

The `enzimos-ai` metapackage includes offline English Voice Typing. Build
`enzimos-streaming-speech` from the inference service's
[`streaming-speech` directory](https://github.com/enz1m/enzimos-inference-service/tree/main/streaming-speech)
and `enzimos-dictation` from the
[Dictation checkout](https://github.com/enz1m/enzimos-dictation). Both directories
provide a PKGBUILD. Include the package receipts in the system and add-on
repository inputs.

### Local AI service packages

Run `makepkg -s` from `packaging/ai-services` in a current Arch build environment.
This split recipe builds `enzimos-inference-service`, `enzimos-ai-broker` and
`enzimos-ai-onnx` from one inference source revision. Include all three archives
in the system and add-on repositories. The worker loads Arch's
`onnxruntime-cpu` dynamically.

### Build-time ELF dependencies

The native-app and host-service jobs generate dependencies from the staged ELF
files and recheck the finished archives. Use the same tool for other package
builders:

```sh
tools/package_elf_deps.py generate STAGING_TREE
tools/package_elf_deps.py check OUTPUT/*.pkg.tar.zst
```

Run these commands in the Arch build environment. Each external `DT_NEEDED`
entry requires an advertised, versioned SONAME dependency. If the owning
package exports no such provide, the tool requires the installed owner's
upstream release or newer, such as `glibc>=2.44`. Arch rebuilds and glibc
branch snapshots (`2.44+r95+g…`) of that release satisfy it, so a mirror or
derivative still carrying an earlier build of the same release can upgrade. Same-archive libraries qualify when the consumer can
find them in its recorded loader search path or the standard library directory.
Keep ordinary dependencies for runtime tools, plugins and libraries loaded
through `dlopen`.

To check packages against an intended distribution, pass repeatable
`--target-db` arguments before the subcommand, in Pacman repository priority
order. Pass the same arguments to `build-repo` or `build-os-repo` to run
the coverage check on all selected archives before signing. A fallback owner must be offered at that version or newer in those databases. Use
`check --audit` for tab-delimited filename, package, installed ELF path,
NEEDED, ELF class, dependency and result. Check package-level availability
with `tools/check-sonames --exact-packages --json`. Pass higher-priority
repositories with `--before` when checking the lower-priority enzimOS repo.

### Managed desktop packages

Build the installed stage and its compositor, scene plugin and Xwayland
companion in a clean Arch environment. From that environment, run
`tools/build-managed-desktop STAGE OUTPUT --release N` and repeat
`--target-db DATABASE` in effective pacman repository order. The `enzimos-greetd`
and Plymouth packages own their standard configuration paths. Pass other
separately packaged native stage owners with `--exclude-package ARCHIVE`.
The build receipt records the archive, hash and ELF dependency plan. Add that
receipt to `build-os-repo --reports` and include the installer supporting
`desktop_package` in the same release. The managed runtime conflicts with the
Arch add-on `enzui-desktop` because both packages supply the same session.

### Adopt the desktop from ISO #5, #6, or #7

Verify the published ISO checksum and extract
`/enzimos/desktop-preview.tar.zst` with xorriso. Obtain the new desktop
package and its detached signature from the verified candidate repository.
Create a fallback generation and mount the new generation in the same
isolated root and boot staging used for system updates. Stop desktop and
package activity in that generation, then run its migration preflight.

```sh
tools/migrate-desktop desktop-preview.tar.zst enzimos-desktop-runtime-VERSION-x86_64.pkg.tar.zst
```

The tool hashes the original archive against the known ISO payloads, then
compares every candidate conflict to the corresponding original bytes, mode or
symlink target. Review its overwrite and retirement lists. It lists changed
obsolete files for retention and blocks any changed file that the new package
must own. Review those conflicts and back up and relocate them explicitly
before retrying. For a file listed in the new package's backup metadata,
restore the reviewed saved bytes and mode after adoption. ISO #6's installer
edits `/etc/pam.d/enzui-lock`, so preserve that configuration. If the
generation lacks a desktop dependency, provide its original signed archive
with repeatable `--dependency ARCHIVE` arguments. ISO #6 lacks Hyprpicker.
Run with `--apply` to install with exact per-path overwrites. The transaction
requires trusted signatures on all local archives. The apply step checks that
every incoming path has the new owner. Keep the fallback generation selectable
and confirm the new one after verifying desktop login, compositor and portal
operation.

### Arch ABI rebuild workflow

The scheduled workflow is disabled unless the repository variable
`ENZIMOS_ABI_REBUILDS` equals `enabled`. Configure the
`abi-rebuild-dispatch` environment for the protected default branch before
enabling it. The watch records the archive digests and affected packages in
both repository stacks. The build job checks the tuple again, builds routed
apps, services and native recipes from verified sources, and attests unsigned
artifacts.
`release_workstation` entries require the native runtime, desktop or fork
builders. Qualify the entire dependency set together before publication.

Reserve pkgrel values 1001–9999 for this workflow. The run number allocates
within that range. Compare candidate versions with both active repositories
before approval. The existing offline archive authority signs the first
releases after reviewing attestations, signatures, package lists and VM
receipts. `tools/prepare-rebuild-signer` performs the optional offline subkey
ceremony after separate approval. Import only the rotating signing subkey into
the protected signing environment, and distribute and verify the updated
archive keyring before enabling that environment.
