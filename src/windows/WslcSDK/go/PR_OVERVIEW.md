# Go SDK PR overview and remaining work

## Pull request

[microsoft/WSL#42543 - Add Go projection for the WSL Containers SDK](https://github.com/microsoft/WSL/pull/42543)

This PR provides a Go interface to the existing WSL Containers SDK. It delivers
the source projection, not the proposed single-`go get` experience that also
supplies the native SDK DLL. Merging this PR does not publish a Go module release.

## What the PR contains

All changes are contained under `src\windows\WslcSDK\go`.

| Area | Included |
|---|---|
| Standalone Go module | Windows amd64 and ARM64 support, Go 1.23 or later, standard-library dependencies only, and no cgo requirement. |
| Public API projection | Sessions, containers, processes, image operations, registry authentication, networks, VHD volumes, crash subscriptions, SDK version, prerequisites, and explicit installation. |
| Native interop | Calls to the exported `wslcsdk.dll` C API, COM initialization, native data marshalling, error conversion, and callback bridges. |
| Resource ownership | Explicit, idempotent `Close` methods, protection against concurrent release during native calls, and callback lifetime management. |
| DLL loading | Loading beside the executable or from an explicit absolute path, with restricted DLL dependency search. |
| Tests | ABI layout and public-header coverage, marshalling, callback handling, error memory ownership, and resource lifetimes; optional read-only checks against a real SDK DLL. |
| Example | A sample that creates a session, pulls Alpine, runs a container, and performs lifecycle cleanup. |
| Documentation | Usage, deployment, ownership rules, validation commands, release guidance, and the detailed SDK-team distribution handoff. |

The call path is:

```text
Go application
  -> Go projection compiled into the application
  -> wslcsdk.dll exported C API
  -> stable IWSLCCompat* SDK-facing COM interfaces
  -> installed WSL service
```

The PR does not change the core WSL service/runtime, native SDK implementation
or ABI, COM interfaces, CMake build, NuGet package, or release pipelines.

## What consumers can use today

The implemented workflow requires the Go source and a separately obtained,
architecture-matching native SDK DLL:

1. Use a local module checkout until a Go release is published.
2. Obtain `wslcsdk.dll` from the `Microsoft.WSL.Containers` NuGet package.
3. Deploy the DLL beside the application, or pass its absolute path to
   `wslc.Open`.

The module contains source, not a precompiled Go library or a bundled DLL.
The application must run on Windows with the required WSL runtime and Windows
features. Loading the SDK does not download DLLs or install WSL automatically.

## Remaining work

### External decisions and setup

These require SDK owners, release engineering, and repository administrators.
They are not provisioned by this PR.

| Deliverable | Suggested owner |
|---|---|
| Approve official Go SDK support, DLL redistribution, licenses, and notices. | SDK owners and compliance reviewers |
| Select and provision a public native-assets repository and permanent Go module path; assign maintainers. | SDK owners and organization administrators |
| Approve a publishing identity, permissions, release gates, and wrapper-tag publication in `microsoft/WSL`. | Release engineering and repository administrators |
| Provide access to final signed x64 and ARM64 SDK DLLs and their build provenance, matching the corresponding NuGet release. | WSL release owners |
| Define runtime compatibility, release ownership, servicing policy, and Windows x64/ARM64 validation environments. | SDK and test/release owners |

### Engineering and release work

External setup alone does not complete the one-command workflow.

| Work item | Expected location |
|---|---|
| Generate a native-assets module containing signed architecture-specific DLLs, embedding code, hashes, version metadata, licenses, and provenance. | New generator under `tools\devops\` and the approved public assets repository |
| Publish an immutable assets-module version and verify public Go proxy/checksum resolution. | Approved release pipeline and assets repository |
| Import and pin that assets version. | Go wrapper `go.mod` and generated `go.sum` |
| Make `wslc.Open("")` verify/extract and load the bundled DLL; retain the explicit absolute-path override. | `native_windows.go` and a new cache helper in the Go module |
| Handle integrity failures, permissions, reparse points, atomic extraction, concurrent startup, and DLLs locked by running applications. | Cache implementation and focused Go tests |
| Validate clean consumer acquisition, offline startup, enterprise overrides, and native execution on Windows x64 and ARM64. | Go tests, consumer fixtures, and CI environments |
| Update usage/examples and wire signed-artifact packaging, dependency updates, and publication into the approved release process. | Go README/example and `.pipelines\` |
| Publish the wrapper release after its assets dependency is available. | A module-prefixed tag such as `src/windows/WslcSDK/go/v0.1.0` |

The intended end state is:

```text
go get <released Go wrapper>
  -> obtains the wrapper and its pinned native-assets dependency
go build
  -> embeds the target architecture's SDK DLL in the application
wslc.Open("")
  -> verifies/extracts and loads the bundled DLL, without a runtime download
```

This design removes separate NuGet acquisition for Go consumers. It does not
remove installed WSL prerequisites. Applications must rebuild and redistribute
to receive a newer embedded SDK DLL. No core WSL or public ABI changes are
required by this design.

## Validation and release boundary

Before PR creation, Go unit tests, strict pointer checks, `go vet`, minimum-Go
tests, ARM64 cross-compilation, and native C ABI compile probes for both
architectures passed. Exact commands and results are recorded in the PR body.

Full core WSL/TAEF tests, live container end-to-end execution, and native ARM64
execution were not run for this PR. Cross-compilation is not ARM64 runtime
validation. Bundled-DLL acquisition, cache behavior, and public releases cannot
be considered validated until the remaining implementation and release gates
are completed.

## Detailed handoff

See [DISTRIBUTION_HANDOFF.md](DISTRIBUTION_HANDOFF.md) for the ownership worksheet,
external setup sequence, extraction requirements, compatibility policy, and
release acceptance checklist. See [README.md](README.md) for the currently
implemented API and consumer workflow.
