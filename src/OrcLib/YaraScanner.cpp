//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2011-2019 ANSSI. All Rights Reserved.
//
// Author(s): Jean Gautier (ANSSI)
//
#include "stdafx.h"

#include "EmbeddedResource.h"
#include "MemoryStream.h"
#include "FileStream.h"
#include "FileMappingStream.h"
#include "Stream/PageFaultMapping.h"
#include "Text/Fmt/std_error_code.h"
#include "Utils/BufferSpan.h"

#include "WideAnsi.h"
#include "ParameterCheck.h"

#include "Configuration/ConfigFile_Common.h"

#include "YaraScanner.h"
#include "YaraStaticExtension.h"
#include "yara.h"

#include <algorithm>
#include <limits>
#include <optional>

#include <boost/algorithm/string.hpp>

using namespace Orc;

namespace {

struct YaraMemoryBlockContext
{
    ByteStream& stream;
    YaraScanner::MemoryBlockBuffer& buffer;
    YR_MEMORY_BLOCK_ITERATOR iterator;
    YR_MEMORY_BLOCK block;
    uint64_t streamSize;  // cache stream size
    const uint8_t* mappedData = nullptr;  // the whole stream, read on access, when it could be mapped
    uint64_t dataEnd = std::numeric_limits<uint64_t>::max();  // where a block read found the end of the data
    std::optional<uint64_t> loadedBase;  // offset of the block the buffer holds
};

// A read stops at the end of an NTFS run: read until 'output' is full or the stream ends
Result<size_t> ReadFully(ByteStream& stream, uint64_t offset, BufferSpan output)
{
    HRESULT hr = stream.SetFilePointer(static_cast<LONGLONG>(offset), FILE_BEGIN, nullptr);
    if (FAILED(hr))
    {
        auto ec = SystemError(hr);
        Log::Debug("Failed to seek the stream to scan (offset: {:#x}) [{}]", offset, ec);
        return ec;
    }

    size_t filled = 0;
    while (filled < output.size())
    {
        ULONGLONG bytesRead = 0;
        hr = stream.Read(output.data() + filled, output.size() - filled, &bytesRead);
        if (FAILED(hr))
        {
            auto ec = SystemError(hr);
            Log::Debug("Failed to read the stream to scan (offset: {:#x}) [{}]", offset + filled, ec);
            return ec;
        }

        if (bytesRead == 0)
        {
            break;
        }

        filled += static_cast<size_t>(bytesRead);
    }

    return filled;
}

const uint8_t* YaraFetchDataCallback(YR_MEMORY_BLOCK* block)
{
    auto context = reinterpret_cast<YaraMemoryBlockContext*>(block->context);

    if (context->mappedData != nullptr)
    {
        return context->mappedData;
    }

    // A stream larger than the buffer is fetched as several blocks, and a block can be fetched again: read at its
    // offset
    const BufferSpan output(context->buffer.data(), context->block.size);

    // YARA fetches a block again for each condition and module reading it: the buffer still holds it
    if (context->loadedBase == context->block.base)
    {
        return output.data();
    }

    context->loadedBase.reset();
    const Result<size_t> filled = ::ReadFully(context->stream, context->block.base, output);
    if (!filled)
    {
        Log::Error("Failed to read within Yara's 'fetch_data' callback [{}]", filled.error());

        // Not sure setting this error is approriate, there is no documentation
        context->iterator.last_error = ERROR_CALLBACK_ERROR;

        return nullptr;
    }

    // YARA checks an offset against the block size before it fetches the block (uint32(), modules): the block keeps
    // its size, with zeroes past the end of the data, or YARA would read what the buffer held before
    if (*filled < output.size())
    {
        const uint64_t dataEnd = context->block.base + *filled;
        if (dataEnd < context->dataEnd)
        {
            Log::Debug(L"Stream to scan ended before its size (end: {:#x}, size: {})", dataEnd, context->streamSize);
            context->dataEnd = dataEnd;
        }

        std::fill(output.begin() + *filled, output.end(), static_cast<uint8_t>(0));
    }

    context->loadedBase = context->block.base;
    return output.data();
};

}  // namespace

