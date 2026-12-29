// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "UsbManager.h"
#include "UsbDevice.h"
#include "UsbUxdRegistry.h"
#include "registry.hpp"
#include "stringshared.h"
#include "wslutil.h"
#include <usbiodef.h>
#include <utility>

namespace wsl::windows::common::usb {

using wsl::shared::string::GuidToString;
using wsl::shared::string::IsEqual;

namespace {

    constexpr wchar_t c_journalPath[] = LXSS_REGISTRY_PATH L"\\Usb";
    constexpr DWORD c_readyTimeoutMs = 30000;
    constexpr DWORD c_reappearanceTimeoutMs = 5000;

    wil::unique_hkey CreateJournalKey(HKEY JournalRoot)
    {
        auto key = registry::CreateKey(JournalRoot, c_journalPath, KEY_READ | KEY_WRITE | WRITE_DAC);
        wil::unique_hlocal security;
        THROW_IF_WIN32_BOOL_FALSE(ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;KA;;;SY)(A;;KA;;;BA)", SDDL_REVISION_1, security.put(), nullptr));
        THROW_IF_WIN32_ERROR(
            RegSetKeySecurity(key.get(), DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, security.get()));
        return key;
    }

    bool HasValidReservationWithId(const PortLocation& Location, const GUID& Id)
    {
        const auto reservation = uxd::ReadReservation(Location);
        return reservation && uxd::OwnsReservation(Id, *reservation) && uxd::IsMappingValid(Id);
    }

    const Device* FindDeviceAtPort(const Inventory& Current, const PortLocation& Location)
    {
        const auto device = std::ranges::find(Current.Devices, Location, &Device::Location);
        return device == Current.Devices.end() ? nullptr : &*device;
    }

    void RemoveJournalEntry(HKEY Journal, const GUID& Id)
    {
        const auto error = RegDeleteValueW(Journal, GuidToString<wchar_t>(Id).c_str());
        if (error != ERROR_FILE_NOT_FOUND)
        {
            THROW_IF_WIN32_ERROR(error);
        }
    }

    bool ReleaseReservation(const PortLocation& Location, const GUID& Id)
    {
        const bool removed = uxd::RemoveReservationIfIdMatches(Location, Id);
        if (removed)
        {
            CyclePort(Location);
        }

        uxd::RemoveMapping(Id);
        return removed;
    }

} // namespace

Manager::~Manager()
{
    Stop();
}

void Manager::CleanupReservations(HKEY JournalRoot) noexcept
try
{
    auto [journal, result] = registry::OpenKeyNoThrow(JournalRoot, c_journalPath, KEY_READ | KEY_WRITE);
    if (result == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) || result == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND))
    {
        return;
    }
    THROW_IF_FAILED(result);

    std::vector<GUID> reservationIds;
    for (const auto& [name, type] : registry::EnumValues(journal.get()))
    {
        try
        {
            GUID id{};
            THROW_IF_FAILED(CLSIDFromString(name.c_str(), &id));
            THROW_WIN32_IF(ERROR_INVALID_DATA, IsEqualGUID(id, GUID_NULL));
            reservationIds.push_back(id);
        }
        CATCH_LOG_MSG("Reading USB journal entry '%ls'", name.c_str())
    }

    const auto reservations = uxd::FindReservations(reservationIds);
    for (const auto& id : reservationIds)
    {
        try
        {
            const auto match =
                std::ranges::find_if(reservations, [&](const auto& entry) { return IsEqualGUID(entry.second.PnpGuid, id); });
            if (match != reservations.end())
            {
                ReleaseReservation(match->first, id);
            }
            else
            {
                uxd::RemoveMapping(id);
            }

            RemoveJournalEntry(journal.get(), id);
        }
        CATCH_LOG_MSG("Recovering USB reservation '%ls'", GuidToString<wchar_t>(id).c_str())
    }
}
CATCH_LOG()

