/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    WslcSDKPrivate.h

Abstract:

    This file contains the private WSL Container SDK definitions.

--*/
#pragma once
#include <windows.h>
#include "wslcsdk.h"
#include "WSLCCompat.h"
#include "IOCallback.h"
#include <stdint.h>
#include <utility>
#include <wil/com.h> // COM helpers
// #include <wil/resource.h> // handle wrappers
// #include <wil/result.h>   // error handling

// SESSION DEFINITIONS
typedef struct WslcSessionOptionsInternal
{
    PCWSTR displayName;
    PCWSTR storagePath;

    uint32_t cpuCount;
    uint32_t memoryMb;
    uint32_t timeoutMS;

    WslcVhdRequirements vhdRequirements;
    WslcSessionFeatureFlags featureFlags;
    PCSTR hostLoopback; // null when host loopback is disabled
} WslcSessionOptionsInternal;

static_assert(sizeof(WslcSessionOptionsInternal) == WSLC_SESSION_OPTIONS_SIZE, "WSLC_SESSION_OPTIONS_INTERNAL size mismatch");

static_assert(
    __alignof(WslcSessionOptionsInternal) == WSLC_SESSION_OPTIONS_ALIGNMENT, "WSLC_SESSION_OPTIONS_INTERNAL alignment mismatch");

static_assert(std::is_trivial_v<WslcSessionOptionsInternal>, "WSLC_SESSION_OPTIONS_INTERNAL must be trivial");

WslcSessionOptionsInternal* GetInternalType(WslcSessionSettings* settings);

struct WslcContainerProcessIOCallbackOptions : public WslcProcessCallbacks
{
    PVOID callbackContext;
};

// PROCESS DEFINITIONS
typedef struct WslcContainerProcessOptionsInternal
{
    PCSTR const* commandLine;
    uint32_t commandLineCount;
    PCSTR const* environment;
    uint32_t environmentCount;
    WslcProcessFlags flags;
    PCSTR workingDirectory;
    WslcContainerProcessIOCallbackOptions ioCallbacks;
} WslcContainerProcessOptionsInternal;

static_assert(
    sizeof(WslcContainerProcessOptionsInternal) == WSLC_CONTAINER_PROCESS_OPTIONS_SIZE,
    "WSLC_CONTAINER_PROCESS_OPTIONS_INTERNAL size mismatch");
static_assert(
    __alignof(WslcContainerProcessOptionsInternal) == WSLC_CONTAINER_PROCESS_OPTIONS_ALIGNMENT,
    "WSLC_CONTAINER_PROCESS_OPTIONS_INTERNAL alignment mismatch");

static_assert(std::is_trivial_v<WslcContainerProcessOptionsInternal>, "WSLC_CONTAINER_PROCESS_OPTIONS_INTERNAL must be trivial");

WslcContainerProcessOptionsInternal* GetInternalType(WslcProcessSettings* settings);

// CONTAINER DEFINITIONS
typedef struct WslcContainerOptionsInternal
{
    PCSTR image;       // Image name (repository:tag)
    PCSTR runtimeName; // Container runtime name (expected to allow DNS resolution between containers)
    PCSTR HostName;
    PCSTR DomainName;
    const WslcContainerPortMapping* ports;
    uint32_t portsCount;
    const WslcContainerVolume* volumes;
    uint32_t volumesCount;
    const WslcContainerNamedVolume* namedVolumes;
    uint32_t namedVolumesCount;
    const WslcContainerProcessOptionsInternal* initProcessOptions;
    PCSTR networkMode; // null when not explicitly set
    WslcContainerFlags containerFlags;
    PCSTR const* capabilityAdditions;
    uint32_t capabilityAdditionsCount;
    PCSTR const* capabilityDrops;
    uint32_t capabilityDropsCount;
    const WslcContainerNetwork* networks;
    uint32_t networksCount;

} WslcContainerOptionsInternal;

static_assert(
    sizeof(WslcContainerOptionsInternal) == WSLC_CONTAINER_OPTIONS_SIZE, "WSLC_CONTAINER_OPTIONS_INTERNAL size mismatch");
static_assert(
    __alignof(WslcContainerOptionsInternal) == WSLC_CONTAINER_OPTIONS_ALIGNMENT,
    "WSLC_CONTAINER_OPTIONS_INTERNAL alignment mismatch");

static_assert(std::is_trivial_v<WslcContainerOptionsInternal>, "WSLC_CONTAINER_OPTIONS_INTERNAL must be trivial");

WslcContainerOptionsInternal* GetInternalType(WslcContainerSettings* settings);
const WslcContainerOptionsInternal* GetInternalType(const WslcContainerSettings* settings);

// Use to allocate the actual objects on the heap to keep it alive.
struct WslcSessionImpl
{
    void SetSession(wil::com_ptr<IWSLCCompatSession>&& input)
    {
        m_session2 = nullptr;
        m_session = std::move(input);
    }

    void SetSession(wil::com_ptr<IWSLCCompatSession2>&& input)
    {
        m_session2 = input.get();
        m_session = std::move(input);
    }

    IWSLCCompatSession* GetSession() const
    {
        return m_session.get();
    }

    IWSLCCompatSession2* GetSession2() const
    {
        return m_session2;
    }

private:
    wil::com_ptr<IWSLCCompatSession> m_session;
    IWSLCCompatSession2* m_session2 = nullptr;
};

WslcSessionImpl* GetInternalType(WslcSession handle);

// Backs a WslcCrashDumpSubscription handle. Keeps the COM shim alive and holds the service-side
// subscription whose release unregisters the callback.
struct WslcCrashDumpSubscriptionImpl
{
    wil::com_ptr<IWSLCCompatCrashDumpCallback> callback;
    wil::com_ptr<IUnknown> subscription;
};

WslcCrashDumpSubscriptionImpl* GetInternalType(WslcCrashDumpSubscription handle);

struct WslcContainerImpl
{
    wil::com_ptr<IWSLCCompatContainer> container;
    // Aliases container when the runtime implements IWSLCCompatContainer2.
    IWSLCCompatContainer2* container2 = nullptr;
    WslcContainerProcessIOCallbackOptions ioCallbackOptions{};
    wil::srwlock ioCallbacksLock;
    // The init process IO callbacks of each start; the last one belongs to the current start. Callbacks of previous starts
    // are kept until they finish, since the container can be restarted from one of them and release waits for all of them.
    _Guarded_by_(ioCallbacksLock) std::vector<std::shared_ptr<IOCallback>> ioCallbacks;
};

WslcContainerImpl* GetInternalType(WslcContainer handle);

struct WslcProcessImpl
{
    wil::com_ptr<IWSLCCompatProcess> process;
    // Null for handles returned by WslcGetContainerInitProcess, whose IO callbacks belong to the container.
    std::shared_ptr<IOCallback> ioCallbacks;
};

WslcProcessImpl* GetInternalType(WslcProcess handle);

// Converts to the internal type and throws an error on null input.
template <typename T>
auto CheckAndGetInternalType(T* value)
{
    THROW_HR_IF_NULL(E_POINTER, value);
    return GetInternalType(value);
}

// Converts to the internal type and throws an error on null input.
template <typename T>
auto CheckAndGetInternalTypeUniquePointer(T* value)
{
    THROW_HR_IF_NULL(E_POINTER, value);
    return std::unique_ptr<std::remove_pointer_t<decltype(GetInternalType(value))>>{GetInternalType(value)};
}