Result<Orc::YaraConfig> Orc::YaraConfig::Get(const ConfigItem& item)
{
    HRESULT hr = E_FAIL;
    YaraConfig config;

    if (item[CONFIG_YARA_SOURCE])
    {
        boost::split(config.Sources(), (std::wstring_view)item[CONFIG_YARA_SOURCE], boost::is_any_of(L",;"));
    }

    if (item[CONFIG_YARA_BLOCK])
    {
        LARGE_INTEGER blockSize = {0L};
        if (SUCCEEDED(GetFileSizeFromArg(item[CONFIG_YARA_BLOCK].c_str(), blockSize)) && blockSize.QuadPart > 0LL)
        {
            if (blockSize.QuadPart > MAXDWORD)
            {
                Log::Error("Configured block size too big (size: {})", blockSize.QuadPart);
                return std::errc::invalid_argument;
            }

            if (FAILED(hr = config.SetBlockSize(blockSize.LowPart)))
            {
                auto ec = SystemError(hr);
                Log::Error(L"Failed to configure block size (size: {}) [{}]", item[CONFIG_YARA_BLOCK].c_str(), ec);
                return ec;
            }
        }
    }

    if (item[CONFIG_YARA_OVERLAP])
    {
        LARGE_INTEGER overlapSize = {0L};
        if (SUCCEEDED(GetFileSizeFromArg(item[CONFIG_YARA_OVERLAP].c_str(), overlapSize)) && overlapSize.QuadPart > 0LL)
        {
            if (overlapSize.QuadPart > MAXDWORD)
            {
                Log::Error("Configured overlap size too big (size: {})", overlapSize.QuadPart);
                return std::errc::invalid_argument;
            }

            if (FAILED(hr = config.SetOverlapSize(overlapSize.LowPart)))
            {
                auto ec = SystemError(hr);
                Log::Error(L"Failed to configure overlap size (size: {}) [{}]", item[CONFIG_YARA_OVERLAP].c_str(), ec);
                return ec;
            }
        }
    }

    if (item[CONFIG_YARA_TIMEOUT])
    {
        DWORD timeout = 0L;
        if (FAILED(hr = GetIntegerFromArg(item[CONFIG_YARA_TIMEOUT].c_str(), timeout)))
        {
            auto ec = SystemError(hr);
            Log::Error(L"Failed to configure timeout (size: {}) [{}]", item[CONFIG_YARA_TIMEOUT].c_str(), ec);
            return ec;
        }
        else
        {
            config.SetTimeOut(std::chrono::seconds(timeout));
        }
    }

    if (item[CONFIG_YARA_SCAN_METHOD])
    {
        if (FAILED(config.SetScanMethod((std::wstring)item[CONFIG_YARA_SCAN_METHOD])))
        {
            auto ec = SystemError(hr);
            Log::Error(L"Failed to configure scan method (method: {}) [{}]", item[CONFIG_YARA_SCAN_METHOD].c_str(), ec);
            return ec;
        }
    }

    config._isValid = true;
    return config;
}

HRESULT Orc::YaraConfig::SetScanMethod(const std::wstring& strMethod)
{
    if (!_wcsicmp(strMethod.c_str(), L"blocks"))
        _scanMethod = YaraScanMethod::Blocks;
    else if (!_wcsicmp(strMethod.c_str(), L"blocks_legacy"))
        _scanMethod = YaraScanMethod::BlocksLegacy;
    else if (!_wcsicmp(strMethod.c_str(), L"filemapping"))
        _scanMethod = YaraScanMethod::FileMapping;
    else
        return E_INVALIDARG;

    return S_OK;
}

HRESULT Orc::YaraScanner::Initialize(bool bWithCompiler)
{
    if (!m_yara)
    {
        m_yara = std::make_shared<YaraStaticExtension>();

        auto ret = m_yara->yr_initialize();
        if (ret != ERROR_SUCCESS)
        {
            Log::Error("Failed yr_initialize (code: {})", ret);
            return E_FAIL;
        }
    }

    if (bWithCompiler && !m_pCompiler)
    {
        auto ret = m_yara->yr_compiler_create(&m_pCompiler);
        if (!m_pCompiler)
        {
            Log::Error("Failed yr_compiler_create (code: {}) ", ret);
            return E_FAIL;
        }

        m_yara->yr_compiler_set_callback(m_pCompiler, compiler_callback, this);
    }

    return S_OK;
}

HRESULT Orc::YaraScanner::Configure(std::unique_ptr<YaraConfig>& config)
{
    if (config && config->isValid())
    {
        if (config->_blockSize.has_value())
            m_config._blockSize = config->_blockSize.value();
        if (config->_overlapSize.has_value())
            m_config._overlapSize = config->_overlapSize.value();
        if (config->_timeOut.has_value())
            m_config._timeOut = config->_timeOut.value();

        m_config = *config;

        m_blockBuffer.resize(m_config.blockSize());
    }
    else
    {
        m_config = YaraConfig();
        Log::Critical(L"Invalid or missing yara configuration, using default");
    }

    return S_OK;
}

