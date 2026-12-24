// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "UsbManager.h"
#include "UsbDevice.h"
#include "UsbUxdRegistry.h"
#include "registry.hpp"
#include "stringshared.h"
#include "wslutil.h"
#include <nlohmann/json.hpp>
#include <usbiodef.h>
#include <utility>

namespace wsl::windows::common::usb {

using wsl::shared::string::GuidToString;
using wsl::shared::string::IsEqual;
using wsl::shared::string::MultiByteToWide;
using wsl::shared::string::WideToMultiByte;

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

    std::wstring GetOwnerSid(PSID UserSid)
    {
        THROW_HR_IF(E_INVALIDARG, UserSid == nullptr || !IsValidSid(UserSid));
        return wslutil::SidToString(UserSid).get();
    }

    bool MatchesRecordedReservation(const PortLocation& Location, const GUID& Id)
    {
        const auto reservation = uxd::ReadReservation(Location);
        return reservation && uxd::OwnsReservation(Id, *reservation) && uxd::IsMappingValid(Id);
    }

    const Device* FindDeviceAtPort(const Inventory& Current, const PortLocation& Location)
    {
        const auto device = std::ranges::find(Current.Devices, Location, &Device::Location);
        return device == Current.Devices.end() ? nullptr : &*device;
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

    auto records = LoadReservationRecords(journal.get());
    CleanupRecords(records, journal.get());
}
CATCH_LOG()

void Manager::CleanupRecords(std::list<Record>& Records, HKEY Journal) noexcept
{
    for (auto& record : Records)
    {
        try
        {
            ReleaseReservation(record, Journal);
        }
        CATCH_LOG_MSG("Recovering USB hub '%ls' port %u", record.Location.HubInstanceId.c_str(), record.Location.PortNumber)
    }
}

void Manager::ThrowIfStopping() const
{
    THROW_HR_IF(CO_E_SERVER_STOPPING, m_stop.is_signaled());
}

void Manager::Start(HKEY JournalRoot)
{
    auto lifecycleLock = m_lifecycleLock.lock_exclusive();
    ThrowIfStopping();
    if (m_worker.joinable())
    {
        return;
    }

    auto journal = CreateJournalKey(JournalRoot);
    auto records = LoadReservationRecords(journal.get());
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
    ThrowIfStopping();
    m_worker = std::thread([this]() { RunNotificationWorker(); });
    m_records.swap(records);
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
    CleanupRecords(m_records, m_journal.get());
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
    do
    {
        ThrowIfStopping();
        THROW_HR_IF_MSG(
            E_CHANGED_STATE,
            !MatchesRecordedReservation(location, Value.Id),
            "Lost reservation for USB hub '%ls' port %u",
            location.HubInstanceId.c_str(),
            location.PortNumber);

        const auto inventory = Inventory::Enumerate();
        if (const auto* current = FindDeviceAtPort(inventory, location))
        {
            if (auto path = current->ProbeWinUsb())
            {
                Value.InstanceId = current->InstanceId;
                Value.InterfacePath = std::move(*path);
                return;
            }
        }
    } while (WaitForDeviceChange(deadline));

    ThrowIfStopping();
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

std::list<Manager::Record> Manager::LoadReservationRecords(HKEY Journal)
{
    std::list<Record> records;
    for (const auto& [name, type] : registry::EnumValues(Journal))
    {
        try
        {
            THROW_WIN32_IF(ERROR_INVALID_DATA, type != REG_SZ);
            Record record;
            THROW_IF_FAILED(CLSIDFromString(name.c_str(), &record.Id));
            THROW_WIN32_IF(ERROR_INVALID_DATA, IsEqualGUID(record.Id, GUID_NULL));

            const auto json = nlohmann::json::parse(WideToMultiByte(registry::ReadString(Journal, nullptr, name.c_str())));
            record.Location.HubInstanceId = MultiByteToWide(json.at("Hub").get<std::string>());
            record.Location.PortNumber = json.at("Port").get<uint32_t>();
            record.OwnerSid = MultiByteToWide(json.at("OwnerSid").get<std::string>());
            records.push_back(std::move(record));
        }
        CATCH_LOG_MSG("Reading USB reservation '%ls'", name.c_str())
    }
    return records;
}

void Manager::WriteReservationRecord(const Record& Value)
{
    const nlohmann::json record{
        {"Hub", WideToMultiByte(Value.Location.HubInstanceId)},
        {"Port", Value.Location.PortNumber},
        {"OwnerSid", WideToMultiByte(Value.OwnerSid)}};

    const auto text = MultiByteToWide(record.dump());
    registry::WriteString(m_journal.get(), nullptr, GuidToString<wchar_t>(Value.Id).c_str(), text.c_str());
}

bool Manager::ReleaseReservation(Record& Value, HKEY Journal)
{
    Value.Active = false;
    const bool removed = uxd::RemoveReservationIfIdMatches(Value.Location, Value.Id);
    if (removed)
    {
        CyclePort(Value.Location);
    }

    uxd::RemoveMapping(Value.Id);
    const auto error = RegDeleteValueW(Journal, GuidToString<wchar_t>(Value.Id).c_str());
    if (error != ERROR_FILE_NOT_FOUND)
    {
        THROW_IF_WIN32_ERROR(error);
    }
    THROW_IF_WIN32_ERROR(RegFlushKey(Journal));
    return removed;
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
            auto lock = manager.m_notificationLock.lock_exclusive();
            manager.m_removals.push_back({identifier, instance});
            manager.m_work.SetEvent();
        }
    }
    CATCH_LOG_MSG("Queueing USB notification for '%ls'", identifier)
    manager.m_changed.SetEvent();
    return ERROR_SUCCESS;
}

