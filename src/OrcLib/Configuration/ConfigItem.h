//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2011-2019 ANSSI. All Rights Reserved.
//
// Author(s): Jean Gautier (ANSSI)
//
#pragma once

#include "OrcLib.h"

#include <vector>
#include <string>

#include "ParameterCheck.h"

#pragma managed(push, off)

namespace Orc {

class ConfigItem
{
public:  // TYPES
    enum ConfigItemType : char
    {
        NODE = 0,
        NODELIST = 1,
        ATTRIBUTE = 1 << 1
    };

    enum ConfigItemFlags : char
    {
        OPTION = 0,
        MANDATORY = 1,
        TRIMMED = 1 << 1,
        ALL = 0x0F
    };

    enum ConfigItemStatus : char
    {
        MISSING = 0,
        PRESENT = 1
    };

    typedef HRESULT (*AdderFunction)(ConfigItem& parent, DWORD dwIndex);
    typedef HRESULT (*NamedAdderFunction)(ConfigItem& parent, DWORD dwIndex, std::wstring_view name);
    typedef HRESULT (*InitFunction)(ConfigItem& item);

public:  // PROPERTIES
    ConfigItemType Type;
    ConfigItemFlags Flags;
    ConfigItemStatus Status;
    std::wstring strName;
    DWORD dwIndex;
    DWORD dwOrderIndex;
    std::vector<ConfigItem> SubItems;
    std::vector<ConfigItem> NodeList;

    std::wstring strData;

public:  // METHODS
    ConfigItem()
    {
        Type = ConfigItem::NODE;
        Flags = ConfigItem::OPTION;
        Status = ConfigItem::MISSING;
        dwIndex = 0;
        dwOrderIndex = 0;
    }

    ConfigItem(LPCWSTR name, DWORD index, ConfigItemType type, ConfigItemFlags flags)
        : Type(type)
        , Flags(flags)
        , Status(MISSING)
        , strName(name)
        , dwIndex(index)
    {
    }

    ConfigItem(const ConfigItem& other) noexcept;

    ConfigItem(ConfigItem&& other) noexcept
    {
        Type = other.Type;
        Flags = other.Flags;
        Status = other.Status;
        std::swap(strName, other.strName);
        dwIndex = other.dwIndex;
        dwOrderIndex = other.dwOrderIndex;
        std::swap(SubItems, other.SubItems);
        std::swap(strData, other.strData);
        std::swap(NodeList, other.NodeList);
    }

    ConfigItem& operator=(const ConfigItem& item) noexcept;
    ConfigItem& operator=(ConfigItem&& other) noexcept
    {
        Type = other.Type;
        Flags = other.Flags;
        Status = other.Status;
        std::swap(strName, other.strName);
        dwIndex = other.dwIndex;
        dwOrderIndex = other.dwOrderIndex;
        std::swap(SubItems, other.SubItems);
        std::swap(strData, other.strData);
        std::swap(NodeList, other.NodeList);
        return *this;
    };

    ConfigItem& operator[](DWORD dwIdx) { return SubItems[dwIdx]; }
    const ConfigItem& operator[](DWORD dwIdx) const { return SubItems[dwIdx]; }

    bool operator!() const
    {
        if (Status != ConfigItemStatus::PRESENT)
            return true;
        return false;
    }

    explicit operator std::wstring() const { return strData; }

    LPCWSTR c_str() const { return strData.c_str(); }
    size_t size() const { return strData.size(); }
    bool empty() const { return strData.empty(); }

    explicit operator DWORD() const;
    explicit operator DWORD32() const;
    explicit operator DWORD64() const;

    explicit operator bool() const
    {
        if ((Status & ConfigItemStatus::PRESENT) == ConfigItemStatus::PRESENT)
            return true;
        return false;
    }

    operator std::wstring_view() const { return std::wstring_view(strData); }
    operator const std::wstring&() const { return strData; }

    ConfigItem& Item(LPCWSTR szIndex);
    const ConfigItem& Item(LPCWSTR szIndex) const;

    HRESULT AddAttribute(std::wstring_view name, DWORD index, ConfigItemFlags flags);
    HRESULT AddAttribute(LPCWSTR szAttr, DWORD index, ConfigItemFlags flags);

