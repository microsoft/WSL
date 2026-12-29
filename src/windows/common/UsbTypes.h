// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include <guiddef.h>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace wsl::windows::common::usb {

struct PortLocation
{
    std::wstring HubInstanceId;
    uint32_t PortNumber = 0;

    bool operator==(const PortLocation& Other) const;
};

struct PortId
{
    std::vector<uint32_t> Parts;

    PortId() = default;
    explicit PortId(std::wstring_view Value);

    std::wstring ToString() const;
    bool operator==(const PortId&) const = default;
};

struct DeviceReservation
{
    GUID Id;
    PortId Port;
    std::wstring DeviceInstanceId;
};

enum class DeviceState
{
    Unattached,
    Attached,
    Unavailable,
    Unsupported
};

struct ListedDevice
{
    std::wstring Port;
    std::wstring Name;
    std::wstring InstanceId;
    DeviceState State;
};

} // namespace wsl::windows::common::usb