void Manager::ProcessDeviceRemovals()
{
    std::vector<Removal> removals;
    {
        auto lock = m_notificationLock.lock_exclusive();
        removals.swap(m_removals);
    }

    for (auto& record : m_records)
    {
        if (std::ranges::any_of(removals, [&](const auto& removal) {
                return IsEqual(removal.Identifier, removal.IsInstance ? record.InstanceId : record.InterfacePath, true);
            }))
        {
            record.Active = false;
            record.Removed = true;
        }
    }
}

void Manager::RunNotificationWorker() noexcept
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
            std::vector<std::pair<GUID, RemovalCallback>> notifications;
            {
                auto lock = m_lock.lock_exclusive();
                ProcessDeviceRemovals();
                for (auto& record : m_records)
                {
                    if (record.Removed)
                    {
                        notifications.emplace_back(record.Id, std::exchange(record.OnRemoval, {}));
                    }
                }
            }

            for (const auto& [reservationId, callback] : notifications)
            {
                if (m_stop.is_signaled())
                {
                    return;
                }

                if (callback)
                {
                    try
                    {
                        callback(reservationId);
                    }
                    CATCH_LOG()
                }

                auto lock = m_lock.lock_exclusive();
                const auto record = FindReservationRecord(reservationId);
                if (record != m_records.end())
                {
                    try
                    {
                        ReleaseReservation(*record, m_journal.get());
                        m_records.erase(record);
                    }
                    CATCH_LOG_MSG("Releasing removed USB device '%ls'", record->InstanceId.c_str())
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
    auto sid = GetOwnerSid(UserSid);
    auto lock = m_lock.lock_exclusive();
    ThrowIfStopping();
    THROW_HR_IF(E_UNEXPECTED, !m_journal);
    ProcessDeviceRemovals();

    const auto inventory = Inventory::Enumerate();
    const auto location = inventory.ResolvePortId(Port);
    const auto existing = FindReservationRecord(location);
    if (existing != m_records.end())
    {
        THROW_HR_IF(E_ACCESSDENIED, existing->OwnerSid != sid);
        THROW_WIN32_IF(ERROR_ALREADY_EXISTS, existing->Active && ValidateReservation(*existing));
        THROW_WIN32(ERROR_BUSY);
    }

    const auto* source = FindDeviceAtPort(inventory, location);
    THROW_WIN32_IF(ERROR_NOT_FOUND, !source);
    THROW_WIN32_IF(ERROR_BUSY, uxd::HasReservation(location) || source->IsRedirected());

    GUID id{};
    THROW_IF_FAILED(CoCreateGuid(&id));
    const auto record = m_records.emplace(
        m_records.end(), Record{.Id = id, .Location = location, .OwnerSid = std::move(sid), .OnRemoval = std::move(OnRemoval)});
    bool journaled = false;
    auto rollback = wil::scope_exit([&] {
        if (journaled)
        {
            record->OnRemoval = {};
            try
            {
                ReleaseReservation(*record, m_journal.get());
            }
            catch (...)
            {
                LOG_CAUGHT_EXCEPTION_MSG("Rolling back USB hub '%ls' port %u", location.HubInstanceId.c_str(), location.PortNumber);
                record->Removed = true;
                m_work.SetEvent();
                return;
            }
        }
        m_records.erase(record);
    });

    WriteReservationRecord(*record);
    journaled = true;
    THROW_IF_WIN32_ERROR(RegFlushKey(m_journal.get()));
    uxd::CreateMapping(id);
    uxd::PublishReservation(location, id);
    CyclePort(location);
    WaitForWinUsbDevice(*record);
    GrantDeviceAccess(record->InterfacePath, UserSid);

    DeviceReservation result{id, Port, record->InstanceId};
    rollback.release();
    return result;
}

void Manager::Commit(PSID UserSid, const GUID& ReservationId)
{
    const auto sid = GetOwnerSid(UserSid);
    auto lock = m_lock.lock_exclusive();
    ThrowIfStopping();
    ProcessDeviceRemovals();

    const auto record = FindReservationRecord(ReservationId);
    THROW_HR_IF(E_CHANGED_STATE, record == m_records.end());
    THROW_HR_IF(E_ACCESSDENIED, record->OwnerSid != sid);
    THROW_WIN32_IF(ERROR_DEVICE_NOT_CONNECTED, !ValidateReservation(*record));
    record->Active = true;
}

void Manager::Release(PSID UserSid, const GUID& ReservationId, bool WaitForReappearance)
{
    const auto sid = GetOwnerSid(UserSid);
    auto lock = m_lock.lock_exclusive();
    const auto record = FindReservationRecord(ReservationId);
    if (record == m_records.end())
    {
        return;
    }

    THROW_HR_IF(E_ACCESSDENIED, record->OwnerSid != sid);
    const bool cycled = ReleaseReservation(*record, m_journal.get());
    if (WaitForReappearance && cycled)
    {
        WaitForDeviceReappearance(record->Location);
    }
    m_records.erase(record);
}

GUID Manager::GetReservationId(PSID UserSid, const PortId& Port)
{
    const auto sid = GetOwnerSid(UserSid);
    auto lock = m_lock.lock_exclusive();
    ThrowIfStopping();
    ProcessDeviceRemovals();

    const auto record = FindReservationRecord(Inventory::Enumerate().ResolvePortId(Port));
    THROW_WIN32_IF(ERROR_NOT_FOUND, record == m_records.end());
    THROW_HR_IF(E_ACCESSDENIED, record->OwnerSid != sid);
    return record->Id;
}

bool Manager::IsValid(PSID UserSid, const GUID& ReservationId)
{
    const auto sid = GetOwnerSid(UserSid);
    auto lock = m_lock.lock_exclusive();
    ThrowIfStopping();
    ProcessDeviceRemovals();

    const auto record = FindReservationRecord(ReservationId);
    if (record == m_records.end())
    {
        return false;
    }

    THROW_HR_IF(E_ACCESSDENIED, record->OwnerSid != sid);
    return record->Active && ValidateReservation(*record);
}

bool Manager::ValidateReservation(Record& Value)
{
    if (Value.Removed)
    {
        return false;
    }

    const auto inventory = Inventory::Enumerate();
    const auto* current = FindDeviceAtPort(inventory, Value.Location);
    if (current && current->IsReady() && IsEqual(current->InstanceId, Value.InstanceId, true) &&
        MatchesRecordedReservation(Value.Location, Value.Id))
    {
        return true;
    }

    Value.Active = false;
    Value.Removed = true;
    m_work.SetEvent();
    return false;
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