HRESULT Orc::YaraScanner::AddRules(const std::wstring& yara_content_spec)
{
    HRESULT hr = E_FAIL;

    CBinaryBuffer buffer;

    if (EmbeddedResource::IsResourceBased(yara_content_spec))
    {
        if (FAILED(hr = EmbeddedResource::ExtractToBuffer(yara_content_spec, buffer)))
        {
            Log::Error(L"Failed to find and extract resource '{}' [{}]", yara_content_spec, SystemError(hr));
            return hr;
        }

        if (FAILED(hr = AddRules(buffer)))
        {
            Log::Error(L"Failed to add rules from resource '{}' [{}]", yara_content_spec, SystemError(hr));
            return hr;
        }
    }
    else
    {
        auto fstream = std::make_shared<FileStream>();
        if (!fstream)
            return E_OUTOFMEMORY;

        if (FAILED(hr = fstream->ReadFrom(yara_content_spec.c_str())))
        {
            Log::Error(L"Failed to open rules file '{}' [{}]", yara_content_spec, SystemError(hr));
            return hr;
        }

        if (FAILED(hr = AddRules(fstream)))
        {
            Log::Error(L"Failed to add rules from file '{}' [{}]", yara_content_spec, SystemError(hr));
            return hr;
        }
    }
    return S_OK;
}

HRESULT Orc::YaraScanner::AddRules(const std::shared_ptr<ByteStream>& stream)
{
    HRESULT hr = E_FAIL;
    auto memstream = std::dynamic_pointer_cast<Orc::MemoryStream>(stream);
    if (!memstream)
    {
        memstream = std::make_shared<MemoryStream>();

        if (FAILED(hr = memstream->OpenForReadWrite((ULONG)stream->GetSize())))
        {
            Log::Error(L"Failed to open memstream for {} bytes read/write [{}]", stream->GetSize(), SystemError(hr));
            return hr;
        }
        ULONGLONG bytesCopied = 0LL;
        if (FAILED(hr = stream->CopyTo(memstream, &bytesCopied)))
        {
            Log::Error(L"Failed to copy yara stream's {} bytes [{}]", stream->GetSize(), SystemError(hr));
            return hr;
        }
    }

    CBinaryBuffer buffer;
    memstream->GrabBuffer(buffer);

    if (buffer.empty())
    {
        Log::Error("Invalid empty yara rules buffer");
        return hr;
    }

    return AddRules(buffer);
}

HRESULT Orc::YaraScanner::AddRules(CBinaryBuffer& buffer)
{
    m_ErrorCount = 0;
    m_WarningCount = 0;

    // we need to make sure that buffer is null terminated because libyara heavily relies on this
    if (buffer.Get<UCHAR>(buffer.GetCount<UCHAR>() - sizeof(UCHAR)) != '\0')
    {
        buffer.SetCount(buffer.GetCount<UCHAR>() + sizeof(UCHAR));
        buffer.Get<UCHAR>(buffer.GetCount<UCHAR>() - sizeof(UCHAR)) = '\0';
    }

    auto errnum = m_yara->yr_compiler_add_string(m_pCompiler, buffer.GetP<const char>(), nullptr);

    if (errnum > 0)
    {
        Log::Error("Failed Yara rule compilation (error(s): {})", errnum);
        return E_INVALIDARG;
    }

    return S_OK;
}

std::vector<std::string> Orc::YaraScanner::GetRulesSpec(LPCSTR szRules)
{
    HRESULT hr = E_FAIL;
    std::vector<std::string> rules;

    boost::split(rules, szRules, boost::is_any_of(";,"));

    if (rules.empty())
    {
        Log::Error("Empty rules list to enable");
    }

    return rules;
}

std::vector<std::string> Orc::YaraScanner::GetRulesSpec(LPCWSTR szRules)
{
    HRESULT hr = E_FAIL;
    std::vector<std::string> rules;

    CBinaryBuffer buffer;
    if (FAILED(WideToAnsi(szRules, buffer)))
        return rules;

    auto pRules = buffer.GetP<CHAR>();
    boost::split(rules, pRules, boost::is_any_of(";,"));

    if (rules.empty())
    {
        Log::Error("Empty rules list to enable");
    }

    return rules;
}

YR_RULES* Orc::YaraScanner::GetRules()
{
    if (m_pRules)
        return m_pRules;

    m_yara->yr_compiler_get_rules(m_pCompiler, &m_pRules);

    return m_pRules;
}

HRESULT Orc::YaraScanner::EnableRule(LPCSTR strRule)
{
    auto rules = GetRulesSpec(strRule);
    if (rules.empty())
        return E_INVALIDARG;

    YR_RULES* yr_rules = GetRules();
    if (!yr_rules)
    {
        Log::Error("No compiled rules to enable");
        return E_INVALIDARG;
    }

    YR_RULE* yr_rule = nullptr;
    yr_rules_foreach(yr_rules, yr_rule)
    {
        for (const auto& rule : rules)
        {
            if (PathMatchSpecA(yr_rule->identifier, rule.c_str()))
            {
                m_yara->yr_rule_enable(yr_rule);
            }
        }
    }

    return S_OK;
}