    HRESULT AddChildNode(std::wstring_view name, DWORD index, ConfigItemFlags flags);
    HRESULT AddChildNode(LPCWSTR szName, DWORD index, ConfigItemFlags flags);

    HRESULT AddChildNodeList(LPCWSTR szName, DWORD index, ConfigItemFlags flags);

    HRESULT AddChild(const ConfigItem& item);

    HRESULT AddChild(ConfigItem&& item);

    HRESULT AddChild(AdderFunction adder, DWORD dwIdx) { return adder(*this, dwIdx); }

    HRESULT AddChild(LPCWSTR szName, NamedAdderFunction adder, DWORD dwIdx);

    HRESULT AddChild(std::wstring_view name, NamedAdderFunction adder, DWORD dwIdx);

    HRESULT ToXml(std::wstring& output) const;

private:
    static std::shared_ptr<XmlLiteExtension> m_xmlLite;
};

}  // namespace Orc

// Logging indexes
constexpr auto CONFIG_LOGFILE = 0U;
constexpr auto CONFIG_TRACE = 1U;
constexpr auto CONFIG_DEBUG = 2U;
constexpr auto CONFIG_INFO = 3U;
constexpr auto CONFIG_WARN = 4U;
constexpr auto CONFIG_ERROR = 5U;
constexpr auto CONFIG_CRITICAL = 6U;
constexpr auto CONFIG_VERBOSE = 7U;
constexpr auto CONFIG_NOCONSOLE = 8U;

constexpr auto CONFIG_CSVENCODING = 0U;

// Output
constexpr auto CONFIG_OUTPUT_FORMAT = 0U;
constexpr auto CONFIG_OUTPUT_COMPRESSION = 1U;
constexpr auto CONFIG_OUTPUT_ENCODING = 2U;
constexpr auto CONFIG_OUTPUT_CONNECTION = 3U;
constexpr auto CONFIG_OUTPUT_TABLE = 4U;
constexpr auto CONFIG_OUTPUT_KEY = 5U;
constexpr auto CONFIG_OUTPUT_DISPOSITION = 6U;
constexpr auto CONFIG_OUTPUT_PASSWORD = 7U;

// UPLOAD
constexpr auto CONFIG_UPLOAD_METHOD = 0U;
constexpr auto CONFIG_UPLOAD_SERVER = 1U;
constexpr auto CONFIG_UPLOAD_ROOTPATH = 2U;
constexpr auto CONFIG_UPLOAD_JOBNAME = 3U;
constexpr auto CONFIG_UPLOAD_USER = 4U;
constexpr auto CONFIG_UPLOAD_PASSWORD = 5U;
constexpr auto CONFIG_UPLOAD_OPERATION = 6U;
constexpr auto CONFIG_UPLOAD_MODE = 7U;
constexpr auto CONFIG_UPLOAD_AUTHSCHEME = 8U;
constexpr auto CONFIG_UPLOAD_FILTER_EXC = 9U;
constexpr auto CONFIG_UPLOAD_FILTER_INC = 10U;
constexpr auto CONFIG_UPLOAD_URI = 11U;
constexpr auto CONFIG_UPLOAD_BITS_SMB_DELETE_SHARE = 12U;
constexpr auto CONFIG_UPLOAD_HTTP_METHOD = 13U;
constexpr auto CONFIG_UPLOAD_HTTP_HEADER = 14U;
constexpr auto CONFIG_UPLOAD_HTTP_QUERY = 15U;
constexpr auto CONFIG_UPLOAD_CHUNK_SIZE = 16U;
constexpr auto CONFIG_UPLOAD_HTTPS_SECURITY = 17U;
constexpr auto CONFIG_UPLOAD_INSECURE = 18U;
constexpr auto CONFIG_UPLOAD_SERVER_CERT_PIN = 19U;
constexpr auto CONFIG_UPLOAD_HEADER_LIST = 20U;

// The <rest> step list under <upload> (REST multi-step upload).
constexpr auto CONFIG_UPLOAD_REST_LIST = 21U;

