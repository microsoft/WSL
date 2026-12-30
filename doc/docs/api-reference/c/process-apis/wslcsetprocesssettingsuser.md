# WslcSetProcessSettingsUser

```c
STDAPI WslcSetProcessSettingsUser(_In_ WslcProcessSettings* processSettings, _In_opt_z_ PCSTR user);
```

| Parameter | Type | Direction |
|---|---|---|
| `processSettings` | `WslcProcessSettings*` | in |
| `user` | `PCSTR` | in, optional |

Return value: `HRESULT`.

Remarks:

- `user` takes the form `user`, `user:group`, `uid` or `uid:gid`. Names must exist in the container image.
- Prefer a user defined in the image. A uid with no `/etc/passwd` entry has no name, `HOME` falls back to `/` unless the environment sets it, and a uid without a gid runs with group 0.
- Pass `NULL` to use the default user. The init process runs as the image's default user (root if the image doesn't set one). A process created with `WslcCreateContainerProcess` runs as the same user the init process was started as.
- Applies to the init process when the settings are passed to `WslcSetContainerSettingsInitProcess`, and to a new process when passed to `WslcCreateContainerProcess`.
- The string isn't copied and must stay valid until `WslcCreateContainer` or `WslcCreateContainerProcess` returns.

Example:

```c
HRESULT hr = WslcSetProcessSettingsUser(&processSettings, "1000:1000");
```
