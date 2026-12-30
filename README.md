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

A fork of [WinBtrfs](https://github.com/maharmstone/btrfs). Reads and writes Btrfs file systems.
Subvolumes, snapshots, compression and RAID work as well. It is only tested on Windows 11 (x64). The
original also supports older versions of Windows, 32-bit x86 and ARM. The fork has not been tried on
them.

Please do not report problems with this fork to Mark Harmstone, they may well be the fork's own!

## Credits

* Mark Harmstone created [WinBtrfs](https://github.com/maharmstone/btrfs) and has maintained it since
  2016. He wrote the driver, the Explorer extension, `mkbtrfs` and the tests that came with it without
  a line of Linux' code. Most of the code here is still his.
* Pierre Schweitzer fixed many leaks and error paths in WinBtrfs and for
  [ReactOS](https://reactos.org). Serge Gautherie, DjArt (ARM), 0xbadfca11, Les De Ridder and others
  contributed as well.
* Chris Mason created Btrfs. He and the developers of Btrfs in Linux and of btrfs-progs designed what
  is on the disk.

## Related projects

WinBtrfsFork is developed as part of [volume-drivers](https://github.com/pinting/volume-drivers),
which holds the tests and the other drivers:

* [WinLUKS](https://github.com/pinting/winluks) (`luks`) opens LUKS1 and LUKS2 containers as Windows volumes.
* [WinExt4](https://github.com/pinting/winext4) (`ext4`) reads and writes ext2, ext3 and ext4. A complete rewrite based on [Ext4Fsd](https://github.com/bobranten/Ext4Fsd).

## What has changed

[CHANGES.md](CHANGES.md) lists the bugs fixed with their causes and commits.

* A full disk is reported when a program writes. Accepted data isn't lost later.
* `FlushFileBuffers` and write-through handles put data and metadata on the disk before they return.
* If a commit fails, the disk keeps its last good state and the volume stays readable.
* Data that a program forces to the disk goes into a small log (Btrfs' log tree), not into a whole
  commit. After a crash the next mount takes it in. Linux can take it in, too.
* A volume with changes that only Linux can replay is mounted read-only to keep them.
* Volumes are read-only while hibernation or Fast Startup is on. Windows no longer writes over what
  Linux has changed in the meantime.
* "Safely remove" works. A disk that was pulled out can be plugged in again.
* On USB disks set for quick removal (Windows' default), everything written is on the disk within
  about a second. This makes writing to them slower. Other disks aren't affected.
* RAID copes with failing disks. Unreadable sectors are repaired from the other copies or the parity.
  A disk that was away and missed commits is no longer mixed with the others.
* Scrub repairs unreadable sectors at all RAID levels. Files can be written while a balance runs.
* Send and receive keep renamed and replaced files, hard links, clones, times and modes.
* Access rights, renames, sharing, oplocks, file times and streams follow NTFS more closely. Some
  details still differ.
* Running out of memory in the middle of an operation is handled.
* A [`btrfs` command](#commands) is used like the one on Linux.

## Features

* Drive letters for Btrfs partitions and for disks without partitions
* RAID0, RAID1 (with two, three or four copies), RAID10, RAID5, RAID6 and DUP
* Degraded mounts, adding, removing and resizing devices, balance and scrub
* Subvolumes, snapshots, send and receive and reflink copies
* ACLs (`security.NTACL`), alternate data streams (`user.*` attributes) and extended attributes
* Hard links, symlinks and other reparse points, sparse files, preallocation, oplocks, case-sensitive
  folders and WSL's Linux metadata
* zlib, LZO and Zstd compression for a volume or with the `btrfs.compression` property
* CRC32C, xxHash, SHA-256 and BLAKE2 checksums
* Free space cache, free space tree, block group tree, metadata UUID, mixed block groups, no-holes and
  skinny metadata
* TRIM
* The [`btrfs` command](#commands)
* Formatting from the command line with `mkbtrfs` or Windows' own `format /fs:btrfs`. Explorer can't
  format a volume as Btrfs.
* Explorer menus for subvolumes, snapshots, send, receive and reflink copies as well as property pages
  for files and volumes

## Limitations

* While hibernation is on (Windows' default on most machines), volumes are mounted read-only. Linux
  can change a volume while Windows is off and Windows must not go on with what it remembered. Turn
  off hibernation and Fast Startup with `powercfg /h off`, then restart or run
  `fsutil volume dismount X:`.
* If you turn hibernation on later, volumes are dismounted before Windows sleeps, hibernates or shuts
  down. They come back read-only.
* Volumes on USB and other removable disks aren't mounted unless you allow them with
  `--allow-removable` when installing. If such a disk is pulled out, what isn't written yet is lost.
* A log that Linux left after a crash is taken in if it has changes of files' data or plain new files.
  With anything else in it, the volume is mounted read-only without the last changes that programs had
  saved with `fsync`. Mount it in Linux once and it mounts read-write again.
* If a commit fails because the disk refuses writes or Windows is out of memory, the volume is
  read-only until it is mounted again.
* Locking or dismounting a volume can fail while files are open, for example while an antivirus scans
  them.
* Quotas aren't supported and their counts aren't updated.
* Volumes with zones, simple quotas, the RAID stripe tree or the second version of the extent tree
  aren't mounted. Volumes with an unknown read-only compatible feature are mounted read-only.
* Files with fs-verity are read-only and aren't verified.
* Defragmentation and Windows transactions (TxF) aren't supported. There are no object IDs, no short
  names (8.3), no change journal and no EFS.
* RAID on USB disks and other removable ones also needs partitions of a Linux type. With a Windows
  type such as basic data the volume isn't mounted.
* Volumes on LVM aren't found. Linux' software RAID (md) isn't supported. If its metadata is at the end
  of the disk (versions 0.90 and 1.0), each half of a mirror looks like a volume of its own. Don't use
  it in Windows because writing to one half makes the two differ.
* Windows uses the ACLs and doesn't enforce Linux' permissions.
* File names have to be UTF-8 (Linux' default).
* Replacing or uninstalling `btrfs.sys` takes a restart because Windows doesn't unload file system
  drivers.

## Building

```bash
sudo apt-get install -y clang lld libclang-rt-dev cmake ninja-build gcc-mingw-w64-x86-64 \
  g++-mingw-w64-x86-64 osslsigncode openssl

git submodule update --init

make
```

`clang` targeting MinGW-w64 builds the driver (for SEH support in kernel mode) and GCC its tools. The
test-signed files are written to `dist`.

## Installing

Copy the contents of `dist` into one folder on the Windows machine (for example `C:\winbtrfs`).

1. Back up the disks you want to use. To try the driver without writing anything, set `Readonly` to 1
   after installing (see [Configuration](#configuration)) and restart.
2. If BitLocker protects the system drive, suspend it with `manage-bde -protectors -disable C:`.
   Otherwise changing the boot configuration can trigger BitLocker recovery.
3. Turn off Secure Boot in the firmware settings. Windows doesn't allow test signing while it is on.
4. Turn off hibernation and Fast Startup with `powercfg /h off`.
5. If Microsoft Defender quarantines the driver, exclude it (PowerShell):
   `Add-MpPreference -ExclusionPath C:\opt\bin,C:\Windows\System32\drivers\btrfs.sys`
6. If Mark Harmstone's WinBtrfs is installed, uninstall it and restart.
7. Run `install.bat`. It asks for administrator rights if it needs them.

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

   This installs the driver, the Explorer extension and `mkbtrfs` and maps your Windows account and
   Administrators to the Linux user. The `btrfs` command and `uninstall-winbtrfs.bat` go to
   `C:\opt\bin`, which is added to the system `PATH`. The installer lets only administrators change
   that folder and stops if it finds a file there that an administrator didn't put there.

   The driver is signed with a certificate made on your machine. Its private key is deleted right away.
8. Restart Windows. `sc query btrfs` then shows the driver as `RUNNING` and Btrfs partitions get drive
   letters.

For Btrfs inside a LUKS container, install [WinLUKS](https://github.com/pinting/winluks) as well and
open the container with it. WinBtrfsFork then mounts the decrypted volume.

To uninstall, run `C:\opt\bin\uninstall-winbtrfs.bat` and restart. Once no test-signed driver is
installed, turn test signing off with `bcdedit /set testsigning off`.

## Configuration

The settings are DWORDs in `HKLM\SYSTEM\CurrentControlSet\Services\btrfs`. Restart Windows after
changing them. To change a setting for a single volume, use the subkey named after its UUID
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

Two subkeys map Windows accounts to Linux ones: `Mappings` holds user IDs and `GroupMappings` holds
group IDs. Their values are DWORDs named after the account's SID (`whoami /user` and `whoami /groups`
print them). `install.bat` fills in yours. Programs that run as administrator create files as
Administrators (`S-1-5-32-544`).

To use Linux' permissions in WSL, put this in `/etc/wsl.conf` there and restart:

```
[automount]
enabled = true
options = "metadata"
```

## Commands

`btrfs` works as on Linux. Open a new prompt after installing. Most commands need an elevated one.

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

`mkbtrfs` creates an empty Btrfs volume. `install.bat` installs it. Run it from an elevated prompt:

```
mkbtrfs <device> [label] [options]
```

| Argument | Meaning |
|---|---|
| `<device>` | A drive (`E:`), partition M of disk N (`\Device\HarddiskN\PartitionM`) or a disk without partitions (`\Device\HarddiskN\Partition0`) |
| `label` | Name of the volume, up to 255 bytes in UTF-8, without `/` and `\`. Put it in quotes if it has spaces |
| `/csum:NAME` | Checksums: `crc32c` (default), `xxhash`, `sha256` or `blake2` |
| `/sectorsize:N` | Sector size in bytes (default: 4096) |
| `/nodesize:N` | Size of the metadata blocks in bytes (default: 16384) |
| `/blockgrouptree` | Makes large volumes mount faster. Linux needs a kernel from 6.1 on |
| `/mixed` | Keeps data and metadata together, for very small volumes |
| `/yes` | Formats without asking first, for scripts |

```
C:\> mkbtrfs E: Games
E:, 931.5 GiB, holds the NTFS volume "Old".
EVERYTHING ON IT WILL BE LOST. Type YES to go on: YES
Completed successfully.
```

* It shows what is on the device and only starts after `YES` in capital letters. With anything else
  nothing is changed. Without a console to ask on, it refuses unless you add `/yes`.
* It says so before asking if files on the volume are open. After `YES` it dismounts the volume anyway
  and the programs lose them.
* It refuses a mounted Btrfs volume that has several devices. If you give a partition or disk by its
  number, it also refuses if a mounted Btrfs volume is on it. Use the drive letter in this case.
* On an SSD the whole partition is TRIMmed first.
* It creates volumes with one device. Add more with `btrfs device add` and convert them to RAID with
  `btrfs balance start -dconvert=raid1 -mconvert=raid1 E:\`.
* To format the inside of a LUKS container, give the drive letter of the open container.
  [WinLUKS](https://github.com/pinting/winluks#creating-containers) creates both in one go with
  `winluks format --fs btrfs`.
* Windows' own `format E: /fs:btrfs /q` works as well and asks first.

`mkbtrfs` without arguments lists the options for turning single features on and off. Exit codes: 0
success, 1 error or nothing was formatted.

Explorer's Format menu doesn't offer Btrfs.

## Troubleshooting

* To give a volume a drive letter or change it, open the Btrfs tab of its Properties in Explorer. Disk
  Management doesn't show Btrfs volumes.
* If nothing appears at all, other software for Linux file systems (Paragon's for example) may have
  turned off automatic mounting. Uninstall it and run `automount enable` in `diskpart`.
* To get a log from the driver, install a build made with `make BUILD_TYPE=Debug`. In the registry key
  above, set `DebugLogLevel` to 1 (errors), 2 (warnings) or 3 (everything). Then set the string
  `LogFile` to a file on another volume (`\??\C:\btrfs.log`) or `LogDevice` to a serial port
  (`\Device\Serial0`).

## Licence

LGPL-3.0-or-later like the original, see [LICENSE](LICENSE). It also holds the licences of the code
included. No code was taken from Linux or other GPL sources.
