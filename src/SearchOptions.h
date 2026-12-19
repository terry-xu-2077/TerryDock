#pragma once
#include "Common.h"
#include <array>

namespace ld
{
enum class FileKind { Folder, Pdf, Document, Image, Media, Archive, Other, Count };
constexpr size_t kFileKinds = static_cast<size_t>(FileKind::Count);
using FileTypes = std::array<bool, kFileKinds>;
constexpr FileTypes kAllTypes{true, true, true, true, true, true, true};
FileKind ClassifyFile(std::wstring_view extension, bool directory);
const wchar_t* GroupTitle(FileKind kind);
std::vector<std::wstring> SystemExclusions();
std::wstring SearchDirectory(std::wstring path);

struct SearchOptions
{
    int engine = 0;
    bool apps = true;
    bool web = true;
    bool suggestions = true;
    FileTypes types = kAllTypes;
    std::vector<std::wstring> excluded = SystemExclusions();
};

namespace web
{
constexpr int kEngines = 3;
const wchar_t* Name(int engine);
bool CanSuggest(std::wstring_view text);
std::wstring Url(int engine, const std::wstring& text);
std::vector<std::wstring> Suggest(int engine, const std::wstring& text);
}
} // namespace ld