HRESULT Orc::YaraScanner::DisableRule(LPCSTR strRule)
{
    auto rules = GetRulesSpec(strRule);
    if (rules.empty())
        return E_INVALIDARG;

    YR_RULES* yr_rules = GetRules();
    if (!yr_rules)
    {
        Log::Error("No compiled rules to enable");
        return E_INVALIDARG;
    }

    YR_RULE* yr_rule = nullptr;
    yr_rules_foreach(yr_rules, yr_rule)
    {
        for (const auto& rule : rules)
        {
            if (PathMatchSpecA(yr_rule->identifier, rule.c_str()))
            {
                m_yara->yr_rule_disable(yr_rule);
            }
        }
    }

    return S_OK;
}

std::pair<std::vector<std::string>, std::vector<std::string>>
Orc::YaraScanner::ScannedRules(std::vector<std::string> rules)
{
    auto retval = std::make_pair(std::vector<std::string>(), std::vector<std::string>());

    std::sort(begin(rules), end(rules));
    auto new_end = std::unique(begin(rules), end(rules));
    rules.erase(new_end, end(rules));

    if (rules.empty())
        return retval;

    YR_RULES* yr_rules = GetRules();
    if (!yr_rules)
    {
        Log::Error("No compiled rules to enable");
        return retval;
    }

    for (const auto& rule : rules)
    {
        bool bFound = false;
        YR_RULE* yr_rule = nullptr;
        yr_rules_foreach(yr_rules, yr_rule)
        {
            if (PathMatchSpecA(yr_rule->identifier, rule.c_str()) && !RULE_IS_DISABLED(yr_rule))
            {
                retval.first.push_back(rule.c_str());
                bFound = true;
                break;
            }
        }
        if (!bFound)
            retval.second.push_back(rule.c_str());
    }

    if (rules.size() != retval.first.size() + retval.second.size())
    {
        Log::Trace(L"Lost some rules while checking if scanned");
    }

    return retval;
}

HRESULT Orc::YaraScanner::Scan(const LPCWSTR& szFileName, MatchingRuleCollection& matchingRules)
{
    HRESULT hr = E_FAIL;
    auto fileStream = std::make_shared<FileStream>();

    if (FAILED(hr = fileStream->ReadFrom(szFileName)))
    {
        Log::Error(L"Failed read for '{}' [{}]", szFileName, SystemError(hr));
        return hr;
    }

    if (FAILED(hr = Scan(fileStream, matchingRules)))
    {
        Log::Error(L"Failed Yara scan for '{}' [{}]", szFileName, SystemError(hr));
        return hr;
    }

    fileStream->Close();

    return S_OK;
}

HRESULT Orc::YaraScanner::Scan(const CBinaryBuffer& buffer, ULONG bytesToScan, MatchingRuleCollection& matchingRules)
{
    if (bytesToScan == 0)
        return S_OK;

    YR_RULES* pRules = GetRules();

    auto scan_details = std::make_pair(this, &matchingRules);

    switch (m_yara->yr_rules_scan_mem(
        pRules,
        buffer.GetP<const uint8_t>(),
        bytesToScan,
        0,
        scan_callback,
        &scan_details,
        (int)std::chrono::seconds(m_config.timeOut()).count()))
    {
        case ERROR_SUCCESS:
            return S_OK;
        case ERROR_INSUFFICIENT_MEMORY:
            return E_OUTOFMEMORY;
        case ERROR_TOO_MANY_SCAN_THREADS:
            Log::Error(L"Too many scan threads");
            return E_FAIL;
        case ERROR_SCAN_TIMEOUT:
            Log::Error(L"Yara scan timeout");
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        case ERROR_CALLBACK_ERROR:
            Log::Error(L"Yara callback return an error");
            return E_FAIL;
        case ERROR_TOO_MANY_MATCHES:
            Log::Error(L"Too many matches in yara scan");
            return S_OK;
        default:
            Log::Error(L"Undefined error code");
            return E_FAIL;
    }
}