// Proxy attributes on <upload>. Registered AFTER the <header> list (20) and <rest> list (21) because
// ConfigItem::AddAttribute requires dwIndex == SubItems.size() (strictly ascending registration).
constexpr auto CONFIG_UPLOAD_PROXY = 22U;
constexpr auto CONFIG_UPLOAD_PROXY_BYPASS = 23U;
constexpr auto CONFIG_UPLOAD_PROXY_USER = 24U;
constexpr auto CONFIG_UPLOAD_PROXY_PASSWORD = 25U;
constexpr auto CONFIG_UPLOAD_PROXY_AUTHSCHEME = 26U;

// follow_redirects (default off). Registered last by the shared upload_proxy_attributes() tail so both upload
// schemas keep identical indices (ConfigItem::AddAttribute requires strictly ascending registration).
constexpr auto CONFIG_UPLOAD_FOLLOW_REDIRECTS = 27U;

// AWS SigV4 (authscheme="AWSv4"). Registered in upload_proxy_attributes(), the shared tail, so both
// Common::upload() and Wolf::upload() get them; AddAttribute requires dwIndex == SubItems.size(), so
// they must come after the <header> (20) and <rest> (21) child lists.
constexpr auto CONFIG_UPLOAD_ACCESS_KEY = 28U;
constexpr auto CONFIG_UPLOAD_SECRET_KEY = 29U;
constexpr auto CONFIG_UPLOAD_SESSION_TOKEN = 30U;
constexpr auto CONFIG_UPLOAD_AWS_REGION = 31U;
constexpr auto CONFIG_UPLOAD_AWS_SERVICE = 32U;
constexpr auto CONFIG_UPLOAD_AWS_CLOCK = 33U;

// Extra attempts at one <upload> entry before the next entry is tried, and the wait between them.
// Registered by the shared upload tail like everything above, so both upload schemas keep identical
// indices (AddAttribute requires dwIndex == SubItems.size(), so attributes can only be appended).
constexpr auto CONFIG_UPLOAD_RETRY = 34U;
constexpr auto CONFIG_UPLOAD_RETRY_DELAY = 35U;

// keep_former_jobs (BITS, default off): a new run leaves the BITS jobs and stored credentials of former runs.
// Appended to the shared upload tail like everything above, so no existing index moves.
constexpr auto CONFIG_UPLOAD_KEEP_FORMER_JOBS = 36U;

// <uploads>: several destinations, each one an <upload> fallback chain of its own. Attributes first,
// then the <destination> list: AddAttribute and AddChildNodeList both require
// dwIndex == SubItems.size(), so the order of these constants IS the registration order.
constexpr auto CONFIG_UPLOADS_FILTER_INC = 0U;
constexpr auto CONFIG_UPLOADS_FILTER_EXC = 1U;
constexpr auto CONFIG_UPLOADS_DELETE_WHEN_DONE = 2U;
constexpr auto CONFIG_UPLOADS_DESTINATION = 3U;

// Attributes/children of a single <destination> (indices local to the destination item), same
// ascending-registration rule.
constexpr auto CONFIG_DESTINATION_NAME = 0U;
constexpr auto CONFIG_DESTINATION_REQUIRED = 1U;
constexpr auto CONFIG_DESTINATION_ARTIFACTS = 2U;
constexpr auto CONFIG_DESTINATION_FILTER_INC = 3U;
constexpr auto CONFIG_DESTINATION_FILTER_EXC = 4U;
constexpr auto CONFIG_DESTINATION_UPLOAD = 5U;

// Attributes/children of a single <rest> step (indices local to the step item).
constexpr auto CONFIG_REST_HTTP_METHOD = 0U;
constexpr auto CONFIG_REST_PATH = 1U;
constexpr auto CONFIG_REST_HTTP_QUERY = 2U;
constexpr auto CONFIG_REST_ACCEPT_STATUS = 3U;
constexpr auto CONFIG_REST_BODY = 4U;
constexpr auto CONFIG_REST_OFFSET = 5U;
constexpr auto CONFIG_REST_CHUNK_SIZE = 6U;
constexpr auto CONFIG_REST_HEADER_LIST = 7U;
constexpr auto CONFIG_REST_RESPONSE_LIST = 8U;

// session="once" and the <form> field list. Registered AFTER the two child lists above because
// ConfigItem::AddAttribute requires dwIndex == SubItems.size() (strictly ascending registration),
// the same reason the <upload> proxy attributes sit after its child lists.
constexpr auto CONFIG_REST_SESSION = 9U;
constexpr auto CONFIG_REST_FORM_LIST = 10U;

