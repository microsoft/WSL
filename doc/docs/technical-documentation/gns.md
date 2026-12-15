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

WSLC's session VM receives its interface MTU through GNS, based on the minimum MTU of connected host interfaces. During session initialization, if `/etc/docker/daemon.json` does not already exist, WSLC generates it with Docker's default bridge MTU set to 1280 to address oversized packets in configurations where the guest interface MTU is 1280. This fixed Docker setting does not track subsequent guest MTU changes. The configuration is generated in `src/linux/init/WSLCInit.cpp`.

See `src/linux/init/GnsEngine.cpp` and `src/windows/service/exe/GnsChannel.cpp`
