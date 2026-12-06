# virtdisk shim

A 64-bit `virtdisk.dll` for the NTK daemon, so that Native Access can install
products that ship as `.iso` images (the Native Browser Preview Library,
Guitar Rig 5 and other older products).

## Why

The daemon mounts an image with `OpenVirtualDisk` + `AttachVirtualDisk`, then
looks for the volume whose device reports the product id `Virtual DVD-ROM`
and the device number `GetVirtualDiskPhysicalPath` returned (`\\.\CDROM<n>`).
It runs the installer from that drive and calls `DetachVirtualDisk`. Wine's
virtdisk is stubs only, so every ISO install fails with "error mounting disk".

## What it does

- `AttachVirtualDisk` runs the hook script (`start.exe /unix <hook> attach
  <token> <image>`). ni-wine unpacks the image with 7z into
  `<prefix>/ni-wine-iso/<token>` and answers `OK <dir>` in the result file.
  The shim makes that folder a drive through Wine's mount manager
  (`IOCTL_MOUNTMGR_DEFINE_UNIX_DRIVE`, what winecfg sends).
- The drive is a fixed disk, not a CD-ROM: Wine opens CD-ROM drives through
  their Linux device node, and a folder has none.
- Wine reports no product id and a disk device number for it, so the daemon
  would skip it. The first attach points the exe's `DeviceIoControl` import
  at a wrapper that answers like Windows does for an attached ISO (`Msft` /
  `Virtual DVD-ROM`, CD-ROM number 1000 + slot), for these drives only.
- `DetachVirtualDisk` removes the drive and runs the hook again (`detach
  <token>`), which deletes the files.
- The other 17 exports return `ERROR_CALL_NOT_IMPLEMENTED`, as Wine's do.
- The DLL sits next to `NTKDaemon.exe` and only loads there:
  `AppDefaults\NTKDaemon.exe\DllOverrides` says `virtdisk=native,builtin`.
  A daemon that started before the shim was put in place runs without it,
  `ni launch` restarts it while Native Access is closed.

No CRT, no network. Imports are `kernel32` and `user32` (for `wsprintf`).

## Verifying

Build it (any 64-bit mingw-w64 toolchain):

    make            # builds virtdisk_shim64.dll

Look at what came out:

    winedump -j export virtdisk_shim64.dll   # 21 exports, names from Wine's virtdisk.spec
    winedump -j import virtdisk_shim64.dll   # KERNEL32.dll, USER32.dll

Packages build the DLL from these sources at package time (see `flake.nix`
and `packaging/aur/PKGBUILD`); no binary is checked in.

## Config file

`virtdisk_shim.cfg` next to the DLL, written by ni-wine (`isomount.py`):

    hook=/home/<user>/.local/state/ni-wine/iso-hook.sh
    results=Z:\home\<user>\.local\state\ni-wine
    log=Z:\home\<user>\.local\state\ni-wine\virtdisk-shim.log
    timeout=3600

No config file means every call fails like Wine's stubs.

## Disarming it

Delete `virtdisk_shim.cfg` next to the DLL. Delete `virtdisk.dll` as well
and restart the daemon to take it out completely.
