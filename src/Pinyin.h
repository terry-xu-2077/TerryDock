#pragma once

#include <string>
#include <string_view>

namespace ld
{
namespace pinyin
{

/// Returns true if the string contains only ASCII letters/digits/spaces/dots/underscores/hyphens
/// and at least one ASCII letter (i.e. worth running Pinyin matching).
bool IsAsciiQuery(std::wstring_view q);
bool IsAsciiQueryUtf8(std::string_view q);

/// Converts Chinese characters (GB2312 Level 1 + common extras) in `text`
/// to lowercase Pinyin concatenated without spaces, keeping ASCII lowercased.
/// Returns `hasChinese = true` if at least one character mapped to Pinyin.
std::string ToFullPinyin(std::wstring_view text, bool* hasChinese = nullptr);
std::string ToInitials(std::wstring_view text, bool* hasChinese = nullptr);

/// UTF-8 convenience wrappers for FileSearch.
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

} // namespace pinyin
} // namespace ld
