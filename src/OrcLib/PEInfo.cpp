// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2011-2021 ANSSI. All Rights Reserved.
//
// Author(s): Jean Gautier (ANSSI)
//
#include "StdAfx.h"

#include "PEInfo.h"
#include "FileInfo.h"
#include "FSUtils.h"

#include "SystemDetails.h"

#include "CryptoHashStream.h"
#include "FuzzyHashStream.h"
#include "MemoryStream.h"
#include "CacheStream.h"

#include "FileFormat/PeParser.h"
#include "ByteStreamHelpers.h"

#pragma comment(lib, "Crypt32.lib")

#include "Log/Log.h"
#include "Utils/Result.h"

using namespace Orc;

namespace {

// The crypto hashes 'algorithms' of 'stream' into 'details': an algorithm not computed (MK_E_UNAVAILABLE) is left empty
HRESULT GetCryptoHashes(CryptoHashStream& stream, CryptoHashStream::Algorithm algorithms, DataDetails& details)
{
    const std::pair<CryptoHashStream::Algorithm, CBinaryBuffer*> outputs[] = {
        {CryptoHashStream::Algorithm::MD5, &details.MD5()},
        {CryptoHashStream::Algorithm::SHA1, &details.SHA1()},
        {CryptoHashStream::Algorithm::SHA256, &details.SHA256()}};

    for (const auto& [algorithm, output] : outputs)
    {
        if (!HasFlag(algorithms, algorithm))
        {
            continue;
        }

        const HRESULT hr = stream.GetHash(algorithm, *output);
        if (FAILED(hr) && hr != MK_E_UNAVAILABLE)
        {
            Log::Debug(L"Failed to get hash {} [{}]", algorithm, SystemError(hr));
            return hr;
        }
    }

    return S_OK;
}

// Up to this size the data is copied in memory once and both the file and the PE hashes read that copy. A larger file
// is read twice from its data stream, by parts, so memory stays bounded (a MemoryStream also stops at 4GB).
constexpr ULONGLONG kInMemoryHashLimit = 256 * 1024 * 1024;

// A copy in memory of 'stream', or nullptr when it cannot be made: the caller then reads the stream itself
std::shared_ptr<MemoryStream> CopyInMemory(ByteStream& stream, ULONGLONG size)
{
    auto memstream = std::make_shared<MemoryStream>();

    HRESULT hr = memstream->OpenForReadWrite(static_cast<DWORD>(size));
    if (FAILED(hr))
    {
        Log::Debug(L"Failed to allocate memory stream (size: {}) [{}]", size, SystemError(hr));
        return nullptr;
    }

    ULONGLONG ullWritten = 0LL;
    hr = stream.CopyTo(*memstream, &ullWritten);
    if (FAILED(hr))
    {
        Log::Debug(L"Failed to copy data in memory (size: {}, copied: {}) [{}]", size, ullWritten, SystemError(hr));
        return nullptr;
    }

    return memstream;
}

// The file hashes of 'source', which is read by parts: a hash stream refuses more than 4GB in one write
HRESULT HashFileData(
    ByteStream& source,
    CryptoHashStream::Algorithm cryptoAlgs,
    FuzzyHashStream::Algorithm fuzzyAlgs,
    DataDetails& details)
{
    HRESULT hr = E_FAIL;

    std::shared_ptr<ByteStream> hashingStream;
    std::shared_ptr<CryptoHashStream> cryptoStream;
    std::shared_ptr<FuzzyHashStream> fuzzyStream;

    if (cryptoAlgs != CryptoHashStream::Algorithm::Undefined)
    {
        cryptoStream = std::make_shared<CryptoHashStream>();
        if (FAILED(hr = cryptoStream->OpenToWrite(cryptoAlgs, nullptr)))
        {
            Log::Debug(L"Failed to open hash stream [{}]", SystemError(hr));
            return hr;
        }

        hashingStream = cryptoStream;
    }

    if (fuzzyAlgs != FuzzyHashStream::Algorithm::Undefined)
    {
        fuzzyStream = std::make_shared<FuzzyHashStream>();
        if (FAILED(hr = fuzzyStream->OpenToWrite(fuzzyAlgs, hashingStream)))
        {
            Log::Debug(L"Failed to open fuzzy hash stream [{}]", SystemError(hr));
            return hr;
        }

        hashingStream = fuzzyStream;
    }

    if (hashingStream == nullptr)
    {
        return S_OK;
    }

    const ULONGLONG size = source.GetSize();
    ULONGLONG ullHashed = 0LL;
    hr = source.CopyTo(*hashingStream, &ullHashed);
    if (FAILED(hr) || ullHashed != size)
    {
        hr = FAILED(hr) ? hr : HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        Log::Debug(L"Failed to hash data (size: {}, hashed: {}) [{}]", size, ullHashed, SystemError(hr));
        return hr;
    }

    if (cryptoStream && FAILED(hr = ::GetCryptoHashes(*cryptoStream, cryptoAlgs, details)))
    {
        return hr;
    }

    if (fuzzyStream && HasFlag(fuzzyAlgs, FuzzyHashStream::Algorithm::SSDeep))
    {
        hr = fuzzyStream->GetHash(FuzzyHashStream::Algorithm::SSDeep, details.SSDeep());
        if (FAILED(hr) && hr != MK_E_UNAVAILABLE)
        {
            Log::Debug(L"Failed to get ssdeep hash [{}]", SystemError(hr));
            return hr;
        }
    }

    return S_OK;
}

template <size_t N>
void StoreHash(const std::optional<std::array<uint8_t, N>>& hash, CBinaryBuffer& output)
{
    if (!hash.has_value())
    {
        return;
    }

    output.SetCount(hash->size());
    std::copy(std::cbegin(*hash), std::cend(*hash), std::begin(output));
}

// The Authenticode hashes 'algorithms' of the PE 'source', which is read by parts
std::error_code HashPeData(ByteStream& source, CryptoHashStream::Algorithm algorithms, DataDetails& details)
{
    std::error_code ec;
    PeParser pe(source, ec);
    if (ec)
    {
        Log::Debug(L"Failed to parse PE [{}]", ec);
        return ec;
    }

    PeParser::PeHash hashes;
    pe.GetAuthenticodeHash(algorithms, hashes, ec);
    if (ec)
    {
        Log::Debug(L"Failed to compute PE hashes [{}]", ec);
        return ec;
    }

    if (HasFlag(algorithms, CryptoHashStream::Algorithm::MD5))
    {
        StoreHash(hashes.md5, details.PeMD5());
    }

    if (HasFlag(algorithms, CryptoHashStream::Algorithm::SHA1))
    {
        StoreHash(hashes.sha1, details.PeSHA1());
    }

    if (HasFlag(algorithms, CryptoHashStream::Algorithm::SHA256))
    {
        StoreHash(hashes.sha256, details.PeSHA256());
    }

    return {};
}

}  // namespace

