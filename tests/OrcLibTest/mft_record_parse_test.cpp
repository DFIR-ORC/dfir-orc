//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#include "stdafx.h"

#include "MFTRecord.h"
#include "AttributeList.h"
#include "NtfsDataStructures.h"
#include "VolumeReaderTest.h"

#include <algorithm>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Orc;

namespace Orc::Test {

// ParseRecord() walking forged file record segments. The case that matters is an attribute chain filling the segment
// exactly: there is then no room for an $END marker, and the bytes left at the last attribute are fewer than
// sizeof(ATTRIBUTE_RECORD_HEADER), which the nonresident Form union inflates to 72. A walk gated on the whole struct
// stops one attribute short and drops it silently. On a large directory that attribute is the resident $BITMAP of
// $I30, and without it GetIndexAttributes() fails and the directory's entire index is lost.
TEST_CLASS(MFTRecordParseTest)
{
    static constexpr ULONG kBytesPerFRS = 1024;
    static constexpr ULONG kBytesPerSector = 512;
    static constexpr ULONG kSectorsPerFRS = kBytesPerFRS / kBytesPerSector;
    static constexpr USHORT kFirstAttributeOffset = 56;
    static constexpr USHORT kUpdateSequenceOffset = 48;
    static constexpr USHORT kUpdateSequenceNumber = 0x0101;

    // Where an attribute record's name, then its value, start for each form.
    static constexpr size_t kResidentNameOffset = 0x18;  // FIELD_OFFSET(.., Form) + the resident part
    static constexpr size_t kNonresidentNameOffset = 0x48;  // FIELD_OFFSET(.., Form) + the nonresident part

    // A reader carrying nothing but the geometry ParseRecord() and MultiSectorFixup() read off it, and the bytes
    // 'read' serves when a test needs the volume.
    class GeometryReader : public VolumeReaderTest
    {
    public:
        GeometryReader(ReadCallBack read = {})
            : VolumeReaderTest(nullptr, read ? &m_read : nullptr)
            , m_read(std::move(read))
        {
            m_BytesPerFRS = kBytesPerFRS;
            m_BytesPerSector = kBytesPerSector;
            m_BytesPerCluster = 4096;
            m_fsType = FSVBR::FSType::NTFS;
        }

    private:
        ReadCallBack m_read;
    };

    // A reader serving 'volume' from offset 0, which DuplicateReader() does not carry over: a test reading through
    // it must keep the reader alive.
    static std::shared_ptr<VolumeReader> MakeVolumeReader(const std::vector<BYTE>& volume)
    {
        return std::make_shared<GeometryReader>(
            [&volume](ULONGLONG offset, CBinaryBuffer& data, ULONGLONG bytesToRead, ULONGLONG& bytesRead) {
                bytesRead = 0;
                if (offset > volume.size() || bytesToRead > volume.size() - offset)
                    return HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);

                memcpy(data.GetData(), volume.data() + offset, static_cast<size_t>(bytesToRead));
                bytesRead = bytesToRead;
                return S_OK;
            });
    }

    // A reader serving 'volume' from where Seek() left it, the way a VolumeStreamReader reads: the positionless Read()
    // of VolumeReaderTest always reads offset 0.
    class SeekingVolumeReader : public GeometryReader
    {
    public:
        SeekingVolumeReader(const std::vector<BYTE>& volume)
            : GeometryReader(
                  [&volume](ULONGLONG offset, CBinaryBuffer& data, ULONGLONG bytesToRead, ULONGLONG& bytesRead) {
                      bytesRead = 0;
                      if (offset > volume.size() || bytesToRead > volume.size() - offset)
                          return HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);

                      memcpy(data.GetData(), volume.data() + offset, static_cast<size_t>(bytesToRead));
                      bytesRead = bytesToRead;
                      return S_OK;
                  })
        {
        }

        HRESULT Seek(ULONGLONG offset) override
        {
            m_position = offset;
            return S_OK;
        }

        HRESULT Read(CBinaryBuffer& data, ULONGLONG bytesToRead, ULONGLONG& bytesRead) override
        {
            HRESULT hr = GeometryReader::Read(m_position, data, bytesToRead, bytesRead);
            m_position += bytesRead;
            return hr;
        }

        using GeometryReader::Read;

