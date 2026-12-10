#
# SPDX-License-Identifier: LGPL-2.1-or-later
#
# Copyright © 2011-2019 ANSSI. All Rights Reserved.
#
# Author(s): fabienfl
#            Jean Gautier
#

macro(orc_add_compile_options)

set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_compile_definitions(
    UNICODE
    _UNICODE
    NOMINMAX
    BOOST_NO_SWPRINTF
    _SILENCE_ALL_CXX17_DEPRECATION_WARNINGS
    _SILENCE_ALL_MS_EXT_DEPRECATION_WARNINGS
    _7ZIP_ST
    GSL_USE_STD_BYTE=0
)

if("${CMAKE_SYSTEM_VERSION}" STREQUAL "5.1")
    add_compile_definitions(
        _WIN32_WINNT=0x0501
        WINVER=0x0501
        NTDDI_VERSION=0x05010200
    )
elseif("${CMAKE_SYSTEM_VERSION}" STREQUAL "6.1")
    add_compile_definitions(
        _WIN32_WINNT=0x0601
        WINVER=0x0601
        NTDDI_VERSION=0x06010000
    )
endif()

if(${TARGET_ARCH} STREQUAL "x64")
    add_compile_definitions(
        _WIN64
    )
endif()

# ORC_VERBOSE_DIAGNOSTICS: see the option in the top-level CMakeLists.txt and the macros in
# src/OrcLib/Log/VerboseDiagnostics.h.
#
# The generator expression is not decoration: these builds are multi-config, so Debug and MinSizeRel
# come out of ONE configure and the choice cannot be made at configure time. Diagnosis configurations
# get it; the ones that ship do not. ORC_SHIP_RELWITHDEBINFO moves RelWithDebInfo to the shipping side
# for a consumer that releases it.
if(ORC_VERBOSE_DIAGNOSTICS)
    message(WARNING
        "ORC_VERBOSE_DIAGNOSTICS is ON for every configuration: logs may carry values normally "
        "withheld, a captured session token among them. Keep such a binary to yourself.")
    add_compile_definitions(
        ORC_VERBOSE_DIAGNOSTICS
    )
else()
    add_compile_definitions(
        $<$<OR:$<CONFIG:Debug>,$<AND:$<CONFIG:RelWithDebInfo>,$<NOT:$<BOOL:${ORC_SHIP_RELWITHDEBINFO}>>>>:ORC_VERBOSE_DIAGNOSTICS>
    )
endif()


#
# Compile options
#

# C4995: Function that was marked with pragma deprecated.
# BEWARE: Option order matters
# This is currently required by fmt 7.0.0
add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:/wd4995>)

if (CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    # C4995: Function that was marked with pragma deprecated.
    #
    # Enable this would triggers some error when using clang-tidy with PCH.
    # Did not investigate but confirmed multiple times it was the cause.
    #
    # ---
    #
    # error: exception handling was enabled in PCH file but is currently disabled [clang-diagnostic-error]
    # 1 error generated.
    # Error while processing C:\dev\orc\dfir-orc\tests\OrcLibTest\binary_buffer_test.cpp.
    # Found compiler errors, but -fix-errors was not specified.
    # Fixes have NOT been applied.
    #
    # Found compiler error(s).
    #
    add_compile_options(
        -Wpointer-to-int-cast
        -Wno-deprecated-declarations
        -Wno-defaulted-function-deleted
        -Wno-delete-non-abstract-non-virtual-dtor
        -Wno-enum-compare
        -Wno-final-dtor-non-final-class
        -Wno-inconsistent-missing-override
        -Wno-ignored-pragmas
        -Wno-invalid-noreturn
        -Wno-logical-not-parentheses
        -Wno-microsoft-extra-qualification
        -Wno-microsoft-exception-spec
        -Wno-microsoft-goto
        -Wno-microsoft-include
        -Wno-microsoft-template
        -Wno-missing-braces
        -Wno-nonportable-include-path
        -Wno-overloaded-virtual
        -Wno-parentheses
        -Wno-pessimizing-move
        -Wno-reorder-ctor
        -Wno-return-type
        -Wno-switch
        -Wno-tautological-constant-out-of-range-compare
        -Wno-unknown-pragmas
        -Wno-unknown-warning-option
        -Wno-unused-const-variable
        -Wno-unused-function
        -Wno-unused-lambda-capture
        -Wno-unused-local-typedef
        -Wno-unused-private-field
        -Wno-unused-value
        -Wno-unused-variable
        -Wno-writable-strings
    )
endif()


# Fix warning with 'cl' about overriding existing value
string(REPLACE "/EHsc" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")

list(APPEND COMPILE_OPTIONS_C_CXX
    /EHa  # Enable C++ exception with SEH (required by Robustness.cpp: _set_se_translator)
    /Oy-  # Omit frame pointer
    /sdl  # Enable additional security checks
    /bigobj
    /WX
)

if (CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    list(APPEND COMPILE_OPTIONS_C_CXX /MP)  # Multi processor compilation
endif()

foreach(OPTION IN ITEMS ${COMPILE_OPTIONS_C_CXX})
    add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:${OPTION}>)
endforeach()

list(APPEND COMPILE_OPTIONS_RELEASE
    $<$<COMPILE_LANGUAGE:C,CXX>:/guard:cf>
)

foreach(OPTION IN ITEMS ${COMPILE_OPTIONS_RELEASE})
    add_compile_options($<$<CONFIG:RELEASE>:${OPTION}>)
    add_compile_options($<$<CONFIG:MINSIZEREL>:${OPTION}>)
    add_compile_options($<$<CONFIG:RELWITHDEBINFO>:${OPTION}>)
endforeach()


#
# Link options
#
if (NOT CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    # TODO: enable SAFESEH when clang add support
    add_link_options("/SAFESEH:NO")
endif()

add_link_options(
    /WX
)

list(APPEND LINK_OPTIONS_RELEASE /GUARD:CF)
foreach(OPTION IN ITEMS ${LINK_OPTIONS_RELEASE})
    add_link_options($<$<CONFIG:RELEASE>:${OPTION}>)
    add_link_options($<$<CONFIG:MINSIZEREL>:${OPTION}>)
    add_link_options($<$<CONFIG:RELWITHDEBINFO>:${OPTION}>)
endforeach()

set(OPTION "/OPT:REF")
add_link_options($<$<CONFIG:MINSIZEREL>:${OPTION}>)

set(OPTION "/INCREMENTAL:NO")
add_link_options($<$<CONFIG:RELWITHDEBINFO>:${OPTION}>)

endmacro()

# rc.exe opens the files of the BINARY resources itself: no dependency scanner sees them, so an edited one would not
# rebuild the .res. Adds them to the OBJECT_DEPENDS of 'rcFile', in the calling directory, since source properties
# are directory scoped: call it in each directory with a target compiling 'rcFile'.
function(orc_add_rc_binary_depends rcFile)
    get_filename_component(rcDir "${rcFile}" DIRECTORY)
    file(STRINGS "${rcFile}" lines REGEX "^[A-Za-z0-9_]+[ \t]+BINARY[ \t]+\"")

    set(depends)
    foreach(line IN LISTS lines)
        string(REGEX REPLACE "^.*BINARY[ \t]+\"([^\"]+)\".*$" "\\1" path "${line}")
        list(APPEND depends "${rcDir}/${path}")
    endforeach()

    set_property(SOURCE "${rcFile}" APPEND PROPERTY OBJECT_DEPENDS ${depends})

    # The list is read at configure time: an edited .rc configures again
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${rcFile}")
endfunction()