PEInfo::PEInfo(FileInfo& fileInfo)
    : m_FileInfo(fileInfo)
{
}

PEInfo::~PEInfo() {}

bool PEInfo::HasFileVersionInfo()
{
    if (m_FileInfo.IsDirectory())
        return false;
    if (FAILED(CheckVersionInformation()))
        return false;
    if (m_FileInfo.GetDetails()->FileVersionAvailable())
        return true;
    return false;
}

bool PEInfo::HasExeHeader()
{
    if (m_FileInfo.IsDirectory())
        return false;

    if (FAILED(CheckPEInformation()))
        return false;

    auto& imageDosHeader = m_FileInfo.GetDetails()->GetImageDosHeader();
    if (!imageDosHeader)
    {
        return false;
    }

    // XXX is IMAGE_OS2_SIGNATURE in dosHdr->e_magic or ntHdr->signature ? (if it's the latter, only check for
    // DOS_SIG here)
    if ((imageDosHeader->e_magic == IMAGE_DOS_SIGNATURE) || (imageDosHeader->e_magic == IMAGE_OS2_SIGNATURE)
        || (imageDosHeader->e_magic == IMAGE_OS2_SIGNATURE_LE))
    {
        return true;
    }

    return false;
}

bool PEInfo::HasPEHeader()
{
    if (m_FileInfo.IsDirectory())
        return false;
    if (FAILED(CheckPEInformation()))
        return false;

    return m_FileInfo.GetDetails()->GetImageFileHeader().has_value();
}

const IMAGE_DOS_HEADER* Orc::PEInfo::GetImageDosHeader() const
{
    if (m_FileInfo.GetDetails() == nullptr)
        return NULL;
    if (!m_FileInfo.GetDetails()->GetImageDosHeader().has_value())
    {
        return NULL;
    }

    return &m_FileInfo.GetDetails()->GetImageDosHeader().value();
}