// Attributes of a single <response> capture (indices local to the response item).
constexpr auto CONFIG_RESTRESP_HEADER = 0U;
constexpr auto CONFIG_RESTRESP_DAV_PROPERTY = 1U;
constexpr auto CONFIG_RESTRESP_NAME = 2U;
constexpr auto CONFIG_RESTRESP_DEFAULT = 3U;
constexpr auto CONFIG_RESTRESP_FORM_INPUT = 4U;

// <response attribute="data-requesttoken">: read an attribute's value off whichever tag carries it.
// Appended, never renumbered: an index here is a position in a ConfigItem's SubItems vector.
constexpr auto CONFIG_RESTRESP_ATTRIBUTE = 5U;

// Attributes of a single <form> field (indices local to the form item).
constexpr auto CONFIG_RESTFORM_FIELD = 0U;
constexpr auto CONFIG_RESTFORM_VALUE = 1U;

// DOWNLOAD
constexpr auto CONFIG_DOWNLOAD_METHOD = 0U;
constexpr auto CONFIG_DOWNLOAD_SERVER = 1U;
constexpr auto CONFIG_DOWNLOAD_ROOTPATH = 2U;
constexpr auto CONFIG_DOWNLOAD_JOBNAME = 3U;
constexpr auto CONFIG_DOWNLOAD_COMMAND = 4U;
constexpr auto CONFIG_DOWNLOAD_FILE = 5U;

constexpr auto CONFIG_DOWNLOAD_FILE_NAME = 0U;
constexpr auto CONFIG_DOWNLOAD_FILE_LOCALPATH = 1U;
constexpr auto CONFIG_DOWNLOAD_FILE_DELETE = 2U;

// REGFIND
constexpr auto CONFIG_REGFIND_KEY = 0L;
constexpr auto CONFIG_REGFIND_KEY_REGEX = 1L;
constexpr auto CONFIG_REGFIND_PATH = 2L;
constexpr auto CONFIG_REGFIND_PATH_REGEX = 3L;
constexpr auto CONFIG_REGFIND_VALUE = 4L;
constexpr auto CONFIG_REGFIND_VALUE_REGEX = 5L;
constexpr auto CONFIG_REGFIND_VALUE_TYPE = 6L;
constexpr auto CONFIG_REGFIND_DATA = 7L;
constexpr auto CONFIG_REGFIND_DATA_HEX = 8L;
constexpr auto CONFIG_REGFIND_DATA_REGEX = 9L;
constexpr auto CONFIG_REGFIND_DATA_SIZE = 10L;
constexpr auto CONFIG_REGFIND_DATA_SIZE_GT = 11L;
constexpr auto CONFIG_REGFIND_DATA_SIZE_GE = 12L;
constexpr auto CONFIG_REGFIND_DATA_SIZE_LT = 13L;
constexpr auto CONFIG_REGFIND_DATA_SIZE_LE = 14L;
constexpr auto CONFIG_REGFIND_DATA_CONTAINS = 15L;
constexpr auto CONFIG_REGFIND_DATA_CONTAINS_HEX = 16L;

