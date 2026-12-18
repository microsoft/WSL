# Accessing Windows drives from Linux

WSL offers mountpoints to access Windows drives from Linux. These mountpoints are mounted under `/mnt` by default, and point to the root of Windows drives.

## Elevated vs non-elevated mountpoints 

Within a distribution, WSL separates between Linux processes that have been created from an elevated (as in administrator level) and from a non-elevated (user level) context. 

This is done by having two separate [mount namespaces](https://man7.org/linux/man-pages/man7/mount_namespaces.7.html) within the distribution. One of them offers an elevated access to Windows drives, and the other offers a non-elevated access to Windows drives.

When a Linux process is created, [wslservice.exe](wslservice.exe.md) determines its elevation status, and then tells [init](init.md) to create the process in the appropriate mount namespace.

## Mounting a Windows drive

*Note: This section only applies to WSL2 distributions. *

When a [session leader](session-leader.md) is created, [wslservice.exe](wslservice.exe.md) starts a [plan9](https://9fans.github.io/plan9port/man/man9/intro.html) file server. This file server can be connected to from the WSL2 virtual machine to mount Windows drives. 

When the WSL distribution is created, [wslservice.exe](wslservice.exe.md) uses the `LX_INIT_CONFIGURATION_INFORMATION` message to indicate whether the process that created the distribution is elevated or not. Based on this, [init](init.md) will mount either the elevated, or un-elevated version of the plan9 server.

Later when the first command is created in the namespace that hasn't been mounted yet, (either elevated, or non-elevated), [wslservice.exe](wslservice.exe.md) sends a `LxInitMessageRemountDrvfs` to [init](init.md), which tells `init` to mount the other namespace. 

See: `src/windows/service/exe/WslCoreInstance.cpp` and `src/linux/drvfs.cpp`. 

## Mounting a drive from Linux 

As long as the Windows plan9 server is running, drives can be mounted simply by calling [mount](https://linux.die.net/man/8/mount). For instance mounting the C: drive manually can be done via: 

```
mount -t drvfs C: /tmp/my-mount-point
```

Internally, this is handled by `/usr/sbin/mount.drvfs`, which is a symlink to `/init`. When `/init` starts, it looks at `argv[0]` to determine which entrypoint to run. If `argv[0]` is `mount.drvfs`, then `/init` runs the `mount.drvfs` entrypoint (see `MountDrvfsEntry()` in `src/linux/init/drvfs.cpp`).

Depending on the distribution configuration, `mount.drvfs` will either mount the drive as `drvfs` (WSL1), or `plan9`, `virtio-plan9` or `virtiofs` (WSL), depending on [.wslconfig](https://learn.microsoft.com/windows/wsl/wsl-config).

## Kernel virtio-fs

Set `kernelVirtioFs=true` under `[wsl2]` in `.wslconfig` to select the kernel
backend. This requires the matching Windows driver and emulator, and a WSL
build configured with `WSL_VIRTIOFS_CONTRACT_DIR` pointing to the directory
containing `VirtioFsHostBackendIoctl.h`.

At VM startup, WSL uses the DMA pool that the guest's Hyper-V PCI driver
reports through `swiotlb_base` and `swiotlb_size`. The kernel backend shares
one mapping of that pool across drives. Virtqueue rings are mapped separately.
If the guest reports no usable pool, WSL warns and selects user-mode VirtioFS
for this VM before mounting drives. It does not map all guest RAM.

WSL opens each eligible local NTFS or ReFS drive root under the selected
normal or elevated Windows user's token and provisions a separate share.
The backend checks the VM account before binding that authorization to
the device. Automount uses the usual `/mnt/<drive>` paths.

ReFS requires a Windows backend with ReFS support, persistent ACLs and
open-by-ID support on the volume. Writable shares also require POSIX
unlink and rename. The backend rejects unsupported `metadata` or `case=dir`
options on ReFS. No separate ReFS setting or guest image is required.

WSL can reclaim a share after its last mount closes, once no other mount
is in progress. A drive with an active mount keeps its share.

The mount passes driver options such as `metadata`, ownership and permission
masks, and `ro`. Buffered writes,
shared mappings, and directory enumeration execute against Windows backing
handles. Cached lookups do not block non-empty directory renames; Windows can
still refuse a move while a descendant is held open by name. An attach or
mount failure does not fall back to 9P.

Set `backend=9p` under `[automount]` in a distribution's `/etc/wsl.conf` to select stock 9P
for that distribution.

For the kernel backend, `[automount]` also accepts
`virtiofsMetadataTtlMs` (0-1000) and `virtiofsReadAheadKb` (0-2048).
The metadata timeout defaults to zero. A nonzero timeout allows Linux to cache
regular-file attributes and absent names for that long; metadata and a
re-read on an existing open may lag a Windows edit. Windows still checks
access on backing opens. The default read-ahead window is 1024 KiB. An
explicit zero leaves the backing device's current read-ahead setting
untouched.

### Pending guest-kernel parity: case-only rename

On case-insensitive directories, a rename such as `report.txt` to `Report.txt` can
return success without changing the NTFS spelling. Both names resolve to the same
inode, so the Linux VFS can complete the rename without sending a FUSE request.
Supporting this operation while preserving one inode per file requires a shared
Linux FUSE/VFS change. This is separate from the Windows backend and WSL attach work.