// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include "UsbTypes.h"
#include "defs.h"
#include <cfgmgr32.h>
#include <wil/resource.h>
#include <functional>
#include <list>
#include <string>
#include <thread>
#include <vector>

namespace wsl::windows::common::usb {

class Manager
{
public:
    using RemovalCallback = std::function<void(const GUID&)>;

    Manager() = default;
    ~Manager();
    NON_COPYABLE(Manager);
    NON_MOVABLE(Manager);

    static void CleanupReservations(HKEY JournalRoot = HKEY_LOCAL_MACHINE) noexcept;

    void Start(HKEY JournalRoot = HKEY_LOCAL_MACHINE);
    void Cancel() noexcept;
    void Stop() noexcept;

    DeviceReservation Reserve(PSID UserSid, const PortId& Port, RemovalCallback OnRemoval);
    void Commit(PSID UserSid, const GUID& ReservationId);
    void Release(PSID UserSid, const GUID& ReservationId, bool WaitForReappearance = false);
    GUID GetReservationId(PSID UserSid, const PortId& Port);
    bool IsValid(PSID UserSid, const GUID& ReservationId);

private:
    struct Record
    {
        GUID Id{};
        PortLocation Location;
        std::wstring OwnerSid;
        std::wstring InterfacePath;
        std::wstring InstanceId;
        RemovalCallback OnRemoval;
        bool Active = false;
        bool Removed = false;
    };

    struct Removal
    {
        std::wstring Identifier;
        bool IsInstance;
    };

    static DWORD CALLBACK OnDeviceNotification(HCMNOTIFICATION, PVOID Context, CM_NOTIFY_ACTION Action, PCM_NOTIFY_EVENT_DATA Data, DWORD) noexcept;
    static std::list<Record> LoadReservationRecords(HKEY Journal);
    static void CleanupRecords(std::list<Record>& Records, HKEY Journal) noexcept;
    static bool ReleaseReservation(Record& Value, HKEY Journal);

    void ThrowIfStopping() const;
    bool WaitForDeviceChange(ULONGLONG Deadline) const;
    void WaitForWinUsbDevice(Record& Value) const;
    void WaitForDeviceReappearance(const PortLocation& Location) const noexcept;
    void RunNotificationWorker() noexcept;
    _Requires_lock_held_(m_lock)
    void ProcessDeviceRemovals();
    _Requires_lock_held_(m_lock)
    void WriteReservationRecord(const PortLocation& Location, const GUID& Id);
    _Requires_lock_held_(m_lock)
    bool ValidateReservation(Record& Value);
    _Requires_lock_held_(m_lock)
    std::list<Record>::iterator FindReservationRecord(const PortLocation& Location);
    _Requires_lock_held_(m_lock)
    std::list<Record>::iterator FindReservationRecord(const GUID& ReservationId);

    wil::srwlock m_lock;
    _Guarded_by_(m_lock) std::list<Record> m_records;
    _Guarded_by_(m_lock) wil::unique_hkey m_journal;
    wil::unique_event m_stop{wil::EventOptions::ManualReset};
    wil::unique_event m_changed{wil::EventOptions::None};
    wil::unique_event m_work{wil::EventOptions::None};
    wil::srwlock m_notificationLock;
    _Guarded_by_(m_notificationLock) std::vector<Removal> m_removals;

    using NotificationHandle = wil::unique_any<HCMNOTIFICATION, decltype(&CM_Unregister_Notification), CM_Unregister_Notification>;
    wil::srwlock m_lifecycleLock;
    _Guarded_by_(m_lifecycleLock) NotificationHandle m_interfaceNotification;
    _Guarded_by_(m_lifecycleLock) NotificationHandle m_instanceNotification;
    _Guarded_by_(m_lifecycleLock) std::thread m_worker;
};

} // namespace wsl::windows::common::usb