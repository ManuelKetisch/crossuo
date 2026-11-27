// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 CrossUO Team

#include "ArtPackManifest.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <fstream>
#include <sstream>

#if defined(_WIN32)
#include <sys/stat.h>
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#endif

namespace
{

constexpr uint64_t kFnvOffsetBasis = 14695981039346656037ULL;
constexpr uint64_t kFnvPrime = 1099511628211ULL;

inline uint64_t FnvMixByte(uint64_t h, uint8_t b)
{
    return (h ^ uint64_t(b)) * kFnvPrime;
}

inline uint64_t FnvMixU64(uint64_t h, uint64_t v)
{
    for (int i = 0; i < 8; ++i)
    {
        h = FnvMixByte(h, uint8_t((v >> (i * 8)) & 0xFFu));
    }
    return h;
}

inline uint64_t FnvMixString(uint64_t h, const std::string &s)
{
    for (size_t i = 0; i < s.size(); ++i)
    {
        h = FnvMixByte(h, uint8_t(s[i]));
    }
    return FnvMixByte(h, 0xFFu);
}

struct FileStatInfo
{
    bool exists = false;
    bool isDir = false;
    uint64_t size = 0;
    uint64_t mtimeSec = 0;
    uint64_t mtimeNsec = 0;
};

FileStatInfo StatPath(const std::string &path, uint64_t *statCalls)
{
    if (statCalls != nullptr)
    {
        ++(*statCalls);
    }
    FileStatInfo info = {};
#if defined(_WIN32)
    struct _stat64 st = {};
    if (_stat64(path.c_str(), &st) != 0)
    {
        return info;
    }
    info.exists = true;
    info.isDir = (st.st_mode & _S_IFDIR) != 0;
    info.size = (st.st_size > 0) ? uint64_t(st.st_size) : 0ULL;
    info.mtimeSec = (st.st_mtime > 0) ? uint64_t(st.st_mtime) : 0ULL;
    info.mtimeNsec = 0ULL;
#else
    struct stat st = {};
    if (stat(path.c_str(), &st) != 0)
    {
        return info;
    }
    info.exists = true;
    info.isDir = S_ISDIR(st.st_mode);
    info.size = (st.st_size > 0) ? uint64_t(st.st_size) : 0ULL;
    info.mtimeSec = (st.st_mtime > 0) ? uint64_t(st.st_mtime) : 0ULL;
#if defined(__APPLE__)
    info.mtimeNsec = (st.st_mtimespec.tv_nsec > 0) ? uint64_t(st.st_mtimespec.tv_nsec) : 0ULL;
#elif defined(_POSIX_C_SOURCE) && _POSIX_C_SOURCE >= 200809L
    info.mtimeNsec = (st.st_mtim.tv_nsec > 0) ? uint64_t(st.st_mtim.tv_nsec) : 0ULL;
#else
    info.mtimeNsec = 0ULL;
#endif
#endif
    return info;
}

struct DirEntryItem
{
    std::string name;
    std::string fullPath;
    bool isDir = false;
    FileStatInfo st;
};

std::string NormalizeSlashes(const std::string &path)
{
    std::string out = path;
    for (size_t i = 0; i < out.size(); ++i)
    {
        if (out[i] == '\\')
        {
            out[i] = '/';
        }
    }
    while (out.size() > 1u && out.back() == '/')
    {
        out.pop_back();
    }
    return out;
}

void ListDirectorySorted(
    const std::string &dirPath, std::vector<DirEntryItem> &outItems, uint64_t *statCalls)
{
    outItems.clear();
#if defined(_WIN32)
    std::string pattern = NormalizeSlashes(dirPath) + "/*";
    WIN32_FIND_DATAA ffd = {};
    HANDLE hFind = FindFirstFileA(pattern.c_str(), &ffd);
    if (hFind == INVALID_HANDLE_VALUE)
    {
        return;
    }
    do
    {
        if (strcmp(ffd.cFileName, ".") == 0 || strcmp(ffd.cFileName, "..") == 0)
        {
            continue;
        }
        DirEntryItem item;
        item.name = ffd.cFileName;
        item.fullPath = NormalizeSlashes(dirPath) + "/" + item.name;
        item.st = StatPath(item.fullPath, statCalls);
        if (!item.st.exists)
        {
            continue;
        }
        item.isDir = item.st.isDir;
        outItems.push_back(item);
    } while (FindNextFileA(hFind, &ffd) != 0);
    FindClose(hFind);
#else
    DIR *dir = opendir(dirPath.c_str());
    if (dir == nullptr)
    {
        return;
    }
    const std::string cleanBase = NormalizeSlashes(dirPath);
    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr)
    {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
        {
            continue;
        }
        DirEntryItem item;
        item.name = ent->d_name;
        item.fullPath = (cleanBase == "/") ? ("/" + item.name) : (cleanBase + "/" + item.name);
        item.st = StatPath(item.fullPath, statCalls);
        if (!item.st.exists)
        {
            continue;
        }
        item.isDir = item.st.isDir;
        outItems.push_back(item);
    }
    closedir(dir);
#endif
    std::sort(
        outItems.begin(),
        outItems.end(),
        [](const DirEntryItem &a, const DirEntryItem &b) { return a.name < b.name; });
}

void FingerprintSubtreeRec(
    const std::string &dirPath,
    const std::string &relPrefix,
    int depth,
    uint64_t &hash,
    uint64_t *statCalls)
{
    if (depth > 8)
    {
        return;
    }
    std::vector<DirEntryItem> items;
    ListDirectorySorted(dirPath, items, statCalls);
    hash = FnvMixU64(hash, uint64_t(items.size()));
    for (size_t i = 0; i < items.size(); ++i)
    {
        const DirEntryItem &item = items[i];
        const std::string rel = relPrefix.empty() ? item.name : (relPrefix + "/" + item.name);
        hash = FnvMixString(hash, rel);
        hash = FnvMixByte(hash, item.isDir ? 1u : 0u);
        hash = FnvMixU64(hash, item.st.mtimeSec);
        hash = FnvMixU64(hash, item.st.mtimeNsec);
        hash = FnvMixU64(hash, item.st.size);
        if (item.isDir)
        {
            FingerprintSubtreeRec(item.fullPath, rel, depth + 1, hash, statCalls);
        }
    }
}

