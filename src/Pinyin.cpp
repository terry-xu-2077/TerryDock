#include "Pinyin.h"

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace ld
{
namespace pinyin
{
namespace
{

#include "PinyinTable.inc"

inline const PinyinSyllable* LookupCodepoint(uint32_t cp) noexcept
{
    if (cp >= 0x4E00u && cp <= 0x9FFFu)
    {
        const uint16_t idx = kUnihanPinyinIndex[cp - 0x4E00u];
        if (idx != 0)
        {
            return &kPinyinSyllables[idx];
        }
    }
    return nullptr;
}

// Zero-allocation UTF-8 codepoint decoder. Advances `i` and returns Unicode scalar.
inline uint32_t NextUtf8Codepoint(std::string_view s, size_t& i) noexcept
{
    const uint8_t b0 = static_cast<uint8_t>(s[i]);
    if (b0 < 0x80u)
    {
        ++i;
        return b0;
    }
    if ((b0 & 0xE0u) == 0xC0u && i + 1 < s.size())
    {
        const uint32_t cp = ((b0 & 0x1Fu) << 6)
            | (static_cast<uint8_t>(s[i + 1]) & 0x3Fu);
        i += 2;
        return cp;
    }
    if ((b0 & 0xF0u) == 0xE0u && i + 2 < s.size())
    {
        const uint32_t cp = ((b0 & 0x0Fu) << 12)
            | ((static_cast<uint8_t>(s[i + 1]) & 0x3Fu) << 6)
            | (static_cast<uint8_t>(s[i + 2]) & 0x3Fu);
        i += 3;
        return cp;
    }
    if ((b0 & 0xF8u) == 0xF0u && i + 3 < s.size())
    {
        const uint32_t cp = ((b0 & 0x07u) << 18)
            | ((static_cast<uint8_t>(s[i + 1]) & 0x3Fu) << 12)
            | ((static_cast<uint8_t>(s[i + 2]) & 0x3Fu) << 6)
            | (static_cast<uint8_t>(s[i + 3]) & 0x3Fu);
        i += 4;
        return cp;
    }
    ++i;
    return 0xFFFDu;
}

inline uint32_t NonAsciiHashBit(uint32_t cp) noexcept
{
    return (1u << 31) | (1u << (27u + (((cp * 2654435761u) >> 30) & 3u)));
}

inline int MatchRankImpl(std::string_view full, std::string_view init, std::string_view q) noexcept
{
    if (q.empty()) return -1;
    if (full == q) return 0;
    if (full.starts_with(q)) return 1;
    if (q.size() >= 2 && init.starts_with(q)) return 2;
    if (q.size() >= 2 && full.find(q) != std::string_view::npos) return 3;
    if (q.size() >= 2 && init.find(q) != std::string_view::npos) return 4;
    return -1;
}

} // namespace

bool IsAsciiQuery(std::wstring_view q)
{
    if (q.empty()) return false;
    bool hasLetter = false;
    for (wchar_t c : q)
    {
        if (c > 0x7F) return false;
        if ((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z'))
            hasLetter = true;
    }
    return hasLetter;
}

bool IsAsciiQueryUtf8(std::string_view q)
{
    if (q.empty()) return false;
    bool hasLetter = false;
    for (unsigned char c : q)
    {
        if (c > 0x7F) return false;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))
            hasLetter = true;
    }
    return hasLetter;
}

std::string ToFullPinyin(std::wstring_view text, bool* hasChinese)
{
    std::string out;
    out.reserve(text.size() * 3);
    bool found = false;
    for (size_t i = 0; i < text.size(); ++i)
    {
        uint32_t cp = static_cast<uint16_t>(text[i]);
        if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1 < text.size())
        {
            const uint32_t lo = static_cast<uint16_t>(text[i + 1]);
            if (lo >= 0xDC00u && lo <= 0xDFFFu)
            {
                cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                ++i;
            }
        }
        if (const PinyinSyllable* syl = LookupCodepoint(cp))
        {
            out.append(syl->str, syl->len);
            found = true;
        }
        else if (cp >= 'A' && cp <= 'Z')
        {
            out.push_back(static_cast<char>(cp - 'A' + 'a'));
        }
        else if (cp < 0x80u && cp != ' ')
        {
            out.push_back(static_cast<char>(cp));
        }
    }
    if (hasChinese) *hasChinese = found;
    return out;
}

std::string ToInitials(std::wstring_view text, bool* hasChinese)
{
    std::string out;
    out.reserve(text.size());
    bool found = false;
    bool wordStart = true;
    for (size_t i = 0; i < text.size(); ++i)
    {
        uint32_t cp = static_cast<uint16_t>(text[i]);
        if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1 < text.size())
        {
            const uint32_t lo = static_cast<uint16_t>(text[i + 1]);
            if (lo >= 0xDC00u && lo <= 0xDFFFu)
            {
                cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                ++i;
            }
        }
        if (const PinyinSyllable* syl = LookupCodepoint(cp))
        {
            out.push_back(syl->str[0]);
            found = true;
            wordStart = true;
        }
        else if (cp == ' ' || cp == '-' || cp == '_' || cp == '.')
        {
            wordStart = true;
        }
        else if (cp >= 'A' && cp <= 'Z')
        {
            if (wordStart) out.push_back(static_cast<char>(cp - 'A' + 'a'));
            wordStart = false;
        }
        else if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9'))
        {
            if (wordStart) out.push_back(static_cast<char>(cp));
            wordStart = false;
        }
    }
    if (hasChinese) *hasChinese = found;
    return out;
}

