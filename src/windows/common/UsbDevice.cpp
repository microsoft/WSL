// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "UsbDevice.h"
#include "UsbUxdRegistry.h"
#include "stringshared.h"
#include <aclapi.h>
#include <cfgmgr32.h>
#include <limits>
#include <setupapi.h>
#include <usbiodef.h>
#include <usbioctl.h>
#include <winusb.h>

#define THROW_IF_CM_ERROR(result) THROW_IF_WIN32_ERROR(CM_MapCrToWin32Err((result), ERROR_GEN_FAILURE))

namespace wsl::windows::common::usb {

using wsl::shared::string::IsEqual;

namespace {

    constexpr std::wstring_view c_audioClassPrefix = L"USB\\Class_01";
    constexpr std::wstring_view c_hubClassPrefix = L"USB\\Class_09";
    constexpr std::wstring_view c_videoClassPrefix = L"USB\\Class_0E";

    using DeviceInfoSet = wil::unique_any<HDEVINFO, decltype(&SetupDiDestroyDeviceInfoList), SetupDiDestroyDeviceInfoList>;
    using WinUsbHandle = wil::unique_any<WINUSB_INTERFACE_HANDLE, decltype(&WinUsb_Free), WinUsb_Free>;

    struct DeviceInterface
    {
        std::wstring InstanceId;
        std::wstring InterfacePath;
    };

    std::wstring GetDeviceInstanceId(DEVINST Node)
    {
        wchar_t value[MAX_DEVICE_ID_LEN]{};
        THROW_IF_CM_ERROR(CM_Get_Device_IDW(Node, value, ARRAYSIZE(value), 0));
        return value;
    }

