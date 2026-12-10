//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#include "stdafx.h"

#include <memory>
#include <string>
#include <vector>

#include "BinaryBuffer.h"
#include "TaskTracker.h"

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Orc;

namespace {

// TEST-NET-1 (RFC 5737): nothing answers there, should the refusal regress into an open
const std::wstring kRemoteImage = L"\\\\192.0.2.1\\orcsamplecheck\\bait.exe";
const std::wstring kWebDavImage = L"\\\\192.0.2.1@80\\dav\\bait.dll";

std::string AutorunItem(const std::string& name, const std::string& imagePath, bool verified)
{
    return "<item><location>HKCU/Run</location><itemname>" + name + "</itemname><imagepath>" + imagePath
        + "</imagepath><signer>" + (verified ? "(Verified) Bait" : "") + "</signer></item>";
}

CBinaryBuffer AutorunsXml(const std::wstring& localImage)
{
    std::string local;
    for (const wchar_t c : localImage)
    {
        Assert::IsTrue(c < 0x80, L"The system directory path is ASCII");
        local += static_cast<char>(c);
    }

    const std::string xml = "<?xml version=\"1.0\" encoding=\"utf-8\"?><autoruns>"
        + AutorunItem("remote", "\\\\192.0.2.1\\orcsamplecheck\\bait.exe", true)
        + AutorunItem("webdav", "\\\\192.0.2.1@80\\dav\\bait.dll", false) + AutorunItem("local", local, false)
        + "</autoruns>";

    CBinaryBuffer buffer;
    Assert::IsTrue(
        SUCCEEDED(buffer.SetData(reinterpret_cast<LPCBYTE>(xml.data()), xml.size())), L"CBinaryBuffer::SetData");
    return buffer;
}

std::wstring SystemFile(const wchar_t* name)
{
    wchar_t buffer[MAX_PATH] = {};
    const UINT length = GetSystemDirectoryW(buffer, MAX_PATH);
    Assert::IsTrue(length > 0 && length < MAX_PATH, L"GetSystemDirectoryW");
    return std::wstring(buffer, length) + L"\\" + name;
}

std::shared_ptr<SampleItem>
FindSample(const std::vector<std::shared_ptr<SampleItem>>& samples, const std::wstring& path)
{
    for (const auto& sample : samples)
    {
        if (_wcsicmp(sample->FullPath.c_str(), path.c_str()) == 0)
        {
            return sample;
        }
    }

    return nullptr;
}

}  // namespace

namespace Orc::Test {

TEST_CLASS(TaskTrackerTest)
{
public:
    // #110: an autostart entry naming a remote image must not be opened, by the location lookup, the signature check
    // or the collection, and is reported as not checked
    TEST_METHOD(CoalesceResultsRefusesRemoteAutorunImagePaths)
    {
        const std::wstring localImage = SystemFile(L"kernel32.dll");
        const CBinaryBuffer xml = AutorunsXml(localImage);

        TaskTracker tracker;
        // Unchecked as in GetSamples
        tracker.InitializeMappings();
        Assert::IsTrue(SUCCEEDED(tracker.LoadAutoRuns(xml)), L"LoadAutoRuns");

        std::vector<std::shared_ptr<SampleItem>> samples;
        Assert::IsTrue(SUCCEEDED(tracker.CoalesceResults(samples)), L"CoalesceResults");
        Assert::IsTrue(SUCCEEDED(tracker.CheckSamplesSignature()), L"CheckSamplesSignature");

        for (const std::wstring& remote : {kRemoteImage, kWebDavImage})
        {
            const std::shared_ptr<SampleItem> sample = FindSample(samples, remote);
            Assert::IsTrue(sample != nullptr, remote.c_str());
            Assert::IsTrue(sample->IsPathRefused, remote.c_str());
            // Even autorunsc's "(Verified)" does not make a refused sample collectable as signed
            Assert::IsTrue(sample->Status.Authenticode == NotCheckedRemotePath, remote.c_str());
            Assert::IsTrue(sample->Location == nullptr, remote.c_str());
            Assert::IsTrue(sample->Path.empty(), remote.c_str());
        }

        const std::shared_ptr<SampleItem> local = FindSample(samples, localImage);
        Assert::IsTrue(local != nullptr, localImage.c_str());
        Assert::IsFalse(local->IsPathRefused, localImage.c_str());
        Assert::IsTrue(local->Status.Authenticode != NotCheckedRemotePath, localImage.c_str());
        Assert::IsTrue(local->Status.Authenticode != ASUndetermined, localImage.c_str());
        Assert::IsTrue(local->Location != nullptr, localImage.c_str());
        Assert::IsFalse(local->Path.empty(), localImage.c_str());
    }
};

}  // namespace Orc::Test
