### WSL Container CLI
This is the WSL Container CLI README

## Operation-scoped registry authentication

Use `--authfile` with `pull`, `build`, or `push` to use temporary registry
credentials without calling `login` or changing saved credentials:

```powershell
wslc pull --authfile C:\Build\auth.json myacr.azurecr.io/base:latest
wslc build --authfile C:\Build\auth.json --pull -t myacr.azurecr.io/app:dev .
wslc push --authfile C:\Build\auth.json myacr.azurecr.io/app:dev
```

The option also works with the corresponding `wslc image` commands. Relative
paths are resolved on Windows against the current directory. The file is read
once before the command starts; it is not modified or imported into WSLc's
credential store.

The file uses the Docker/Podman registry-authentication format with UTF-8 JSON:

```json
{
  "auths": {
    "myacr.azurecr.io": {
      "auth": "<base64 of username:password-or-token>"
    },
    "another.example.com": {
      "identitytoken": "<registry identity token>"
    }
  }
}
```

Use a registry-issued token with the appropriate username (for example, the
username required by ACR's token workflow). `auth` is ordinary base64, not
encryption. Plain `username`/`password` entries are also accepted. Include each
registry needed by the operation, including private base images, external
build stages, Dockerfile frontends, and registry exporters used by a build.

An explicit authfile is authoritative: a missing registry is accessed
anonymously, **never** using a saved login. Malformed files fail without
falling back. Empty `{"auths": {}}` explicitly selects anonymous access.
Files with duplicate JSON keys or multiple entries that normalize to the
same registry are rejected.
Without `--authfile`, existing credential behavior is unchanged.

Files are limited to 1 MiB. Registry keys may include an HTTP/HTTPS scheme,
a port, or a trailing slash. Docker Hub's `docker.io`, `registry-1.docker.io`,
and `https://index.docker.io/v1/` aliases are recognized. Repository-scoped
Podman keys, `registrytoken`, and external credential helpers (`credsStore`
or nonempty `credHelpers`) are not supported. Other Docker settings are not
forwarded. This option does not read `DOCKER_CONFIG` or `REGISTRY_AUTH_FILE`.

For pull and push, credentials are sent through the existing per-request
authentication API. For builds, only the normalized registry entries are
transferred to a unique, private directory under the VM's memory-backed
`/run`, with a mode-0600 configuration file. Only that build process receives
the directory as its Docker configuration, so concurrent invocations do not
share mutable credentials. The directory is removed on success, failure, or
cancellation; a service/VM crash can delay cleanup until VM teardown. No
credentials are added to shared Windows or VM login stores.

The caller owns the source authfile's permissions and lifecycle. Keep it
outside the build context so it cannot be copied into an image, restrict
access to it, and delete it when finished. Do not put credentials in command
arguments, build arguments, Dockerfiles, source control, or logs. Tokens are
not refreshed automatically; obtain a fresh token and retry after expiry.