    private:
        ULONGLONG m_position = 0;
    };

    static std::vector<BYTE>
    MakeResident(ATTRIBUTE_TYPE_CODE type, const std::wstring& name, DWORD recordLength, DWORD valueLength)
    {
        const size_t nameBytes = name.size() * sizeof(WCHAR);
        const size_t valueOffset = kResidentNameOffset + nameBytes;
        Assert::IsTrue(valueOffset + valueLength <= recordLength, L"forged resident attribute does not fit");

        std::vector<BYTE> bytes(recordLength, BYTE(0));
        ATTRIBUTE_RECORD_HEADER* header = reinterpret_cast<ATTRIBUTE_RECORD_HEADER*>(bytes.data());
        header->TypeCode = type;
        header->RecordLength = recordLength;
        header->FormCode = RESIDENT_FORM;
        header->NameLength = static_cast<UCHAR>(name.size());
        header->NameOffset = static_cast<USHORT>(name.empty() ? 0 : kResidentNameOffset);
        header->Form.Resident.ValueOffset = static_cast<USHORT>(valueOffset);
        header->Form.Resident.ValueLength = valueLength;
        if (!name.empty())
        {
            memcpy(bytes.data() + kResidentNameOffset, name.c_str(), nameBytes);
        }

        return bytes;
    }

    // A nonresident attribute record covering a single cluster, its mapping pairs placed right after the name.
    static std::vector<BYTE> MakeNonresident(ATTRIBUTE_TYPE_CODE type, const std::wstring& name, DWORD recordLength)
    {
        const size_t nameBytes = name.size() * sizeof(WCHAR);
        const size_t mappingPairsOffset = kNonresidentNameOffset + nameBytes;
        Assert::IsTrue(mappingPairsOffset + 4 <= recordLength, L"forged nonresident attribute does not fit");

        std::vector<BYTE> bytes(recordLength, BYTE(0));
        ATTRIBUTE_RECORD_HEADER* header = reinterpret_cast<ATTRIBUTE_RECORD_HEADER*>(bytes.data());
        header->TypeCode = type;
        header->RecordLength = recordLength;
        header->FormCode = NONRESIDENT_FORM;
        header->NameLength = static_cast<UCHAR>(name.size());
        header->NameOffset = static_cast<USHORT>(name.empty() ? 0 : kNonresidentNameOffset);
        header->Form.Nonresident.LowestVcn = 0;
        header->Form.Nonresident.HighestVcn = 0;
        header->Form.Nonresident.MappingPairsOffset = static_cast<USHORT>(mappingPairsOffset);
        header->Form.Nonresident.AllocatedLength = 4096;
        header->Form.Nonresident.FileSize = 4096;
        header->Form.Nonresident.ValidDataLength = 4096;
        if (!name.empty())
        {
            memcpy(bytes.data() + kNonresidentNameOffset, name.c_str(), nameBytes);
        }

        bytes[mappingPairsOffset] = 0x11;  // one run: a one byte length, a one byte offset
        bytes[mappingPairsOffset + 1] = 0x01;
        bytes[mappingPairsOffset + 2] = 0x02;

        return bytes;
    }


    // A resident $REPARSE_POINT whose value opens on the reparse tag, which is all GetReparsePointType() reads of
    // it. The DataLength is the bytes that follow the fixed fields, as it is on disk.
    static std::vector<BYTE> MakeReparsePoint(DWORD tag, DWORD recordLength, DWORD valueLength)
    {
        Assert::IsTrue(valueLength >= sizeof(REPARSE_POINT_ATTRIBUTE), L"forged reparse point value is too short");

        std::vector<BYTE> bytes = MakeResident($REPARSE_POINT, L"", recordLength, valueLength);
        REPARSE_POINT_ATTRIBUTE* reparse =
            reinterpret_cast<REPARSE_POINT_ATTRIBUTE*>(bytes.data() + kResidentNameOffset);
        reparse->TypeAndFlags = tag;
        reparse->DataLength = static_cast<USHORT>(valueLength - FIELD_OFFSET(REPARSE_POINT_ATTRIBUTE, Data));

        return bytes;
    }
    // Each sector's last two bytes hold the update sequence number on disk and are restored from the array by
    // MultiSectorFixup(). Must be re-stamped after any write that lands on a sector tail, or the fixup refuses the
    // record. The array entries stay zero: that is what those tail bytes really hold here.
    static void StampUpdateSequence(std::vector<BYTE>& record)
    {
        USHORT* updateSequenceArray = reinterpret_cast<USHORT*>(record.data() + kUpdateSequenceOffset);
        updateSequenceArray[0] = kUpdateSequenceNumber;
        for (ULONG sector = 0; sector < kSectorsPerFRS; ++sector)
        {
            updateSequenceArray[1 + sector] = 0;
            *reinterpret_cast<USHORT*>(record.data() + (sector + 1) * kBytesPerSector - 2) = kUpdateSequenceNumber;
        }
    }

    // A file record segment holding 'attributes' back to back from kFirstAttributeOffset.
    static std::vector<BYTE> MakeRecord(const std::vector<std::vector<BYTE>>& attributes, bool directory)
    {
        std::vector<BYTE> record(kBytesPerFRS, BYTE(0));
        memcpy(record.data(), "FILE", 4);

        FILE_RECORD_SEGMENT_HEADER* header = reinterpret_cast<FILE_RECORD_SEGMENT_HEADER*>(record.data());
        header->MultiSectorHeader.UpdateSequenceArrayOffset = kUpdateSequenceOffset;
        header->MultiSectorHeader.UpdateSequenceArraySize = static_cast<USHORT>(1 + kSectorsPerFRS);
        header->SequenceNumber = 1;
        header->FirstAttributeOffset = kFirstAttributeOffset;
        header->Flags =
            static_cast<USHORT>(FILE_RECORD_SEGMENT_IN_USE | (directory ? FILE_FILE_NAME_INDEX_PRESENT : 0));

        size_t offset = kFirstAttributeOffset;
        for (const std::vector<BYTE>& attribute : attributes)
        {
            Assert::IsTrue(offset + attribute.size() <= record.size(), L"forged attributes overflow the segment");
            memcpy(record.data() + offset, attribute.data(), attribute.size());
            offset += attribute.size();
        }

        StampUpdateSequence(record);
        return record;
    }

    // Overwrites the attribute the walk lands on at 'offset' with a header declaring 'formCode' over 'recordLength'
    // bytes, which is how a forged record understates the span of its own form.
    static void
    ForgeAttributeAt(std::vector<BYTE>& record, size_t offset, ATTRIBUTE_TYPE_CODE type, UCHAR formCode, DWORD recordLength)
    {
        ATTRIBUTE_RECORD_HEADER* forged = reinterpret_cast<ATTRIBUTE_RECORD_HEADER*>(record.data() + offset);
        forged->TypeCode = type;
        forged->RecordLength = recordLength;
        forged->FormCode = formCode;
        forged->NameLength = 0;
        forged->NameOffset = 0;
        StampUpdateSequence(record);
    }

    static HRESULT Parse(
        MFTRecord& mftRecord,
        std::vector<BYTE>& record,
        MFTRecord* baseRecord = nullptr,
        std::shared_ptr<VolumeReader> reader = std::make_shared<GeometryReader>())
    {
        return mftRecord.ParseRecord(
            reader, reinterpret_cast<PFILE_RECORD_SEGMENT_HEADER>(record.data()), kBytesPerFRS, baseRecord);
    }

    // MFTWalker only ever hands a child record a base that has already parsed its own $ATTRIBUTE_LIST, which is
    // what allocates the list ParseRecord() registers a child's attributes into. Given directly here: what the
    // tests below are about is the registration, not the forging of a whole attribute list.
    static void GiveBaseRecordAnAttributeList(MFTRecord& baseRecord)
    {
        Assert::IsTrue(baseRecord.IsParsed(), L"the base record must be parsed before a child refers to it");
        baseRecord.m_pAttributeList = std::make_shared<AttributeList>();
    }

