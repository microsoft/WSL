// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

namespace wsl::windows::common::usb {

inline constexpr wchar_t c_winusbHardwareId[] = L"USB\\MS_COMP_VMREDIR";

namespace uxd {

    bool IsSupported();

} // namespace uxd

} // namespace wsl::windows::common::usb