constexpr auto CONFIG_FILEFIND_NAME = 0U;
constexpr auto CONFIG_FILEFIND_NAME_MATCH = 1U;
constexpr auto CONFIG_FILEFIND_NAME_REGEX = 2U;
constexpr auto CONFIG_FILEFIND_PATH = 3U;
constexpr auto CONFIG_FILEFIND_PATH_MATCH = 4U;
constexpr auto CONFIG_FILEFIND_PATH_REGEX = 5U;
constexpr auto CONFIG_FILEFIND_SIZE = 6U;
constexpr auto CONFIG_FILEFIND_SIZE_GT = 7U;
constexpr auto CONFIG_FILEFIND_SIZE_GE = 8U;
constexpr auto CONFIG_FILEFIND_SIZE_LT = 9U;
constexpr auto CONFIG_FILEFIND_SIZE_LE = 10U;
constexpr auto CONFIG_FILEFIND_MD5 = 11U;
constexpr auto CONFIG_FILEFIND_SHA1 = 12U;
constexpr auto CONFIG_FILEFIND_SHA256 = 13U;
constexpr auto CONFIG_FILEFIND_HEADER = 14U;
constexpr auto CONFIG_FILEFIND_HEADER_REGEX = 15U;
constexpr auto CONFIG_FILEFIND_HEADER_HEX = 16U;
constexpr auto CONFIG_FILEFIND_HEADER_LENGTH = 17U;
constexpr auto CONFIG_FILEFIND_ADS = 18U;
constexpr auto CONFIG_FILEFIND_ADS_MATCH = 19U;
constexpr auto CONFIG_FILEFIND_ADS_REGEX = 20U;
constexpr auto CONFIG_FILEFIND_EA = 21U;
constexpr auto CONFIG_FILEFIND_EA_MATCH = 22U;
constexpr auto CONFIG_FILEFIND_EA_REGEX = 23U;
constexpr auto CONFIG_FILEFIND_ATTR_NAME = 24U;
constexpr auto CONFIG_FILEFIND_ATTR_MATCH = 25U;
constexpr auto CONFIG_FILEFIND_ATTR_REGEX = 26U;
constexpr auto CONFIG_FILEFIND_ATTR_TYPE = 27U;
constexpr auto CONFIG_FILEFIND_CONTAINS = 28U;
constexpr auto CONFIG_FILEFIND_CONTAINS_HEX = 29U;
constexpr auto CONFIG_FILEFIND_YARA_RULE = 30U;

constexpr auto CONFIG_YARA_SOURCE = 0L;
constexpr auto CONFIG_YARA_BLOCK = 1L;
constexpr auto CONFIG_YARA_OVERLAP = 2L;
constexpr auto CONFIG_YARA_TIMEOUT = 3L;
constexpr auto CONFIG_YARA_SCAN_METHOD = 4L;

constexpr auto CONFIG_TEMPLATE_NAME = 0L;
constexpr auto CONFIG_TEMPLATE_LOCATION = 1L;

constexpr auto CONFIG_HIVE_NAME = 0L;
constexpr auto CONFIG_HIVE_TEMPLATE = 1L;
constexpr auto CONFIG_HIVE_FILEFIND = 2L;
constexpr auto CONFIG_HIVE_FILE = 3L;
constexpr auto CONFIG_HIVE_REGFIND = 4L;

constexpr auto CONFIG_HIVE_REGFIND_TEMPLATE = 0L;

constexpr auto CONFIG_MAXTOTALBYTES = 0U;
constexpr auto CONFIG_MAXBYTESPERSAMPLE = 1U;
constexpr auto CONFIG_MAXSAMPLECOUNT = 2U;
constexpr auto CONFIG_SAMPLE_CONTENT = 3U;
constexpr auto CONFIG_SAMPLE_EXCLUDE = 4U;
constexpr auto CONFIG_SAMPLE_FILEFIND = 5U;
constexpr auto CONFIG_SAMPLE_NAME = 6U;

constexpr auto CONFIG_SAMPLE = 5U;
constexpr auto CONFIG_SAMPLE_NAME_FORMAT = 6U;

constexpr auto CONFIG_COMPUTERNAME = 0U;
constexpr auto CONFIG_BYTESPERSECTOR = 1U;
constexpr auto CONFIG_BYTESPERCLUSTER = 2U;
constexpr auto CONFIG_BYTESPERFRS = 3U;
constexpr auto CONFIG_VOLUME_OFFSET = 4U;
constexpr auto CONFIG_VOLUME_SIZE = 5U;
constexpr auto CONFIG_VOLUME_SHADOWS = 6U;
constexpr auto CONFIG_VOLUME_SHADOWS_PARSER = 7U;
constexpr auto CONFIG_VOLUME_ALTITUDE = 8U;
constexpr auto CONFIG_VOLUME_EXCLUDE = 9U;

constexpr auto CONFIG_SQL_TABLEKEY = 0U;

constexpr auto CONFIG_SQL_CONNECTIONSTRING = 0U;
constexpr auto CONFIG_SQL_TABLE = 1U;
constexpr auto CONFIG_SQL_DISPOSITION = 2U;