public:
    // The regression. 56 + 832 + 88 = 976, so the $BITMAP starts 48 bytes before the end of the segment and ends at
    // 1016, leaving 8 bytes with no room for an $END marker. 48 is less than sizeof(ATTRIBUTE_RECORD_HEADER).
    TEST_METHOD(TrailingAttributeOfAnExactlyFilledRecordIsParsed)
    {
        const std::vector<std::vector<BYTE>> attributes {
            MakeResident($INDEX_ROOT, L"$I30", 832, 700),
            MakeNonresident($INDEX_ALLOCATION, L"$I30", 88),
            MakeResident($BITMAP, L"$I30", 40, 8)};

        std::vector<BYTE> record = MakeRecord(attributes, true);
        MFTRecord mftRecord;

        Assert::IsTrue(SUCCEEDED(Parse(mftRecord, record)));
        Assert::IsTrue(mftRecord.IsParsed());
        Assert::IsNotNull(mftRecord.GetIndexRootAttribute(L"$I30").get());
        Assert::IsNotNull(mftRecord.GetIndexAllocationAttribute(L"$I30").get());
        Assert::IsNotNull(
            mftRecord.GetBitmapAttribute(L"$I30").get(), L"the trailing resident $BITMAP was dropped by the walk");
    }

    // Control: the same chain with room left for an $END marker, which has always been parsed.
    TEST_METHOD(TrailingAttributeFollowedByAnEndMarkerIsParsed)
    {
        const std::vector<std::vector<BYTE>> attributes {
            MakeResident($INDEX_ROOT, L"$I30", 800, 700),
            MakeNonresident($INDEX_ALLOCATION, L"$I30", 88),
            MakeResident($BITMAP, L"$I30", 40, 8)};

        std::vector<BYTE> record = MakeRecord(attributes, true);
        *reinterpret_cast<ATTRIBUTE_TYPE_CODE*>(record.data() + 56 + 800 + 88 + 40) = $END;
        MFTRecord mftRecord;

        Assert::IsTrue(SUCCEEDED(Parse(mftRecord, record)));
        Assert::IsNotNull(mftRecord.GetBitmapAttribute(L"$I30").get());
    }

    // Fewer bytes than a fixed attribute header cannot describe an attribute at all: the walk stops there and keeps
    // everything it has already parsed.
    TEST_METHOD(TrailingBytesTooShortForAHeaderStopTheWalk)
    {
        const std::vector<std::vector<BYTE>> attributes {MakeResident($DATA, L"", 960, 900)};

        std::vector<BYTE> record = MakeRecord(attributes, false);
        memset(record.data() + 56 + 960, 0xB0, kBytesPerFRS - (56 + 960));  // 8 bytes, short of a header
        StampUpdateSequence(record);
        MFTRecord mftRecord;

        Assert::IsTrue(SUCCEEDED(Parse(mftRecord, record)));
        Assert::IsTrue(mftRecord.IsParsed());
        Assert::AreEqual(size_t(1), mftRecord.GetDataAttributes().size());
    }

    // A RecordLength that does not cover the form the attribute declares is refused before any Form field is read:
    // the walk only guarantees the fixed header at the cursor, so reading Form would leave the record.
    TEST_METHOD(AttributeShorterThanItsDeclaredFormIsRefused)
    {
        // 56 + 952 = 1008, so the walk lands there with exactly 16 bytes left: enough for the fixed header, and
        // short of both the resident form (24 bytes) and the nonresident one (72).
        for (const UCHAR formCode : {RESIDENT_FORM, NONRESIDENT_FORM})
        {
            const std::vector<std::vector<BYTE>> attributes {MakeResident($DATA, L"", 952, 900)};
            std::vector<BYTE> record = MakeRecord(attributes, false);
            ForgeAttributeAt(record, 1008, $BITMAP, formCode, 16);
            MFTRecord mftRecord;

            Assert::IsTrue(SUCCEEDED(Parse(mftRecord, record)));
            Assert::AreEqual(size_t(1), mftRecord.GetDataAttributes().size());
            Assert::IsNull(mftRecord.GetBitmapAttribute(L"").get(), std::to_wstring(formCode).c_str());
        }
    }

    // A $REPARSE_POINT does not have to sit in the base record. A file with enough names, or a long enough
    // attribute list, keeps it in a child record, while every consumer asks the base record what kind of file this
    // is: ParseRecord() registers a child's attributes with its base, so the attribute is reachable from there and
    // only the flags were missing. The wof flag was fixed when a collected sample came back full of zeros; these
    // answer the record dump, which then named no reparse point while holding its attribute, and had no fixture
    // until ParseRecord() could be driven over a forged base and child pair.
    //
    // 'wof' is not among the tags: WOFReparseAttribute parses the reparse data at construction, so that one is
    // pinned by the xpress16k fixture with its reparse point in a child record, against the filesystem's hashes.
    TEST_METHOD(ReparsePointOfAChildRecordMarksTheBaseRecord)
    {
        const std::vector<std::pair<DWORD, bool>> tags {
            {IO_REPARSE_TAG_SYMLINK, true}, {IO_REPARSE_TAG_MOUNT_POINT, false}};

        for (const auto& [tag, isSymLink] : tags)
        {
            std::vector<BYTE> baseSegment = MakeRecord({MakeResident($DATA, L"", 952, 900)}, false);
            std::vector<BYTE> childSegment = MakeRecord({MakeReparsePoint(tag, 48, 16)}, false);
            MFTRecord baseRecord;
            MFTRecord childRecord;

            Assert::IsTrue(SUCCEEDED(Parse(baseRecord, baseSegment)), L"the base record itself");
            GiveBaseRecordAnAttributeList(baseRecord);

            Assert::IsTrue(SUCCEEDED(Parse(childRecord, childSegment, &baseRecord)), L"the child record");
            Assert::IsTrue(childRecord.HasReparsePoint(), L"the child record holding the attribute was not marked");
            Assert::IsTrue(
                baseRecord.HasReparsePoint(), L"the base record of a reparse point held in a child was not marked");
            Assert::AreEqual(isSymLink, baseRecord.IsSymbolicLink(), L"base record symlink flag");
            Assert::AreEqual(!isSymLink, baseRecord.IsJunction(), L"base record junction flag");
            Assert::IsFalse(baseRecord.IsOverlayFile(), L"neither tag is a wof overlay");

            // The other half of the blind spot: the attribute always did reach the base record, so the dump read
            // the flags as "no reparse point" over an attribute list that held one.
            const std::vector<AttributeListEntry>& entries = baseRecord.GetAttributeList();
            Assert::IsTrue(
                std::any_of(
                    entries.cbegin(),
                    entries.cend(),
                    [](const AttributeListEntry& entry) { return entry.TypeCode() == $REPARSE_POINT; }),
                L"the child's attribute was not registered with the base record");
        }
    }

    // A WOF reparse point that fails to parse, here too short for its header, must not drop the record: the file
    // stays listed, still marked as an overlay so its data is not read as the zeros of its sparse $DATA.
    TEST_METHOD(BadWofReparsePointKeepsTheRecord)
    {
        std::vector<BYTE> record = MakeRecord({MakeReparsePoint(IO_REPARSE_TAG_WOF, 48, 16)}, false);
        MFTRecord mftRecord;

        Assert::IsTrue(SUCCEEDED(Parse(mftRecord, record)));
        Assert::IsTrue(mftRecord.HasReparsePoint());
        Assert::IsTrue(mftRecord.IsOverlayFile());
    }

    // A $REPARSE_POINT can be non resident: its tag must be read from the volume, else a WOF file is not seen as one
    // and its sparse $DATA reads as zeros. The value sits in cluster 3 of the test volume.
    TEST_METHOD(NonResidentWofReparsePointIsRead)
    {
        // Cluster 3: the tag then 16 bytes of WOF header (version 1, file provider, provider version 1, XPRESS4K)
        std::vector<BYTE> volume(4 * 4096, BYTE(0));
        const size_t reparseOffset = 3 * 4096;
        *reinterpret_cast<ULONG*>(&volume[reparseOffset]) = IO_REPARSE_TAG_WOF;
        *reinterpret_cast<USHORT*>(&volume[reparseOffset + 4]) = 16;
        const ULONG wofHeader[4] = {1, 2, 1, 0};
        memcpy(&volume[reparseOffset + 8], wofHeader, sizeof(wofHeader));

        std::vector<BYTE> reparse = MakeNonresident($REPARSE_POINT, L"", 0x50);
        ATTRIBUTE_RECORD_HEADER* header = reinterpret_cast<ATTRIBUTE_RECORD_HEADER*>(reparse.data());
        header->Form.Nonresident.FileSize = 24;
        header->Form.Nonresident.ValidDataLength = 24;
        reparse[header->Form.Nonresident.MappingPairsOffset + 2] = 0x03;

        std::vector<BYTE> record = MakeRecord({reparse}, false);
        MFTRecord mftRecord;

        Assert::IsTrue(SUCCEEDED(Parse(mftRecord, record, nullptr, MakeVolumeReader(volume))));
        Assert::IsTrue(mftRecord.HasReparsePoint());
        Assert::IsTrue(mftRecord.IsOverlayFile());
    }

    // The names of a symlink whose reparse data does not fit in the record are read from the value the record parse
    // read off the volume: Parse() refused a non resident value, and the symlink had no target.
    TEST_METHOD(NonResidentSymlinkReparsePointHasItsNames)
    {
        const std::wstring substituteName = L"\\Device\\HarddiskVolume1\\target";
        const std::wstring printName = L"C:\\target";
        const USHORT substituteBytes = static_cast<USHORT>(substituteName.size() * sizeof(WCHAR));
        const USHORT printBytes = static_cast<USHORT>(printName.size() * sizeof(WCHAR));
        const USHORT dataLength =
            static_cast<USHORT>(FIELD_OFFSET(REPARSE_POINT_DATA, Data) + substituteBytes + printBytes);
        const ULONG valueLength = FIELD_OFFSET(REPARSE_POINT_ATTRIBUTE, Data) + dataLength;

        // Cluster 3: the symlink reparse point, its substitute name then its print name
        std::vector<BYTE> volume(4 * 4096, BYTE(0));
        const size_t reparseOffset = 3 * 4096;
        REPARSE_POINT_ATTRIBUTE* reparseValue = reinterpret_cast<REPARSE_POINT_ATTRIBUTE*>(&volume[reparseOffset]);
        reparseValue->TypeAndFlags = IO_REPARSE_TAG_SYMLINK;
        reparseValue->DataLength = dataLength;
        REPARSE_POINT_DATA* reparseData = reinterpret_cast<REPARSE_POINT_DATA*>(reparseValue->Data);
        reparseData->SubstituteNameOffset = 0;
        reparseData->SubstituteNameLength = substituteBytes;
        reparseData->PrintNameOffset = substituteBytes;
        reparseData->PrintNameLength = printBytes;
        memcpy(reparseData->Data, substituteName.c_str(), substituteBytes);
        memcpy(reparseData->Data + substituteBytes, printName.c_str(), printBytes);

        std::vector<BYTE> reparse = MakeNonresident($REPARSE_POINT, L"", 0x50);
        ATTRIBUTE_RECORD_HEADER* header = reinterpret_cast<ATTRIBUTE_RECORD_HEADER*>(reparse.data());
        header->Form.Nonresident.FileSize = valueLength;
        header->Form.Nonresident.ValidDataLength = valueLength;
        reparse[header->Form.Nonresident.MappingPairsOffset + 2] = 0x03;

        std::vector<BYTE> record = MakeRecord({reparse}, false);
        MFTRecord mftRecord;

        Assert::IsTrue(SUCCEEDED(Parse(mftRecord, record, nullptr, MakeVolumeReader(volume))));
        Assert::IsTrue(mftRecord.IsSymbolicLink());

        const std::vector<AttributeListEntry>& entries = mftRecord.GetAttributeList();
        const auto entry = std::find_if(entries.cbegin(), entries.cend(), [](const AttributeListEntry& candidate) {
            return candidate.TypeCode() == $REPARSE_POINT;
        });
        Assert::IsTrue(entry != entries.cend(), L"the $REPARSE_POINT was not registered");

        const std::shared_ptr<ReparsePointAttribute> symlink =
            std::dynamic_pointer_cast<ReparsePointAttribute>(entry->Attribute());
        Assert::IsNotNull(symlink.get());
        Assert::IsTrue(SUCCEEDED(symlink->Parse()), L"the names of a non resident value were refused");
        Assert::AreEqual(substituteName, symlink->SubstituteName());
        Assert::AreEqual(printName, symlink->PrintName());
    }

    // A tag this code knows nothing about is still a reparse point, and the kind flags stay off: the dump prints
    // [reparse point] alone for it, on the base record as on the child.
    TEST_METHOD(UnknownReparseTagMarksNothingButTheReparsePoint)
    {
        std::vector<BYTE> baseSegment = MakeRecord({MakeResident($DATA, L"", 952, 900)}, false);
        std::vector<BYTE> childSegment = MakeRecord({MakeReparsePoint(IO_REPARSE_TAG_DEDUP, 48, 16)}, false);
        MFTRecord baseRecord;
        MFTRecord childRecord;

        Assert::IsTrue(SUCCEEDED(Parse(baseRecord, baseSegment)));
        GiveBaseRecordAnAttributeList(baseRecord);

        Assert::IsTrue(SUCCEEDED(Parse(childRecord, childSegment, &baseRecord)));
        Assert::IsTrue(baseRecord.HasReparsePoint());
        Assert::IsFalse(baseRecord.IsSymbolicLink());
        Assert::IsFalse(baseRecord.IsJunction());
        Assert::IsFalse(baseRecord.IsOverlayFile());
    }

    // The record holding its own reparse point keeps answering for itself, which is every file small enough to fit
    // in one record.
    TEST_METHOD(ReparsePointOfABaseRecordMarksThatRecord)
    {
        std::vector<BYTE> record = MakeRecord({MakeReparsePoint(IO_REPARSE_TAG_MOUNT_POINT, 48, 16)}, false);
        MFTRecord mftRecord;

        Assert::IsTrue(SUCCEEDED(Parse(mftRecord, record)));
        Assert::IsTrue(mftRecord.HasReparsePoint());
        Assert::IsTrue(mftRecord.IsJunction());
        Assert::IsFalse(mftRecord.IsSymbolicLink());
    }

    // A record can parse to no attributes at all: an $END marker where the first attribute should be, which is
    // what an incomplete or forged record looks like. It then never allocates an attribute list, and every reader
    // of GetAttributeList() dereferenced that null - NTFSInfo's columns, FileFind, the record dump, nineteen call
    // sites. The list reads as empty instead, and the attribute lookups answer "not found" rather than crashing.
    TEST_METHOD(RecordWithNoAttributeHasAnEmptyAttributeList)
    {
        std::vector<BYTE> record = MakeRecord({}, false);
        *reinterpret_cast<ATTRIBUTE_TYPE_CODE*>(record.data() + kFirstAttributeOffset) = $END;
        MFTRecord mftRecord;

        Assert::IsTrue(SUCCEEDED(Parse(mftRecord, record)));
        Assert::IsTrue(mftRecord.IsParsed());
        Assert::IsTrue(mftRecord.GetAttributeList().empty(), L"a record with no attribute has no attributes");
        Assert::IsNull(mftRecord.GetBitmapAttribute(L"$I30").get());
        Assert::IsNull(mftRecord.GetIndexRootAttribute(L"$I30").get());
        Assert::IsNull(mftRecord.GetIndexAllocationAttribute(L"$I30").get());

        // GetIndexAttributes is the one a directory-flagged record of this shape reaches, through
        // ParseI30AndCallback: it must report the index as unusable, not fault on the way there.
        std::shared_ptr<IndexRootAttribute> indexRoot;
        std::shared_ptr<IndexAllocationAttribute> indexAllocation;
        std::shared_ptr<BitmapAttribute> bitmap;
        const std::shared_ptr<VolumeReader> reader = std::make_shared<GeometryReader>();
        Assert::IsTrue(
            FAILED(mftRecord.GetIndexAttributes(reader, L"$I30", indexRoot, indexAllocation, bitmap)),
            L"an index with no attribute behind it is invalid data");
    }

    // The base record of a child does not have to carry a list either. ParseRecord registers a child's attributes
    // into its base's list, so a base record that parsed none was a null dereference there: the child is kept and
    // the base is given an empty list, which the registration a few lines down already allowed for.
    TEST_METHOD(ChildRecordOfABaseWithoutAnAttributeListIsRegistered)
    {
        std::vector<BYTE> baseSegment = MakeRecord({}, false);
        *reinterpret_cast<ATTRIBUTE_TYPE_CODE*>(baseSegment.data() + kFirstAttributeOffset) = $END;
        std::vector<BYTE> childSegment = MakeRecord({MakeReparsePoint(IO_REPARSE_TAG_SYMLINK, 48, 16)}, false);
        MFTRecord baseRecord;
        MFTRecord childRecord;

        Assert::IsTrue(SUCCEEDED(Parse(baseRecord, baseSegment)));
        Assert::IsTrue(baseRecord.GetAttributeList().empty(), L"the base record has no list of its own");

        Assert::IsTrue(SUCCEEDED(Parse(childRecord, childSegment, &baseRecord)));
        Assert::AreEqual(
            size_t(1), baseRecord.GetAttributeList().size(), L"the child's attribute was not registered");
        Assert::IsTrue(baseRecord.IsSymbolicLink(), L"and the flags still reach it");
    }

    // A run list that cannot be decoded, here a run whose length field claims 9 bytes, must fail the open of the data:
    // it used to give an empty stream with S_OK, a sample silently collected empty with no lost range.
    TEST_METHOD(BadRunListFailsTheDataOpen)
    {
        std::vector<BYTE> data = MakeNonresident($DATA, L"", 0x50);
        const size_t mappingPairsOffset =
            reinterpret_cast<ATTRIBUTE_RECORD_HEADER*>(data.data())->Form.Nonresident.MappingPairsOffset;
        data[mappingPairsOffset] = 0x19;
        std::vector<BYTE> record = MakeRecord({data}, false);
        MFTRecord mftRecord;

        Assert::IsTrue(SUCCEEDED(Parse(mftRecord, record)));
        Assert::AreEqual(size_t(1), mftRecord.GetDataAttributes().size());

        const std::shared_ptr<VolumeReader> reader = std::make_shared<GeometryReader>();
        std::shared_ptr<ByteStream> rawStream;
        std::shared_ptr<ByteStream> dataStream;
        Assert::IsTrue(
            FAILED(mftRecord.GetDataAttributes()[0]->GetStreams(reader, rawStream, dataStream)),
            L"a run list that cannot be decoded must fail the data open");
        Assert::IsNull(dataStream.get());
        Assert::IsNull(mftRecord.GetDataAttributes()[0]->GetDataStream(reader).get());
    }

    // A continuation attribute is placed at its lowest vcn: with the extension record of vcn 1 missing, the extents of
    // vcn 2 must still be read at offset 8192, and the missing cluster read as zeros.
    TEST_METHOD(ContinuationIsPlacedAtItsLowestVcn)
    {
        constexpr ULONGLONG kCluster = 4096;
        std::vector<BYTE> baseBytes = MakeNonresident($DATA, L"", 0x50);
        ATTRIBUTE_RECORD_HEADER* baseHeader = reinterpret_cast<ATTRIBUTE_RECORD_HEADER*>(baseBytes.data());
        baseHeader->Form.Nonresident.AllocatedLength = 3 * kCluster;
        baseHeader->Form.Nonresident.FileSize = 3 * kCluster;
        baseHeader->Form.Nonresident.ValidDataLength = 3 * kCluster;

        // vcn 2, one cluster at lcn 3
        std::vector<BYTE> lastBytes = MakeNonresident($DATA, L"", 0x50);
        ATTRIBUTE_RECORD_HEADER* lastHeader = reinterpret_cast<ATTRIBUTE_RECORD_HEADER*>(lastBytes.data());
        lastHeader->Form.Nonresident.LowestVcn = 2;
        lastHeader->Form.Nonresident.HighestVcn = 2;
        lastBytes[lastHeader->Form.Nonresident.MappingPairsOffset + 2] = 0x03;

        const auto base = std::make_shared<MftRecordAttribute>(baseHeader, nullptr);
        const auto last = std::make_shared<MftRecordAttribute>(lastHeader, nullptr);
        Assert::IsTrue(SUCCEEDED(base->AddContinuationAttribute(last)));

        const std::shared_ptr<VolumeReader> reader = std::make_shared<GeometryReader>();
        MFTUtils::NonResidentDataAttrInfo* info = base->GetNonResidentInformation(reader);
        Assert::IsNotNull(info);

        std::vector<MFTUtils::DataSegment> segments;
        Assert::IsTrue(SUCCEEDED(MFTUtils::GetDataSegments(*info, segments)));
        Assert::AreEqual(size_t(3), segments.size());
        Assert::IsTrue(segments[1].bUnallocated, L"the missing cluster must be read as zeros");
        Assert::AreEqual(kCluster, segments[1].ullFileBasedOffset);
        Assert::AreEqual(2 * kCluster, segments[2].ullFileBasedOffset);
        Assert::AreEqual(3 * kCluster, segments[2].ullDiskBasedOffset);
        Assert::IsFalse(segments[2].bUnallocated);
    }

    // Only a run with no LCN field is sparse. $Boot is written '11 <count> 00': an LCN of 0 is cluster 0 and was read
    // as a hole, so $Boot was collected as zeros. A delta of 0 still names clusters; a negative LCN fails the run list.
    TEST_METHOD(RunListLcnZeroIsNotSparse)
    {
        // The cluster size of GeometryReader
        constexpr ULONGLONG kCluster = 4096;
        const std::shared_ptr<VolumeReader> reader = std::make_shared<GeometryReader>();
        const auto decode =
            [&reader](std::initializer_list<BYTE> runs, LONGLONG highestVcn, MFTUtils::NonResidentDataAttrInfo& info) {
                std::vector<BYTE> bytes = MakeNonresident($DATA, L"", 0x60);
                ATTRIBUTE_RECORD_HEADER* header = reinterpret_cast<ATTRIBUTE_RECORD_HEADER*>(bytes.data());
                std::fill(bytes.begin() + header->Form.Nonresident.MappingPairsOffset, bytes.end(), BYTE(0));
                std::copy(runs.begin(), runs.end(), bytes.begin() + header->Form.Nonresident.MappingPairsOffset);
                header->Form.Nonresident.HighestVcn = highestVcn;
                return MFTUtils::GetAttributeNRExtents(header, info, reader);
            };

        MFTUtils::NonResidentDataAttrInfo boot;
        Assert::IsTrue(SUCCEEDED(decode({0x11, 0x02, 0x00}, 1, boot)));
        Assert::AreEqual(size_t(1), boot.ExtentsVector.size());
        Assert::IsFalse(boot.ExtentsVector[0].bZero);
        Assert::AreEqual(ULONGLONG(0), boot.ExtentsVector[0].DiskOffset);
        Assert::AreEqual(2 * kCluster, boot.ExtentsVector[0].DataSize);

        // lcn 2, then a delta of 0 (lcn 2 again), then a run with no LCN field
        MFTUtils::NonResidentDataAttrInfo runs;
        Assert::IsTrue(SUCCEEDED(decode({0x11, 0x01, 0x02, 0x11, 0x01, 0x00, 0x01, 0x01}, 2, runs)));
        Assert::AreEqual(size_t(3), runs.ExtentsVector.size());
        Assert::IsFalse(runs.ExtentsVector[1].bZero);
        Assert::AreEqual(2 * kCluster, runs.ExtentsVector[1].DiskOffset);
        Assert::IsTrue(runs.ExtentsVector[2].bZero);

        MFTUtils::NonResidentDataAttrInfo negative;
        Assert::IsTrue(FAILED(decode({0x11, 0x01, 0xFF}, 0, negative)));

        // lcn 1, then the largest 8-byte delta: the sum overflows
        MFTUtils::NonResidentDataAttrInfo overflow;
        Assert::IsTrue(FAILED(
            decode({0x11, 0x01, 0x01, 0x81, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x7F}, 1, overflow)));
    }

    // The valid data length counts decoded bytes. It was applied to the compressed bytes of the unit holding it: a unit
    // stored as raw chunks (a 2-byte header each) lost the last 2 * 4 bytes before it, read as zeros (DATA-309). The
    // unit: 4 raw chunks over 5 clusters at lcn 2, then 11 sparse clusters; the valid data length is inside chunk 3.
    TEST_METHOD(CompressedValidDataLengthCutsTheDecodedData)
    {
        constexpr ULONGLONG kCluster = 4096;
        constexpr size_t kChunk = 4096;
        constexpr size_t kChunkCount = 4;
        constexpr ULONGLONG kFileSize = kChunkCount * kChunk;
        constexpr ULONGLONG kValidDataSize = 3 * kChunk + 100;

        std::vector<BYTE> volume(8 * kCluster, BYTE(0));
        std::vector<BYTE> expected(static_cast<size_t>(kFileSize), BYTE(0));
        for (size_t chunk = 0; chunk < kChunkCount; ++chunk)
        {
            // An uncompressed chunk header: 4096 + 2 - 3 in the low 12 bits, the compressed bit clear
            const size_t header = 2 * kCluster + chunk * (kChunk + 2);
            volume[header] = 0xFF;
            volume[header + 1] = 0x3F;
            for (size_t i = 0; i < kChunk; ++i)
            {
                const BYTE value = static_cast<BYTE>((chunk * kChunk + i) % 251 + 1);
                volume[header + 2 + i] = value;
                if (chunk * kChunk + i < kValidDataSize)
                {
                    expected[chunk * kChunk + i] = value;
                }
            }
        }

        std::vector<BYTE> dataBytes = MakeNonresident($DATA, L"", 0x50);
        ATTRIBUTE_RECORD_HEADER* header = reinterpret_cast<ATTRIBUTE_RECORD_HEADER*>(dataBytes.data());
        header->Flags = 0x0001;  // LZNT1, within ATTRIBUTE_FLAG_COMPRESSION_MASK
        header->Form.Nonresident.CompressionUnit = 4;
        header->Form.Nonresident.HighestVcn = 15;
        header->Form.Nonresident.AllocatedLength = 16 * kCluster;
        header->Form.Nonresident.FileSize = kFileSize;
        header->Form.Nonresident.ValidDataLength = kValidDataSize;
        const BYTE runs[] = {0x11, 0x05, 0x02, 0x01, 0x0B, 0x00};
        std::copy(std::cbegin(runs), std::cend(runs), dataBytes.begin() + header->Form.Nonresident.MappingPairsOffset);

        const auto attribute = std::make_shared<MftRecordAttribute>(header, nullptr);
        const std::shared_ptr<VolumeReader> reader = std::make_shared<SeekingVolumeReader>(volume);
        std::shared_ptr<ByteStream> rawStream;
        std::shared_ptr<ByteStream> dataStream;
        Assert::IsTrue(SUCCEEDED(attribute->GetStreams(reader, rawStream, dataStream)));
        Assert::IsNotNull(dataStream.get());
        Assert::AreEqual(kFileSize, dataStream->GetSize());

        std::vector<BYTE> data(static_cast<size_t>(kFileSize), BYTE(0xCC));
        ULONGLONG read = 0;
        Assert::IsTrue(SUCCEEDED(dataStream->Read(data.data(), data.size(), &read)));
        Assert::AreEqual(kFileSize, read);

        const size_t validEnd = static_cast<size_t>(kValidDataSize);
        Assert::IsTrue(
            std::equal(expected.cbegin() + validEnd - 16, expected.cbegin() + validEnd, data.cbegin() + validEnd - 16),
            L"the bytes before the valid data length must be the stored ones");
        Assert::IsTrue(
            std::all_of(data.cbegin() + validEnd, data.cend(), [](BYTE value) { return value == 0; }),
            L"the bytes from the valid data length on must be zeros");
        Assert::IsTrue(data == expected);
    }
};

}  // namespace Orc::Test
