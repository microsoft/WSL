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

WSLC's session VM receives its interface MTU through GNS, based on the minimum MTU of connected host interfaces and the guest adapter's maximum. During startup, GNS writes that effective MTU to `/etc/docker/daemon.json` before Docker starts, so Docker's default bridge uses the same MTU as `eth0`. On later `eth0` MTU changes, GNS also updates the live `docker0` bridge and its attached ports. Docker does not reload its network defaults from `daemon.json` during this update, and container-side interfaces are not reconfigured; a new session is needed to apply the new MTU consistently to all containers.

See `src/linux/init/GnsEngine.cpp` and `src/windows/common/GnsChannel.cpp`
