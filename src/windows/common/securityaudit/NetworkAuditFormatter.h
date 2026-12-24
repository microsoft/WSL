// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include "lxinitshared.h"
#include <gsl/gsl>

namespace wsl::windows::common::securityaudit {

class EventSource;
struct AuditAttribution;
struct FormattedAuditEvent;

FormattedAuditEvent FormatNetworkAudit(gsl::span<gsl::byte> bytes, const AuditAttribution* attribution = nullptr);
void ReportNetworkAudit(EventSource& source, const LX_INIT_NETWORK_AUDIT& event, const FormattedAuditEvent& formatted);

} // namespace wsl::windows::common::securityaudit