const IMAGE_FILE_HEADER* Orc::PEInfo::GetImageFileHeader() const
{
    if (m_FileInfo.GetDetails() == nullptr)
        return NULL;
    if (!m_FileInfo.GetDetails()->GetImageFileHeader().has_value())
    {
        return NULL;
    }

    return &m_FileInfo.GetDetails()->GetImageFileHeader().value();
}

const IMAGE_OPTIONAL_HEADER32* Orc::PEInfo::GetPe32OptionalHeader() const
{
    auto header = m_FileInfo.GetDetails()->GetOptionalImageHeader();
    if (!header)
    {
        return NULL;
    }

    return std::get_if<IMAGE_OPTIONAL_HEADER32>(&header.value());
}

const IMAGE_OPTIONAL_HEADER64* Orc::PEInfo::GetPe64OptionalHeader() const
{
    auto header = m_FileInfo.GetDetails()->GetOptionalImageHeader();
    if (!header)
    {
        return NULL;
    }

    return std::get_if<IMAGE_OPTIONAL_HEADER64>(&header.value());
}

HRESULT PEInfo::CheckPEInformation()
{
    if (m_FileInfo.GetDetails() == nullptr)
        return E_POINTER;
    if (m_FileInfo.GetDetails()->PEChecked())
        return S_OK;
    return OpenPEInformation();
}

HRESULT PEInfo::OpenPEInformation()
{
    HRESULT hr = E_FAIL;

    if (m_FileInfo.IsDirectory())
        return HRESULT_FROM_WIN32(ERROR_DIRECTORY);

    if (FAILED(hr = m_FileInfo.CheckStream()))
        return hr;

    if (m_FileInfo.GetDetails() == nullptr)
        return E_POINTER;

    m_FileInfo.GetDetails()->SetPEChecked(true);

    CBinaryBuffer buf;
    if (!buf.SetCount(0x400))
        return E_OUTOFMEMORY;

    ULONGLONG ullBytesRead = 0L;

    std::shared_ptr<ByteStream> directStream = m_FileInfo.GetDetails()->GetDataStream();

    CacheStream stream(*directStream, 2048);  // 2048 bytes cache is the sweet spot when measuring I/O

    // > Store first bytes in m_FirstBytes
    {
        if (FAILED(hr = stream.SetFilePointer(0LL, FILE_BEGIN, NULL)))
            return hr;

        if (FAILED(hr = stream.Read(buf.GetData(), buf.GetCount(), &ullBytesRead)))
            return hr;

        buf.SetCount(static_cast<size_t>(ullBytesRead));

        if (!buf.empty())
        {
            CBinaryBuffer fb;
            if (!fb.SetCount(std::min(static_cast<size_t>(BYTES_IN_FIRSTBYTES), buf.GetCount())))
            {
                return E_OUTOFMEMORY;
            }

            CopyMemory(fb.GetData(), buf.GetData(), fb.GetCount());
            m_FileInfo.GetDetails()->SetFirstBytes(std::move(fb));
        }
    }

    std::error_code ec;
    PeParser parser(stream, ec);
    if (ec)
    {
        // BEWARE: Don't log that could be very verbose
        // Log::Debug("Failed to parse PE file [{}]", ec);
        buf.RemoveAll();
        return S_OK;
    }

    m_FileInfo.GetDetails()->SetImageDosHeader(parser.ImageDosHeader());
    if (parser.ImageFileHeader())
    {
        m_FileInfo.GetDetails()->SetImageFileHeader(*parser.ImageFileHeader());
    }

    if (parser.ImageOptionalHeader())
    {
        m_FileInfo.GetDetails()->SetOptionalImageHeader(*parser.ImageOptionalHeader());
    }

    auto securityDirectoryChunk = parser.GetSecurityDirectoryChunk();
    if (securityDirectoryChunk)
    {
        m_FileInfo.GetDetails()->SetSecurityDirectoryChunk(*securityDirectoryChunk);
    }

    // IDEA: could look firstly for lang #0 (neutral) or lang #1033 (en-US) instead of blindly taking the first
    auto versionInfoChunk = parser.GetResourceDataChunk(
        static_cast<WORD>(reinterpret_cast<ULONG_PTR>(RT_VERSION)), static_cast<WORD>(VS_VERSION_INFO));
    if (versionInfoChunk)
    {
        m_FileInfo.GetDetails()->SetVersionInfoChunk(*versionInfoChunk);
    }

    return S_OK;
}

