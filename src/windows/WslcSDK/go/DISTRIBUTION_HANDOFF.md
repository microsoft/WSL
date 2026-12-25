# Go SDK distribution handoff

## Purpose and current status

This document hands off the decisions, external setup, and engineering needed
to offer the WSL Containers SDK through a single `go get`, including the native
SDK DLL. It is a proposal and execution checklist, not a declaration that these
services, permissions, packages, or releases already exist.

The current change provides a Windows amd64/arm64 Go source projection of the
public C API, explicit resource ownership, callback marshalling, tests, and an
example. It does **not** implement bundled DLL distribution:

| Area | Current behavior |
|---|---|
| Go module | Source under `src\windows\WslcSDK\go`; no native-assets dependency. |
| Native SDK | The application separately provides an architecture-matching `wslcsdk.dll`, currently obtainable from `Microsoft.WSL.Containers` NuGet. |
| Loading | `SDK.Open("")` looks beside the executable; `SDK.Open(absolutePath)` loads an explicitly selected DLL. |
| Publishing | This change does not publish Go version tags, create an assets repository, or configure publishing credentials. |
| Automation | No native-assets generator, extraction cache, or Go release-publishing stage is included. |

The existing [README](README.md) describes the currently implemented workflow.
Publishing the source module alone does not deliver the proposed one-command
experience.

## Intended consumer experience

After both modules are publicly released, a consumer adds the Go wrapper to
their application using `go get`. Normal Go dependency resolution also obtains
a pinned native-assets module. Building the application embeds only the target
architecture's DLL, and opening the SDK automatically extracts and loads it.

```text
go get <wrapper-module>@<released-version>
  -> wrapper source and pinned native-assets module
go build
  -> application containing the matching SDK DLL
application calls SDK.Open("")
  -> verify/extract bundled DLL and load it
  -> native C API
  -> IWSLCCompat* SDK-facing COM interfaces
  -> installed WSL service
```

No separate NuGet acquisition, Go installation hook, runtime DLL download, or
manual DLL copy is required. WSL and its required Windows features remain
machine prerequisites. The wrapper must not install or update them implicitly.
An explicit DLL-path override remains available for managed deployments.

Go cannot embed a file across a module boundary: the assets module must contain
its own architecture-specific embedding code and expose the DLL data to the
wrapper. Release attachments alone are not downloaded by `go get`; the DLLs
must be present in the assets module's published contents.

## Ownership and decisions to obtain

Suggested owners below are roles, not assignments or approvals. The SDK team
should record the actual owners and decisions before enabling publication.

| Decision or deliverable | Suggested owner | Status |
|---|---|---|
| Approve official Go SDK distribution and ongoing support | SDK owners | Pending |
| Approve native DLL redistribution, license, and required notices | SDK/release owners with the appropriate compliance reviewers | Pending |
| Select the public native-assets repository and permanent Go module path | SDK owners and GitHub organization administrators | Pending |
| Assign repository maintainers and release/update ownership | SDK owners | Pending |
| Select a release pipeline and approve its publishing identity | Release engineering and repository administrators | Pending |
| Grant access to final signed x64 and ARM64 artifacts | WSL release owners | Pending |
| Establish wrapper, DLL, and installed-runtime support policy | SDK owners | Pending |
| Provide Windows x64 and ARM64 validation environments | SDK test/release owners | Pending |

Do not commit credentials, private signing material, or service-connection
secrets to either repository.

## External setup sequence

### 1. Approve and provision the native-assets module

Create or designate an approved public repository. Choose its permanent module
path before wiring the dependency into the wrapper; changing that path later
changes consumer dependency identity.

The generated release contents should include:

- `go.mod` declaring the approved module path.
- Architecture-specific Go files embedding the corresponding release DLL.
- The signed x64 and ARM64 `wslcsdk.dll` binaries.
- SDK build/version identity and per-architecture cryptographic hashes.
- License, redistribution notices, provenance, and maintenance instructions.

Keep the generated native binaries out of the main WSL source tree. This
proposal does not require adding DLLs to this repository or changing NuGet's
existing contents.

The assets module uses Go semantic versions. Its major version does not have
to equal the native SDK's major version; record native SDK identity separately.
If the assets module itself reaches Go major version 2 or later, follow Go's
major-version module-path rules.

### 2. Configure publishing permissions and release controls

Use the organization's approved CI authentication mechanism, such as a
restricted GitHub App or approved service connection. Repository administrators
must grant only the permissions needed to publish generated source and tags to
the selected repository. Coordinate separately the permission to publish
wrapper tags in `microsoft/WSL`.

Configure required approvals, tag/repository rules, credential rotation, and
auditability. Do not expose publishing credentials to untrusted pull-request
builds. Decide whether generated commits require a reviewed PR or another
approved release gate.

Go publication does not require a separate package upload account. A public
repository and correctly named, publicly accessible version tags are the
distribution source. Public proxy/checksum access must work without internal
credentials or consumer-specific proxy bypasses.

### 3. Connect the signed native artifacts

The existing `.pipelines\build-job.yml` stages SDK output for each architecture
under its SDK artifact directory and selects the signed staging DLL for release
builds. Reuse those final artifacts rather than rebuilding the DLL for Go.

Release engineering must identify the exact artifact source and grant the
packaging job read access. Verify:

- Both x64 and ARM64 DLLs come from the intended SDK release.
- Their signatures satisfy the approved signing policy.
- PE architecture, SDK version, hashes, and build provenance are correct.
- Their bytes match the DLLs distributed through that release's NuGet package.
- No debug binaries, signing keys, credentials, or internal-only files enter
  the public generated repository.

