# wslservice.exe

WslService is a session 0 service, running as SYSTEM. Its job is to manage WSL sessions, communicate with the WSL2 virtual machine and configure WSL distributions. 

## COM Interface

Clients can connect to WslService via its COM interface, ILxssUserSession. Its definition can be found in `src/windows/service/inc/wslservice.idl`.

When a COM client calls [CoCreateInstance()](https://learn.microsoft.com/windows/win32/api/combaseapi/nf-combaseapi-cocreateinstance) on this interface, the service receives the requests via `LxssUserSessionFactory` (see `src/windows/service/exe/LxssUserSessionFactory.cpp`) and returns an instance of `LxssUserSession` (see `src/windows/service/exe/LxssUserSession.cpp`) per Windows user (calling CoCreateInstance() multiple times from the same Windows user accounts returns the same instance).

The client can then use its `ILxssUserSession` instance to call methods into the service, such as:

- `CreateInstance()`: Launch a WSL distribution
- `CreateLxProcess()`: Launch a process inside a distribution
- `RegisterDistribution()`: Register a new WSL distribution
- `Shutdown()`: Terminate all WSL distributions

## WSL2 Virtual machine

WslService manages the WSL2 Virtual Machine. The virtual machine management logic can be found in `src/windows/service/exe/WslCoreVm.cpp`. 

Once booted, WslService maintains an [hvsocket](https://learn.microsoft.com/virtualization/hyper-v-on-windows/user-guide/make-integration-service) with the Virtual Machine which it uses to send various commands to Linux processes (see [mini_init](mini_init.md) for more details). 

## WSL2 Distributions 

Once the virtual machine is running, WSL distributions can be started by calling `WslCoreVm::CreateInstance`. Each running distribution is represented by a `WslCoreInstance` (see `src/windows/service/exe/WslCoreInstance.cpp`).

Each `WslCoreInstance` maintains an hvsocket connection to [init](init.md) which allows WslService to perform various tasks such as:

- Launching processes inside the distribution
- Be notified when the distribution exits
- Mount drvfs shares (/mnt/*)
- Stop the distribution

## Linux security audit events

In Event Viewer, open **Applications and Services Logs > Microsoft > Windows > WSL > SecurityAudit**.

WslService publishes WSL 2 and WSLC guest events to `Microsoft-Windows-WSL/SecurityAudit`, not to the Windows `Security` log. The MSI registers the `Microsoft-Windows-WSL-SecurityAudit` provider and a separate 64 MiB circular log. Configure log retention and forwarding for this channel independently. Administrators and Event Log Readers can query it with:

```powershell
Get-WinEvent -LogName 'Microsoft-Windows-WSL/SecurityAudit' -MaxEvents 10
```

At VM startup, WSL applies the `[general]` `securityAudit` setting in `.wslconfig` and the `AllowSecurityAuditUserSetting` computer policy. Windows audit subcategories select the events to collect. For example, **Process Creation** success auditing enables Linux process creation (62013) and execution (62012). **Application Generated** is not required. Command-line collection and mount/namespace auditing retain their own policy controls.

These are guest observations, not Windows process creation events (4688). Consumers should filter by provider and event ID and parse the versioned JSON in `EventData/Details` rather than the localized display text. `VmPid` is a guest PID; `WslcVmId` is empty for WSL 2 distributions.