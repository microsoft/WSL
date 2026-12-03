# WSLC Compose samples

These runnable examples show the Compose functionality available on
`feature/compose`. Functional tests execute these same files, without rewriting
their Compose definitions.
As features become available, extend these examples or add a new sample together
with a functional test.

## Prerequisites

Use Windows with a working WSLC installation built from `feature/compose`.
The released WSL package may not contain these commands. Put that installation's
`wslc.exe` on `PATH`, and run the commands below in PowerShell from the repository
root. All commands use the default WSLC session.

Download the images used by the samples:

```powershell
wslc image pull alpine:latest
wslc image pull python:3.12-alpine
```

The web sample publishes Windows port `18080`; that port must be free.
The project names beginning with `wslc-sample-` below are reserved for these
examples. Do not use them for other workloads. Tests use separate project names.

The samples use `create` followed by `start` so the shell remains available.
There is no dependency on attached-mode input, terminal handling, or Ctrl-C.

## 1. Hello: environment and working directory

```powershell
wslc compose -p wslc-sample-hello -f .\samples\compose\hello\compose.yaml create
wslc compose -p wslc-sample-hello start
wslc container logs wslc-sample-hello-greeter-1
wslc compose list --all
```

The container prints the configured environment variable and working directory,
then exits successfully:

```text
Hello from WSLC Compose!
/tmp
```

If the logs are initially empty, run the logs command again. The project appears
as `exited(1)` in `wslc compose list --all --format json`.

Cleanup:

```powershell
wslc compose -p wslc-sample-hello remove
wslc network remove wslc-sample-hello_default
```

## 2. Web: Windows bind mount and published port

```powershell
wslc compose -p wslc-sample-web -f .\samples\compose\web\compose.yaml create
wslc compose -p wslc-sample-web start
wslc compose list
(Invoke-WebRequest -UseBasicParsing http://127.0.0.1:18080/).Content
```

Open `http://127.0.0.1:18080/` in a browser to see "Hello from WSLC Compose!".
If the first request precedes server startup, retry it.
The page comes from `samples\compose\web\site\index.html` on Windows, mounted
read-only at `/www` in the container. Edit that file and refresh the browser to
demonstrate live host-file access. Restore your edit before running the tests.

Cleanup:

```powershell
wslc compose -p wslc-sample-web stop
wslc compose -p wslc-sample-web remove
wslc network remove wslc-sample-web_default
```

## 3. Network: two services and service-name DNS

```powershell
wslc compose -p wslc-sample-network -f .\samples\compose\network\compose.yaml create
wslc compose -p wslc-sample-network start
wslc compose list
wslc container exec wslc-sample-network-client-1 wget -qO- http://server:8080/
```

The client resolves the service name `server` on the project's default network
and prints:

```text
Hello from the Compose server!
```

If the first request precedes server startup, retry it. This sample publishes no
host port. The client stays available for additional requests for 24 hours.

Stop and restart both services as a project, then repeat the request:

```powershell
wslc compose -p wslc-sample-network stop
wslc compose -p wslc-sample-network start
wslc container exec wslc-sample-network-client-1 wget -qO- http://server:8080/
```

Cleanup:

```powershell
wslc compose -p wslc-sample-network stop
wslc compose -p wslc-sample-network remove
wslc network remove wslc-sample-network_default
```

## Current boundaries

Each sample is a single Compose file using the supported subset. These examples
do not imply support for builds, interpolation, profiles, health checks,
dependency ordering, or multi-file overrides.

`create` reuses an existing project without applying definition changes.
To apply edits to a Compose file, stop and remove its containers and network,
then repeat `create` and `start`. `remove` deletes stopped containers; it does not
delete the default network, which is why cleanup includes `network remove`.

## Functional validation and adding samples

`test\windows\wslc\WSLCE2EComposeSampleTests.cpp` has one functional test per sample.
The build copies the sample assets alongside `wsltests.dll`; the tests do not need
a source checkout at runtime. Tests preload the existing Alpine and Python test
images, so they do not need a public-registry download.

From an elevated PowerShell, configure and build the entire project, then run:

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

The tests verify greeting output and exit status, the web page through the
published Windows port and its read-only bind mount, and service-name HTTP
communication before and after a project restart. They also verify project
listing and removal. Port `18080` must be free during the web test.

When adding a feature sample, keep it self-contained in a new directory here,
document its commands, expected results, prerequisites, and cleanup, and add a
functional test that runs its checked-in Compose file unchanged. Use separate
test project names and clean up containers and networks even when assertions
fail.
