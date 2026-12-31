#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace ld
{
namespace pinyin
{

/// Returns true if the string contains only ASCII characters (<= 0x7F)
/// and at least one ASCII letter (i.e. worth running Pinyin matching).
bool IsAsciiQuery(std::wstring_view q);
bool IsAsciiQueryUtf8(std::string_view q);

/// Converts Chinese characters (all 20,992 Unihan CJK Unified Ideographs
/// U+4E00..U+9FFF) in `text` to lowercase Pinyin concatenated without spaces,
/// keeping ASCII lowercased. Sets `*hasChinese = true` if at least one CJK
/// character mapped to Pinyin.
std::string ToFullPinyin(std::wstring_view text, bool* hasChinese = nullptr);
std::string ToInitials(std::wstring_view text, bool* hasChinese = nullptr);

/// UTF-8 convenience wrappers.
std::string ToFullPinyinUtf8(std::string_view utf8, bool* hasChinese = nullptr);
std::string ToInitialsUtf8(std::string_view utf8, bool* hasChinese = nullptr);

/// Returns match rank for an ASCII query against a Chinese display name:
///  -1 = no match
///   0 = exact full-pinyin match ("yuancheng" -> "远程")
///   1 = full-pinyin prefix match ("yuanch" -> "远程")
///   2 = initials prefix match ("yc" -> "远程")
///   3 = full-pinyin substring match ("cheng" -> "远程")
///   4 = initials substring match
int MatchRank(std::wstring_view name, std::wstring_view asciiLowerQuery);
int MatchRankUtf8(std::string_view utf8Name, std::string_view asciiLowerQuery);

/// Zero-allocation fast path when `cleanLowerAsciiQuery` is already lowercased
/// and contains no spaces.
int MatchRankUtf8PreNormalized(std::string_view utf8Name,
                               std::string_view cleanLowerAsciiQuery);

/// Computes a 32-bit character + Pinyin letter bloom mask for a UTF-8 filename:
///  - Bits 0..25: lowercase ASCII letters + all letters of every CJK Pinyin syllable
///  - Bit 26:     ASCII digits '0'..'9'
///  - Bits 27..30: 4-bit hash of non-ASCII codepoints
///  - Bit 31:     contains at least one non-ASCII codepoint
uint32_t ComputeUtf8NameBloom(std::string_view utf8Name,
                              bool& outHasChinesePinyin,
                              bool& outHasUpperAscii,
                              uint8_t& outFirstLowerChar);

/// Computes the required bloom mask for a UTF-8 query term or pattern.
/// `(nameBloom & queryBloom) == queryBloom` has 100% mathematical recall
/// (zero false negatives) across literal ASCII, Chinese UTF-8, full Pinyin,
/// Pinyin prefix/substring, and Pinyin initial queries.
uint32_t ComputeUtf8QueryBloom(std::string_view utf8Query);

} // namespace pinyin
} // namespace ld
