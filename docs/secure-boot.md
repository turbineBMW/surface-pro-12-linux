# systemd-boot and Secure Boot on the Surface Pro 12 (Intel)

Since Omarchy 4.6 this machine boots with systemd-boot instead of Limine, and
with Secure Boot on, using our own keys. Moved 2026-12-03.

## Why

Stock Limine doesn't boot this firmware (`docs/limine.md`). We had to keep a
patched build and hold it through every Omarchy package refresh, and a refresh
that replaced it left the machine unbootable. systemd-boot and the kernel's UKI
stub already carry `NX_COMPAT` (DllCharacteristics `0x0160`), which the
Project Mu firmware requires. They don't touch firmware-owned memory the way
Limine's `init_memmap()` did, so stock systemd-boot just works.

## The switch

Omarchy 4.6's `omarchy-boot-switch` (menu: Update → Secure Bootloader) does
it in stages:
1. The preflight (`omarchy-boot-switch --check`) passes here.
2. The kernel command line moves from `/etc/limine-entry-tool.d/` and
   `/etc/default/limine` to `/etc/kernel/cmdline` and `/etc/cmdline.d/*.conf`.
3. Boot images are built into `/var/lib/omarchy/boot` and published as UKIs
   on the ESP.
4. One trial boot runs through `BootNext`. This firmware honours it.
5. The next boot removes Limine.

Do two things before switching:
- **Choose the default kernel.** Limine kept booting `linux-sp12test` only
  because it remembers the last entry (`LimineLastBootedEntry`). Omarchy's
  default is `linux-omarchy`, and systemd-boot boots Omarchy's default. Run
  `sudo omarchy-kernel set linux-sp12test` after staging, so both loaders
  boot it. A hibernation image is only resumed by the kernel that wrote it.
- **Fix our pacman hooks.** Ours mustn't call `limine-mkinitcpio`
  unconditionally (sp12-flex-tools 1.36+). On systemd-boot, Omarchy's
  `90-mkinitcpio-install.hook` rebuilds the images when modprobe.d,
  firmware, DKMS sources or kernels change.

Don't hibernate between the trial boot and the final one.

After the switch, kernel parameters are set with
`sudo omarchy-boot-cmdline set NAME PARAMS...`. Rebuild with
`sudo omarchy-boot-rebuild [PKGBASE]`, which replaces `limine-mkinitcpio`,
for example after a manual `dkms install`.

## Secure Boot with our own keys

**Don't use Omarchy's own Secure Boot mode** (`omarchy-boot-sync
secure-enable`, Type 1 entries). It publishes only kernels signed by the
Omarchy Root CA, so `linux-sp12test` would be refused. It also adds
`lockdown=integrity` to the command line, which:
- turns hibernation off, and with it lid suspend-then-hibernate;
- rejects the sp12 DKMS modules. They're signed with the local DKMS key, which
  the kernel doesn't trust without shim and MOK. Without them the keyboard
  (also at the LUKS prompt), Bluetooth, buttons, cameras and NFC are dead.

What we use instead:
- **Keys:** our own, made with `sbctl` and enrolled with Microsoft's
  (`sbctl enroll-keys --microsoft`), so Windows and Microsoft-signed option
  ROMs keep working. The firmware was in Setup Mode with no PK, KEK, db or dbx
  at all. Secure Boot came on at the first boot after enrolling; nothing had
  to change in the Surface UEFI.
- **Boot images:** Omarchy signs every UKI it builds, snapshot entries
  included. That happens when its store has `signing=required` and a db key
  at `/var/lib/omarchy/boot/keys/db.{key,crt}`.
- **Loader:** sbctl signs `\EFI\systemd\systemd-bootx64.efi` and
  `/usr/lib/systemd/boot/efi/systemd-bootx64.efi.signed`, which bootctl
  prefers. Its pacman hook re-signs both after updates. Nothing updates the
  ESP loader on its own: `systemd-boot-update.service` is disabled.
- **Kernels:** no forced lockdown and no IMA arch policy, so Secure Boot adds
  no restrictions. DKMS modules load (they taint the kernel `E` as before),
  and hibernation stays available.
- **Side effect:** sbctl's mkinitcpio post hook also signs
  `/usr/lib/modules/*/vmlinuz` in place, so `pacman -Qkk` reports those files
  as changed. It's harmless.

`sp12-secure-boot` (sp12-flex-tools) does the setup:

```sh
sudo pacman -S sbctl sbsigntools
sudo sbctl create-keys
sudo sp12-secure-boot setup     # hands the db key to Omarchy, signing=required, rebuild, sign the loader
sudo sp12-secure-boot check     # every EFI binary on the ESP signed by our db key?
sudo sbctl enroll-keys --microsoft
reboot; sbctl status            # Setup Mode: Disabled, Secure Boot: Enabled
```

Run `check` before enrolling, and after anything that changes the ESP.

## Boot messages

The kernel's EFI stub prints `EFI stub: WARNING: Ignoring DXE services
table: invalid signature`. It does so before it reads `quiet` from the
command line. The firmware's DXE services table has a non-standard signature,
so the stub ignores it. That table is only a fallback: the stub uses the
firmware's `EFI_MEMORY_ATTRIBUTE_PROTOCOL` first. It's harmless.

## Recovery

- **A boot fails with Secure Boot on** (an unsigned image or loader): turn
  Secure Boot off in the Surface UEFI (Volume Up + Power → Security), boot,
  run `sudo sp12-secure-boot check`, sign or rebuild, then turn it back on.
- **The loader is gone:** the ESP has no `\EFI\BOOT\BOOTX64.EFI` fallback,
  only the "Omarchy Boot" NVRAM entry. From Windows or a live USB, copy a UKI
  from `\EFI\Linux\` on OMARCHY_EFI to `\EFI\systemd\systemd-bootx64.efi`.
  The firmware then boots that kernel directly. Then reinstall the loader.