HRESULT YaraScanner::ScanBlocks(const std::shared_ptr<ByteStream>& stream, MatchingRuleCollection& matchingRules)
{
    // The whole stream is one block (see 'iterator.first'): mapped, it is read as YARA accesses it with a bounded
    // memory use. Without address space for the mapping (32 bits) it is loaded in the block buffer.
    constexpr size_t kMappingWindowSize = 1024 * 1024;
    constexpr size_t kMappingMemoryBudget = 64 * 1024 * 1024;

    std::unique_ptr<PageFaultMapping> mapping;
    if (stream->GetSize() != 0)
    {
        auto rv = PageFaultMapping::Create(stream, kMappingWindowSize, kMappingMemoryBudget);
        if (rv)
        {
            mapping = std::move(*rv);
        }
        else
        {
            Log::Debug("Failed to map the stream to scan, loading it [{}]", rv.error());
        }
    }

    // Without a mapping the stream is loaded as one block (see 'iterator.first'), in a buffer sized here and not in
    // YARA's callbacks: an allocation failure must not throw through YARA's C frames, and on 32 bits the stream size
    // must not be truncated. A stream larger than the bound is scanned as several blocks, where modules like 'pe' may
    // not see the whole file but every byte is scanned.
    constexpr uint64_t kMaximumBlockSize = sizeof(size_t) == 8 ? 1024ULL * 1024 * 1024 : 256ULL * 1024 * 1024;
    const uint64_t streamSize = stream->GetSize();
    if (!mapping && streamSize != 0)
    {
        const size_t blockSize = static_cast<size_t>(std::min(streamSize, kMaximumBlockSize));
        if (blockSize < streamSize)
        {
            Log::Debug("Scanning the stream by blocks (size: {}, block size: {})", streamSize, blockSize);
        }

        m_blockBuffer.resize(blockSize);
    }

    ::YaraMemoryBlockContext context = {*stream, m_blockBuffer};
    context.mappedData = mapping ? mapping->Data().data() : nullptr;
    context.block.context = &context;
    context.block.fetch_data =
        ::YaraFetchDataCallback;  // BEWARE: will be called for both 'iterator.first' and 'iterator.next'
    context.streamSize = stream->GetSize();  // TODO: still needed as of Yara v4.1.3 but should be useless in the future

    context.iterator.context = reinterpret_cast<void*>(&context);
    context.iterator.last_error = 0;

    // BEWARE: the 'file_size' callback is optional
    context.iterator.file_size = [](YR_MEMORY_BLOCK_ITERATOR* iterator) -> uint64_t {
        auto context = reinterpret_cast<YaraMemoryBlockContext*>(iterator->context);
        return context->stream.GetSize();
    };

    context.iterator.first = [](YR_MEMORY_BLOCK_ITERATOR* iterator) -> YR_MEMORY_BLOCK* {
        auto context = reinterpret_cast<::YaraMemoryBlockContext*>(iterator->context);
        if (context->stream.GetSize() == 0)
        {
            return nullptr;
        }

        ULONGLONG originalOffset;
        HRESULT hr = context->stream.SetFilePointer(0, FILE_BEGIN, &originalOffset);
        if (FAILED(hr))
        {
            Log::Error(L"Failed to seek within 'iterator.first' callback [{}]", SystemError(hr));
            context->iterator.last_error =
                ERROR_CALLBACK_ERROR;  // Not sure setting this error is approriate, there is no documentation
            return nullptr;
        }

        //
        // COMMENT: Unfortunately the block API does not seem to work at least for some modules like 'pe'. It silently
        // fails to parse security directory and rule does not match. The yara.exe binary does map the file completely
        // aswell.
        //
        // On first fetch only read 1MB as it will be often enough for header matching
        // context->block.size = std::min(
        //    static_cast<uint64_t>(context->buffer.size()),
        //    std::min(static_cast<uint64_t>(1048576), context->streamSize));
        if (context->mappedData != nullptr)
        {
            context->block.size = static_cast<size_t>(context->streamSize);
        }
        else
        {
            context->block.size =
                static_cast<size_t>(std::min(context->streamSize, static_cast<uint64_t>(context->buffer.size())));
        }

        context->block.base = 0;
        return &context->block;
    };

    context.iterator.next = [](YR_MEMORY_BLOCK_ITERATOR* iterator) -> YR_MEMORY_BLOCK* {
        auto context = reinterpret_cast<::YaraMemoryBlockContext*>(iterator->context);

        if (context->iterator.last_error)
        {
            return nullptr;
        }

        // The blocks past the end of the data (a stream holding less than its size) would only be zeroes
        if (context->block.base + context->block.size >= context->dataEnd)
        {
            return nullptr;
        }

        context->block.base += context->block.size;
        if (context->block.base == context->streamSize)
        {
            return nullptr;
        }

        if (context->block.base > context->streamSize)
        {
            Log::Warn(L"Unexpected file offset in Yara callback but rule evaluation should consistent");
            return nullptr;
        }

        context->block.size =
            std::min(context->streamSize - context->block.base, static_cast<uint64_t>(context->buffer.size()));
        return &context->block;
    };

    auto scan_details = std::make_pair(this, &matchingRules);

    auto rv = m_yara->yr_rules_scan_mem_blocks(
        GetRules(),
        &context.iterator,
        0,
        scan_callback,
        &scan_details,
        static_cast<int>(std::chrono::seconds(m_config.timeOut()).count()));

    if (mapping && mapping->DataEnd() < mapping->Data().size())
    {
        Log::Warn(
            "Scanned zeroes past the end of the data (end: {:#x}, size: {})",
            mapping->DataEnd(),
            mapping->Data().size());
    }

    if (mapping && mapping->UnreadableBytes() != 0)
    {
        Log::Warn(
            "Scanned zeroes in place of {} unreadable bytes [{}]",
            mapping->UnreadableBytes(),
            mapping->FirstReadError());
    }

    // A stream loaded whole leaves the buffer at its size: release a large one rather than keep it for the whole run
    if (m_blockBuffer.capacity() > kMappingMemoryBudget)
    {
        MemoryBlockBuffer().swap(m_blockBuffer);
    }

    switch (rv)
    {
        case ERROR_SUCCESS:
            return S_OK;
        case ERROR_INSUFFICIENT_MEMORY:
            return E_OUTOFMEMORY;
        case ERROR_TOO_MANY_SCAN_THREADS:
            Log::Error("Too many scan threads");
            return E_FAIL;
        case ERROR_SCAN_TIMEOUT:
            Log::Error("Yara scan timeout");
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        case ERROR_CALLBACK_ERROR:
            Log::Error("Yara callback return an error");
            return E_FAIL;
        case ERROR_TOO_MANY_MATCHES:
            Log::Error("Too many matches in yara scan");
            return S_OK;
        default:
            Log::Error("Unsupported yara error code [{}]", rv);
            return E_FAIL;
    }
}

