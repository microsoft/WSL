// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include <windows.h>
#include <cstdint>
#include <optional>
#include <string>

namespace wsl::windows::common::usb::uxd {

inline constexpr wchar_t c_winusbHardwareId[] = L"USB\\MS_COMP_VMREDIR";

#pragma pack(push, 4)
struct Reservation
{
    uint32_t Version;
    GUID PnpGuid;
    GUID OwnerGuid;
    uint32_t DeleteOnShutdown;
    uint32_t DeleteOnReload;
    uint32_t DeleteOnDisconnect;
    uint32_t Reserved[5];
};
#pragma pack(pop)

struct ReservationIdentity
{
    std::wstring HubInstanceId;
    uint32_t Port = 0;
    GUID Id{};
};

bool IsSupported();
bool HasReservation(const ReservationIdentity& Value);
std::optional<Reservation> ReadReservation(const ReservationIdentity& Value);
bool OwnsReservation(const GUID& Owner, const Reservation& Value) noexcept;
void CreateMapping(const ReservationIdentity& Value);
bool MappingMatches(const ReservationIdentity& Value);
void PublishReservation(const ReservationIdentity& Value);
bool RemoveReservation(const ReservationIdentity& Value);
void RemoveMapping(const ReservationIdentity& Value);

} // namespace wsl::windows::common::usb::uxd