void Manager::Start(HKEY JournalRoot)
{
    auto lifecycleLock = m_lifecycleLock.lock_exclusive();
    THROW_HR_IF(CO_E_SERVER_STOPPING, m_stop.is_signaled());
    if (m_worker.joinable())
    {
        return;
    }

    auto journal = CreateJournalKey(JournalRoot);
    NotificationHandle interfaceNotification;
    NotificationHandle instanceNotification;

    CM_NOTIFY_FILTER filter{};
    filter.cbSize = sizeof(filter);
    filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
    filter.u.DeviceInterface.ClassGuid = GUID_DEVINTERFACE_USB_DEVICE;
    THROW_IF_WIN32_ERROR(CM_MapCrToWin32Err(
        CM_Register_Notification(&filter, this, OnDeviceNotification, interfaceNotification.put()), ERROR_GEN_FAILURE));

    filter = {};
    filter.cbSize = sizeof(filter);
    filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINSTANCE;
    filter.Flags = CM_NOTIFY_FILTER_FLAG_ALL_DEVICE_INSTANCES;
    THROW_IF_WIN32_ERROR(CM_MapCrToWin32Err(
        CM_Register_Notification(&filter, this, OnDeviceNotification, instanceNotification.put()), ERROR_GEN_FAILURE));

    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(CO_E_SERVER_STOPPING, m_stop.is_signaled());
    m_worker = std::thread([this]() { RunDeviceRemovalWorker(); });
    m_journal = std::move(journal);
    m_interfaceNotification = std::move(interfaceNotification);
    m_instanceNotification = std::move(instanceNotification);
}

void Manager::Cancel() noexcept
{
    m_stop.SetEvent();
}

void Manager::Stop() noexcept
try
{
    Cancel();
    auto lifecycleLock = m_lifecycleLock.lock_exclusive();
    if (!m_worker.joinable())
    {
        return;
    }

    m_interfaceNotification.reset();
    m_instanceNotification.reset();
    m_worker.join();

    auto lock = m_lock.lock_exclusive();
    for (auto& record : m_records)
    {
        try
        {
            ReleaseReservationIfOwned(record);
        }
        CATCH_LOG_MSG("Releasing USB hub '%ls' port %u", record.Location.HubInstanceId.c_str(), record.Location.PortNumber)
    }
    m_records.clear();
    m_journal.reset();
}
CATCH_LOG()

bool Manager::WaitForDeviceChange(ULONGLONG Deadline) const
{
    const auto now = GetTickCount64();
    if (now >= Deadline)
    {
        return false;
    }

    const HANDLE events[] = {m_stop.get(), m_changed.get()};
    const auto wait = WaitForMultipleObjects(ARRAYSIZE(events), events, FALSE, gsl::narrow_cast<DWORD>(Deadline - now));
    THROW_LAST_ERROR_IF(wait == WAIT_FAILED);
    return wait == WAIT_OBJECT_0 + 1;
}

void Manager::WaitForWinUsbDevice(Record& Value) const
{
    const auto& location = Value.Location;
    const auto deadline = GetTickCount64() + c_readyTimeoutMs;

    // This naive wait can time out if the device returns with its original driver.
    // Correlating PnP events across the port cycle could detect failed redirection sooner.
    do
    {
        THROW_HR_IF(CO_E_SERVER_STOPPING, m_stop.is_signaled());

        const auto inventory = Inventory::Enumerate();
        if (const auto* current = FindDeviceAtPort(inventory, location))
        {
            if (auto path = current->ProbeWinUsb())
            {
                Value.RedirectedInstanceId = current->InstanceId;
                Value.InterfacePath = std::move(*path);
                return;
            }
        }
    } while (WaitForDeviceChange(deadline));

    THROW_HR_IF(CO_E_SERVER_STOPPING, m_stop.is_signaled());
    THROW_WIN32_MSG(ERROR_TIMEOUT, "Waiting for WinUSB on hub '%ls' port %u", location.HubInstanceId.c_str(), location.PortNumber);
}

void Manager::WaitForDeviceReappearance(const PortLocation& Location) const noexcept
try
{
    const auto deadline = GetTickCount64() + c_reappearanceTimeoutMs;
    while (!m_stop.is_signaled())
    {
        const auto inventory = Inventory::Enumerate();
        const auto* current = FindDeviceAtPort(inventory, Location);
        if ((current && !current->IsRedirected()) || !WaitForDeviceChange(deadline))
        {
            return;
        }
    }
}
CATCH_LOG_MSG("Waiting for USB hub '%ls' port %u to return to Windows", Location.HubInstanceId.c_str(), Location.PortNumber)

bool Manager::ReleaseReservationIfOwned(Record& Value)
{
    const bool cycled = ReleaseReservation(Value.Location, Value.Id);
    RemoveJournalEntry(m_journal.get(), Value.Id);
    return cycled;
}

