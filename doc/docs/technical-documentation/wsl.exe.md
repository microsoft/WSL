# wsl.exe

wsl.exe is the main command line entrypoint for WSL. Its job is to:

- Parse the command line arguments (See `src/windows/common/WslClient.cpp`)
- Call [wslservice.exe](wslservice.exe.md) via COM to launch WSL (see `src/windows/common/svccomm.cpp`)
- Relay stdin / stdout / stderr from and to the linux process

## Repairing mirrored networking

An elevated `wsl.exe --repair-network` counts matching temporary mirrored networks on the **host**, not just those used by the current distribution. The preview does not change any networks or diagnose a connectivity failure.

If restarting WSL alone has not helped, save work, quit Docker Desktop and stop other compute workloads, including programs that restart them. Run `wsl.exe --shutdown`. From an elevated Windows terminal, use `wsl.exe --repair-network --apply --allow-disruption` only during a maintenance window. Both options are required. The next mirrored launch requests the networks again. Test outbound connectivity and a known Windows loopback listener after the interfaces come up.

WslService admits the reset only when no WSL workloads are registered. It holds an exclusive activity token from before enumeration through the last removal, so a competing WSL start or reset fails with a busy error. The service checks the caller's administrator rights and runs the network operations as that caller. There is no client-side deletion fallback.

The reset selects only nonpersistent flow-steering networks with a matching FSE name, mirrored type, interface constraint and recognized flags. It stops if it detects an active compute system, an attached endpoint on a target or a changed target. It does not stop workloads, change firewall settings or reset NAT.

**This is not an atomic idle-only operation.** Independent HCN clients do not participate in the WSL admission check. A client attaching during removal could lose connectivity even if deletion fails, because HNS can send a pre-delete notification. The acknowledgement does not override any busy checks. After an interruption, preview the remaining networks before retrying.
