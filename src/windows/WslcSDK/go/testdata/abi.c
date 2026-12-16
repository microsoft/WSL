// Copyright (C) Microsoft Corporation. All rights reserved.

#include <stddef.h>
#include "wslcsdk.h"

// Keep these in sync with TestNativeABI. This optional compile-only probe
// checks the Go layout expectations against the actual Windows SDK C header.
#define CHECK(expression) _Static_assert((expression), #expression)

CHECK(sizeof(void*) == 8);
CHECK(sizeof(WslcSessionSettings) == 80 && _Alignof(WslcSessionSettings) == 8);
CHECK(sizeof(WslcContainerSettings) == 152 && _Alignof(WslcContainerSettings) == 8);
CHECK(sizeof(WslcProcessSettings) == 72 && _Alignof(WslcProcessSettings) == 8);
CHECK(sizeof(WslcVhdRequirements) == 32);
CHECK(sizeof(WslcContainerPortMapping) == 16);
CHECK(sizeof(WslcContainerVolume) == 24);
CHECK(sizeof(WslcContainerNamedVolume) == 24);
CHECK(sizeof(WslcContainerNetwork) == 40);
CHECK(sizeof(WslcProcessCallbacks) == 24);
CHECK(sizeof(WslcImageProgressMessage) == 32);
CHECK(sizeof(WslcPullImageOptions) == 32);
CHECK(sizeof(WslcPushImageOptions) == 32);
CHECK(sizeof(WslcImportImageOptions) == 16 && sizeof(WslcLoadImageOptions) == 16);
CHECK(sizeof(WslcTagImageOptions) == 24);
CHECK(sizeof(WslcImageInfo) == 304);
CHECK(sizeof(WslcNetworkSettings) == 56);
CHECK(sizeof(WslcNetworkInfo) == 640);
CHECK(sizeof(WslcSessionCrashDumpInfo) == 32);
CHECK(offsetof(WslcNetworkSettings, ipv4Subnet) == 16);
CHECK(offsetof(WslcNetworkInfo, createdUnixTime) == 584);
CHECK(offsetof(WslcNetworkInfo, ipv4Subnet) == 600);
CHECK(offsetof(WslcImageProgressMessage, detail) == 16);
