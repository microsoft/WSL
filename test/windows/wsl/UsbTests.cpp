// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "Common.h"
#include "UsbTypes.h"

using namespace wsl::windows::common;

namespace UsbTests {

class UsbTests
{
    WSL_TEST_CLASS(UsbTests)

    TEST_METHOD(PortIds)
    {
        const usb::PortId port{L"2.1"};
        VERIFY_IS_TRUE((port.Parts == std::vector<uint32_t>{2, 1}));
        VERIFY_ARE_EQUAL(std::wstring(L"2.1"), port.ToString());
        const usb::PortId nested{L"2.1.3.4"};
        VERIFY_IS_TRUE((nested.Parts == std::vector<uint32_t>{2, 1, 3, 4}));
        VERIFY_ARE_EQUAL(std::wstring(L"2.1.3.4"), nested.ToString());
        VERIFY_IS_TRUE(nested == usb::PortId{nested.ToString()});
        VERIFY_IS_TRUE(usb::PortId{L"02.01.003.004"} == nested);
        VERIFY_IS_FALSE(port == nested);
        VERIFY_ARE_EQUAL(999u, usb::PortId{L"1.999"}.Parts.back());
        VERIFY_ARE_EQUAL(1000u, usb::PortId{L"1.1000"}.Parts.back());
        VERIFY_ARE_EQUAL(4294967295u, usb::PortId{L"1.4294967295"}.Parts.back());
        VERIFY_ARE_EQUAL(4294967295u, usb::PortId{L"4294967295.1"}.Parts.front());
        for (const auto* invalid :
             {L"",
              L"2",
              L"2-1",
              L"2:1",
              L"0.1",
              L"1.0",
              L"-1.2",
              L"1..2",
              L"1.2 ",
              L"4294967296.1",
              L".1",
              L"1.",
              L"1.2.",
              L"1.-2",
              L"1.2-3",
              L"1.2.0",
              L"1.4294967296"})
        {
            VERIFY_THROWS(usb::PortId{invalid}, wil::ResultException);
        }
    }
};

} // namespace UsbTests