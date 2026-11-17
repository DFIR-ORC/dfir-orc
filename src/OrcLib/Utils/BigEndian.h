//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//
#pragma once

#include <cassert>
#include <cstdint>
#include <type_traits>

#include "Utils/BufferView.h"

namespace Orc {

// The bytes of a value, written most significant first, as an integer: fewer bytes than 'T' are the low ones
template <typename T>
std::enable_if_t<std::is_unsigned_v<T>, T> BigEndianValue(BufferView bytes)
{
    assert(bytes.size() <= sizeof(T));

    T value = 0;
    for (const uint8_t byte : bytes)
    {
        value = static_cast<T>((value << 8) | byte);
    }

    return value;
}

}  // namespace Orc
