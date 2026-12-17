// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include "lxinitshared.h"
#include <gsl/gsl>

namespace wsl::windows::common::securityaudit {

class EventSource;
struct AuditAttribution;
struct FormattedAuditEvent;

FormattedAuditEvent FormatSystemAudit(gsl::span<gsl::byte> bytes, const AuditAttribution* attribution = nullptr);
void ReportSystemAudit(EventSource& source, const LX_INIT_SYSTEM_AUDIT& event, const FormattedAuditEvent& formatted);

} // namespace wsl::windows::common::securityaudit
