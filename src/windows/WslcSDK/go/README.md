# WSL Containers SDK for Go

A Windows amd64/arm64 projection of the public `wslcsdk.h` C API. This is a
self-contained Go module; it does not change the WSL service, runtime, native
SDK ABI, CMake build, or existing NuGet package.

Requires Go 1.23 or later and the WSL runtime prerequisites required by the
native SDK. No cgo, C compiler, WinRT projection, or COM registration is needed.
Applications using it must run on Windows.

Automatic bundled-DLL distribution through a single `go get` is not implemented.
The [plain-text public release guide](PUBLIC_RELEASE_GUIDE.txt) explains the
remaining work step by step for an engineer taking over the release.
See the [PR overview and remaining work](PR_OVERVIEW.md) for a summary of the
change and what remains before release.
See the [SDK team distribution handoff](DISTRIBUTION_HANDOFF.md) for the proposed
design, external setup, remaining engineering, and release acceptance criteria.

## Consume and distribute

The module path is:

```text
github.com/microsoft/WSL/src/windows/WslcSDK/go
```

Until a release containing this module is published, use a local checkout:

```powershell
go mod edit -require=github.com/microsoft/WSL/src/windows/WslcSDK/go@v0.0.0
go mod edit -replace=github.com/microsoft/WSL/src/windows/WslcSDK/go=C:\source\WSL\src\windows\WslcSDK\go
```

Go imports use the standard slash-separated module path:

```go
import wslc "github.com/microsoft/WSL/src/windows/WslcSDK/go"
```

The Go module contains **source only**, not the native SDK binary. Obtain the
`Microsoft.WSL.Containers` NuGet package, and copy the matching SDK DLL into the
application's distribution:

| Go architecture | NuGet package path |
|---|---|
| `amd64` | `runtimes\win-x64\native\wslcsdk.dll` |
| `arm64` | `runtimes\win-arm64\native\wslcsdk.dll` |

Use the native DLL, not the C# `wslcsdkcs.dll`. Match its architecture to the Go
executable, including when running an amd64 executable on an ARM64 machine.
Honor the native package's license and redistribution notices. The user's
machine must separately have the WSL runtime and required Windows features
installed. `SDK.MissingComponents` checks prerequisites; installation is only
performed by an explicit `SDK.Install` call.

```go
sdk, err := wslc.Open("") // wslcsdk.dll beside the executable
// Alternatively: wslc.Open(`C:\MyApp\native\wslcsdk.dll`)
```

Relative DLL paths are rejected. The loader does not search the current
working directory or `PATH`; native dependencies are searched only beside the
DLL and in System32. It never downloads DLLs or installs WSL automatically.
Keep the application and DLL directory protected against untrusted writes.

The SDK DLL and its COM multithreaded apartment remain loaded for the process
lifetime. There is intentionally no `SDK.Close`; sessions and their child
resources have explicit `Close` methods. Native exports are resolved on demand.
Using a function absent from an older SDK DLL returns an error rather than
panicking; native HRESULTs report runtime feature incompatibilities separately.

## Example

From this module directory, with a matching SDK DLL and a dedicated storage
directory:

```powershell
go run .\examples\hello -dll C:\SDK\wslcsdk.dll -storage C:\WslcData\go-hello
```

This example **creates a session, pulls Alpine, and runs a container**. It does
not install components or change the default WSL distribution. It deletes the
container, terminates the session, and closes its handles on exit; the dedicated
storage directory and cached images may remain. Do not share the storage
directory with another application/session. Its five-minute context bounds
waiting and requests cancellation through image progress, but native calls
without a cancellation API can continue until their native timeout expires.

To build a distributable executable and place `wslcsdk.dll` next to it:

```powershell
$env:CGO_ENABLED = "0"
go build -o .\hello.exe .\examples\hello
```

## Ownership and concurrency

- Close processes, containers and crash dump subscriptions before their session.
  `Close` releases the client handle; use `Delete`, `Stop`, or `Terminate` for
  lifecycle operations. Close is idempotent and preserves ownership on failure
  so that it can be retried. There are no resource finalizers.
- Handles are protected against concurrent `Close` while a native call is in
  progress. Settings are marshalled for each creation call; all borrowed strings,
  arrays, opaque buffers and their referents are pinned until creation returns.
  Do not mutate settings or their slices concurrently with a call.
- Calls initialize COM on their OS thread and may be made from ordinary Go
  goroutines. Calling from an STA-initialized thread returns a COM error.
- Callbacks run synchronously on native threads. They must return promptly and
  must not invoke SDK methods, including `Close`, or wait for work that does.
  Send work to another goroutine instead. Do not panic in a callback. Output
  and progress data are copied before user code is called.
- Registering any process callback consumes the native output handles.
  `ProcessCallbacks.OnExit` means output has drained; `Process.Wait` and
  `ExitEvent` signal process exit only. `Close` may cancel outstanding callbacks,
  so it must not be used as a substitute for waiting for `OnExit`.