HRESULT Orc::YaraScanner::Scan(const std::shared_ptr<ByteStream>& stream, MatchingRuleCollection& matchingRules)
{
    if (m_config.ScanMethod() == YaraScanMethod::Blocks)
    {
        return ScanBlocks(stream, matchingRules);
    }

    HRESULT hr = E_FAIL;
    if (stream->GetSize() < m_config.blockSize())
    {
        // Simple case, we scan all the file in one bloc
        auto [hr, memstream] = GetMemoryStream(stream);
        if (FAILED(hr))
            return hr;
        if (!memstream)
            return E_FAIL;

        CBinaryBuffer buffer;
        memstream->GrabBuffer(buffer);

        return Scan(buffer, (ULONG)buffer.GetCount(), matchingRules);
    }
    else
    {
        switch (m_config.ScanMethod())
        {
            case YaraScanMethod::BlocksLegacy:
                return Scan(stream, m_config.blockSize(), m_config.overlapSize(), matchingRules);
            case YaraScanMethod::FileMapping: {
                ULONG ulBytesScanned = 0;
                return ScanFileMapping(stream, matchingRules, ulBytesScanned);
            }
            default:
                return E_UNEXPECTED;
        }
    }
}

HRESULT Orc::YaraScanner::ScanFrom(
    const std::shared_ptr<ByteStream>& stream,
    DWORD dwMoveMethod,
    ULONGLONG pos,
    CBinaryBuffer& buffer,
    MatchingRuleCollection& matchingRules,
    ULONG& bytesScanned)
{
    HRESULT hr = E_FAIL;

    if (FAILED(hr = stream->SetFilePointer(pos, dwMoveMethod, NULL)))
    {
        Log::Error("Failed to move inside stream for yara scan");
        return hr;
    }

    ULONGLONG leftToRead = buffer.GetCount();
    ULONGLONG bytesRead = 0L;

    while (leftToRead > 0)
    {
        ULONGLONG ullBytesRead = 0LL;
        if (FAILED(
                hr = stream->Read(buffer.GetP<BYTE>(static_cast<size_t>(bytesRead)), (UINT)leftToRead, &ullBytesRead)))
        {
            Log::Error("Failed to read {} bytes from stream for yara scan [{}]", buffer.GetCount(), SystemError(hr));
            break;
        }

        if (ullBytesRead == 0)
            break;

        bytesRead += ullBytesRead;
        leftToRead -= ullBytesRead;
    }

    if (FAILED(hr = Scan(buffer, static_cast<ULONG>(bytesRead), matchingRules)))
    {
        Log::Error("Yara scan failed");
        bytesScanned = 0L;
        return hr;
    }
    bytesScanned = static_cast<ULONG>(bytesRead);
    return S_OK;
}

HRESULT Orc::YaraScanner::ScanFileMapping(
    const std::shared_ptr<ByteStream>& stream,
    MatchingRuleCollection& matchingRules,
    ULONG& bytesScanned)
{
    auto fmstream = std::make_shared<FileMappingStream>();
    if (!fmstream)
        return E_POINTER;

    HRESULT hr = fmstream->Open(INVALID_HANDLE_VALUE, PAGE_READWRITE, stream->GetSize(), nullptr);
    if (FAILED(hr))
    {
        Log::Error(
            L"Failed to create pagefile backed filemapping (size: {}, [{}])", stream->GetSize(), SystemError(hr));
        return hr;
    }

    ULONGLONG ullBytesCopied = 0LL;
    if (FAILED(hr = stream->CopyTo(fmstream, &ullBytesCopied)))
    {
        Log::Error(
            "Failed to copy file into file mapping (size: {}, copied: {}, [{}])",
            stream->GetSize(),
            ullBytesCopied,
            SystemError(hr));
        return hr;
    }

    if (ullBytesCopied != stream->GetSize())
    {
        Log::Error(
            "Failed to copy all file content into file mapping (size: {}, copied: {}, [{}])",
            stream->GetSize(),
            ullBytesCopied,
            SystemError(hr));
        return hr;
    }

    auto buffer = fmstream->GetMappedData();

    if (buffer.GetCount() == ullBytesCopied)  // all good
    {
        if (FAILED(hr = Scan(buffer, matchingRules)))
        {
            Log::Error(L"Failed to scan file content in file mapping", stream->GetSize(), ullBytesCopied);
            return hr;
        }
    }
    else
    {
        Log::Error(L"Failed to scan file content in file mapping", stream->GetSize(), ullBytesCopied);
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }
    return S_OK;
}