    uint32_t GetDevicePort(DEVINST Node)
    {
        uint32_t port = 0;
        DEVPROPTYPE type{};
        ULONG size = sizeof(port);
        THROW_IF_CM_ERROR(CM_Get_DevNode_PropertyW(Node, &DEVPKEY_Device_Address, &type, reinterpret_cast<PBYTE>(&port), &size, 0));
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), size != sizeof(port) || (type != DEVPROP_TYPE_UINT32 && type != DEVPROP_TYPE_INT32));
        return port;
    }

    std::wstring GetDevicePropertyString(DEVINST Node, const DEVPROPKEY& Key, DEVPROPTYPE Expected = DEVPROP_TYPE_STRING)
    try
    {
        std::wstring text;
        DEVPROPTYPE type{};
        ULONG size = 0;
        auto result = CM_Get_DevNode_PropertyW(Node, &Key, &type, nullptr, &size, 0);
        if (result == CR_BUFFER_SMALL)
        {
            THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), size % sizeof(wchar_t) != 0);
            text.resize(size / sizeof(wchar_t));
            result = CM_Get_DevNode_PropertyW(Node, &Key, &type, reinterpret_cast<PBYTE>(text.data()), &size, 0);
        }
        if (result == CR_NO_SUCH_VALUE)
        {
            return {};
        }

        THROW_IF_CM_ERROR(result);
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), type != Expected);
        text.resize(size / sizeof(wchar_t));
        if (!text.empty())
        {
            THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), text.back() != L'\0');
            text.pop_back();
        }
        return text;
    }
    catch (...)
    {
        const auto hr = wil::ResultFromCaughtException();
        wchar_t instanceId[MAX_DEVICE_ID_LEN]{};
        const auto result = CM_Get_Device_IDW(Node, instanceId, ARRAYSIZE(instanceId), 0);

        WSL_LOG(
            "GetDevicePropertyStringFailed",
            TraceLoggingHResult(hr, "result"),
            TraceLoggingGuid(Key.fmtid, "PropertySet"),
            TraceLoggingUInt32(Key.pid, "PropertyId"),
            TraceLoggingWideString(result == CR_SUCCESS ? instanceId : L"", "InstanceId"));

        throw;
    }

    std::vector<std::wstring> GetDevicePropertyStrings(DEVINST Node, const DEVPROPKEY& Key)
    {
        return wsl::shared::string::Split(GetDevicePropertyString(Node, Key, DEVPROP_TYPE_STRING_LIST), L'\0');
    }

    void ForEachDeviceInterface(const GUID& Class, PCWSTR Instance, const auto& Callback)
    {
        const auto raw = SetupDiGetClassDevsW(&Class, Instance, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
        THROW_LAST_ERROR_IF(raw == INVALID_HANDLE_VALUE);
        DeviceInfoSet devices(raw);

        for (DWORD index = 0;; ++index)
        {
            SP_DEVICE_INTERFACE_DATA entry{sizeof(entry)};
            if (!SetupDiEnumDeviceInterfaces(devices.get(), nullptr, &Class, index, &entry))
            {
                const auto error = GetLastError();
                if (error == ERROR_NO_MORE_ITEMS)
                {
                    return;
                }
                THROW_WIN32(error);
            }

            // Query the detail size, then retrieve the interface path and device instance.
            DWORD size = 0;
            SetupDiGetDeviceInterfaceDetailW(devices.get(), &entry, nullptr, 0, &size, nullptr);
            const auto error = GetLastError();
            THROW_WIN32_IF(error, error != ERROR_INSUFFICIENT_BUFFER);

            std::vector<BYTE> buffer(size);
            auto* details = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buffer.data());
            details->cbSize = sizeof(*details);
            SP_DEVINFO_DATA node{sizeof(node)};
            THROW_IF_WIN32_BOOL_FALSE(SetupDiGetDeviceInterfaceDetailW(devices.get(), &entry, details, size, nullptr, &node));
            Callback(node.DevInst, details->DevicePath);
        }
    }

    std::vector<DeviceInterface> EnumerateDeviceInterfaces(const GUID& Class, PCWSTR Instance = nullptr)
    {
        std::vector<DeviceInterface> interfaces;
        ForEachDeviceInterface(
            Class, Instance, [&](DEVINST node, PCWSTR path) { interfaces.push_back({GetDeviceInstanceId(node), path}); });
        return interfaces;
    }

    std::vector<Hub> EnumerateHubs()
    {
        // Root and downstream hubs share the same interface class. Only root hubs have a host controller as their parent.
        const auto controllers = EnumerateDeviceInterfaces(GUID_DEVINTERFACE_USB_HOST_CONTROLLER);
        std::vector<Hub> hubs;
        ForEachDeviceInterface(GUID_DEVINTERFACE_USB_HUB, nullptr, [&](DEVINST node, PCWSTR path) {
            try
            {
                Hub hub{GetDeviceInstanceId(node), path};
                DEVINST parent{};
                THROW_IF_CM_ERROR(CM_Get_Parent(&parent, node, 0));
                auto parentId = GetDeviceInstanceId(parent);
                if (!std::ranges::any_of(
                        controllers, [&](const auto& controller) { return IsEqual(controller.InstanceId, parentId, true); }))
                {
                    hub.Location = PortLocation{std::move(parentId), GetDevicePort(node)};
                }
                hubs.push_back(std::move(hub));
            }
            CATCH_LOG()
        });

        return hubs;
    }

} // namespace

bool PortLocation::operator==(const PortLocation& Other) const
{
    return PortNumber == Other.PortNumber && IsEqual(HubInstanceId, Other.HubInstanceId, true);
}

PortId::PortId(std::wstring_view Value)
{
    const auto parse = [](std::wstring_view text) {
        THROW_HR_IF(E_INVALIDARG, text.empty());
        uint32_t result = 0;
        for (const auto digit : text)
        {
            THROW_HR_IF(E_INVALIDARG, digit < L'0' || digit > L'9');
            const auto number = static_cast<uint32_t>(digit - L'0');
            THROW_HR_IF(E_INVALIDARG, result > (std::numeric_limits<uint32_t>::max() - number) / 10);
            result = result * 10 + number;
        }

        return result;
    };

    for (const auto component : Value | std::views::split(L'.'))
    {
        const std::wstring_view text(component.begin(), component.end());
        Parts.push_back(parse(text));
    }
    THROW_HR_IF(E_INVALIDARG, Parts.size() < 2);
}

