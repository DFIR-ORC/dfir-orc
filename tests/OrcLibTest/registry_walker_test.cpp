//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#include "stdafx.h"

#include "MemoryStream.h"
#include "RegistryWalker.h"

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Orc;
using namespace Orc::Test;

namespace {

// Minimal hive: the 'regf' block followed by one 'hbin' of 0x1000 bytes. Cell offsets are relative to
// the first hbin, as in the hive format.
constexpr DWORD kHbinSize = 0x1000;
constexpr DWORD kRootOffset = 0x20;
constexpr DWORD kNoCell = 0xFFFFFFFF;

class CraftedHive
{
public:
    CraftedHive()
        : m_buffer(0x1000 + kHbinSize, 0)
    {
        auto header = reinterpret_cast<RegistryFile*>(m_buffer.data());
        memcpy(header->Signature, "regf", 4);
        header->OffsetToKeyRecord = kRootOffset;
        header->DataBlockSize = kHbinSize;
        memcpy(m_buffer.data() + 0x1000, "hbin", 4);
    }

    void AddKey(DWORD offset, KeyType type, DWORD parent, const char* name, DWORD subkeyList)
    {
        const WORD nameLength = static_cast<WORD>(strlen(name));
        auto key = Cell<KeyHeader>(offset, FIELD_OFFSET(KeyHeader, Name) + nameLength);
        memcpy(key->Signature, "nk", 2);
        key->Type = type;
        key->OffsetToParent = parent;
        key->NumberOfSubKeys = subkeyList == kNoCell ? 0 : 1;
        key->OffsetToLFHeader = subkeyList;
        key->OffsetToValueList = kNoCell;
        key->OffsetToSKHeader = kNoCell;
        key->OffsetToClassName = kNoCell;
        key->NameLength = nameLength;
        memcpy(key->Name, name, nameLength);
    }

    // 'signature' is "li" or "ri": both are a plain array of cell offsets
    void AddList(DWORD offset, const char* signature, std::initializer_list<DWORD> records)
    {
        auto list =
            Cell<LI_RI_Header>(offset, FIELD_OFFSET(LI_RI_Header, Records) + records.size() * sizeof(NoHashRecord));
        memcpy(list->Signature, signature, 2);
        list->NumberOfKeys = static_cast<WORD>(records.size());

        DWORD i = 0;
        for (DWORD record : records)
        {
            list->Records[i++].OffsetToKeyHeader = record;
        }
    }

    // Walk the hive and return the names of the reported keys
    std::vector<std::string> Walk()
    {
        auto stream = std::make_shared<MemoryStream>();
        Assert::IsTrue(SUCCEEDED(stream->OpenForReadOnly(m_buffer.data(), m_buffer.size())));

        RegistryHive hive(L"crafted");
        Assert::IsTrue(SUCCEEDED(hive.LoadHive(*stream)));

        std::vector<std::string> keys;
        hive.Walk(
            [&keys](const RegistryKey* const key) { keys.push_back(key->GetKeyName()); },
            [](const RegistryValue* const) {});
        return keys;
    }

private:
    template <typename T>
    T* Cell(DWORD offset, size_t size)
    {
        const size_t cellSize = (size + 7) & ~size_t(7);
        Assert::IsTrue(offset + cellSize <= kHbinSize);

        auto cell = reinterpret_cast<T*>(m_buffer.data() + 0x1000 + offset);
        cell->Header.BlockSize = static_cast<DWORD>(0 - cellSize);
        return cell;
    }

    std::vector<uint8_t> m_buffer;
};

}  // namespace

namespace Orc::Test {
TEST_CLASS(RegistryWalkerTest) {public :
                                    // Two 'ri' lists referencing each other used to recurse until the stack overflowed
                                    TEST_METHOD(RiListCycleTerminates) {CraftedHive hive;
hive.AddKey(kRootOffset, KeyType::rootkey, kNoCell, "ROOT", 0x100);
hive.AddList(0x100, "ri", {0x120});
hive.AddList(0x120, "ri", {0x100});

auto keys = hive.Walk();
Assert::AreEqual(size_t(1), keys.size());
}  // namespace Orc::Test

// A key listing itself as its subkey used to be queued again forever
TEST_METHOD(KeyCycleTerminates)
{
    CraftedHive hive;
    hive.AddKey(kRootOffset, KeyType::rootkey, kNoCell, "ROOT", 0x100);
    hive.AddList(0x100, "li", {0x200});
    hive.AddKey(0x200, KeyType::key, kRootOffset, "CHILD", 0x140);
    hive.AddList(0x140, "li", {0x200});

    auto keys = hive.Walk();
    Assert::AreEqual(size_t(2), keys.size());
    Assert::AreEqual(std::string("\\CHILD"), keys[1]);
}

// The key reachable through 'ri' -> 'li' (the nesting Windows writes) is still reported
TEST_METHOD(RiOfLiReportsSubkey)
{
    CraftedHive hive;
    hive.AddKey(kRootOffset, KeyType::rootkey, kNoCell, "ROOT", 0x100);
    hive.AddList(0x100, "ri", {0x120});
    hive.AddList(0x120, "li", {0x200});
    hive.AddKey(0x200, KeyType::key, kRootOffset, "CHILD", kNoCell);

    auto keys = hive.Walk();
    Assert::AreEqual(size_t(2), keys.size());
}

// A chain of distinct 'ri' cells deeper than the bound is cut instead of recursing along it
TEST_METHOD(DeepRiChainIsBounded)
{
    CraftedHive hive;
    hive.AddKey(kRootOffset, KeyType::rootkey, kNoCell, "ROOT", 0x100);

    constexpr DWORD kChainLength = 16;
    for (DWORD i = 0; i < kChainLength; i++)
    {
        const DWORD next = i + 1 < kChainLength ? 0x100 + (i + 1) * 0x10 : 0x400;
        hive.AddList(0x100 + i * 0x10, "ri", {next});
    }
    hive.AddKey(0x400, KeyType::key, kRootOffset, "DEEP", kNoCell);

    auto keys = hive.Walk();
    Assert::AreEqual(size_t(1), keys.size());
}
}
;
}  // namespace Orc::Test
