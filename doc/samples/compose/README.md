# WSLC Compose samples

These runnable examples show the Compose functionality available on
`feature/compose`. Each sample has its own directory, Compose file, supporting
assets, and README. Smoke tests execute the same Compose files unchanged.

## Setup

Use Windows with a working WSLC installation built from `feature/compose`.
The released WSL package may not contain these commands. Put that installation's
`wslc.exe` on `PATH` and use PowerShell for the sample commands.
All commands use the default WSLC session.

Download the images used by the samples:

```powershell
wslc image pull alpine:latest
wslc image pull python:3.12-alpine
```

The project names beginning with `wslc-sample-` are reserved for these
examples. Do not use them for other workloads. Tests use separate project names.

The samples use `create` followed by `start` so the shell remains available.
There is no dependency on attached-mode input, terminal handling, or Ctrl-C.

## Samples

| Sample | What it shows |
| --- | --- |
| [Hello](hello/README.md) | Environment variables, working directory, and a one-shot container. |
| [Web](web/README.md) | A read-only Windows bind mount and a published HTTP port. |
| [Network](network/README.md) | Service-name DNS, inter-service HTTP, and project stop/start. |

After setup, follow the README in each sample directory for its prerequisites,
run commands, expected results, and cleanup. Run its commands from that directory.

## Current boundaries

Each sample is a single Compose file using the supported subset. These examples
do not imply support for builds, interpolation, profiles, health checks,
dependency ordering, or multi-file overrides.

`create` reuses an existing project without applying definition changes.
To apply edits to a Compose file, stop and remove its containers and network,
then repeat `create` and `start`. `remove` deletes stopped containers; it does not
delete the default network, which is why cleanup includes `network remove`.

## Smoke tests

`test\windows\wslc\WSLCE2EComposeSampleTests.cpp` has one simple smoke test per
sample to check that its Compose file is valid and the sample works as expected.
These are not exhaustive functional tests: they do not strictly assert every
detail of the sample's output, configuration, or lifecycle. Detailed behavior
belongs in feature-specific tests.

The build copies the sample assets alongside `wsltests.dll`; the tests do not need
a source checkout at runtime. Tests preload the existing Alpine and Python test
images, so they do not need a public-registry download.

From an elevated PowerShell in the repository root, configure and build the
entire project, then run:

```powershell
cmake .
cmake --build . -- -m
.\bin\x64\debug\test.bat '/name:*WSLCE2E_Compose_Sample_*'
```

Use the matching binary directory for another architecture or configuration.
The first test run after building must omit `-f` to install the package and test
distribution. After that setup run succeeds, subsequent runs may use:

```powershell
.\bin\x64\debug\test.bat -f '/name:*WSLCE2E_Compose_Sample_*'
```

Each test creates and starts its sample, checks that the workload succeeds,
then stops and removes it. The checks cover a successful container exit for
Hello, an HTTP response for Web, and a successful service-to-service request for
Network. Port `18080` must be free during the web test.

## Adding a sample

1. Create a self-contained directory here with a `compose.yaml`, any supporting
   assets, and its own `README.md`. Use features supported by `feature/compose`.
2. Document what the sample shows, any prerequisites beyond shared setup, commands
   to run from its directory, expected results, and cleanup. Choose a distinct
   `wslc-sample-` project name.
3. Add a smoke test in
   `test\windows\wslc\WSLCE2EComposeSampleTests.cpp` that runs the checked-in
   Compose file unchanged and checks that its workload succeeds. Keep the checks
   simple and focused on successful execution. Use a separate test project name
   and clean up containers and networks even when assertions fail.
4. Add every new file to `COMPOSE_SAMPLE_FILES` in
   `test\windows\wslc\CMakeLists.txt` so the build and test deployment include
   the assets and Solution Explorer shows them.
5. Link the sample in the table above and update shared setup for any new images
   or dependencies.

As features become available, extend an existing sample or add a new one together
with its smoke-test coverage.