std::wstring PortId::ToString() const
{
    std::wstring result;
    for (const auto part : Parts)
    {
        if (!result.empty())
        {
            result += L'.';
        }
        result += std::to_wstring(part);
    }
    return result;
}

wil::srwlock Inventory::s_rootHubNumberingLock;
std::vector<std::wstring> Inventory::s_rootHubNumberingTable;

Inventory::Inventory(std::vector<Hub> Hubs) : Hubs(std::move(Hubs))
{
    std::vector<std::wstring> roots;
    for (const auto& hub : this->Hubs)
    {
        if (!hub.Location)
        {
            roots.push_back(hub.InstanceId);
        }
    }
    std::ranges::sort(roots);

    auto lock = s_rootHubNumberingLock.lock_exclusive();
    for (const auto& root : roots)
    {
        if (!std::ranges::any_of(s_rootHubNumberingTable, [&](const auto& id) { return IsEqual(id, root, true); }))
        {
            s_rootHubNumberingTable.push_back(root);
        }
    }
    m_rootHubs = s_rootHubNumberingTable;
}

Inventory Inventory::Enumerate()
{
    // Enumerate hubs first so physical devices can be identified by their parent.
    Inventory result(EnumerateHubs());

    const auto raw = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_PRESENT | DIGCF_ALLCLASSES);
    THROW_LAST_ERROR_IF(raw == INVALID_HANDLE_VALUE);
    DeviceInfoSet devices(raw);

    for (DWORD index = 0;; ++index)
    {
        SP_DEVINFO_DATA node{sizeof(node)};
        if (!SetupDiEnumDeviceInfo(devices.get(), index, &node))
        {
            const auto error = GetLastError();
            if (error == ERROR_NO_MORE_ITEMS)
            {
                return result;
            }
            THROW_WIN32(error);
        }

        try
        {
            // Keep devices directly connected to a hub; exclude hubs and composite functions.
            DEVINST parent{};
            THROW_IF_CM_ERROR(CM_Get_Parent(&parent, node.DevInst, 0));
            Device device;
            device.Location.HubInstanceId = GetDeviceInstanceId(parent);
            device.InstanceId = GetDeviceInstanceId(node.DevInst);
            if (!std::ranges::any_of(
                    result.Hubs, [&](const auto& hub) { return IsEqual(hub.InstanceId, device.Location.HubInstanceId, true); }) ||
                std::ranges::any_of(result.Hubs, [&](const auto& hub) { return IsEqual(hub.InstanceId, device.InstanceId, true); }))
            {
                continue;
            }

            const auto compatible = GetDevicePropertyStrings(node.DevInst, DEVPKEY_Device_CompatibleIds);
            if (std::ranges::any_of(
                    compatible, [](const auto& id) { return wsl::shared::string::StartsWith(id, c_hubClassPrefix, true); }))
            {
                continue;
            }

            // Read the device's physical port number on its parent hub.
            device.Location.PortNumber = GetDevicePort(node.DevInst);
            result.GetHubPath(device.Location.HubInstanceId);

            // Prefer the friendly name, then fall back to bus and device descriptions.
            device.Name = GetDevicePropertyString(node.DevInst, DEVPKEY_Device_FriendlyName);
            if (device.Name.empty())
            {
                device.Name = GetDevicePropertyString(node.DevInst, DEVPKEY_Device_BusReportedDeviceDesc);
            }
            if (device.Name.empty())
            {
                device.Name = GetDevicePropertyString(node.DevInst, DEVPKEY_Device_DeviceDesc);
            }

            device.HardwareIds = GetDevicePropertyStrings(node.DevInst, DEVPKEY_Device_HardwareIds);
            device.Service = GetDevicePropertyString(node.DevInst, DEVPKEY_Device_Service);
            ULONG problemCode = 0;
            THROW_IF_CM_ERROR(CM_Get_DevNode_Status(&device.Status, &problemCode, node.DevInst, 0));
            for (auto& entry : EnumerateDeviceInterfaces(GUID_DEVINTERFACE_USB_DEVICE, device.InstanceId.c_str()))
            {
                device.InterfacePaths.push_back(std::move(entry.InterfacePath));
            }

            result.Devices.push_back(std::move(device));
        }
        CATCH_LOG()
    }
}