HRESULT PEInfo::CheckVersionInformation()
{
    if (m_FileInfo.GetDetails() == nullptr)
        return E_POINTER;
    if (m_FileInfo.GetDetails()->FileVersionChecked())
        return S_OK;
    return OpenVersionInformation();
}

HRESULT PEInfo::OpenVersionInformation()
{
    HRESULT hr = E_FAIL;

    if (FAILED(hr = m_FileInfo.CheckStream()))
        return hr;
    if (FAILED(hr = CheckPEInformation()))
        return hr;

    m_FileInfo.GetDetails()->SetFileVersionChecked(true);

    if (!HasPEHeader())
        return S_OK;

    if (!m_FileInfo.GetDetails()->GetVersionInfoChunk().has_value())
    {
        return S_OK;
    }

    std::shared_ptr<ByteStream> directStream = m_FileInfo.GetDetails()->GetDataStream();
    if (!directStream)
    {
        return E_POINTER;
    }

    auto stream = std::make_shared<CacheStream>(*directStream, 4096);  // sweet spot for version info

    std::error_code ec;
    PeVersionInfo versionInfo(*stream, *m_FileInfo.GetDetails()->GetVersionInfoChunk(), ec);
    if (ec)
    {
        // The file does hold a version resource but it cannot be parsed: report it here, once, instead of letting
        // each version backed column fail with a generic error. Those columns are then left empty.
        Log::Error(L"Failed to parse version information for '{}' [{}]", m_FileInfo.GetFullName(), ec);
        return S_OK;
    }

    m_FileInfo.GetDetails()->SetVersionInfo(std::move(versionInfo));
    return S_OK;
}

HRESULT PEInfo::CheckSecurityDirectory()
{
    if (m_FileInfo.GetDetails() == nullptr)
        return E_POINTER;
    if (m_FileInfo.GetDetails()->SecurityDirectoryChecked())
        return S_OK;
    return OpenSecurityDirectory();
}

HRESULT PEInfo::OpenSecurityDirectory()
{
    std::error_code ec;
    HRESULT hr = E_FAIL;

    if (m_FileInfo.IsDirectory())
        return HRESULT_FROM_WIN32(ERROR_DIRECTORY);

    if (FAILED(hr = m_FileInfo.CheckStream()))
        return hr;
    if (FAILED(hr = CheckPEInformation()))
        return hr;

    m_FileInfo.GetDetails()->SetSecurityDirectoryChecked(true);

    if (!HasPEHeader())
        return S_OK;

    if (!m_FileInfo.GetDetails()->GetSecurityDirectoryChunk().has_value())
    {
        return S_OK;
    }

    std::shared_ptr<ByteStream> stream = m_FileInfo.GetDetails()->GetDataStream();

    const auto& chunk = *m_FileInfo.GetDetails()->GetSecurityDirectoryChunk();
    std::vector<uint8_t> buffer;
    ReadChunkAt(*stream, chunk.offset, chunk.length, buffer, ec);
    if (ec)
    {
        return ToHRESULT(ec);
    }

    CBinaryBuffer bb;
    if (FAILED(hr = bb.SetData(buffer.data(), buffer.size())))
    {
        Log::Error("Failed to store the security directory [{}]", SystemError(hr));
        return hr;
    }

    m_FileInfo.GetDetails()->SetSecurityDirectory(std::move(bb));

    return S_OK;
}

