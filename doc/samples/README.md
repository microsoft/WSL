# WSL container samples

Standalone, self-contained samples for WSL containers, including the
[WSL Container API](https://aka.ms/wslc) (`Microsoft.WSL.Containers`) and
`wslc compose`.

| Sample | Language | Description |
| --- | --- | --- |
| [Compose](compose) | YAML | Runnable Compose projects covering environment variables, bind mounts, published ports, and service networking. |
| [WSLC-HelloWorld](WSLC-HelloWorld) | C | Minimal sample that runs `echo` in an `alpine` container and prints its output. |
| [WSLC-Neofetch](WSLC-Neofetch) | C++/WinRT | Runs the Linux `neofetch` command from a native Windows `.exe`. |
| [WSLC-NextCloud](WSLC-NextCloud) | C# | Runs a Nextcloud server in a container, exposed on `http://localhost:8080`. |
| [WSLC-CustomContainer](WSLC-CustomContainer) | C# CLI | Generates a scannable QR code in your terminal with a Python tool in a **custom Containerfile that is auto-built at F5**. |
