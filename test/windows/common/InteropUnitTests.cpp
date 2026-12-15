// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "Common.h"
#include "interop.hpp"

namespace {

std::wstring_view FindVariable(const std::wstring& block, std::wstring_view name)
{
    for (size_t offset = 0; offset < block.size();)
    {
        std::wstring_view entry{block.c_str() + offset};
        const auto separator = entry.find(L'=');
        if (separator != entry.npos &&
            CompareStringOrdinal(entry.data(), static_cast<int>(separator), name.data(), static_cast<int>(name.size()), TRUE) == CSTR_EQUAL)
        {
            return entry.substr(separator + 1);
        }
        offset += entry.size() + 1;
    }
    return {};
}

} // namespace

namespace InteropUnitTests {

class InteropUnitTests
{
    WSL_TEST_CLASS(InteropUnitTests)

    TEST_METHOD(OnlyMstscExecutableReceivesVmMarker)
    {
        using wsl::windows::common::interop::IsMstscExecutable;
        VERIFY_IS_TRUE(IsMstscExecutable(L"C:\\Windows\\System32\\MSTSC.EXE"));
        VERIFY_IS_TRUE(IsMstscExecutable(L"mstsc.exe"));
        VERIFY_IS_FALSE(IsMstscExecutable(L"C:\\Windows\\System32\\mstsc.exe.old"));
        VERIFY_IS_FALSE(IsMstscExecutable(L"other.exe"));
    }

    TEST_METHOD(VmMarkerOverridesLinuxEnvironmentAndIsAbsentOtherwise)
    {
        using namespace wsl::windows::common::interop;
        char linuxEnvironment[] = "WSL_VM_INTEROP_VM_ID=forged\0wsl_vm_interop_vm_id=also-forged\0UNRELATED=kept\0\0";
        auto environmentData = gsl::make_span(reinterpret_cast<gsl::byte*>(linuxEnvironment), sizeof(linuxEnvironment));
        const GUID vmId{0x12345678, 0x1234, 0x5678, {0x90, 0xab, 0xcd, 0xef, 0x12, 0x34, 0x56, 0x78}};

        const auto vmEnvironment = BuildEnvironment(environmentData, &vmId);
        VERIFY_ARE_EQUAL(std::wstring_view{L"12345678-1234-5678-90ab-cdef12345678"}, FindVariable(vmEnvironment, c_vmInteropVmIdEnvironmentVariable));
        VERIFY_ARE_EQUAL(std::wstring_view{L"kept"}, FindVariable(vmEnvironment, L"UNRELATED"));

        const auto ordinaryEnvironment = BuildEnvironment(environmentData);
        VERIFY_IS_TRUE(FindVariable(ordinaryEnvironment, c_vmInteropVmIdEnvironmentVariable).empty());
        VERIFY_ARE_EQUAL(std::wstring_view{L"kept"}, FindVariable(ordinaryEnvironment, L"UNRELATED"));

        const auto inheritedEnvironment = BuildEnvironment({});
        VERIFY_IS_TRUE(FindVariable(inheritedEnvironment, c_vmInteropVmIdEnvironmentVariable).empty());
    }
};

} // namespace InteropUnitTests