DWORD CALLBACK Manager::OnDeviceNotification(HCMNOTIFICATION, PVOID Context, CM_NOTIFY_ACTION Action, PCM_NOTIFY_EVENT_DATA Data, DWORD) noexcept
{
    const bool instance = Action == CM_NOTIFY_ACTION_DEVICEINSTANCEENUMERATED ||
                          Action == CM_NOTIFY_ACTION_DEVICEINSTANCESTARTED || Action == CM_NOTIFY_ACTION_DEVICEINSTANCEREMOVED;
    const bool removed = Action == CM_NOTIFY_ACTION_DEVICEINSTANCEREMOVED || Action == CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL;
    if (!instance && Action != CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL && !removed)
    {
        return ERROR_SUCCESS;
    }

    auto& manager = *static_cast<Manager*>(Context);
    const auto* identifier = instance ? Data->u.DeviceInstance.InstanceId : Data->u.DeviceInterface.SymbolicLink;
    try
    {
        if (instance && !wsl::shared::string::StartsWith(identifier, L"USB\\", true))
        {
            return ERROR_SUCCESS;
        }

        if (removed)
        {
            auto lock = manager.m_removalQueueLock.lock_exclusive();
            manager.m_removals.push_back({identifier, instance});
            manager.m_work.SetEvent();
        }
    }
    CATCH_LOG_MSG("Queueing USB notification for '%ls'", identifier)
    manager.m_changed.SetEvent();
    return ERROR_SUCCESS;
}

void Manager::RunDeviceRemovalWorker() noexcept
try
{
    auto initialize = wil::CoInitializeEx(COINIT_MULTITHREADED);
    const HANDLE events[] = {m_stop.get(), m_work.get()};
    for (;;)
    {
        const auto wait = WaitForMultipleObjects(ARRAYSIZE(events), events, FALSE, INFINITE);
        THROW_LAST_ERROR_IF(wait == WAIT_FAILED);
        if (wait == WAIT_OBJECT_0)
        {
            return;
        }

        try
        {
            std::vector<Removal> removals;
            {
                auto lock = m_removalQueueLock.lock_exclusive();
                removals.swap(m_removals);
            }

            std::list<Record> removed;
            {
                auto lock = m_lock.lock_exclusive();
                for (auto next = m_records.begin(); next != m_records.end();)
                {
                    const auto record = next++;
                    if (!std::ranges::any_of(removals, [&](const auto& removal) {
                            return IsEqual(removal.Identifier, removal.IsInstance ? record->RedirectedInstanceId : record->InterfacePath, true);
                        }))
                    {
                        continue;
                    }

                    try
                    {
                        // The WinUSB driver removes the port reservation when the device is unplugged
                        // (DeleteOnDisconnect) or disabled (DeleteOnReload).
                        uxd::RemoveMapping(record->Id);
                        RemoveJournalEntry(m_journal.get(), record->Id);
                    }
                    CATCH_LOG_MSG("Cleaning up removed USB device '%ls'", record->RedirectedInstanceId.c_str())

                    removed.splice(removed.end(), m_records, record);
                }
            }

            for (const auto& record : removed)
            {
                if (record.OnRemoval && !m_stop.is_signaled())
                {
                    try
                    {
                        record.OnRemoval(record.Id);
                    }
                    CATCH_LOG()
                }
            }
        }
        CATCH_LOG()
    }
}
CATCH_LOG()

DeviceReservation Manager::Reserve(PSID UserSid, const PortId& Port, RemovalCallback OnRemoval)
{
    THROW_HR_IF(E_INVALIDARG, !OnRemoval);
    const auto sid = wslutil::SidToString(UserSid);
    auto lock = m_lock.lock_exclusive();
    THROW_HR_IF(CO_E_SERVER_STOPPING, m_stop.is_signaled());
    THROW_HR_IF(E_UNEXPECTED, !m_journal);

    const auto inventory = Inventory::Enumerate();
    const auto location = inventory.ResolvePortId(Port);
    const auto existing = FindReservationRecord(location);
    if (existing != m_records.end())
    {
        THROW_HR_IF(E_ACCESSDENIED, existing->OwnerSid != sid.get());
        THROW_WIN32(ERROR_ALREADY_EXISTS);
    }

    const auto* source = FindDeviceAtPort(inventory, location);
    THROW_WIN32_IF(ERROR_NOT_FOUND, !source);
    THROW_WIN32_IF(ERROR_NOT_SUPPORTED, source->HasUnsupportedClass());
    THROW_WIN32_IF(ERROR_BUSY, uxd::HasReservation(location) || source->IsRedirected());

    GUID id{};
    THROW_IF_FAILED(CoCreateGuid(&id));
    const auto record = m_records.emplace(
        m_records.end(),
        Record{
            .Id = id,
            .Location = location,
            .OwnerSid = sid.get(),
            .OriginalName = source->Name,
            .OriginalInstanceId = source->InstanceId,
            .OnRemoval = std::move(OnRemoval)});
    bool journaled = false;
    auto rollback = wil::scope_exit_log(WI_DIAGNOSTICS_INFO, [&] {
        if (journaled)
        {
            record->OnRemoval = {};
            ReleaseReservationIfOwned(*record);
        }
        m_records.erase(record);
    });

    registry::WriteString(m_journal.get(), nullptr, GuidToString<wchar_t>(id).c_str(), L"");
    journaled = true;
    THROW_IF_WIN32_ERROR(RegFlushKey(m_journal.get()));
    uxd::CreateMapping(id);
    uxd::PublishReservation(location, id);
    CyclePort(location);
    WaitForWinUsbDevice(*record);
    GrantDeviceAccess(record->InterfacePath, UserSid);

    DeviceReservation result{id, Port, record->RedirectedInstanceId};
    rollback.release();
    return result;
}