HRESULT Orc::YaraScanner::Scan(
    const std::shared_ptr<ByteStream>& stream,
    ULONG blockSize,
    ULONG overlapSize,
    MatchingRuleCollection& matchingRules)
{
    HRESULT hr = E_FAIL;
    ULONGLONG ullBytesToScan = stream->GetSize();

    if (ullBytesToScan < blockSize)
        return Scan(stream, matchingRules);

    ULONGLONG ullBytesScanned = 0LL;

    if (FAILED(hr = stream->SetFilePointer(0, FILE_BEGIN, NULL)))
        return hr;

    CBinaryBuffer buffer(true);
    buffer.SetCount(blockSize);

    CBinaryBuffer overlap(true);
    overlap.SetCount(overlapSize);

    bool scanOverlapFlag = false;
    UINT overlapCurrentSize = 0L;
    UINT sizeToCopy = 0L;
    UINT posInBuffer = 0L;

    while (ullBytesScanned < ullBytesToScan)
    {
        ULONG bytes = 0L;
        if (FAILED(hr = ScanFrom(stream, FILE_CURRENT, 0LL, buffer, matchingRules, bytes)))
        {
            Log::Error("Stream yara scan failed [{}]", SystemError(hr));
            return hr;
        }
        if (bytes == 0)  // we have reached a (portentially unexpected) end of file
            return S_OK;

        // Saving beginning of block in end of overlap buffer
        sizeToCopy = std::min(bytes, overlapSize / 2);
        if (auto err = memcpy_s(overlap.GetP<BYTE>(overlapCurrentSize), sizeToCopy, buffer.GetP<BYTE>(), sizeToCopy))
        {
            Log::Error("Error executing memcpy_s (errno: {})", err);
        }
        overlapCurrentSize += sizeToCopy;

        // Scan overlap (but not the first time)
        if (scanOverlapFlag == true)
        {
            if (FAILED(hr = Scan(overlap, overlapCurrentSize, matchingRules)))
            {
                Log::Error("Stream yara overlap scan failed [{}]", SystemError(hr));
                return hr;
            }
            overlapCurrentSize = 0L;
        }
        else
        {
            scanOverlapFlag = true;
        }

        // Saving end of block in beginning of overlap buffer
        // Useless if bytes <= blocksize
        if (bytes < overlapSize / 2)
        {
            sizeToCopy = bytes;
            posInBuffer = 0;
        }
        else
        {
            sizeToCopy = overlapSize / 2;
            posInBuffer = bytes - sizeToCopy;
        }
        if (auto err = memcpy_s(overlap.GetP<BYTE>(), sizeToCopy, buffer.GetP<BYTE>(posInBuffer), sizeToCopy))
        {
            Log::Error("Error executing memcpy_s (errno: {})", err);
        }
        overlapCurrentSize = sizeToCopy;

        ullBytesScanned += bytes;
    }

    return S_OK;
}

HRESULT Orc::YaraScanner::PrintConfiguration()
{
    YR_RULES* yr_rules = GetRules();
    if (!yr_rules)
    {
        Log::Error("No compiled rules to enable");
        return E_INVALIDARG;
    }

    Log::Info(L"Yara scanner is configured with the following rules:");

    YR_RULE* yr_rule = nullptr;
    yr_rules_foreach(yr_rules, yr_rule)
    {
        const auto rule = RULE_IS_DISABLED(yr_rule) ? "disabled" : "enabled";
        Log::Info("Rule: {} ({})", yr_rule->identifier, rule);
    }
    return S_OK;
}

Orc::YaraScanner::~YaraScanner()
{
    if (m_pCompiler)
    {
        m_yara->yr_compiler_destroy(m_pCompiler);
        m_pCompiler = nullptr;
    }
}