constexpr auto CONFIG_SCHEMA_COLUMN_NAME = 0U;
constexpr auto CONFIG_SCHEMA_COLUMN_DESCRIPTION = 1U;
constexpr auto CONFIG_SCHEMA_COLUMN_ARTIFACT = 2U;
constexpr auto CONFIG_SCHEMA_COLUMN_NULL = 3U;
constexpr auto CONFIG_SCHEMA_COLUMN_NOTNULL = 4U;
constexpr auto CONFIG_SCHEMA_COLUMN_FMT = 5U;
constexpr auto CONFIG_SCHEMA_COLUMN_COMMON_MAX = 5U;

constexpr auto CONFIG_SCHEMA_COLUMN_UTF8_MAXLEN = CONFIG_SCHEMA_COLUMN_COMMON_MAX + 1U;
constexpr auto CONFIG_SCHEMA_COLUMN_UTF8_LEN = CONFIG_SCHEMA_COLUMN_COMMON_MAX + 2U;
constexpr auto CONFIG_SCHEMA_COLUMN_UTF16_MAXLEN = CONFIG_SCHEMA_COLUMN_COMMON_MAX + 1U;
constexpr auto CONFIG_SCHEMA_COLUMN_UTF16_LEN = CONFIG_SCHEMA_COLUMN_COMMON_MAX + 2U;

constexpr auto CONFIG_SCHEMA_COLUMN_BINARY_LEN = CONFIG_SCHEMA_COLUMN_COMMON_MAX + 1U;
constexpr auto CONFIG_SCHEMA_COLUMN_BINARY_MAXLEN = CONFIG_SCHEMA_COLUMN_COMMON_MAX + 2U;

constexpr auto CONFIG_SCHEMA_COLUMN_XML_MAXLEN = CONFIG_SCHEMA_COLUMN_COMMON_MAX + 1U;

constexpr auto CONFIG_SCHEMA_COLUMN_ENUM_VALUE = CONFIG_SCHEMA_COLUMN_COMMON_MAX + 1U;
constexpr auto CONFIG_SCHEMA_COLUMN_ENUM_VALUE_INDEX = 0U;

constexpr auto CONFIG_SCHEMA_COLUMN_FLAGS_VALUE = CONFIG_SCHEMA_COLUMN_COMMON_MAX + 1U;
constexpr auto CONFIG_SCHEMA_COLUMN_FLAGS_VALUE_INDEX = 0U;

constexpr auto CONFIG_SCHEMA_TABLEKEY = 0U;

constexpr auto CONFIG_SCHEMA_COLUMN_FIRST_TYPE = 1U;
constexpr auto CONFIG_SCHEMA_COLUMN_BOOL = 1U;
constexpr auto CONFIG_SCHEMA_COLUMN_UINT8 = 2U;
constexpr auto CONFIG_SCHEMA_COLUMN_INT8 = 3U;
constexpr auto CONFIG_SCHEMA_COLUMN_UINT16 = 4U;
constexpr auto CONFIG_SCHEMA_COLUMN_INT16 = 5U;
constexpr auto CONFIG_SCHEMA_COLUMN_UINT32 = 6U;
constexpr auto CONFIG_SCHEMA_COLUMN_INT32 = 7U;
constexpr auto CONFIG_SCHEMA_COLUMN_UINT64 = 8U;
constexpr auto CONFIG_SCHEMA_COLUMN_INT64 = 9U;
constexpr auto CONFIG_SCHEMA_COLUMN_TIMESTAMP = 10U;
constexpr auto CONFIG_SCHEMA_COLUMN_UTF8 = 11U;
constexpr auto CONFIG_SCHEMA_COLUMN_UTF16 = 12U;
constexpr auto CONFIG_SCHEMA_COLUMN_BINARY = 13U;
constexpr auto CONFIG_SCHEMA_COLUMN_GUID = 14U;
constexpr auto CONFIG_SCHEMA_COLUMN_XML = 15U;
constexpr auto CONFIG_SCHEMA_COLUMN_ENUM = 16U;
constexpr auto CONFIG_SCHEMA_COLUMN_FLAGS = 17U;
constexpr auto CONFIG_SCHEMA_COLUMN_LAST_TYPE = 17U;

constexpr auto CONFIG_SCHEMA_TOOL = 0U;
constexpr auto CONFIG_SCHEMA_TABLE = 1U;

#pragma managed(pop)