std::string ToFullPinyinUtf8(std::string_view utf8, bool* hasChinese)
{
    std::string out;
    out.reserve(utf8.size() * 2);
    bool found = false;
    for (size_t i = 0; i < utf8.size();)
    {
        const uint32_t cp = NextUtf8Codepoint(utf8, i);
        if (const PinyinSyllable* syl = LookupCodepoint(cp))
        {
            out.append(syl->str, syl->len);
            found = true;
        }
        else if (cp >= 'A' && cp <= 'Z')
        {
            out.push_back(static_cast<char>(cp - 'A' + 'a'));
        }
        else if (cp < 0x80u && cp != ' ')
        {
            out.push_back(static_cast<char>(cp));
        }
    }
    if (hasChinese) *hasChinese = found;
    return out;
}

std::string ToInitialsUtf8(std::string_view utf8, bool* hasChinese)
{
    std::string out;
    out.reserve(utf8.size());
    bool found = false;
    bool wordStart = true;
    for (size_t i = 0; i < utf8.size();)
    {
        const uint32_t cp = NextUtf8Codepoint(utf8, i);
        if (const PinyinSyllable* syl = LookupCodepoint(cp))
        {
            out.push_back(syl->str[0]);
            found = true;
            wordStart = true;
        }
        else if (cp == ' ' || cp == '-' || cp == '_' || cp == '.')
        {
            wordStart = true;
        }
        else if (cp >= 'A' && cp <= 'Z')
        {
            if (wordStart) out.push_back(static_cast<char>(cp - 'A' + 'a'));
            wordStart = false;
        }
        else if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9'))
        {
            if (wordStart) out.push_back(static_cast<char>(cp));
            wordStart = false;
        }
    }
    if (hasChinese) *hasChinese = found;
    return out;
}

int MatchRank(std::wstring_view name, std::wstring_view asciiLowerQuery)
{
    if (!IsAsciiQuery(asciiLowerQuery)) return -1;

    char qBuf[256];
    size_t qLen = 0;
    for (wchar_t c : asciiLowerQuery)
    {
        if (c == L' ') continue;
        if (qLen >= sizeof(qBuf)) return -1;
        qBuf[qLen++] = (c >= L'A' && c <= L'Z')
            ? static_cast<char>(c - L'A' + 'a')
            : static_cast<char>(c);
    }
    if (qLen == 0) return -1;

    char fullBuf[768];
    char initBuf[256];
    size_t fullLen = 0;
    size_t initLen = 0;
    bool hasZh = false;
    bool wordStart = true;

    for (size_t i = 0; i < name.size(); ++i)
    {
        uint32_t cp = static_cast<uint16_t>(name[i]);
        if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1 < name.size())
        {
            const uint32_t lo = static_cast<uint16_t>(name[i + 1]);
            if (lo >= 0xDC00u && lo <= 0xDFFFu)
            {
                cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                ++i;
            }
        }

        if (const PinyinSyllable* syl = LookupCodepoint(cp))
        {
            hasZh = true;
            if (fullLen + syl->len <= sizeof(fullBuf))
            {
                std::memcpy(fullBuf + fullLen, syl->str, syl->len);
                fullLen += syl->len;
            }
            if (initLen < sizeof(initBuf))
            {
                initBuf[initLen++] = syl->str[0];
            }
            wordStart = true;
        }
        else if (cp < 0x80u)
        {
            char ch = static_cast<char>(cp);
            if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
            if (ch != ' ' && fullLen < sizeof(fullBuf))
            {
                fullBuf[fullLen++] = ch;
            }
            if (ch == ' ' || ch == '-' || ch == '_' || ch == '.')
            {
                wordStart = true;
            }
            else if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9'))
            {
                if (wordStart && initLen < sizeof(initBuf))
                {
                    initBuf[initLen++] = ch;
                }
                wordStart = false;
            }
        }
    }

    if (!hasZh) return -1;
    return MatchRankImpl(
        std::string_view(fullBuf, fullLen),
        std::string_view(initBuf, initLen),
        std::string_view(qBuf, qLen));
}