bool ReadWholeTextFile(const std::string &path, std::string &outText)
{
    std::ifstream ifs(path.c_str(), std::ios::in | std::ios::binary);
    if (!ifs.is_open())
    {
        return false;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    outText = oss.str();
    return true;
}

bool ParseUint32Token(const std::string &tok, uint32_t &outVal)
{
    if (tok.empty())
    {
        return false;
    }
    int base = 10;
    size_t start = 0;
    if (tok.size() > 2u && tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X'))
    {
        base = 16;
        start = 2;
    }
    if (start >= tok.size())
    {
        return false;
    }
    uint64_t acc = 0;
    for (size_t i = start; i < tok.size(); ++i)
    {
        const unsigned char c = static_cast<unsigned char>(tok[i]);
        uint32_t digit = 0;
        if (c >= '0' && c <= '9')
        {
            digit = uint32_t(c - '0');
        }
        else if (base == 16 && c >= 'a' && c <= 'f')
        {
            digit = uint32_t(10 + (c - 'a'));
        }
        else if (base == 16 && c >= 'A' && c <= 'F')
        {
            digit = uint32_t(10 + (c - 'A'));
        }
        else
        {
            return false;
        }
        acc = acc * uint64_t(base) + digit;
        if (acc > 0xFFFFFFFFULL)
        {
            return false;
        }
    }
    outVal = uint32_t(acc);
    return true;
}

bool HasSuffix(const std::string &s, const char *suffix)
{
    const size_t slen = strlen(suffix);
    return s.size() >= slen && s.compare(s.size() - slen, slen, suffix) == 0;
}

// ---------------------------------------------------------------------------
// Minimal Zero-Dep C++14 Recursive-Descent JSON Parser (no exceptions/RTTI)
// ---------------------------------------------------------------------------
struct JsonVal
{
    enum Type : uint8_t
    {
        Null = 0,
        Bool,
        Number,
        String,
        Array,
        Object,
    };

    Type type = Null;
    bool boolVal = false;
    double numVal = 0.0;
    int64_t intVal = 0;
    bool isInt = false;
    std::string strVal;
    std::vector<JsonVal> arrayVal;
    std::vector<std::pair<std::string, JsonVal>> objectVal;

    const JsonVal *Find(const char *key) const
    {
        if (type != Object)
        {
            return nullptr;
        }
        for (size_t i = 0; i < objectVal.size(); ++i)
        {
            if (objectVal[i].first == key)
            {
                return &objectVal[i].second;
            }
        }
        return nullptr;
    }
};

class JsonParser
{
public:
    explicit JsonParser(const std::string &src)
        : m_src(src)
        , m_pos(0)
    {
    }

    bool Parse(JsonVal &out, std::string *outErr)
    {
        SkipWs();
        if (!ParseValue(out, 0))
        {
            if (outErr != nullptr)
            {
                *outErr = m_err.empty() ? "invalid JSON" : m_err;
            }
            return false;
        }
        SkipWs();
        if (m_pos != m_src.size())
        {
            if (outErr != nullptr)
            {
                *outErr = "trailing tokens after JSON document";
            }
            return false;
        }
        return true;
    }

private:
    static constexpr int kMaxDepth = 32;

    void SkipWs()
    {
        while (m_pos < m_src.size())
        {
            const char c = m_src[m_pos];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
            {
                ++m_pos;
            }
            else
            {
                break;
            }
        }
    }

    bool ParseValue(JsonVal &out, int depth)
    {
        if (depth > kMaxDepth)
        {
            m_err = "JSON nesting depth exceeded";
            return false;
        }
        SkipWs();
        if (m_pos >= m_src.size())
        {
            m_err = "unexpected end of JSON";
            return false;
        }
        const char c = m_src[m_pos];
        if (c == '{')
        {
            return ParseObject(out, depth + 1);
        }
        if (c == '[')
        {
            return ParseArray(out, depth + 1);
        }
        if (c == '"')
        {
            out = JsonVal{};
            out.type = JsonVal::String;
            return ParseString(out.strVal);
        }
        if (c == 't' && m_src.compare(m_pos, 4, "true") == 0)
        {
            m_pos += 4;
            out = JsonVal{};
            out.type = JsonVal::Bool;
            out.boolVal = true;
            return true;
        }
        if (c == 'f' && m_src.compare(m_pos, 5, "false") == 0)
        {
            m_pos += 5;
            out = JsonVal{};
            out.type = JsonVal::Bool;
            out.boolVal = false;
            return true;
        }
        if (c == 'n' && m_src.compare(m_pos, 4, "null") == 0)
        {
            m_pos += 4;
            out = JsonVal{};
            out.type = JsonVal::Null;
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9'))
        {
            return ParseNumber(out);
        }
        m_err = "unexpected token in JSON";
        return false;
    }

    bool ParseString(std::string &outStr)
    {
        outStr.clear();
        if (m_pos >= m_src.size() || m_src[m_pos] != '"')
        {
            m_err = "expected '\"'";
            return false;
        }
        ++m_pos;
        while (m_pos < m_src.size())
        {
            const char c = m_src[m_pos++];
            if (c == '"')
            {
                return true;
            }
            if (static_cast<unsigned char>(c) < 0x20u)
            {
                m_err = "unescaped control character in JSON string";
                return false;
            }
            if (c == '\\')
            {
                if (m_pos >= m_src.size())
                {
                    m_err = "unterminated escape in JSON string";
                    return false;
                }
                const char esc = m_src[m_pos++];
                switch (esc)
                {
                    case '"': outStr.push_back('"'); break;
                    case '\\': outStr.push_back('\\'); break;
                    case '/': outStr.push_back('/'); break;
                    case 'b': outStr.push_back('\b'); break;
                    case 'f': outStr.push_back('\f'); break;
                    case 'n': outStr.push_back('\n'); break;
                    case 'r': outStr.push_back('\r'); break;
                    case 't': outStr.push_back('\t'); break;
                    case 'u':
                    {
                        if (m_pos + 4 > m_src.size())
                        {
                            m_err = "truncated \\u escape";
                            return false;
                        }
                        uint32_t code = 0;
                        for (int i = 0; i < 4; ++i)
                        {
                            const char h = m_src[m_pos++];
                            code <<= 4;
                            if (h >= '0' && h <= '9')
                                code |= uint32_t(h - '0');
                            else if (h >= 'a' && h <= 'f')
                                code |= uint32_t(10 + (h - 'a'));
                            else if (h >= 'A' && h <= 'F')
                                code |= uint32_t(10 + (h - 'A'));
                            else
                            {
                                m_err = "invalid hex in \\u escape";
                                return false;
                            }
                        }
                        if (code == 0u)
                        {
                            m_err = "embedded NUL (\\u0000) not permitted in JSON string";
                            return false;
                        }
                        if (code <= 0x7Fu)
                        {
                            outStr.push_back(char(code));
                        }
                        else if (code <= 0x7FFu)
                        {
                            outStr.push_back(char(0xC0u | (code >> 6)));
                            outStr.push_back(char(0x80u | (code & 0x3Fu)));
                        }
                        else
                        {
                            outStr.push_back(char(0xE0u | (code >> 12)));
                            outStr.push_back(char(0x80u | ((code >> 6) & 0x3Fu)));
                            outStr.push_back(char(0x80u | (code & 0x3Fu)));
                        }
                        break;
                    }
                    default:
                        m_err = "invalid escape sequence in JSON string";
                        return false;
                }
            }
            else
            {
                outStr.push_back(c);
            }
        }
        m_err = "unterminated JSON string";
        return false;
    }

    bool ParseNumber(JsonVal &out)
    {
        const size_t start = m_pos;
        if (m_src[m_pos] == '-')
        {
            ++m_pos;
        }
        if (m_pos >= m_src.size() || !isdigit(static_cast<unsigned char>(m_src[m_pos])))
        {
            m_err = "invalid JSON number";
            return false;
        }
        if (m_src[m_pos] == '0')
        {
            ++m_pos;
        }
        else
        {
            while (m_pos < m_src.size() && isdigit(static_cast<unsigned char>(m_src[m_pos])))
            {
                ++m_pos;
            }
        }
        bool hasFracOrExp = false;
        if (m_pos < m_src.size() && m_src[m_pos] == '.')
        {
            hasFracOrExp = true;
            ++m_pos;
            if (m_pos >= m_src.size() || !isdigit(static_cast<unsigned char>(m_src[m_pos])))
            {
                m_err = "invalid JSON fractional number";
                return false;
            }
            while (m_pos < m_src.size() && isdigit(static_cast<unsigned char>(m_src[m_pos])))
            {
                ++m_pos;
            }
        }
        if (m_pos < m_src.size() && (m_src[m_pos] == 'e' || m_src[m_pos] == 'E'))
        {
            hasFracOrExp = true;
            ++m_pos;
            if (m_pos < m_src.size() && (m_src[m_pos] == '+' || m_src[m_pos] == '-'))
            {
                ++m_pos;
            }
            if (m_pos >= m_src.size() || !isdigit(static_cast<unsigned char>(m_src[m_pos])))
            {
                m_err = "invalid JSON exponent";
                return false;
            }
            while (m_pos < m_src.size() && isdigit(static_cast<unsigned char>(m_src[m_pos])))
            {
                ++m_pos;
            }
        }
        const std::string slice = m_src.substr(start, m_pos - start);
        out = JsonVal{};
        out.type = JsonVal::Number;
        char *endPtr = nullptr;
        out.numVal = strtod(slice.c_str(), &endPtr);
        if (!hasFracOrExp)
        {
            char *intEnd = nullptr;
            out.intVal = strtoll(slice.c_str(), &intEnd, 10);
            out.isInt = (intEnd != nullptr && *intEnd == '\0');
        }
        return true;
    }

    bool ParseArray(JsonVal &out, int depth)
    {
        ++m_pos; // '['
        out = JsonVal{};
        out.type = JsonVal::Array;
        SkipWs();
        if (m_pos < m_src.size() && m_src[m_pos] == ']')
        {
            ++m_pos;
            return true;
        }
        while (m_pos < m_src.size())
        {
            JsonVal elem;
            if (!ParseValue(elem, depth))
            {
                return false;
            }
            out.arrayVal.push_back(elem);
            SkipWs();
            if (m_pos >= m_src.size())
            {
                m_err = "unterminated JSON array";
                return false;
            }
            if (m_src[m_pos] == ',')
            {
                ++m_pos;
                continue;
            }
            if (m_src[m_pos] == ']')
            {
                ++m_pos;
                return true;
            }
            m_err = "expected ',' or ']' in JSON array";
            return false;
        }
        m_err = "unterminated JSON array";
        return false;
    }

    bool ParseObject(JsonVal &out, int depth)
    {
        ++m_pos; // '{'
        out = JsonVal{};
        out.type = JsonVal::Object;
        SkipWs();
        if (m_pos < m_src.size() && m_src[m_pos] == '}')
        {
            ++m_pos;
            return true;
        }
        while (m_pos < m_src.size())
        {
            SkipWs();
            std::string key;
            if (!ParseString(key))
            {
                return false;
            }
            SkipWs();
            if (m_pos >= m_src.size() || m_src[m_pos] != ':')
            {
                m_err = "expected ':' after JSON object key";
                return false;
            }
            ++m_pos;
            JsonVal val;
            if (!ParseValue(val, depth))
            {
                return false;
            }
            out.objectVal.push_back(std::make_pair(key, val));
            SkipWs();
            if (m_pos >= m_src.size())
            {
                m_err = "unterminated JSON object";
                return false;
            }
            if (m_src[m_pos] == ',')
            {
                ++m_pos;
                continue;
            }
            if (m_src[m_pos] == '}')
            {
                ++m_pos;
                return true;
            }
            m_err = "expected ',' or '}' in JSON object";
            return false;
        }
        m_err = "unterminated JSON object";
        return false;
    }

    const std::string &m_src;
    size_t m_pos;
    std::string m_err;
};

struct ParsedFileCandidate
{
    bool valid = false;
    bool ignoredOrm = false;
    ArtAssetKind kind = ArtAssetKind_Art;
    uint32_t id = 0;
    bool isAnimFrame = false;
    uint16_t animGraphic = 0;
    uint8_t animGroup = 0;
    uint8_t animDirection = 0;
    uint8_t animFrame = 0;
    ArtMaterialChannel channel = ArtMaterialChannel_Albedo;
    uint8_t scaleHint = 0; // 0 = unspecified, else 1/2/4
    int extPriority = 0;
    bool isKtx2 = false;
};

// Parses stems such as:
//   "1234", "0x4d2", "1234_n", "1234_e", "1234@2x", "1234@4x_n",
//   or for anims: "400_0_1_2", "400_0_1_2_n", "400_0_1_2_e".
ParsedFileCandidate ParseAssetFilename(
    const std::string &filename,
    bool hasKindFromDir,
    ArtAssetKind dirKind,
    uint8_t dirScaleHint)
{
    ParsedFileCandidate out = {};
    const size_t dotPos = filename.find_last_of('.');
    if (dotPos == std::string::npos || dotPos == 0u)
    {
        return out;
    }
    std::string stem = filename.substr(0, dotPos);
    std::string ext = filename.substr(dotPos);
    for (size_t i = 0; i < ext.size(); ++i)
    {
        ext[i] = char(tolower(static_cast<unsigned char>(ext[i])));
    }

    int prio = 0;
    if (ext == ".ktx2")
    {
        prio = 50;
    }
    else if (ext == ".png")
    {
        prio = 40;
    }
    else if (ext == ".bmp")
    {
        prio = 30;
    }
    else if (ext == ".jpg")
    {
        prio = 20;
    }
    else if (ext == ".jpeg")
    {
        prio = 10;
    }
    else
    {
        return out;
    }

    std::string stemLower = stem;
    for (size_t i = 0; i < stemLower.size(); ++i)
    {
        stemLower[i] = char(tolower(static_cast<unsigned char>(stemLower[i])));
    }

    // ADR-003 §3.1: strictly 3 channels ONLY — explicitly ignore _orm sidecars!
    if (HasSuffix(stemLower, "_orm"))
    {
        out.ignoredOrm = true;
        return out;
    }

    ArtMaterialChannel channel = ArtMaterialChannel_Albedo;
    if (HasSuffix(stemLower, "_n"))
    {
        channel = ArtMaterialChannel_Normal;
        stem.resize(stem.size() - 2u);
        stemLower.resize(stemLower.size() - 2u);
    }
    else if (HasSuffix(stemLower, "_e"))
    {
        channel = ArtMaterialChannel_Emissive;
        stem.resize(stem.size() - 2u);
        stemLower.resize(stemLower.size() - 2u);
    }

    uint8_t scaleHint = dirScaleHint;
    if (HasSuffix(stemLower, "@4x"))
    {
        scaleHint = 4u;
        stem.resize(stem.size() - 3u);
        stemLower.resize(stemLower.size() - 3u);
    }
    else if (HasSuffix(stemLower, "@2x"))
    {
        scaleHint = 2u;
        stem.resize(stem.size() - 3u);
        stemLower.resize(stemLower.size() - 3u);
    }
    else if (HasSuffix(stemLower, "@1x"))
    {
        scaleHint = 1u;
        stem.resize(stem.size() - 3u);
        stemLower.resize(stemLower.size() - 3u);
    }

    if (!hasKindFromDir)
    {
        return out;
    }

    out.kind = dirKind;
    out.channel = channel;
    out.scaleHint = scaleHint;
    out.extPriority = prio;
    out.isKtx2 = (ext == ".ktx2");

    // Check animation composite key "<graphic>_<group>_<dir>_<frame>"
    if (dirKind == ArtAssetKind_Anim && stem.find('_') != std::string::npos)
    {
        std::vector<std::string> parts;
        size_t pos = 0;
        while (pos <= stem.size())
        {
            const size_t next = stem.find('_', pos);
            if (next == std::string::npos)
            {
                parts.push_back(stem.substr(pos));
                break;
            }
            parts.push_back(stem.substr(pos, next - pos));
            pos = next + 1u;
        }
        if (parts.size() == 4u)
        {
            uint32_t graphic = 0;
            uint32_t group = 0;
            uint32_t dir = 0;
            uint32_t frame = 0;
            if (ParseUint32Token(parts[0], graphic) && ParseUint32Token(parts[1], group) &&
                ParseUint32Token(parts[2], dir) && ParseUint32Token(parts[3], frame) &&
                graphic <= 0xFFFFu && group <= 0xFFu && dir <= 0xFFu && frame <= 0xFFu)
            {
                out.isAnimFrame = true;
                out.animGraphic = uint16_t(graphic);
                out.animGroup = uint8_t(group);
                out.animDirection = uint8_t(dir);
                out.animFrame = uint8_t(frame);
                out.id = graphic;
                out.valid = true;
                return out;
            }
        }
        return out;
    }

    uint32_t parsedId = 0;
    if (!ParseUint32Token(stem, parsedId) || parsedId > 0xFFFFu)
    {
        return out;
    }

    out.id = parsedId;
    out.valid = true;
    return out;
}

int PathExtensionPriority(const std::string &path)
{
    const size_t dot = path.find_last_of('.');
    if (dot == std::string::npos)
    {
        return 0;
    }
    std::string ext = path.substr(dot);
    for (size_t i = 0; i < ext.size(); ++i)
    {
        ext[i] = char(tolower(static_cast<unsigned char>(ext[i])));
    }
    if (ext == ".ktx2")
        return 50;
    if (ext == ".png")
        return 40;
    if (ext == ".bmp")
        return 30;
    if (ext == ".jpg")
        return 20;
    if (ext == ".jpeg")
        return 10;
    return 0;
}

bool ChannelShouldReplace(
    const std::string &existingPath,
    int newPriority,
    bool forceManifestOverride)
{
    if (existingPath.empty() || forceManifestOverride)
    {
        return true;
    }
    return newPriority > PathExtensionPriority(existingPath);
}

void ApplyCandidateToEntry(
    ArtPackEntry &entry,
    const ParsedFileCandidate &cand,
    const std::string &fullPath,
    const FileStatInfo &st)
{
    ArtPackFileStamp stamp;
    stamp.mtimeSec = st.mtimeSec;
    stamp.mtimeNsec = st.mtimeNsec;
    stamp.fileSize = st.size;

    if (cand.channel == ArtMaterialChannel_Albedo)
    {
        if (ChannelShouldReplace(entry.albedoPath, cand.extPriority, false))
        {
            entry.albedoPath = fullPath;
            entry.albedoIsKtx2 = cand.isKtx2;
            entry.albedoStamp = stamp;
            if (cand.scaleHint != 0u)
            {
                entry.texScale = ArtPackManifest::ValidateTexScale(int(cand.scaleHint), 1u);
            }
        }
    }
    else if (cand.channel == ArtMaterialChannel_Normal)
    {
        if (ChannelShouldReplace(entry.normalPath, cand.extPriority, false))
        {
            entry.normalPath = fullPath;
            entry.normalIsKtx2 = cand.isKtx2;
            entry.normalStamp = stamp;
        }
    }
    else if (cand.channel == ArtMaterialChannel_Emissive)
    {
        if (ChannelShouldReplace(entry.emissivePath, cand.extPriority, false))
        {
            entry.emissivePath = fullPath;
            entry.emissiveIsKtx2 = cand.isKtx2;
            entry.emissiveStamp = stamp;
        }
    }
}

void ScanDirRec(
    const std::string &dirPath,
    bool hasKind,
    ArtAssetKind curKind,
    uint8_t curScaleHint,
    int depth,
    std::unordered_map<uint64_t, ArtPackEntry> &entries,
    std::unordered_map<uint64_t, ArtPackEntry> &animFrames,
    std::vector<std::pair<std::string, std::string>> &discoveredManifests,
    uint64_t &statCalls,
    uint64_t &ignoredOrmFiles)
{
    if (depth > 6)
    {
        return;
    }
    std::vector<DirEntryItem> items;
    ListDirectorySorted(dirPath, items, &statCalls);
    for (size_t i = 0; i < items.size(); ++i)
    {
        const DirEntryItem &item = items[i];
        std::string lowerName = item.name;
        for (size_t j = 0; j < lowerName.size(); ++j)
        {
            lowerName[j] = char(tolower(static_cast<unsigned char>(lowerName[j])));
        }
        if (item.isDir)
        {
            ArtAssetKind nextKind = curKind;
            bool nextHasKind = hasKind;
            uint8_t nextScale = curScaleHint;
            ArtAssetKind parsedDirKind = ArtAssetKind_Art;
            if (ArtPackManifest::ParseKindName(lowerName, parsedDirKind))
            {
                nextKind = parsedDirKind;
                nextHasKind = true;
            }
            else if (lowerName == "2x")
            {
                nextScale = 2u;
            }
            else if (lowerName == "4x")
            {
                nextScale = 4u;
            }
            else if (lowerName == "1x")
            {
                nextScale = 1u;
            }
            ScanDirRec(
                item.fullPath,
                nextHasKind,
                nextKind,
                nextScale,
                depth + 1,
                entries,
                animFrames,
                discoveredManifests,
                statCalls,
                ignoredOrmFiles);
        }
        else
        {
            if (lowerName == "manifest.json" && depth <= 1)
            {
                discoveredManifests.push_back(std::make_pair(item.fullPath, dirPath));
                continue;
            }
            const ParsedFileCandidate cand =
                ParseAssetFilename(item.name, hasKind, curKind, curScaleHint);
            if (cand.ignoredOrm)
            {
                ++ignoredOrmFiles;
                continue;
            }
            if (!cand.valid)
            {
                continue;
            }
            if (cand.isAnimFrame)
            {
                const uint64_t key = ArtPackManifest::MakeAnimFrameKey(
                    cand.animGraphic, cand.animGroup, cand.animDirection, cand.animFrame);
                ArtPackEntry &entry = animFrames[key];
                entry.kind = ArtAssetKind_Anim;
                entry.id = cand.animGraphic;
                entry.animGraphic = cand.animGraphic;
                entry.animGroup = cand.animGroup;
                entry.animDirection = cand.animDirection;
                entry.animFrame = cand.animFrame;
                entry.isAnimFrame = true;
                ApplyCandidateToEntry(entry, cand, item.fullPath, item.st);
            }
            else
            {
                const uint64_t key = ArtPackManifest::MakeKey(cand.kind, cand.id);
                ArtPackEntry &entry = entries[key];
                entry.kind = cand.kind;
                entry.id = cand.id;
                entry.isAnimFrame = false;
                ApplyCandidateToEntry(entry, cand, item.fullPath, item.st);
            }
        }
    }
}

void PruneEntriesWithoutAlbedo(std::unordered_map<uint64_t, ArtPackEntry> &map)
{
    for (auto it = map.begin(); it != map.end();)
    {
        if (it->second.albedoPath.empty())
        {
            it = map.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

} // namespace

uint64_t ArtPackManifest::MakeKey(ArtAssetKind kind, uint32_t id)
{
    return (uint64_t(kind) << 32) | uint64_t(id);
}

uint64_t ArtPackManifest::MakeAnimFrameKey(
    uint16_t graphic, uint8_t group, uint8_t direction, uint8_t frame)
{
    return (1ULL << 56) | (uint64_t(graphic) << 24) | (uint64_t(group) << 16) |
           (uint64_t(direction) << 8) | uint64_t(frame);
}

uint8_t ArtPackManifest::ValidateTexScale(int rawScale, uint8_t fallback)
{
    if (rawScale == 1 || rawScale == 2 || rawScale == 4)
    {
        return uint8_t(rawScale);
    }
    if (fallback == 1u || fallback == 2u || fallback == 4u)
    {
        return fallback;
    }
    return 1u;
}

uint8_t ArtPackManifest::InferTexScaleFromDims(
    int physicalWidth, int physicalHeight, int logicalWidth, int logicalHeight)
{
    if (physicalWidth <= 0 || physicalHeight <= 0 || logicalWidth <= 0 || logicalHeight <= 0)
    {
        return 1u;
    }
    if (physicalWidth == logicalWidth * 4 && physicalHeight == logicalHeight * 4)
    {
        return 4u;
    }
    if (physicalWidth == logicalWidth * 2 && physicalHeight == logicalHeight * 2)
    {
        return 2u;
    }
    if (physicalWidth == logicalWidth && physicalHeight == logicalHeight)
    {
        return 1u;
    }
    // Nearest power-of-two ratio clamped to {1, 2, 4}
    const double rx = double(physicalWidth) / double(logicalWidth);
    const double ry = double(physicalHeight) / double(logicalHeight);
    const double avg = 0.5 * (rx + ry);
    if (avg >= 3.0)
    {
        return 4u;
    }
    if (avg >= 1.5)
    {
        return 2u;
    }
    return 1u;
}

bool ArtPackManifest::ParseKindName(const std::string &name, ArtAssetKind &outKind)
{
    const std::string low = ToLowerAscii(name);
    if (low == "gump" || low == "gumps")
    {
        outKind = ArtAssetKind_Gump;
        return true;
    }
    if (low == "art" || low == "static" || low == "statics")
    {
        outKind = ArtAssetKind_Art;
        return true;
    }
    if (low == "land" || low == "lands")
    {
        outKind = ArtAssetKind_Land;
        return true;
    }
    if (low == "texmap" || low == "texmaps" || low == "texture" || low == "textures")
    {
        outKind = ArtAssetKind_Texmap;
        return true;
    }
    if (low == "light" || low == "lights")
    {
        outKind = ArtAssetKind_Light;
        return true;
    }
    if (low == "anim" || low == "anims" || low == "animation" || low == "animations")
    {
        outKind = ArtAssetKind_Anim;
        return true;
    }
    return false;
}

const char *ArtPackManifest::KindName(ArtAssetKind kind)
{
    switch (kind)
    {
        case ArtAssetKind_Gump: return "gump";
        case ArtAssetKind_Art: return "art";
        case ArtAssetKind_Land: return "land";
        case ArtAssetKind_Texmap: return "texmap";
        case ArtAssetKind_Light: return "light";
        case ArtAssetKind_Anim: return "anim";
        default: return "unknown";
    }
}

bool ArtPackManifest::ComputeSubtreeFingerprint(
    const std::string &rootDir,
    uint64_t &outFingerprint,
    uint64_t &outRootMtimeSec,
    uint64_t *outStatCalls)
{
    outFingerprint = 0ULL;
    outRootMtimeSec = 0ULL;
    if (rootDir.empty())
    {
        return false;
    }
    const std::string clean = NormalizeSlashes(rootDir);
    const FileStatInfo rootSt = StatPath(clean, outStatCalls);
    if (!rootSt.exists || !rootSt.isDir)
    {
        return false;
    }
    outRootMtimeSec = rootSt.mtimeSec;
    uint64_t hash = kFnvOffsetBasis;
    hash = FnvMixU64(hash, rootSt.mtimeSec);
    hash = FnvMixU64(hash, rootSt.mtimeNsec);
    FingerprintSubtreeRec(clean, std::string(), 0, hash, outStatCalls);
    outFingerprint = (hash == 0ULL) ? 1ULL : hash;
    return true;
}

void ArtPackManifest::Clear()
{
    m_rootDir.clear();
    m_packId.clear();
    m_packFormat.clear();
    m_defaultTexScale = 1u;
    m_rootMtimeSec = 0ULL;
    m_subtreeFingerprint = 0ULL;
    m_entries.clear();
    m_animFrames.clear();
    for (int i = 0; i < ArtAssetKind_Count; ++i)
    {
        m_kindCounts[i] = 0u;
    }
}

bool ArtPackManifest::EntriesEqual(const ArtPackEntry &a, const ArtPackEntry &b)
{
    return a.kind == b.kind && a.id == b.id && a.isAnimFrame == b.isAnimFrame &&
           a.animGraphic == b.animGraphic && a.animGroup == b.animGroup &&
           a.animDirection == b.animDirection && a.animFrame == b.animFrame &&
           a.albedoPath == b.albedoPath && a.normalPath == b.normalPath &&
           a.emissivePath == b.emissivePath && a.albedoStamp == b.albedoStamp &&
           a.normalStamp == b.normalStamp && a.emissiveStamp == b.emissiveStamp &&
           a.texScale == b.texScale && a.albedoIsKtx2 == b.albedoIsKtx2 &&
           a.normalIsKtx2 == b.normalIsKtx2 && a.emissiveIsKtx2 == b.emissiveIsKtx2;
}

bool ArtPackManifest::IsSafeRelativePath(const std::string &relPath)
{
    if (relPath.empty() || relPath.find('\0') != std::string::npos)
    {
        return false;
    }
    if (relPath[0] == '/' || relPath[0] == '\\')
    {
        return false;
    }
    if (relPath.size() >= 2u && relPath[1] == ':')
    {
        return false;
    }
    std::string norm = relPath;
    for (size_t i = 0; i < norm.size(); ++i)
    {
        if (norm[i] == '\\')
        {
            norm[i] = '/';
        }
    }
    size_t pos = 0;
    while (pos <= norm.size())
    {
        const size_t next = norm.find('/', pos);
        const std::string seg =
            (next == std::string::npos) ? norm.substr(pos) : norm.substr(pos, next - pos);
        if (seg == "..")
        {
            return false;
        }
        if (next == std::string::npos)
        {
            break;
        }
        pos = next + 1u;
    }
    return true;
}

std::string ArtPackManifest::JoinPath(const std::string &base, const std::string &rel)
{
    if (base.empty())
    {
        return NormalizeSlashes(rel);
    }
    const std::string cleanBase = NormalizeSlashes(base);
    std::string cleanRel = rel;
    for (size_t i = 0; i < cleanRel.size(); ++i)
    {
        if (cleanRel[i] == '\\')
        {
            cleanRel[i] = '/';
        }
    }
    while (!cleanRel.empty() && cleanRel[0] == '/')
    {
        cleanRel.erase(cleanRel.begin());
    }
    return cleanBase + "/" + cleanRel;
}

std::string ArtPackManifest::ToLowerAscii(const std::string &input)
{
    std::string out = input;
    for (size_t i = 0; i < out.size(); ++i)
    {
        out[i] = char(tolower(static_cast<unsigned char>(out[i])));
    }
    return out;
}

int ArtPackManifest::ExtensionPriority(const std::string &extLower)
{
    if (extLower == ".ktx2")
        return 50;
    if (extLower == ".png")
        return 40;
    if (extLower == ".bmp")
        return 30;
    if (extLower == ".jpg")
        return 20;
    if (extLower == ".jpeg")
        return 10;
    return 0;
}

bool ArtPackManifest::ParseManifestJsonInto(
    const std::string &jsonText,
    const std::string &baseDir,
    std::unordered_map<uint64_t, ArtPackEntry> &entries,
    std::unordered_map<uint64_t, ArtPackEntry> &animFrames,
    bool checkFilesOnDisk,
    uint64_t &statCalls,
    uint64_t &ignoredOrmFiles,
    std::string *outError)
{
    JsonVal root;
    JsonParser parser(jsonText);
    if (!parser.Parse(root, outError))
    {
        return false;
    }
    if (root.type != JsonVal::Object)
    {
        if (outError != nullptr)
        {
            *outError = "manifest root must be a JSON object";
        }
        return false;
    }

    const JsonVal *schemaVer = root.Find("schemaVersion");
    if (schemaVer == nullptr || schemaVer->type != JsonVal::Number ||
        int(schemaVer->isInt ? schemaVer->intVal : int64_t(schemaVer->numVal)) != 1)
    {
        if (outError != nullptr)
        {
            *outError = "manifest schemaVersion must equal 1";
        }
        return false;
    }

    uint8_t packDefaultScale = 1u;
    if (const JsonVal *defScaleVal = root.Find("defaultTexScale"))
    {
        if (defScaleVal->type == JsonVal::Number)
        {
            const int raw =
                int(defScaleVal->isInt ? defScaleVal->intVal : int64_t(defScaleVal->numVal));
            packDefaultScale = ValidateTexScale(raw, 1u);
        }
    }
    if (const JsonVal *packIdVal = root.Find("packId"))
    {
        if (packIdVal->type == JsonVal::String)
        {
            m_packId = packIdVal->strVal;
        }
    }
    if (const JsonVal *fmtVal = root.Find("format"))
    {
        if (fmtVal->type == JsonVal::String)
        {
            m_packFormat = fmtVal->strVal;
        }
    }
    m_defaultTexScale = packDefaultScale;

    const JsonVal *entriesVal = root.Find("entries");
    if (entriesVal == nullptr || entriesVal->type != JsonVal::Array)
    {
        if (outError != nullptr)
        {
            *outError = "manifest missing 'entries' array";
        }
        return false;
    }

    auto resolveOptionalPath = [&](const JsonVal *pathVal,
                                   std::string &outFull,
                                   bool &outIsKtx2,
                                   ArtPackFileStamp &outStamp) -> bool {
        outFull.clear();
        outIsKtx2 = false;
        outStamp = ArtPackFileStamp{};
        if (pathVal == nullptr || pathVal->type != JsonVal::String || pathVal->strVal.empty())
        {
            return false;
        }
        if (!IsSafeRelativePath(pathVal->strVal))
        {
            return false;
        }
        const std::string joined = JoinPath(baseDir, pathVal->strVal);
        if (checkFilesOnDisk)
        {
            const FileStatInfo st = StatPath(joined, &statCalls);
            if (!st.exists || st.isDir)
            {
                return false;
            }
            outStamp.mtimeSec = st.mtimeSec;
            outStamp.mtimeNsec = st.mtimeNsec;
            outStamp.fileSize = st.size;
        }
        outFull = joined;
        outIsKtx2 = HasSuffix(ToLowerAscii(joined), ".ktx2");
        return true;
    };

    for (size_t i = 0; i < entriesVal->arrayVal.size(); ++i)
    {
        const JsonVal &obj = entriesVal->arrayVal[i];
        if (obj.type != JsonVal::Object)
        {
            continue;
        }
        // Explicitly track and ignore any unsupported _orm field (ADR-003 §3.1: 3 channels only!)
        if (obj.Find("orm") != nullptr || obj.Find("_orm") != nullptr)
        {
            ++ignoredOrmFiles;
        }

        const JsonVal *kindVal = obj.Find("kind");
        const JsonVal *idVal = obj.Find("id");
        const JsonVal *albedoVal = obj.Find("albedo");
        if (kindVal == nullptr || kindVal->type != JsonVal::String || idVal == nullptr ||
            albedoVal == nullptr || albedoVal->type != JsonVal::String)
        {
            continue;
        }

        ArtAssetKind kind = ArtAssetKind_Art;
        if (!ParseKindName(kindVal->strVal, kind))
        {
            continue;
        }

        uint32_t id = 0;
        if (idVal->type == JsonVal::Number)
        {
            const int64_t iv = idVal->isInt ? idVal->intVal : int64_t(idVal->numVal);
            if (iv < 0 || iv > 0xFFFF)
            {
                continue;
            }
            id = uint32_t(iv);
        }
        else if (idVal->type == JsonVal::String)
        {
            if (!ParseUint32Token(idVal->strVal, id) || id > 0xFFFFu)
            {
                continue;
            }
        }
        else
        {
            continue;
        }

        std::string albedoPath;
        bool albedoIsKtx2 = false;
        ArtPackFileStamp albedoStamp;
        if (!resolveOptionalPath(albedoVal, albedoPath, albedoIsKtx2, albedoStamp))
        {
            continue;
        }

        ArtPackEntry entry;
        entry.kind = kind;
        entry.id = id;
        entry.albedoPath = albedoPath;
        entry.albedoIsKtx2 = albedoIsKtx2;
        entry.albedoStamp = albedoStamp;
        entry.texScale = packDefaultScale;
        entry.fromManifestJson = true;

        resolveOptionalPath(
            obj.Find("normal"), entry.normalPath, entry.normalIsKtx2, entry.normalStamp);
        resolveOptionalPath(
            obj.Find("emissive"), entry.emissivePath, entry.emissiveIsKtx2, entry.emissiveStamp);

        if (const JsonVal *scaleVal = obj.Find("texScale"))
        {
            if (scaleVal->type == JsonVal::Number)
            {
                const int raw =
                    int(scaleVal->isInt ? scaleVal->intVal : int64_t(scaleVal->numVal));
                entry.texScale = ValidateTexScale(raw, packDefaultScale);
            }
        }

        const JsonVal *groupVal = obj.Find("group");
        const JsonVal *dirVal = obj.Find("direction");
        const JsonVal *frameVal = obj.Find("frame");
        if (kind == ArtAssetKind_Anim && groupVal != nullptr && dirVal != nullptr &&
            frameVal != nullptr && groupVal->type == JsonVal::Number &&
            dirVal->type == JsonVal::Number && frameVal->type == JsonVal::Number)
        {
            const int64_t gv = groupVal->isInt ? groupVal->intVal : int64_t(groupVal->numVal);
            const int64_t dv = dirVal->isInt ? dirVal->intVal : int64_t(dirVal->numVal);
            const int64_t fv = frameVal->isInt ? frameVal->intVal : int64_t(frameVal->numVal);
            if (gv >= 0 && gv <= 0xFF && dv >= 0 && dv <= 0xFF && fv >= 0 && fv <= 0xFF)
            {
                entry.isAnimFrame = true;
                entry.animGraphic = uint16_t(id);
                entry.animGroup = uint8_t(gv);
                entry.animDirection = uint8_t(dv);
                entry.animFrame = uint8_t(fv);
                const uint64_t fkey = MakeAnimFrameKey(
                    entry.animGraphic, entry.animGroup, entry.animDirection, entry.animFrame);
                animFrames[fkey] = entry;
                continue;
            }
        }

        const uint64_t key = MakeKey(kind, id);
        entries[key] = entry;
    }

    return true;
}

void ArtPackManifest::ScanDirectoryTree(
    const std::string &rootDir,
    std::unordered_map<uint64_t, ArtPackEntry> &entries,
    std::unordered_map<uint64_t, ArtPackEntry> &animFrames,
    uint64_t &statCalls,
    uint64_t &ignoredOrmFiles)
{
    std::vector<std::pair<std::string, std::string>> discoveredManifests;
    ScanDirRec(
        NormalizeSlashes(rootDir),
        false,
        ArtAssetKind_Art,
        0u,
        0,
        entries,
        animFrames,
        discoveredManifests,
        statCalls,
        ignoredOrmFiles);

    PruneEntriesWithoutAlbedo(entries);
    PruneEntriesWithoutAlbedo(animFrames);

    // Apply manifest.json files on top of loose directory entries (manifest is authoritative).
    for (size_t i = 0; i < discoveredManifests.size(); ++i)
    {
        std::string jsonText;
        if (ReadWholeTextFile(discoveredManifests[i].first, jsonText))
        {
            std::string err;
            ParseManifestJsonInto(
                jsonText,
                discoveredManifests[i].second,
                entries,
                animFrames,
                true,
                statCalls,
                ignoredOrmFiles,
                &err);
        }
    }
}

void ArtPackManifest::RecomputeKindCounts()
{
    for (int i = 0; i < ArtAssetKind_Count; ++i)
    {
        m_kindCounts[i] = 0u;
    }
    for (auto it = m_entries.begin(); it != m_entries.end(); ++it)
    {
        const ArtAssetKind k = it->second.kind;
        if (k < ArtAssetKind_Count)
        {
            ++m_kindCounts[k];
        }
    }
    m_kindCounts[ArtAssetKind_Anim] += uint32_t(m_animFrames.size());
}

ArtPackRebuildResult ArtPackManifest::Rebuild(
    const std::string &rootDir, ArtPackEvictCallback onEvict, void *userData)
{
    ArtPackRebuildResult result;
    const std::unordered_map<uint64_t, ArtPackEntry> prevEntries = m_entries;
    const std::unordered_map<uint64_t, ArtPackEntry> prevAnimFrames = m_animFrames;

    std::unordered_map<uint64_t, ArtPackEntry> nextEntries;
    std::unordered_map<uint64_t, ArtPackEntry> nextAnimFrames;

    m_rootDir = rootDir.empty() ? std::string() : NormalizeSlashes(rootDir);
    m_packId.clear();
    m_packFormat.clear();
    m_defaultTexScale = 1u;

    uint64_t buildStats = 0ULL;
    uint64_t ignoredOrm = 0ULL;
    uint64_t fingerprint = 0ULL;
    uint64_t rootMtime = 0ULL;

    const bool exists =
        !m_rootDir.empty() && ComputeSubtreeFingerprint(m_rootDir, fingerprint, rootMtime, &buildStats);
    result.rootExists = exists;

    if (exists)
    {
        ScanDirectoryTree(m_rootDir, nextEntries, nextAnimFrames, buildStats, ignoredOrm);
    }

    // Diff standard entries
    for (auto it = nextEntries.begin(); it != nextEntries.end(); ++it)
    {
        auto prevIt = prevEntries.find(it->first);
        if (prevIt == prevEntries.end())
        {
            ArtPackChange ch;
            ch.kind = it->second.kind;
            ch.id = it->second.id;
            ch.added = true;
            result.changes.push_back(ch);
        }
        else if (!EntriesEqual(prevIt->second, it->second))
        {
            ArtPackChange ch;
            ch.kind = it->second.kind;
            ch.id = it->second.id;
            ch.modified = true;
            result.changes.push_back(ch);
        }
    }
    for (auto it = prevEntries.begin(); it != prevEntries.end(); ++it)
    {
        if (nextEntries.find(it->first) == nextEntries.end())
        {
            ArtPackChange ch;
            ch.kind = it->second.kind;
            ch.id = it->second.id;
            ch.removed = true;
            result.changes.push_back(ch);
        }
    }

    // Diff animation frame entries
    for (auto it = nextAnimFrames.begin(); it != nextAnimFrames.end(); ++it)
    {
        auto prevIt = prevAnimFrames.find(it->first);
        if (prevIt == prevAnimFrames.end())
        {
            ArtPackChange ch;
            ch.kind = ArtAssetKind_Anim;
            ch.id = it->second.id;
            ch.animGraphic = it->second.animGraphic;
            ch.isAnimFrame = true;
            ch.added = true;
            result.changes.push_back(ch);
        }
        else if (!EntriesEqual(prevIt->second, it->second))
        {
            ArtPackChange ch;
            ch.kind = ArtAssetKind_Anim;
            ch.id = it->second.id;
            ch.animGraphic = it->second.animGraphic;
            ch.isAnimFrame = true;
            ch.modified = true;
            result.changes.push_back(ch);
        }
    }
    for (auto it = prevAnimFrames.begin(); it != prevAnimFrames.end(); ++it)
    {
        if (nextAnimFrames.find(it->first) == nextAnimFrames.end())
        {
            ArtPackChange ch;
            ch.kind = ArtAssetKind_Anim;
            ch.id = it->second.id;
            ch.animGraphic = it->second.animGraphic;
            ch.isAnimFrame = true;
            ch.removed = true;
            result.changes.push_back(ch);
        }
    }

    m_entries.swap(nextEntries);
    m_animFrames.swap(nextAnimFrames);
    RecomputeKindCounts();

    m_rootMtimeSec = rootMtime;
    m_subtreeFingerprint = fingerprint;
    m_statCallsDuringBuild += buildStats;
    m_ignoredOrmFiles = ignoredOrm;
    ++m_rebuildCount;
    ++m_generation;

    result.succeeded = true;
    result.generation = m_generation;

    if (onEvict != nullptr)
    {
        for (size_t i = 0; i < result.changes.size(); ++i)
        {
            const ArtPackChange &ch = result.changes[i];
            onEvict(ch.kind, ch.id, ch.isAnimFrame, ch.animGraphic, userData);
        }
    }

    return result;
}

bool ArtPackManifest::LoadManifestJsonString(
    const std::string &jsonText,
    const std::string &baseDir,
    std::string *outError,
    bool checkFilesOnDisk)
{
    uint64_t statCalls = 0ULL;
    uint64_t ignoredOrm = 0ULL;
    const bool ok = ParseManifestJsonInto(
        jsonText,
        baseDir,
        m_entries,
        m_animFrames,
        checkFilesOnDisk,
        statCalls,
        ignoredOrm,
        outError);
    if (ok)
    {
        m_statCallsDuringBuild += statCalls;
        m_ignoredOrmFiles += ignoredOrm;
        RecomputeKindCounts();
        ++m_generation;
    }
    return ok;
}

bool ArtPackManifest::CheckMtimeAndRebuild(
    ArtPackEvictCallback onEvict, void *userData, ArtPackRebuildResult *outResult)
{
    if (m_rootDir.empty())
    {
        return false;
    }
    uint64_t currentFp = 0ULL;
    uint64_t currentMtime = 0ULL;
    uint64_t probeStats = 0ULL;
    const bool exists =
        ComputeSubtreeFingerprint(m_rootDir, currentFp, currentMtime, &probeStats);
    m_statCallsDuringBuild += probeStats;

    if (!exists && m_subtreeFingerprint == 0ULL)
    {
        return false;
    }
    if (exists && currentFp == m_subtreeFingerprint && currentMtime == m_rootMtimeSec)
    {
        return false;
    }

    const ArtPackRebuildResult res = Rebuild(m_rootDir, onEvict, userData);
    if (outResult != nullptr)
    {
        *outResult = res;
    }
    return true;
}

const ArtPackEntry *ArtPackManifest::Find(ArtAssetKind kind, uint32_t id) const
{
    // Strictly O(1) in-memory map lookup: ZERO stat() syscalls!
    if (kind >= ArtAssetKind_Count)
    {
        ++m_lookupMisses;
        return nullptr;
    }
    const auto it = m_entries.find(MakeKey(kind, id));
    if (it == m_entries.end())
    {
        ++m_lookupMisses;
        return nullptr;
    }
    ++m_lookupHits;
    return &it->second;
}

const ArtPackEntry *ArtPackManifest::FindAnimFrame(
    uint16_t graphic, uint8_t group, uint8_t direction, uint8_t frame) const
{
    const auto it = m_animFrames.find(MakeAnimFrameKey(graphic, group, direction, frame));
    if (it != m_animFrames.end())
    {
        ++m_lookupHits;
        return &it->second;
    }
    // Optional fallback to graphic-wide anim override
    return Find(ArtAssetKind_Anim, graphic);
}

bool ArtPackManifest::Has(ArtAssetKind kind, uint32_t id) const
{
    return Find(kind, id) != nullptr;
}

bool ArtPackManifest::HasAnyOfKind(ArtAssetKind kind) const
{
    return (kind < ArtAssetKind_Count) && (m_kindCounts[kind] > 0u);
}

ArtPackManifestStats ArtPackManifest::Stats() const
{
    ArtPackManifestStats s;
    s.generation = m_generation;
    s.entryCount = uint64_t(m_entries.size());
    s.animFrameCount = uint64_t(m_animFrames.size());
    s.rootMtimeSec = m_rootMtimeSec;
    s.subtreeFingerprint = m_subtreeFingerprint;
    s.statCallsDuringBuild = m_statCallsDuringBuild;
    s.statCallsOnLookup = 0ULL;
    s.lookupHits = m_lookupHits;
    s.lookupMisses = m_lookupMisses;
    s.rebuildCount = m_rebuildCount;
    s.ignoredOrmFiles = m_ignoredOrmFiles;
    return s;
}
