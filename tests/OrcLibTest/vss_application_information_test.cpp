//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#include "stdafx.h"

#include "Filesystem/Ntfs/ShadowCopy/ApplicationInformation.h"

#include <cstdint>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Orc;
using namespace Orc::Ntfs::ShadowCopy;

namespace {

// A length-prefixed UTF-16 string as VssLocalInfo stores it: a 16-bit byte count, then the characters
void AppendLengthValue(std::vector<uint8_t>& buffer, const std::wstring& value)
{
    const uint16_t length = static_cast<uint16_t>(value.size() * sizeof(wchar_t));
    const uint8_t* lengthBytes = reinterpret_cast<const uint8_t*>(&length);
    buffer.insert(buffer.end(), lengthBytes, lengthBytes + sizeof(length));

    const uint8_t* valueBytes = reinterpret_cast<const uint8_t*>(value.data());
    buffer.insert(buffer.end(), valueBytes, valueBytes + length);
}

}  // namespace

namespace Orc::Test {
TEST_CLASS(VssApplicationInformationTest)
{
public:
    // The service string follows the machine string: each must be decoded after its own length prefix
    TEST_METHOD(VssLocalInfoDecodesMachineThenService)
    {
        ApplicationInformation::VssLocalInfo::Layout layout = {};
        std::memcpy(&layout.guid, &ApplicationInformation::VssLocalInfo::kMicrosoftGuid, sizeof(GUID));

        const uint8_t* layoutBytes = reinterpret_cast<const uint8_t*>(&layout);
        std::vector<uint8_t> buffer(layoutBytes, layoutBytes + sizeof(layout));
        AppendLengthValue(buffer, L"MACHINE");
        AppendLengthValue(buffer, L"SVC");

        ApplicationInformation::VssLocalInfo info;
        std::error_code ec;
        ApplicationInformation::VssLocalInfo::Parse(BufferView(buffer), info, ec);
        Assert::IsFalse(static_cast<bool>(ec));
        Assert::AreEqual(std::wstring(L"MACHINE"), info.MachineString());
        Assert::AreEqual(std::wstring(L"SVC"), info.ServiceString());
    }

    // A buffer shorter than the fixed header must be rejected before the header is read
    TEST_METHOD(ShortBufferIsRejected)
    {
        const std::vector<uint8_t> buffer(sizeof(ApplicationInformation::Layout) - 1, 0);

        ApplicationInformation info;
        std::error_code ec;
        ApplicationInformation::Parse(BufferView(buffer), info, ec);
        Assert::IsTrue(ec == std::errc::message_size);
    }
};
}  // namespace Orc::Test
