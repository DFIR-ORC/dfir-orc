//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): DFIR-ORC Team
//
#include "stdafx.h"

#include "Configuration/ConfigFile.h"
#include "Configuration/ConfigFile_Common.h"

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Orc;

namespace Orc::Test {

// The <sample> schema is the real one, registered under a bare root, so a test checks the node
// GetSamples writes into the generated GetThis configuration rather than a hand-built tree.
TEST_CLASS(ConfigFileSampleTest)
{
private:
    static void MakeSampleSchema(ConfigItem& root)
    {
        root.strName = L"dfir-orc";
        root.Flags = ConfigItem::MANDATORY;
        root.dwIndex = 0L;
        root.Status = ConfigItem::MISSING;

        Assert::IsTrue(SUCCEEDED(Orc::Config::Common::sample(root, 0)));
    }

    static const ConfigItem& SingleFind(const ConfigItem& sample)
    {
        Assert::AreEqual(size_t(1), sample.NodeList.size());

        const ConfigItem& find = sample.NodeList[0].SubItems[CONFIG_SAMPLE_FILEFIND];
        Assert::IsTrue(find.Status == ConfigItem::PRESENT);
        Assert::AreEqual(size_t(1), find.NodeList.size());
        return find.NodeList[0];
    }

public:
    TEST_METHOD(FileNameOnlyIsWrittenAsName)
    {
        ConfigItem root;
        MakeSampleSchema(root);
        ConfigItem& sample = root.SubItems[0];

        ConfigFile config;
        Assert::AreEqual(S_OK, config.AddSample(sample, L"", L"evil.exe"));

        const ConfigItem& find = SingleFind(sample);
        Assert::IsTrue(find.SubItems[CONFIG_FILEFIND_NAME].Status == ConfigItem::PRESENT);
        Assert::AreEqual(std::wstring(L"evil.exe"), find.SubItems[CONFIG_FILEFIND_NAME].strData);
        Assert::IsTrue(find.SubItems[CONFIG_FILEFIND_PATH].Status != ConfigItem::PRESENT);
    }

    TEST_METHOD(PathWinsOverFileName)
    {
        ConfigItem root;
        MakeSampleSchema(root);
        ConfigItem& sample = root.SubItems[0];

        ConfigFile config;
        Assert::AreEqual(S_OK, config.AddSample(sample, L"\\Windows\\Temp\\evil.exe", L"evil.exe"));

        const ConfigItem& find = SingleFind(sample);
        Assert::IsTrue(find.SubItems[CONFIG_FILEFIND_PATH].Status == ConfigItem::PRESENT);
        Assert::AreEqual(std::wstring(L"\\Windows\\Temp\\evil.exe"), find.SubItems[CONFIG_FILEFIND_PATH].strData);
        Assert::IsTrue(find.SubItems[CONFIG_FILEFIND_NAME].Status != ConfigItem::PRESENT);
    }

    TEST_METHOD(NeitherPathNorFileNameAddsNothing)
    {
        ConfigItem root;
        MakeSampleSchema(root);
        ConfigItem& sample = root.SubItems[0];

        ConfigFile config;
        Assert::AreEqual(S_FALSE, config.AddSample(sample, L"", L""));
        Assert::AreEqual(size_t(0), sample.NodeList.size());
        Assert::IsTrue(sample.Status != ConfigItem::PRESENT);
    }
};

}  // namespace Orc::Test