std::vector<const Hub*> Inventory::GetHubPath(std::wstring_view InstanceId) const
{
    std::vector<const Hub*> path;
    for (;;)
    {
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), InstanceId.empty());
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), path.size() >= Hubs.size());
        const auto hub = std::ranges::find_if(Hubs, [&](const auto& value) { return IsEqual(value.InstanceId, InstanceId, true); });
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), hub == Hubs.end());
        path.push_back(&*hub);
        if (!hub->Location)
        {
            break;
        }

        InstanceId = hub->Location->HubInstanceId;
    }

    std::ranges::reverse(path);
    return path;
}

PortId Inventory::GetPortId(const PortLocation& Location) const
{
    const auto path = GetHubPath(Location.HubInstanceId);
    const auto root = std::ranges::find_if(m_rootHubs, [&](const auto& id) { return IsEqual(id, path.front()->InstanceId, true); });
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), root == m_rootHubs.end());

    PortId result;
    result.Parts.push_back(gsl::narrow_cast<uint32_t>(std::distance(m_rootHubs.begin(), root) + 1));
    for (const auto* hub : path | std::views::drop(1))
    {
        result.Parts.push_back(hub->Location->PortNumber);
    }
    result.Parts.push_back(Location.PortNumber);
    return result;
}

PortLocation Inventory::ResolvePortId(const PortId& Port) const
{
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), Port.Parts.size() < 2);
    const auto rootNumber = Port.Parts.front();
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), rootNumber < 1 || rootNumber > m_rootHubs.size());

    auto hub = std::ranges::find_if(
        Hubs, [&](const auto& value) { return !value.Location && IsEqual(value.InstanceId, m_rootHubs[rootNumber - 1], true); });
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), hub == Hubs.end());
    for (const auto port : Port.Parts | std::views::drop(1) | std::views::take(Port.Parts.size() - 2))
    {
        hub = std::ranges::find(Hubs, PortLocation{hub->InstanceId, port}, &Hub::Location);
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), hub == Hubs.end());
    }
    return {hub->InstanceId, Port.Parts.back()};
}

bool Device::IsRedirected() const
{
    return std::ranges::any_of(HardwareIds, [](const auto& id) { return IsEqual(id, uxd::c_winusbHardwareId, true); });
}

bool Device::IsReady() const
{
    return IsRedirected() && IsEqual(Service, L"WINUSB", true) && WI_IsFlagSet(Status, DN_STARTED) &&
           WI_IsFlagClear(Status, DN_HAS_PROBLEM) && !InterfacePaths.empty();
}