int MatchRankUtf8PreNormalized(std::string_view utf8Name,
                               std::string_view cleanLowerAsciiQuery)
{
    if (cleanLowerAsciiQuery.empty() || utf8Name.empty()) return -1;

    char fullBuf[768];
    char initBuf[256];
    size_t fullLen = 0;
    size_t initLen = 0;
    bool hasZh = false;
    bool wordStart = true;

    for (size_t i = 0; i < utf8Name.size();)
    {
        const uint8_t b0 = static_cast<uint8_t>(utf8Name[i]);
        if (b0 < 0x80u)
        {
            ++i;
            char ch = static_cast<char>(b0);
            if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
            if (ch != ' ' && fullLen < sizeof(fullBuf))
            {
                fullBuf[fullLen++] = ch;
            }
            if (ch == ' ' || ch == '-' || ch == '_' || ch == '.')
            {
                wordStart = true;
            }
            else if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9'))
            {
                if (wordStart && initLen < sizeof(initBuf))
                {
                    initBuf[initLen++] = ch;
                }
                wordStart = false;
            }
            continue;
        }

        const uint32_t cp = NextUtf8Codepoint(utf8Name, i);
        if (const PinyinSyllable* syl = LookupCodepoint(cp))
        {
            hasZh = true;
            if (fullLen + syl->len <= sizeof(fullBuf))
            {
                std::memcpy(fullBuf + fullLen, syl->str, syl->len);
                fullLen += syl->len;
            }
            if (initLen < sizeof(initBuf))
            {
                initBuf[initLen++] = syl->str[0];
            }
            wordStart = true;
        }
    }

    if (!hasZh) return -1;
    return MatchRankImpl(
        std::string_view(fullBuf, fullLen),
        std::string_view(initBuf, initLen),
        cleanLowerAsciiQuery);
}

int MatchRankUtf8(std::string_view utf8Name, std::string_view asciiLowerQuery)
{
    if (!IsAsciiQueryUtf8(asciiLowerQuery)) return -1;

    bool hasNonAscii = false;
    for (unsigned char c : utf8Name)
    {
        if (c >= 0x80u)
        {
            hasNonAscii = true;
            break;
        }
    }
    if (!hasNonAscii) return -1;

    char qBuf[256];
    size_t qLen = 0;
    for (char c : asciiLowerQuery)
    {
        if (c == ' ') continue;
        if (qLen >= sizeof(qBuf)) return -1;
        qBuf[qLen++] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    }
    return MatchRankUtf8PreNormalized(utf8Name, std::string_view(qBuf, qLen));
}

uint32_t ComputeUtf8NameBloom(std::string_view utf8Name,
                              bool& outHasChinesePinyin,
                              bool& outHasUpperAscii,
                              uint8_t& outFirstLowerChar)
{
    outHasChinesePinyin = false;
    outHasUpperAscii = false;
    outFirstLowerChar = 0;
    uint32_t mask = 0;

    for (size_t i = 0; i < utf8Name.size();)
    {
        const uint8_t b0 = static_cast<uint8_t>(utf8Name[i]);
        if (b0 < 0x80u)
        {
            ++i;
            uint8_t ch = b0;
            if (ch >= 'A' && ch <= 'Z')
            {
                outHasUpperAscii = true;
                ch = static_cast<uint8_t>(ch - 'A' + 'a');
            }
            if (ch >= 'a' && ch <= 'z')
            {
                mask |= (1u << (ch - 'a'));
                if (outFirstLowerChar == 0) outFirstLowerChar = ch;
            }
            else if (ch >= '0' && ch <= '9')
            {
                mask |= (1u << 26);
                if (outFirstLowerChar == 0) outFirstLowerChar = ch;
            }
            continue;
        }

        const uint32_t cp = NextUtf8Codepoint(utf8Name, i);
        mask |= NonAsciiHashBit(cp);
        if (const PinyinSyllable* syl = LookupCodepoint(cp))
        {
            outHasChinesePinyin = true;
            if (outFirstLowerChar == 0)
            {
                outFirstLowerChar = static_cast<uint8_t>(syl->str[0]);
            }
            for (uint8_t k = 0; k < syl->len; ++k)
            {
                const uint8_t c = static_cast<uint8_t>(syl->str[k]);
                if (c >= 'a' && c <= 'z')
                {
                    mask |= (1u << (c - 'a'));
                }
            }
        }
    }

    return mask;
}

uint32_t ComputeUtf8QueryBloom(std::string_view utf8Query)
{
    uint32_t mask = 0;
    for (size_t i = 0; i < utf8Query.size();)
    {
        const uint8_t b0 = static_cast<uint8_t>(utf8Query[i]);
        if (b0 < 0x80u)
        {
            ++i;
            uint8_t ch = b0;
            if (ch >= 'A' && ch <= 'Z') ch = static_cast<uint8_t>(ch - 'A' + 'a');
            if (ch >= 'a' && ch <= 'z')
            {
                mask |= (1u << (ch - 'a'));
            }
            else if (ch >= '0' && ch <= '9')
            {
                mask |= (1u << 26);
            }
            continue;
        }

        const uint32_t cp = NextUtf8Codepoint(utf8Query, i);
        mask |= NonAsciiHashBit(cp);
    }
    return mask;
}

} // namespace pinyin
} // namespace ld
