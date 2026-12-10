//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2011-2019 ANSSI. All Rights Reserved.
//
// Author(s): Yann SALAUN
//
#pragma once

#include "OrcLib.h"

#include "FatTableEntry.h"
#include "BinaryBuffer.h"
#include "Log/Log.h"

#include <algorithm>

#pragma managed(push, off)

namespace Orc {

class FatTable
{
public:
    enum FatTableType
    {
        FAT12,
        FAT16,
        FAT32
    };

    using ClusterChain = std::vector<FatTableEntry>;
    using FatTableChunks = std::vector<std::shared_ptr<CBinaryBuffer>>;

    FatTable(FatTableType type)
        : m_FatTableType(type)
    {
    }

    ~FatTable() {}

    bool IsFat12Table() const { return m_FatTableType == FAT12; }
    bool IsFat16Table() const { return m_FatTableType == FAT16; }
    bool IsFat32Table() const { return m_FatTableType == FAT32; }

    DWORD GetEntrySizeInBits() const
    {
        if (m_FatTableType == FAT12)
            return 12;
        if (m_FatTableType == FAT16)
            return 16;
        else
            return 32;
    }

    void AddChunk(const std::shared_ptr<CBinaryBuffer>& chunk) { mFatTableChunks.push_back(chunk); }

    const FatTableChunks& GetFatTableChunks() { return mFatTableChunks; }

    // The links come from the disk: a chain looping back on one of its clusters (A -> B -> A) is cut at the loop and
    // fails, keeping the clusters before it
    HRESULT FillClusterChain(ULONG firstClusterNumber, ClusterChain& clusterChain) const
    {
        clusterChain.clear();
        FatTableEntry entry(firstClusterNumber, GetEntrySizeInBits());

        uint64_t tableSize = 0;
        for (const auto& chunk : mFatTableChunks)
        {
            tableSize += chunk->GetCount();
        }

        const uint64_t entryCount = (tableSize * 8) / GetEntrySizeInBits();
        std::vector<bool> visited(static_cast<size_t>(entryCount), false);

        do
        {
            const ULONG cluster = entry.GetValue();
            if (cluster < visited.size())
            {
                if (visited[cluster])
                {
                    Log::Debug(
                        L"FAT cluster chain loops back to cluster {:#x} (first: {:#x})", cluster, firstClusterNumber);
                    return HRESULT_FROM_WIN32(ERROR_FILE_CORRUPT);
                }

                visited[cluster] = true;
            }

            clusterChain.push_back(entry);

            if (FAILED(GetEntry(cluster, entry)))
            {
                Log::Debug(L"FAT cluster out of the table (cluster: {:#x}, first: {:#x})", cluster, firstClusterNumber);
                return E_FAIL;
            }

        } while (entry.IsUsed());

        return S_OK;
    }

    HRESULT GetEntry(ULONG entryNumber, FatTableEntry& entry) const
    {
        ULONGLONG ulCurrentOffset = 0;
        ULONGLONG ulTargetOffset = (static_cast<ULONGLONG>(entryNumber) * GetEntrySizeInBits()) / 8;

        auto chunkIter = std::find_if(
            mFatTableChunks.begin(),
            mFatTableChunks.end(),
            [this, &ulCurrentOffset, ulTargetOffset, &entry](const std::shared_ptr<CBinaryBuffer>& chunk) -> bool {
                ULONGLONG ulChunkEndOffset = ulCurrentOffset + chunk->GetCount();

                if (ulTargetOffset >= ulCurrentOffset && ulTargetOffset < ulChunkEndOffset)
                {
                    return true;
                }

                ulCurrentOffset += chunk->GetCount();
                return false;
            });

        if (chunkIter != mFatTableChunks.end())
        {
            ULONGLONG index = ulTargetOffset - ulCurrentOffset;
            const std::shared_ptr<CBinaryBuffer>& buffer(*chunkIter);

            const ULONGLONG readSize =
                (IsFat12Table() || IsFat16Table()) ? sizeof(unsigned short) : sizeof(unsigned long);
            if (index >= buffer->GetCount() || readSize > buffer->GetCount() - index)
                return E_FAIL;

            if (IsFat12Table())
            {
                if (entryNumber % 2 == 0)
                    entry = FatTableEntry(
                        *(reinterpret_cast<unsigned short*>(buffer->GetData() + index)) & 0x0FFF, GetEntrySizeInBits());
                else
                    entry = FatTableEntry(
                        (*(reinterpret_cast<unsigned short*>(buffer->GetData() + index)) & 0xFFF0) >> 4,
                        GetEntrySizeInBits());
            }
            else if (IsFat16Table())
            {
                entry = FatTableEntry(
                    *(reinterpret_cast<unsigned short*>(buffer->GetData() + index)), GetEntrySizeInBits());
            }
            else
                entry =
                    FatTableEntry(*(reinterpret_cast<unsigned long*>(buffer->GetData() + index)), GetEntrySizeInBits());

            return S_OK;
        }
        else
        {
            return E_FAIL;
        }
    }

private:
    FatTableChunks mFatTableChunks;
    FatTableType m_FatTableType;
};

}  // namespace Orc
#pragma managed(pop)