std::optional<std::wstring> Device::ProbeWinUsb() const
{
    if (!IsReady())
    {
        return {};
    }

    const auto& path = InterfacePaths.front();
    wil::unique_hfile file(CreateFileW(
        path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
    THROW_LAST_ERROR_IF_MSG(!file, "Opening USB device '%ls'", path.c_str());

    WinUsbHandle usb;
    THROW_IF_WIN32_BOOL_FALSE_MSG(WinUsb_Initialize(file.get(), usb.put()), "Initializing WinUSB device '%ls'", path.c_str());
    return path;
}

bool Device::HasUnsupportedClass() const
{
    THROW_HR_IF(E_INVALIDARG, InstanceId.empty());

    auto instanceId = InstanceId;
    DEVINST node{};
    THROW_IF_CM_ERROR(CM_Locate_DevNodeW(&node, instanceId.data(), CM_LOCATE_DEVNODE_NORMAL));

    std::vector<DEVINST> pending{node};
    while (!pending.empty())
    {
        const auto current = pending.back();
        pending.pop_back();

        const auto compatible = GetDevicePropertyStrings(current, DEVPKEY_Device_CompatibleIds);
        if (std::ranges::any_of(compatible, [](std::wstring_view compatibleId) {
                const auto deviceClass = compatibleId.substr(0, compatibleId.find(L'&'));
                return IsEqual(deviceClass, c_audioClassPrefix, true) || IsEqual(deviceClass, c_videoClassPrefix, true);
            }))
        {
            return true;
        }

        DEVINST child{};
        auto result = CM_Get_Child(&child, current, 0);
        while (result == CR_SUCCESS)
        {
            pending.push_back(child);
            result = CM_Get_Sibling(&child, child, 0);
        }
        if (result != CR_NO_SUCH_DEVNODE)
        {
            THROW_IF_CM_ERROR(result);
        }
    }
    return false;
}

void GrantDeviceAccess(const std::wstring& InterfacePath, PSID UserSid)
{
    THROW_HR_IF(E_INVALIDARG, UserSid == nullptr || !IsValidSid(UserSid));

    wil::unique_hfile file(CreateFileW(
        InterfacePath.c_str(), READ_CONTROL | WRITE_DAC, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
    THROW_LAST_ERROR_IF_MSG(!file, "Opening USB device '%ls' to set permissions", InterfacePath.c_str());

    BYTE systemSid[SECURITY_MAX_SID_SIZE]{};
    BYTE adminSid[SECURITY_MAX_SID_SIZE]{};
    DWORD size = sizeof(systemSid);
    THROW_IF_WIN32_BOOL_FALSE(CreateWellKnownSid(WinLocalSystemSid, nullptr, systemSid, &size));
    size = sizeof(adminSid);
    THROW_IF_WIN32_BOOL_FALSE(CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, adminSid, &size));

    const auto makeAccess = [](PSID sid, DWORD permissions) {
        EXPLICIT_ACCESSW access{};
        access.grfAccessPermissions = permissions;
        access.grfAccessMode = SET_ACCESS;
        access.grfInheritance = NO_INHERITANCE;
        BuildTrusteeWithSidW(&access.Trustee, sid);
        return access;
    };
    EXPLICIT_ACCESSW access[] = {
        makeAccess(systemSid, GENERIC_ALL), makeAccess(adminSid, GENERIC_ALL), makeAccess(UserSid, GENERIC_READ | GENERIC_WRITE)};

    wil::unique_hlocal_ptr<ACL> acl;
    THROW_IF_WIN32_ERROR(SetEntriesInAclW(ARRAYSIZE(access), access, nullptr, wil::out_param(acl)));
    THROW_IF_WIN32_ERROR(SetSecurityInfo(file.get(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, acl.get(), nullptr));
}

void CyclePort(const PortLocation& Location)
{
    const auto hubs = EnumerateDeviceInterfaces(GUID_DEVINTERFACE_USB_HUB, Location.HubInstanceId.c_str());
    THROW_WIN32_IF(ERROR_NOT_FOUND, hubs.empty());
    wil::unique_hfile file(CreateFileW(
        hubs.front().InterfacePath.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
    THROW_LAST_ERROR_IF_MSG(!file, "Opening USB hub '%ls'", Location.HubInstanceId.c_str());

    USB_CYCLE_PORT_PARAMS parameters{};
    parameters.ConnectionIndex = Location.PortNumber;
    DWORD returned = 0;
    THROW_IF_WIN32_BOOL_FALSE_MSG(
        DeviceIoControl(file.get(), IOCTL_USB_HUB_CYCLE_PORT, &parameters, sizeof(parameters), &parameters, sizeof(parameters), &returned, nullptr),
        "Cycling USB hub '%ls' port %u",
        Location.HubInstanceId.c_str(),
        Location.PortNumber);
    THROW_HR_IF_MSG(
        HRESULT_FROM_WIN32(ERROR_GEN_FAILURE),
        parameters.StatusReturned != 0,
        "Cycling USB hub '%ls' port %u failed with USB status 0x%08X",
        Location.HubInstanceId.c_str(),
        Location.PortNumber,
        parameters.StatusReturned);
}

} // namespace wsl::windows::common::usb