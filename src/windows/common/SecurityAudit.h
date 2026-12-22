// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include <evntprov.h>
#include <wil/resource.h>

namespace wsl::windows::common::securityaudit {

inline constexpr GUID c_processCreationAuditSubcategory{0x0cce922b, 0x69ae, 0x11d9, {0xbe, 0xd3, 0x50, 0x50, 0x54, 0x50, 0x30, 0x30}};

bool Enabled();

class EventSource
{
public:
    EventSource();
    NON_COPYABLE(EventSource);
    NON_MOVABLE(EventSource);

    void ProcessExecuted(uint32_t pid);

private:
    wil::unique_any<REGHANDLE, decltype(&EventUnregister), EventUnregister> m_provider;
};

} // namespace wsl::windows::common::securityaudit
