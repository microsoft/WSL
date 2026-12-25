// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include "UsbTypes.h"
#include <windows.h>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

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

bool IsSupported();
bool HasReservation(const PortLocation& Location);
std::optional<Reservation> ReadReservation(const PortLocation& Location);
bool OwnsReservation(const GUID& Owner, const Reservation& Value) noexcept;
std::vector<std::pair<PortLocation, Reservation>> FindReservations(const std::vector<GUID>& ReservationIds);
void CreateMapping(const GUID& Id);
bool IsMappingValid(const GUID& Id);
void PublishReservation(const PortLocation& Location, const GUID& Id);
bool RemoveReservationIfIdMatches(const PortLocation& Location, const GUID& Id);
void RemoveMapping(const GUID& Id);

} // namespace wsl::windows::common::usb::uxd