HRESULT PEInfo::OpenAllHash(Intentions localIntentions)
{
    DWORD dwMajor = 0L, dwMinor = 0L;
    SystemDetails::GetOSVersion(dwMajor, dwMinor);

    const auto& details = m_FileInfo.GetDetails();

    if (details->PeHashAvailable() && details->HashAvailable())
        return S_OK;

    CryptoHashStream::Algorithm algs = CryptoHashStream::Algorithm::Undefined;
    if (HasFlag(localIntentions, Intentions::FILEINFO_MD5))
        algs |= CryptoHashStream::Algorithm::MD5;
    if (HasFlag(localIntentions, Intentions::FILEINFO_SHA1))
        algs |= CryptoHashStream::Algorithm::SHA1;
    if (HasFlag(localIntentions, Intentions::FILEINFO_SHA256))
        algs |= CryptoHashStream::Algorithm::SHA256;

    CryptoHashStream::Algorithm pe_algs = CryptoHashStream::Algorithm::Undefined;
    if (HasFlag(localIntentions, Intentions::FILEINFO_PE_MD5))
        pe_algs |= CryptoHashStream::Algorithm::MD5;
    if (HasFlag(localIntentions, Intentions::FILEINFO_PE_SHA1))
        pe_algs |= CryptoHashStream::Algorithm::SHA1;
    if (HasFlag(localIntentions, Intentions::FILEINFO_PE_SHA256))
        pe_algs |= CryptoHashStream::Algorithm::SHA256;

    FuzzyHashStream::Algorithm fuzzy_algs = FuzzyHashStream::Algorithm::Undefined;

#ifdef ORC_BUILD_SSDEEP
    if (HasFlag(localIntentions, Intentions::FILEINFO_SSDEEP))
        fuzzy_algs = fuzzy_algs | FuzzyHashStream::Algorithm::SSDeep;
#endif

    if (HasAnyFlag(
            localIntentions, Intentions::FILEINFO_AUTHENTICODE_STATUS | Intentions::FILEINFO_AUTHENTICODE_SIGNER))
    {
        pe_algs |=
            CryptoHashStream::Algorithm::MD5 | CryptoHashStream::Algorithm::SHA1 | CryptoHashStream::Algorithm::SHA256;
    }

    auto stream = m_FileInfo.GetDetails()->GetDataStream();
    if (stream == nullptr)
        return E_POINTER;

    const ULONGLONG size = stream->GetSize();
    std::shared_ptr<MemoryStream> copy;
    if (size <= kInMemoryHashLimit)
    {
        copy = ::CopyInMemory(*stream, size);
    }

    // A file hash failure leaves those hashes empty, the PE hashes are still computed before it is returned
    const HRESULT hashError = ::HashFileData(copy ? *copy : *stream, algs, fuzzy_algs, *details);
    if (FAILED(hashError))
    {
        Log::Error(L"Failed to compute hashes of '{}' [{}]", m_FileInfo.m_szFullName, SystemError(hashError));
    }

    std::error_code ec;
    if (copy)
    {
        ec = ::HashPeData(*copy, pe_algs, *details);
    }
    else
    {
        CacheStream cache(*stream, 1048576);
        ec = ::HashPeData(cache, pe_algs, *details);
    }

    // A malformed PE only leaves the PE hashes empty: returning its error would also discard the file hashes above,
    // as their column would fail to write (10.4.0 returned the positive std::errc value, which read as a success)
    if (ec)
    {
        Log::Error(L"Failed to compute PE hashes of '{}' [{}]", m_FileInfo.m_szFullName, ec);
    }

    return hashError;
}

HRESULT PEInfo::OpenPeHash(Intentions localIntentions)
{
    HRESULT hr = E_FAIL;
    if (m_FileInfo.GetDetails()->PeHashAvailable())
        return S_OK;

    if (FAILED(hr = CheckPEInformation()))
        return hr;
    if (!HasPEHeader())
    {
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATATYPE);
    }

    DWORD dwMajor = 0L, dwMinor = 0L;
    SystemDetails::GetOSVersion(dwMajor, dwMinor);

    CryptoHashStream::Algorithm algs = CryptoHashStream::Algorithm::Undefined;
    if (HasFlag(localIntentions, Intentions::FILEINFO_PE_MD5))
        algs |= CryptoHashStream::Algorithm::MD5;
    if (HasFlag(localIntentions, Intentions::FILEINFO_PE_SHA1))
        algs |= CryptoHashStream::Algorithm::SHA1;
    if (HasFlag(localIntentions, Intentions::FILEINFO_PE_SHA256))
        algs |= CryptoHashStream::Algorithm::SHA256;
    if (HasAnyFlag(
            localIntentions, Intentions::FILEINFO_AUTHENTICODE_STATUS | Intentions::FILEINFO_AUTHENTICODE_SIGNER))
    {
        algs |=
            CryptoHashStream::Algorithm::MD5 | CryptoHashStream::Algorithm::SHA1 | CryptoHashStream::Algorithm::SHA256;
    }

    auto stream = m_FileInfo.GetDetails()->GetDataStream();
    if (stream == nullptr)
        return E_POINTER;

    CacheStream cache(*stream, 1048576);
    const std::error_code ec = ::HashPeData(cache, algs, *m_FileInfo.GetDetails());
    if (ec)
    {
        Log::Error(L"Failed to compute PE hashes of '{}' [{}]", m_FileInfo.m_szFullName, ec);
        return ToHRESULT(ec);
    }

    return S_OK;
}