- Init process callbacks require `ContainerStartAttach`. Deferred callbacks
  additionally require `ActivateIOCallbacks`. Register init callbacks before
  starting the container.
- `IOHandle` returns an owned `*os.File`. `ExitEvent` and `TerminationEvent`
  return owned `syscall.Handle` values. Close these independently. Image import
  and load methods borrow their input handle only until the method returns.
- `Wait` context cancellation stops waiting; it does not kill a process or
  terminate a session. Image progress callbacks can cancel by returning an
  error, including `ctx.Err()`. Other operations expose native timeouts rather
  than pretending to support context cancellation.

## API mapping

All public functions in the current C header are represented. Opaque native
settings initializers/setters are folded into Go settings structs; initialization
and setters run when the corresponding resource is created.

| C API area | Go surface |
|---|---|
| Session init/settings/create, including creation flags | `SDK.CreateSession(SessionSettings)` |
| Session release, termination/event/reason | `Session.Close`, `Terminate`, `TerminationEvent`, `TerminationReason`, `Wait` |
| Crash dump registration/release | `Session.SubscribeCrashDumps`, `CrashDumpSubscription.Close` |
| Container init/settings/create/open | `Session.CreateContainer(ContainerSettings)`, `OpenContainer` |
| Container start/stop/delete/release | `Container.Start`, `Stop`, `Delete`, `Close` |
| ID, inspect, state and init process | `Container.ID`, `Inspect`, `State`, `InitProcess` |
| Init process callbacks and activation | `Container.SetInitProcessCallbacks`, `ActivateIOCallbacks` |
| Container network attachment | `Container.ConnectNetwork`, `DisconnectNetwork` |
| Process init/settings/create | `Container.CreateProcess(ProcessSettings)` |
| Process PID, state, exit code/event, signal, IO, release | `Process.PID`, `State`, `ExitCode`, `ExitEvent`, `Signal`, `IOHandle`, `Close`, `Wait` |
| Images | `Session.PullImage`, `PushImage`, `TagImage`, `DeleteImage`, `ListImages` |
| Handle-based and file-based import/load | `Session.ImportImage`, `ImportImageFromFile`, `LoadImage`, `LoadImageFromFile` |
| Registry authentication | `Session.Authenticate` |
| Networks | `Session.ListNetworks`, `CreateNetwork`, `DeleteNetwork` |
| Named VHD volumes | `Session.CreateVHDVolume`, `DeleteVHDVolume` |
| Prerequisites, version, installation | `SDK.MissingComponents`, `Version`, `Install` |

Optional network addresses/prefixes use invalid `netip.Addr`/`netip.Prefix`
values for "unspecified". A `/0` prefix is rejected because the C API reserves
prefix length zero for no subnet. Network address bytes use network byte order.
The SDK/runtime decides which flags, protocols and settings it supports.

Native failures return `*wslc.Error` with `Operation`, `Code` and, when provided,
the localized native message. For example:

```go
if errors.Is(err, wslc.ErrContainerNotFound) {
    // Handle a missing container.
}
```

Image callback cancellation preserves both the callback's Go error and the
native HRESULT through `errors.Join`. Registry authentication tokens are
sensitive and must not be logged.

## Validate

From this directory on Windows:

```powershell
go test ./...
go vet ./...
go test -gcflags=all=-d=checkptr=2 ./...
```

These tests do not create sessions, change WSL configuration or install
components. They cover ABI layouts, public C API coverage, native callback
trampolines, marshalling, error memory ownership and resource lifetimes.

Optional read-only checks against a real matching SDK DLL:

```powershell
$env:WSLC_SDK_DLL = "C:\SDK\wslcsdk.dll"
go test -run TestNativeSDKSettings -v .
```

Cross-compile the package and sample for Windows ARM64 without a C compiler:

```powershell
$env:GOOS = "windows"
$env:GOARCH = "arm64"
$env:CGO_ENABLED = "0"
go build ./...
```

ARM64 binaries must be executed and tested on an ARM64 Windows machine.

For native SDK maintainers with a Visual Studio x64 or ARM64 developer shell,
an optional compile-only probe checks the Go ABI expectations against the
actual public C header:

```powershell
cl /nologo /std:c11 /c /I.. .\testdata\abi.c /Fo"$env:TEMP\wslc-go-abi.obj"
```

This probe is not part of the Go build and is not required by consumers.

## Release

This module uses its own semantic version, independent of WSL/NuGet versions.
Release a commit containing this directory with a module-prefixed Git tag,
for example **`src/windows/WslcSDK/go/v0.1.0`**. After that tag is published,
consumers can use:

```powershell
go get github.com/microsoft/WSL/src/windows/WslcSDK/go@v0.1.0
```

That command is an example of a future release, not a claim that the tag already
exists. Pin the Go module version and native NuGet version in the application's
dependency management. Publish source/module tags through the Go module
ecosystem; continue distributing the architecture-specific native SDK through
the existing NuGet package. No native release or package changes are needed for
the Go source module itself.
