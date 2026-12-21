// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once
#include "WslCoreNetworkEndpointSettings.h"

namespace wsl::core {

class INetworkingEngine
{
public:
    virtual ~INetworkingEngine() = default;
    virtual void Initialize() = 0;
    virtual void TraceLoggingRundown() noexcept = 0;
    virtual void FillInitialConfiguration(LX_MINI_INIT_NETWORKING_CONFIGURATION& message) = 0;
    virtual void StartPortTracker(wil::unique_socket&& socket) = 0;
};

// Implemented by networking engines that forward host ports to guest ports on the caller's request, rather than only in
// response to the guest's port tracker.
class IPortMapper
{
public:
    virtual ~IPortMapper() = default;

    // A zero port in ListenAddress asks the engine to allocate one, which is returned in AllocatedHostPort.
    virtual HRESULT MapPort(_In_ const SOCKADDR_INET& ListenAddress, _In_ USHORT GuestPort, _In_ int Protocol, _Out_ USHORT* AllocatedHostPort) = 0;
    virtual HRESULT UnmapPort(_In_ const SOCKADDR_INET& ListenAddress, _In_ USHORT GuestPort, _In_ int Protocol) = 0;
};
} // namespace wsl::core