Prefer a manifest binding the Go assets release to the originating SDK/NuGet
release and pipeline build.

### 4. Publish and verify the assets release

After implementing the generator and validation below, publish an immutable
assets-module version tag through the approved release process. The tag must
identify contents that actually include the DLLs and embedding code.

For a module at the assets repository root, a tag such as `v0.1.0` is sufficient.
For a nested module, prefix the tag with its repository-relative module
directory. These are naming examples, not existing releases.

Verify the release through the public Go proxy and checksum infrastructure
before updating the wrapper's dependency. Never move or overwrite a published
version tag; release corrections under a new version.

### 5. Pin, validate, and publish the wrapper release

Update the wrapper to import the published assets package and pin its version
in `go.mod`; generate `go.sum` using Go tooling. Review and merge those changes
with the loader, tests, example, and documentation updates.

The existing wrapper module path is:

```text
github.com/microsoft/WSL/src/windows/WslcSDK/go
```

For a first `v0.1.0` wrapper release, its repository tag would be
`src/windows/WslcSDK/go/v0.1.0`. Publish the assets dependency before this wrapper
tag, and verify that the wrapper's released module contains no local `replace`
directive or dependency on an unpublished assets version.

Publication should follow repository release policy and required approvals;
merging this source PR alone does not publish either module.

## Engineering still required

External provisioning alone is not enough. The following code and pipeline
work is also pending and can proceed using local development artifacts while
repository provisioning is arranged:

| Location | Required implementation |
|---|---|
| New tool under `tools\devops\` | Generate an assets-module release from approved signed artifacts, embedding templates, notices, provenance, and hashes; reject invalid or incomplete inputs. |
| Public assets module | Provide the generated architecture-specific embedding package and version metadata. |
| `src\windows\WslcSDK\go\go.mod` and generated `go.sum` | Import and pin the approved public assets-module version. |
| `src\windows\WslcSDK\go\native_windows.go` | Make `SDK.Open("")` select the bundled DLL while retaining the explicit absolute-path override and restricted DLL dependency search. |
| New cache helper under `src\windows\WslcSDK\go\` | Implement integrity-checked, version/architecture-specific extraction and safe concurrent startup. |
| Go tests and consumer fixtures | Cover extraction failures, tampering, concurrency, native ownership, architecture selection, and clean-consumer acquisition. |
| `README.md` and `examples\hello\main_windows.go` | Describe the actual one-command workflow, cache behavior, overrides, prerequisites, and updates. |
| New Go release stage under `.pipelines\` and pipeline wiring | Consume final signed artifacts, generate/validate/publish the assets module, and coordinate the reviewed wrapper dependency update and release. |

The extraction design must account for Windows directory/file permissions,
pre-existing or tampered cache entries, reparse-point/path redirection, atomic
publication, concurrent processes, and files locked by loaded DLLs. Fail
explicitly rather than silently loading an unexpected DLL. Validate behavior
under applicable enterprise application-control policies and document how to
use an explicitly deployed DLL when cache extraction or loading is disallowed.

Do not download executable code at application startup or assume `go generate`
runs automatically during dependency acquisition. Keep packaging and Go release
steps separate from normal core WSL compilation.

No service, public C ABI, SDK-facing COM IDL, or NuGet consumer changes are
required by this design.

## Compatibility, servicing, and release gates

Pin a tested assets release for each wrapper release rather than requiring
consumers to select matching Go and NuGet versions. Document:

- Supported Windows architectures, minimum Go version, and WSL prerequisites.
- Wrapper version, pinned assets version, and bundled native SDK identity.
- The minimum supported installed WSL runtime and feature-specific limitations.
- Behavior and support expectations when an external DLL overrides the bundle.
- Ownership and response process for native SDK security/servicing updates.

The native DLL continues to negotiate SDK-facing COM compatibility. Preserve
missing-export and SDK/runtime-update errors; do not bypass the stable
`IWSLCCompat*` surface or assume identical version numbers imply compatibility.

Applications embedding the DLL must rebuild and redistribute to receive an
updated bundled SDK. Updating the Go module cache alone does not update an
already-built executable. Cache cleanup must not remove a DLL still in use.

Before calling the one-command workflow released, collect evidence that:

- [ ] Public module paths, maintainers, redistribution approvals, and publishing
  permissions are recorded.
- [ ] The assets release contains the approved signed SDK DLLs for both
  architectures and its provenance manifest.
- [ ] Public Go tooling resolves both released modules without private
  credentials, local replacements, or proxy/checksum bypasses.
- [ ] Clean Windows x64 and ARM64 consumers can `go get`, build, and run a
  minimal application without NuGet tooling or manually copied DLLs.
- [ ] Startup and normal SDK use work offline after dependencies have been
  obtained; no runtime DLL download occurs.
- [ ] Cache corruption, concurrent startup, permission/application-control
  failures, and explicit DLL overrides have defined, verified behavior.
- [ ] Supported installed-runtime combinations pass native end-to-end coverage;
  cross-compilation alone is not treated as ARM64 runtime validation.
- [ ] The published README matches the implemented behavior and accurately
  distinguishes SDK delivery from WSL installation.

## References

- [Current Go SDK usage and validation](README.md)
- [Go module publication](https://go.dev/doc/modules/publishing)
- [Module repositories and subdirectory tags](https://go.dev/doc/modules/managing-source)
- [Go embedding rules](https://pkg.go.dev/embed)
