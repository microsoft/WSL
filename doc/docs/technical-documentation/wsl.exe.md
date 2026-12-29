# wsl.exe

wsl.exe is the main command line entrypoint for WSL. Its job is to:

- Parse the command line arguments (See `src/windows/common/WslClient.cpp`)
- Call [wslservice.exe](wslservice.exe.md) via COM to launch WSL (see `src/windows/common/svccomm.cpp`)
- Relay stdin / stdout / stderr from and to the linux process

## Repairing mirrored networking

An elevated `wsl.exe --repair-network` previews the number of temporary mirrored networks on the **host**, not just those used by the current distribution. It does not diagnose the cause of a connectivity failure or change any networks.

If restarting WSL alone has not helped, save work, quit Docker Desktop and other compute workloads, then run `wsl.exe --shutdown`. Keep workloads stopped while running `wsl.exe --repair-network --apply` from an elevated Windows terminal. The next mirrored launch requests the networks again; test both outbound connectivity and a known Windows loopback listener after the interfaces come up.

The command uses HCN directly. It only considers nonpersistent flow-steering networks with a matching FSE name, type, interface constraint and supported flags. It does not stop virtual machines, detach endpoints, reset NAT or change firewall settings. An existing compute system or an endpoint on a target blocks removal. The operation is not atomic: a workload starting concurrently or a failure during deletion can leave a partially completed reset. Inspect the remaining networks with the preview before retrying.