void Manager::Release(PSID UserSid, const GUID& ReservationId, bool WaitForReappearance)
{
    const auto sid = wslutil::SidToString(UserSid);
    auto lock = m_lock.lock_exclusive();
    const auto record = FindReservationRecord(ReservationId);
    if (record == m_records.end())
    {
        return;
    }

    THROW_HR_IF(E_ACCESSDENIED, record->OwnerSid != sid.get());
    const bool cycled = ReleaseReservationIfOwned(*record);
    if (WaitForReappearance && cycled)
    {
        WaitForDeviceReappearance(record->Location);
    }
    m_records.erase(record);
}

GUID Manager::GetReservationId(PSID UserSid, const PortId& Port)
{
    const auto sid = wslutil::SidToString(UserSid);
    auto lock = m_lock.lock_shared();
    THROW_HR_IF(CO_E_SERVER_STOPPING, m_stop.is_signaled());

    const auto record = FindReservationRecord(Inventory::Enumerate().ResolvePortId(Port));
    THROW_WIN32_IF(ERROR_NOT_FOUND, record == m_records.end());
    THROW_HR_IF(E_ACCESSDENIED, record->OwnerSid != sid.get());
    return record->Id;
}

bool Manager::IsValid(PSID UserSid, const GUID& ReservationId)
{
    const auto sid = wslutil::SidToString(UserSid);
    auto lock = m_lock.lock_shared();
    THROW_HR_IF(CO_E_SERVER_STOPPING, m_stop.is_signaled());

    const auto record = FindReservationRecord(ReservationId);
    if (record == m_records.end())
    {
        return false;
    }

    THROW_HR_IF(E_ACCESSDENIED, record->OwnerSid != sid.get());
    return HasValidReservationWithId(record->Location, record->Id);
}

std::vector<Manager::DeviceInfo> Manager::List(PSID UserSid, const Inventory& Current)
{
    using State = DeviceInfo::State;
    const auto sid = wslutil::SidToString(UserSid);
    auto lock = m_lock.lock_shared();
    THROW_HR_IF(CO_E_SERVER_STOPPING, m_stop.is_signaled());

    std::vector<DeviceInfo> result;
    result.reserve(Current.Devices.size());
    for (const auto& device : Current.Devices)
    {
        const auto record = FindReservationRecord(device.Location);
        const bool hasRecord = record != m_records.end();
        auto state = State::Available;
        try
        {
            if (device.HasUnsupportedClass())
            {
                state = State::Unsupported;
            }
            else if (hasRecord || device.IsRedirected() || uxd::HasReservation(device.Location))
            {
                state = State::Unavailable;
            }
        }
        catch (...)
        {
            LOG_CAUGHT_EXCEPTION_MSG("Listing USB device '%ls'", device.InstanceId.c_str());
            continue;
        }

        std::optional<GUID> reservationId;
        if (state == State::Unavailable && hasRecord && record->OwnerSid == sid.get())
        {
            try
            {
                if (HasValidReservationWithId(record->Location, record->Id))
                {
                    state = State::Reserved;
                    reservationId = record->Id;
                }
            }
            CATCH_LOG_MSG("Validating USB reservation for '%ls'", device.InstanceId.c_str())
        }

        result.push_back(
            {device.Location,
             hasRecord && !record->OriginalName.empty() ? record->OriginalName : device.Name,
             hasRecord && !record->OriginalInstanceId.empty() ? record->OriginalInstanceId : device.InstanceId,
             state,
             reservationId});
    }
    return result;
}

std::list<Manager::Record>::iterator Manager::FindReservationRecord(const PortLocation& Location)
{
    return std::ranges::find(m_records, Location, &Record::Location);
}

std::list<Manager::Record>::iterator Manager::FindReservationRecord(const GUID& ReservationId)
{
    return std::ranges::find(m_records, ReservationId, &Record::Id);
}

} // namespace wsl::windows::common::usb