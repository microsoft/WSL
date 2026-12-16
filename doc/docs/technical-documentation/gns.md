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

WSLC's session VM receives its interface MTU through GNS, based on the minimum MTU of connected host interfaces. During session initialization, if `/etc/docker/daemon.json` does not already exist, WSLC reads the current MTU from `/sys/class/net/eth0/mtu` and uses it for Docker's default bridge MTU. This aligns the bridge with the guest interface and avoids assuming a fixed MTU. Docker reads this value when it starts; subsequent guest MTU changes do not automatically update the daemon configuration. The configuration is generated in `src/linux/init/WSLCInit.cpp`.

See `src/linux/init/GnsEngine.cpp` and `src/windows/service/exe/GnsChannel.cpp`
