# WinBtrfsFork

> [!WARNING]
> **Disclaimer:** This project is a mad and dangerous experiment!
> I wanted a way to access a LUKS encrypted disk from Windows without
> booting up a Linux kernel. So I have been doing what the kiddos did
> with that recently released triple A game: asking Claude to do it!
> And not merely asking: I put an agent in a sandbox with a VM and run it
> in an infinite loop so it can write and test drivers on its own.
>
> Everything is provided as is with no warranty of any kind!
> It may corrupt your file system! Use at your own risk!
>
> **Under development!**

A fork of [WinBtrfs](https://github.com/maharmstone/btrfs), Mark Harmstone's Btrfs driver for Windows.
The fork is only tested on Windows 11 (x64). The original also supports older versions of Windows, 32-bit
x86 and ARM.

**DO NOT** report problems with this fork to Mark Harmstone, they may well be the fork's own!

## Related projects

WinBtrfsFork is developed as part of [volume-drivers](https://github.com/pinting/volume-drivers),
which holds the tests and the other drivers:

* [WinLUKS](https://github.com/pinting/winluks) (`luks`) opens LUKS1 and LUKS2 containers as Windows volumes.
* [WinExt4](https://github.com/pinting/winext4) (`ext4`) reads and writes ext2, ext3 and ext4. A complete rewrite based on [Ext4Fsd](https://github.com/bobranten/Ext4Fsd).

## Credits

* Mark Harmstone created [WinBtrfs](https://github.com/maharmstone/btrfs) and has maintained it since
  2016. He wrote the driver, the Explorer extension, `mkbtrfs` and the tests that came with it without
  a line of Linux' code. Most of the code here is still his.
* Pierre Schweitzer fixed many leaks and error paths in WinBtrfs and for
  [ReactOS](https://reactos.org). Serge Gautherie, DjArt (ARM), 0xbadfca11, Les De Ridder and others
  contributed as well.
* Chris Mason created Btrfs. He and the developers of Btrfs in Linux and of btrfs-progs designed what
  is on the disk.

## What has changed

[CHANGES.md](CHANGES.md) lists the bugs fixed with their causes and commits.

* A full disk is reported when a program writes. Accepted data isn't lost later.
* `FlushFileBuffers` and write-through handles put data and metadata on the disk before they return.
* Data that a program forces to the disk goes into a small log (Btrfs' log tree) instead of a whole
  commit. After a crash the next mount takes it in, on Linux too.
* If a commit fails, the disk keeps its last good state. The volume stays readable and is read-only until
  it is mounted again.
* "Safely remove" works. A disk that was pulled out can be plugged in again.
* On USB disks set for quick removal (Windows' default), everything written is on the disk within
  about a second. This makes writing to them slower.
* RAID copes with failing disks. Unreadable sectors are repaired from the other copies or the parity.
  A disk that missed commits is no longer mixed with the others.
* Scrub repairs unreadable sectors at all RAID levels. Files can be written while a balance runs.
* Send and receive keep renamed and replaced files, hard links, clones, times and modes.
* Access rights, renames, sharing, oplocks, file times and streams follow NTFS more closely.
* Running out of memory in the middle of an operation is handled.

## Features

* Hard links, symlinks and other reparse points, sparse files, preallocation, oplocks, case-sensitive
  folders and WSL's Linux metadata
* Explorer menus for subvolumes, snapshots, send, receive and reflink copies as well as property pages
  for files and volumes
* Free space cache, free space tree, block group tree, metadata UUID, mixed block groups, no-holes and
  skinny metadata
* ACLs (`security.NTACL`), alternate data streams (`user.*` attributes) and extended attributes
* zlib, LZO and Zstd compression for a volume or with the `btrfs.compression` property
* RAID0, RAID1 (with two, three or four copies), RAID10, RAID5, RAID6 and DUP
* Degraded mounts, adding, removing and resizing devices, balance and scrub
* Drive letters for Btrfs partitions and for disks without partitions
* Subvolumes, snapshots, send and receive and reflink copies
* A [`btrfs` command](#commands) like the one on Linux
* CRC32C, xxHash, SHA-256 and BLAKE2 checksums
* [Formatting](#formatting) with `mkbtrfs`
* TRIM

## Limitations

* Volumes are read-only while hibernation or Fast Startup is on because Linux could change them while
  Windows is off. After turning both off (see [Installing](#installing)), restart or run
  `fsutil volume dismount X:`.
* Volumes on USB and other removable disks are only mounted if you allow it when installing. Pulling
  out a disk loses what isn't written yet.
* If Linux crashed, its log is taken in if it only has changed data and plain new files. With anything
  else in it, the volume is read-only and lacks the last changes that programs saved with `fsync`.
  Mounting it in Linux once fixes this.
* Windows uses the ACLs and doesn't enforce Linux' permissions.
* Quotas aren't supported and their counts aren't updated.
* Volumes with zones, simple quotas, the RAID stripe tree or the second version of the extent tree
  aren't mounted. Volumes with an unknown read-only compatible feature are read-only.
* Files with fs-verity are read-only and aren't verified.
* There is no defragmentation, no transactions (TxF), no object IDs, no short names (8.3), no change
  journal and no EFS.
* Volumes with several disks aren't mounted if the disks are LUKS containers, even if all of them are
  open. Windows may offer to format such a container. Don't let it, as this destroys the volume.
* RAID on removable disks needs partitions of a Linux type.
* Volumes on LVM aren't found.
* Don't use Linux' software RAID (md). With its metadata at the end of the disk (versions 0.90 and 1.0)
  each half of a mirror looks like a volume of its own and writing to one makes the two differ.
* File names have to be UTF-8 (Linux' default).

## Performance

**NTFS vs. LUKS + ext4 vs. LUKS + btrfs on Samsung SSD 970 EVO Plus 1TB NVMe**

Measured with volume-drivers [`da69f2a`](https://github.com/pinting/volume-drivers/commit/da69f2a): WinLUKS
[`6a5f1a7`](https://github.com/pinting/winluks/commit/6a5f1a7), WinExt4
[`eecbfb0`](https://github.com/pinting/winext4/commit/eecbfb0) and WinBtrfsFork
[`7a1cae49`](https://github.com/pinting/winbtrfsfork/commit/7a1cae49).

![NTFS vs. LUKS + ext4 vs. LUKS + btrfs](screenshot.png)

## Building

```bash
sudo apt-get install -y clang lld libclang-rt-dev cmake ninja-build gcc-mingw-w64-x86-64 \
  g++-mingw-w64-x86-64 osslsigncode openssl

git submodule update --init

make
```

`clang` builds the driver (for SEH support in kernel mode) and GCC its tools. The test-signed files go to
`dist`.

## Installing

Copy the contents of `dist` into one folder on the Windows machine (for example `C:\winbtrfs`).

1. Back up the disks you want to use. To try the driver without writing anything, set `Readonly` to 1
   after installing (see [Configuration](#configuration)).
2. If BitLocker protects the system drive, suspend it with `manage-bde -protectors -disable C:`.
   Otherwise it can ask for the recovery key after the next restart.
3. Turn off Secure Boot in the firmware settings. It doesn't allow test signing.
4. Turn off hibernation and Fast Startup with `powercfg /h off`.
5. If Microsoft Defender quarantines the driver, exclude it (PowerShell):
   `Add-MpPreference -ExclusionPath C:\opt\volume-drivers,C:\Windows\System32\drivers\btrfs.sys`
6. If Mark Harmstone's WinBtrfs is installed, uninstall it and restart.
7. Run `install.bat`.

   ```
   install.bat [--uid N] [--file-mode MODE] [--dir-mode MODE] [--allow-removable | --no-removable]
   ```

   It turns on test signing and asks for what the flags don't give. Enter takes the default or keeps
   what is already set:

   | Question | Flag | Default |
   |---|---|---|
   | Linux user and group that own the files you create | `--uid N` | 1000 |
   | Permissions of new files | `--file-mode MODE` | 644 |
   | Permissions of new folders | `--dir-mode MODE` | 755 |
   | Mount USB and other removable disks | `--allow-removable`, `--no-removable` | no |

   Your Windows account and Administrators are mapped to the Linux user. The files go
   to `C:\opt\volume-drivers\winbtrfs`. Its `bin` folder with `btrfs.exe` and `mkbtrfs.exe` is added to
   the system `PATH`. Only administrators can change these folders. The installer stops if it finds a
   file in `C:\opt\volume-drivers` that an administrator didn't put there.

   The driver is signed with a certificate made on your machine. Its private key is deleted right away.
8. Restart Windows. Btrfs partitions then get drive letters.

For Btrfs inside a LUKS container, open it with [WinLUKS](https://github.com/pinting/winluks).

To uninstall, run `C:\opt\volume-drivers\winbtrfs\uninstall.bat` and restart. Once no test-signed driver is
installed, turn test signing off with `bcdedit /set testsigning off`.

## Configuration

The settings are DWORDs in `HKLM\SYSTEM\CurrentControlSet\Services\btrfs`. Restart Windows after
changing them. Settings for a single volume go into the subkey named after its UUID
(`btrfs filesystem show` prints it). Those marked with * always apply to all volumes.

| Value | Meaning | Default |
|---|---|---|
| `AllowRemovable` * | 0: leave volumes on USB and other removable disks alone | 1 (`install.bat` asks) |
| `DefaultFileMode`, `DefaultDirMode` | Permissions of new files and folders | those of the parent folder (`install.bat` asks) |
| `Readonly` | 1: mount read-only | 0 |
| `Ignore` | 1: don't mount (for a single volume only) | 0 |
| `AllowDegraded` | 1: mount a volume with a disk missing | 0 |
| `Compress` | 1: compress new files | 0 |
| `CompressForce` | 1: compress files even if it doesn't seem worth it | 0 |
| `CompressType` | 1: zlib, 2: LZO, 3: Zstd; 0: Zstd or LZO if the volume already uses it, else zlib | 0 |
| `ZlibLevel`, `ZstdLevel` | Compression levels | 3 |
| `FlushInterval` | Seconds between commits | 30 |
| `MaxInline` | The size up to which a file is stored in the metadata | 2048 |
| `NoDataCOW` | 1: no copy-on-write for new files | 0 |
| `NoLogTree` | 1: no log, each forced write is a whole commit | 0 |
| `NoTrim` | 1: no TRIM | 0 |
| `SubvolId` (QWORD) | The subvolume to mount as the root (for a single volume only) | the volume's default |
| `NoRootDir` | 1: no hidden folder `$Root` if another subvolume is mounted as the root | 0 |
| `SkipBalance` | 1: don't go on with an interrupted balance | 0 |

The subkeys `Mappings` and `GroupMappings` map Windows accounts to Linux user and group IDs. Their
values are DWORDs named after the account's SID (`whoami /user` and `whoami /groups` print them).
`install.bat` fills in yours. Programs that run as administrator create files as Administrators
(`S-1-5-32-544`).

To use Linux' permissions in WSL, put this in `/etc/wsl.conf` there and restart:

```
[automount]
enabled = true
options = "metadata"
```

## Commands

Open a new prompt after installing. Most commands need an elevated one.

```
btrfs subvolume create E:\work
btrfs subvolume snapshot -r E:\work E:\work-monday
btrfs subvolume list E:\
btrfs send -f D:\monday.stream E:\work-monday
btrfs receive -f D:\monday.stream F:\backup
btrfs scrub start -B E:\
btrfs balance start -dusage=50 E:\
btrfs device add disk2 E:\
btrfs filesystem usage E:\
```

| Command | What for |
|---|---|
| `subvolume` | `create`, `snapshot`, `list`, `delete` |
| `filesystem` | `show`, `df`, `usage`, `label`, `resize`, `sync` |
| `device` | `add`, `remove`, `usage`, `stats` |
| `balance` | `start` (with filters and `convert`), `pause`, `resume`, `cancel`, `status` |
| `scrub` | `start`, `cancel`, `resume`, `status` |
| `send`, `receive` | whole and incremental streams, compatible with Linux |
| `property` | `get`, `set`, `list`: `ro`, `label`, `compression` |
| `reflink clone` | copies a file or folder without copying its data |
| `inspect-internal rootid` | the ID of a path's subvolume |

* `btrfs help` lists the commands and `btrfs <command> --help` their options. Commands can be
  shortened (`btrfs fi us E:\`).
* Devices are named by drive (`E:`), disk (`disk2`) or partition (`disk2p1`).
* `btrfs send ... | btrfs receive ...` works in `cmd`. PowerShell before 7.4 damages what goes through
  a pipe. Use `-f` there.

## Formatting

From an elevated prompt:

```
mkbtrfs <device> [--label NAME] [options] [--yes]
```

| Argument | Meaning |
|---|---|
| `<device>` | A drive (`E:`), partition M of disk N (`diskNpM`) or a disk without partitions (`diskN`) |
| `--label NAME` | Name of the volume, up to 255 bytes in UTF-8, without `/` and `\` |
| `--csum NAME` | Checksums: `crc32c` (default), `xxhash`, `sha256` or `blake2` |
| `--sectorsize N` | Sector size in bytes (default: 4096) |
| `--nodesize N` | Size of the metadata blocks in bytes (default: 16384) |
| `--blockgrouptree` | Makes large volumes mount faster. Linux needs a kernel from 6.1 on |
| `--mixed` | Keeps data and metadata together, for very small volumes |
| `--yes` | Formats without asking first, for scripts |

```
C:\> mkbtrfs disk1p1 --label Games
disk1p1, 931.5 GiB, holds data that Windows doesn't recognize.
EVERYTHING ON IT WILL BE LOST. Type yes in uppercase to go on: YES
Completed successfully.
```

* It refuses the Windows volume, partitions that Windows needs to start, disks that still have
  partitions, volumes with open files and Btrfs volumes with several devices.
* Give a Btrfs volume that already has a drive letter by its letter.
* On an SSD the whole partition is TRIMmed first.
* For RAID, add devices with `btrfs device add` and run
  `btrfs balance start -dconvert=raid1 -mconvert=raid1 E:\`.
* In an open LUKS container, give the container's drive letter. `winluks format --fs btrfs`
  [creates both](https://github.com/pinting/winluks#creating-containers) in one go.
* Windows' own `format E: /fs:btrfs /q` works as well. Explorer's Format menu doesn't offer Btrfs.
* The options of WinBtrfs such as `/csum:sha256` still work.

`mkbtrfs` without arguments lists the options for turning single features on and off.

Exit codes: 0 success, 1 usage, 2 nothing was changed, 5 error.

## Troubleshooting

* Disk Management doesn't show Btrfs volumes. Change drive letters in the Btrfs tab of the volume's
  Properties in Explorer.
* If no volume appears, check with `sc query btrfs` that the driver is running. Other software for Linux
  file systems (Paragon's for example) may have turned off automatic mounting. Uninstall it and run
  `automount enable` in `diskpart`.
* For a log, install a build made with `make BUILD_TYPE=Debug`. In the registry key above, set
  `DebugLogLevel` to 1 (errors), 2 (warnings) or 3 (everything). Then set the string `LogFile` to a file
  on another volume (`\??\C:\btrfs.log`) or `LogDevice` to a serial port (`\Device\Serial0`).

## Licence

LGPL-3.0-or-later like the original, see [LICENSE](LICENSE). It also holds the licences of the code
included. No code was taken from Linux or other GPL sources.
