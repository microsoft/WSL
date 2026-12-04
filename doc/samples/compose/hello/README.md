# Hello: environment and working directory

This sample runs a one-shot container that prints a configured environment
variable and its working directory, then exits successfully.

## Prerequisites

Complete the [shared setup](../README.md#setup), then open PowerShell in this
directory (`doc\samples\compose\hello` in the repository).

## Run

```powershell
wslc compose -p wslc-sample-hello -f .\compose.yaml create
wslc compose -p wslc-sample-hello start
wslc container logs wslc-sample-hello-greeter-1
wslc compose list --all
```

The container prints:

```text
Hello from WSLC Compose!
/tmp
```

If the logs are initially empty, run the logs command again. After the container
exits, the project appears as `exited(1)` in
`wslc compose list --all --format json`.

## Cleanup

After the container exits, remove it and the project's default network:

```powershell
wslc compose -p wslc-sample-hello remove
wslc network remove wslc-sample-hello_default
```