void Orc::YaraScanner::compiler_message(int error_level, const char* file_name, int line_number, const char* message)
{
    switch (error_level)
    {
        case YARA_ERROR_LEVEL_ERROR:
            Log::Error("Error in yara rule: {} (line: {})", message, line_number);
            m_ErrorCount++;
            break;
        case YARA_ERROR_LEVEL_WARNING:
            Log::Warn("Warning in yara rule: {} (line: {})", message, line_number);
            m_WarningCount++;
            break;
        default:
            Log::Info("Level: {}, line: {}, {}", error_level, line_number, message);
            break;
    }
}

int Orc::YaraScanner::scan_message(int message, void* message_data, MatchingRuleCollection& matchingRules)
{
    switch (message)
    {
        case CALLBACK_MSG_RULE_MATCHING: {
            Log::Debug("Text matched rule: {}", ((YR_RULE*)message_data)->identifier);
            matchingRules.push_back(((YR_RULE*)message_data)->identifier);
            break;
        }
        case CALLBACK_MSG_RULE_NOT_MATCHING:
            Log::Debug("Text did not match rule: {}", ((YR_RULE*)message_data)->identifier);
            break;
        case CALLBACK_MSG_SCAN_FINISHED:
            Log::Debug("Scan finished");
            break;
        case CALLBACK_MSG_IMPORT_MODULE:
            Log::Debug("Importing module {}", ((YR_MODULE_IMPORT*)message_data)->module_name);
            break;
        case CALLBACK_MSG_MODULE_IMPORTED:
            Log::Debug("Module {} imported", ((YR_OBJECT_STRUCTURE*)message_data)->identifier);
            break;
        default:
            break;
    }
    return CALLBACK_CONTINUE;
}

int Orc::YaraScanner::scan_callback(YR_SCAN_CONTEXT* context, int message, void* message_data, void* user_data)
{
    auto scan_data = (ScanData*)user_data;
    if (scan_data)
        return scan_data->first->scan_message(message, message_data, *(scan_data->second));
    else
        return CALLBACK_ERROR;
}

size_t Orc::YaraScanner::read(void* ptr, size_t size, size_t count, void* user_data)
{
    auto pStream = (ByteStream*)user_data;

    if (!pStream || pStream->IsOpen() != S_OK || pStream->CanRead() != S_OK)
        return 0;

    ULONGLONG cbBytesRead = 0LL;

    if (FAILED(pStream->Read(ptr, size * count, &cbBytesRead)))
    {
        return 0;
    }
    return (size_t)cbBytesRead;
}

size_t Orc::YaraScanner::write(const void* ptr, size_t size, size_t count, void* user_data)
{
    auto pStream = (ByteStream*)user_data;

    if (!pStream || pStream->IsOpen() != S_OK || pStream->CanRead() != S_OK)
        return 0;

    ULONGLONG cbBytesWritten = 0LL;

    if (FAILED(pStream->Write((const PVOID)ptr, size * count, &cbBytesWritten)))
    {
        return 0;
    }
    return (size_t)cbBytesWritten;
}

struct YaraStream : YR_STREAM
{
    std::shared_ptr<ByteStream> byteStream;
};

std::pair<HRESULT, std::shared_ptr<MemoryStream>>
Orc::YaraScanner::GetMemoryStream(const std::shared_ptr<ByteStream>& byteStream)
{
    HRESULT hr = E_FAIL;
    auto memstream = std::dynamic_pointer_cast<MemoryStream>(byteStream);

    if (!memstream)
    {
        memstream = std::make_shared<MemoryStream>();
        if (!memstream)
        {
            return std::make_pair(E_OUTOFMEMORY, nullptr);
        }

        if (FAILED(hr = memstream->OpenForReadWrite(static_cast<DWORD>(byteStream->GetSize()))))
        {
            Log::Error(L"Failed to allocate %I64d bytes in memory stream [{}]", byteStream->GetSize(), SystemError(hr));
            return std::make_pair(hr, nullptr);
        }

        ULONG64 ullBytesCopied = 0LL;
        if (FAILED(hr = byteStream->CopyTo(memstream, &ullBytesCopied)))
        {
            Log::Error(
                L"Failed to load stream %I64d bytes into memory stream [{}]", byteStream->GetSize(), SystemError(hr));
            return std::make_pair(hr, nullptr);
        }

        if (ullBytesCopied != byteStream->GetSize())
        {
            Log::Error(L"Failed to load stream %I64d bytes into memory stream", byteStream->GetSize());
            return std::make_pair(E_FAIL, nullptr);
        }
    }
    return std::make_pair(S_OK, memstream);
}

std::unique_ptr<YR_STREAM> Orc::YaraScanner::GetYaraStream(const std::shared_ptr<ByteStream>& byteStream)
{
    auto retval = std::unique_ptr<YaraStream>();

    retval->read = YaraScanner::read;
    retval->write = YaraScanner::write;
    retval->byteStream = byteStream;
    retval->user_data = retval->byteStream.operator->();

    return retval;
}
