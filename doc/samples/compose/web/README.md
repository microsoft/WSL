# Web: Windows bind mount and published port

This sample serves a page from a read-only Windows bind mount through a
container port published to the host.

## Prerequisites

Complete the [shared setup](../README.md#setup), then open PowerShell in this
directory (`doc\samples\compose\web` in the repository).
Windows port `18080` must be free.

## Run

```powershell
wslc compose -p wslc-sample-web -f .\compose.yaml create
wslc compose -p wslc-sample-web start
wslc compose list
(Invoke-WebRequest -UseBasicParsing http://127.0.0.1:18080/).Content
```

Open `http://127.0.0.1:18080/` in a browser to see "Hello from WSLC Compose!".
If the first request precedes server startup, retry it.

The page comes from `site\index.html` in this directory, mounted read-only at
`/www` in the container. Edit that file and refresh the browser to demonstrate
live host-file access. Restore your edit when finished.

## Cleanup

Stop the container, then remove it and the project's default network:

```powershell
wslc compose -p wslc-sample-web stop
wslc compose -p wslc-sample-web remove
wslc network remove wslc-sample-web_default
```
