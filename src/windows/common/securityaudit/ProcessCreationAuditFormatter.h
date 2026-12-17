// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include <cstdint>
#include <gsl/gsl>

namespace wsl::windows::common::securityaudit {

class EventSource;
struct AuditAttribution;
struct FormattedAuditEvent;

FormattedAuditEvent FormatProcessCreation(gsl::span<gsl::byte> bytes, const AuditAttribution* attribution = nullptr);
void ReportProcessCreation(EventSource& source, uint32_t childPid, const FormattedAuditEvent& formatted);

} // namespace wsl::windows::common::securityaudit
