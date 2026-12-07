# Network: two services and service-name DNS

This sample uses a client container to request a page from a server container
over the project's default network. It publishes no host port.

## Prerequisites

Complete the [shared setup](../README.md#setup), then open PowerShell in this
directory (`doc\samples\compose\network` in the repository).

## Run

```powershell
wslc compose -p wslc-sample-network -f .\compose.yaml create
wslc compose -p wslc-sample-network start
wslc compose list
wslc container exec wslc-sample-network-client-1 wget -qO- http://server:8080/
```

The client resolves the service name `server` on the project's default network
and prints:

```text
Hello from the Compose server!
```

If the first request precedes server startup, retry it. The client stays
available for additional requests for 24 hours.

## Stop and restart

Stop and restart both services as a project, then repeat the request:

```powershell
wslc compose -p wslc-sample-network stop
wslc compose -p wslc-sample-network start
wslc container exec wslc-sample-network-client-1 wget -qO- http://server:8080/
```

If the request precedes server startup after restarting, retry it.

## Cleanup

Stop both containers, then remove them and the project's default network:

```powershell
wslc compose -p wslc-sample-network stop
wslc compose -p wslc-sample-network remove
wslc network remove wslc-sample-network_default
```
