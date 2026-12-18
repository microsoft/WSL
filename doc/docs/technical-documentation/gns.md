# GNS

`gns` is a process created by `mini_init`. Its job is to configure networking within the WSL2 virtual machine. 

## Networking configuration 

Networking settings are shared by all WSL2 distributions. While WSL2 is running, `gns` maintains an hvsocket channel to [wslservice.exe](wslservice.exe.md), which is used to send various networking related configurations such as:

- Interface IP configuration
- Routing table entries
- DNS configuration
- MTU size configuration

When DNS tunneling is enabled, `gns` is also responsible for replying to DNS requests.

## WSLC container networking

WSLC's session VM receives its interface MTU through GNS, based on the minimum MTU of connected host interfaces. GNS writes Docker's default bridge MTU to `/etc/docker/daemon.json` to match `eth0` after applying the host-derived interface MTU (which Docker reads when it starts) and, if `docker0` already exists, updates `docker0` and its attached bridge port MTUs dynamically via netlink when `eth0`'s MTU changes.

See `src/linux/init/GnsEngine.cpp` and `src/windows/common/GnsChannel.cpp`
