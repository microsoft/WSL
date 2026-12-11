# WSL container API C++ reference

This reference documents the **C++/WinRT projection** in `Microsoft::WSL::Containers`.

> **Preview notice:** `wslcsdk.h` explicitly marks this API as **preview** and subject to breaking changes.
>
> **Header:** `#include <winrt/Microsoft.WSL.Containers.h>`
>
> **Namespace:** `winrt::Microsoft::WSL::Containers`

The projection is layered as **Session → Container → Process**. Errors surface as `winrt::hresult_error`. Image and installation operations use `IAsyncActionWithProgress<T>`.

## Shutdown and DLL lifetime

For deterministic shutdown:

1. Stop starting new SDK operations, and complete or cancel and await outstanding asynchronous operations.
2. Call `Process::Close()` for processes created by `Container::CreateProcess()`, and `Container::Close()` for container-owned init-process callbacks. These calls wait for native callback rundown, so call them outside the corresponding IO callbacks and ensure the callbacks can return.
3. Release all SDK objects, streams, event revokers, and activation factory references.
4. If loading the SDK DLL explicitly, retain your loader reference while checking its [`DllCanUnloadNow`](https://learn.microsoft.com/windows/win32/api/combaseapi/nf-combaseapi-dllcanunloadnow) export. Wait for `S_OK` before calling `FreeLibrary()`.

A `Process` returned by `Container::InitProcess()` uses container-owned IO callbacks. Closing that process handle does not wait for callback rundown and is allowed from those callbacks; call the owning `Container::Close()` before releasing init-process callback state. `Container::Close()` waits for the init-process callbacks of every container start.

Calling `Close()` from an IO callback that it waits for fails and leaves the object open. Arrange for another thread to close it after the callback returns.

Releasing the last object reference inside an IO callback defers cleanup until the callback can return. The SDK retains a temporary DLL loader reference while that cleanup runs. `DllCanUnloadNow` reports `S_FALSE` during deferred cleanup, including COM apartment teardown. Do not wait for unload readiness inside the callback that cleanup is waiting for.

`FreeLibrary()` releases the caller's loader reference; it does not wait for SDK cleanup. The temporary SDK reference prevents premature unloading but does not replace the shutdown sequence above.

---

## In this reference

- [Data Classes](data-classes/index.md)
- [Settings Classes](settings-classes/index.md)
- [Core Classes](core-classes/index.md)
- [Service Class](service-class/index.md)
- [Delegates and Events](delegates-and-events/index.md)
- [Enumerations](enumerations/index.md)
- [Not Yet Implemented and Known Gaps](not-yet-implemented-and-known-gaps.md)
- [End-to-End Example](end-to-end-example.md)
