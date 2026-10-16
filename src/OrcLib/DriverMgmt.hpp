#pragma once

#include "DriverMgmt.h"


#pragma managed(push, off)

namespace Orc {

template <typename _Tout, typename _Tin>
inline Result<size_t> Driver::DeviceIoControl(DWORD dwIoControlCode, const Span<_Tin>& input, const Span<_Tout>& output)
{
    using namespace msl::utilities;

    DWORD nOutBufferSize = 0LU;
    if (!SafeCast(output.size() * sizeof(_Tout), nOutBufferSize))
        return Win32Error(ERROR_ARITHMETIC_OVERFLOW);

    DWORD dwBytesReturned = 0LU;
    if (auto hr = DeviceIoControl(
            dwIoControlCode,
            static_cast<LPVOID>(input.data()),
            SafeInt<DWORD>(input.size() * sizeof(_Tin)),
            static_cast<LPVOID>(output.data()),
            nOutBufferSize,
            &dwBytesReturned,
            NULL);
        FAILED(hr))
        return SystemError(hr);

    auto count = DeviceIoControlOutputCount(dwBytesReturned, nOutBufferSize, sizeof(_Tout));
    if (!count)
    {
        Log::Error(
            L"{}::DeviceIoControl({}) returned incomplete/invalid data ({} bytes returned for an output buffer of {} "
            L"bytes when expected element size is {})",
            m_strServiceName,
            dwIoControlCode,
            dwBytesReturned,
            nOutBufferSize,
            sizeof(_Tout));
    }

    return count;
}

template <typename _Tout, typename _Tin>
inline Result<Buffer<_Tout>>
Driver::DeviceIoControl(DWORD dwIoControlCode, const Span<_Tin>& input, DWORD dwExpectedOutputElements)
{
    using namespace msl::utilities;

    Buffer<_Tout> output;
    output.resize(dwExpectedOutputElements);

    DWORD nOutBufferSize = 0LU;
    if (!SafeCast(output.size() * sizeof(_Tout), nOutBufferSize))
        return Win32Error(ERROR_ARITHMETIC_OVERFLOW);

    DWORD dwBytesReturned = 0LU;

    if (input.empty())
    {
        if (auto hr = DeviceIoControl(
                dwIoControlCode, NULL, 0LU, static_cast<LPVOID>(output.data()), nOutBufferSize, &dwBytesReturned, NULL);
            FAILED(hr))
            return SystemError(hr);
    }
    else
    {
        if (auto hr = DeviceIoControl(
                dwIoControlCode,
                static_cast<LPVOID>(input.data()),
                SafeInt<DWORD>(input.size() * sizeof(_Tin)),
                static_cast<LPVOID>(output.data()),
                nOutBufferSize,
                &dwBytesReturned,
                NULL);
            FAILED(hr))
            return SystemError(hr);
    }

    auto count = DeviceIoControlOutputCount(dwBytesReturned, nOutBufferSize, sizeof(_Tout));
    if (!count)
    {
        Log::Error(
            L"{}::DeviceIoControl({}) returned incomplete/invalid data ({} bytes returned for an output buffer of {} "
            L"bytes when expected element size is {})",
            m_strServiceName,
            dwIoControlCode,
            dwBytesReturned,
            nOutBufferSize,
            sizeof(_Tout));
        return count.error();
    }

    output.resize(*count);
    return output;
}

template <typename _Tin>
inline Result<void> Driver::DeviceIoControl(DWORD dwIoControlCode, const Span<_Tin>& input)
{
    using namespace msl::utilities;

    DWORD dwBytesReturned = 0LU;
    if (auto hr = DeviceIoControl(
            dwIoControlCode,
            static_cast<LPVOID>(input.data()),
            SafeInt<DWORD>(input.size() * sizeof(_Tin)),
            NULL,
            0LU,
            &dwBytesReturned,
            NULL);
        FAILED(hr))
        return SystemError(hr);
    return {};
}

template <typename _Tout>
inline Result<Buffer<_Tout>> Driver::DeviceIoControl(DWORD dwIoControlCode, DWORD dwExpectedOutputElements)
{
    using namespace msl::utilities;

    Buffer<_Tout> output;
    output.resize(dwExpectedOutputElements);

    DWORD nOutBufferSize = 0LU;
    if (!SafeCast(output.size() * sizeof(_Tout), nOutBufferSize))
        return Win32Error(ERROR_ARITHMETIC_OVERFLOW);

    DWORD dwBytesReturned = 0LU;
    if (auto hr = DeviceIoControl(
            dwIoControlCode, NULL, 0LU, static_cast<LPVOID>(output.data()), nOutBufferSize, &dwBytesReturned, NULL);
        FAILED(hr))
        return SystemError(hr);

    auto count = DeviceIoControlOutputCount(dwBytesReturned, nOutBufferSize, sizeof(_Tout));
    if (!count)
    {
        Log::Error(
            L"{}::DeviceIoControl({}) returned incomplete/invalid data ({} bytes returned for an output buffer of {} "
            L"bytes when expected element size is {})",
            m_strServiceName,
            dwIoControlCode,
            dwBytesReturned,
            nOutBufferSize,
            sizeof(_Tout));
        return count.error();
    }

    output.resize(*count);
    return output;
}

}

#pragma managed(pop)
