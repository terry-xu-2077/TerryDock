#include "SearchOptions.h"
#include "Utils.h"
#include "Json.h"

#include <winhttp.h>

namespace ld
{
FileKind ClassifyFile(std::wstring_view ext, bool directory)
{
    if (directory) return FileKind::Folder;
    auto matches = [&](std::initializer_list<std::wstring_view> types) {
        return std::any_of(types.begin(), types.end(), [&](auto type) {
            return ext.size() == type.size() && !_wcsnicmp(ext.data(), type.data(), type.size());
        });
    };
    if (matches({L"pdf"})) return FileKind::Pdf;
    if (matches({L"doc", L"docx", L"ppt", L"pptx", L"xls", L"xlsx", L"csv", L"txt",
                 L"md", L"rtf", L"odt"})) return FileKind::Document;
    if (matches({L"jpg", L"jpeg", L"png", L"webp", L"gif", L"bmp", L"svg", L"psd",
                 L"tif", L"tiff", L"heic", L"avif"})) return FileKind::Image;
    if (matches({L"wav", L"flac", L"mp3", L"m4a", L"mp4", L"mov", L"mkv",
                 L"avi", L"webm"})) return FileKind::Media;
    if (matches({L"zip", L"rar", L"7z", L"tar", L"gz"})) return FileKind::Archive;
    return FileKind::Other;
}

const wchar_t* GroupTitle(FileKind kind)
{
    switch (kind)
    {
    case FileKind::Folder: return L"文件夹";
    case FileKind::Pdf: return L"PDF 文稿";
    case FileKind::Document: return L"文稿";
    case FileKind::Image: return L"图像";
    case FileKind::Media: return L"影音";
    case FileKind::Archive: return L"压缩包";
    default: return L"其他文件";
    }
}

std::wstring SearchDirectory(std::wstring path)
{
    std::replace(path.begin(), path.end(), L'/', L'\\');
    if (path.size() < 2 || path[1] != L':' || !iswalpha(path[0])) return {};
    if (path.size() == 2) path += L'\\';
    if (path[2] != L'\\') return {};
    path[0] = static_cast<wchar_t>(towupper(path[0]));
    while (path.size() > 3 && path.back() == L'\\') path.pop_back();
    return path;
}

std::vector<std::wstring> SystemExclusions()
{
    std::vector<std::wstring> paths;
    auto add = [&](std::wstring path) {
        path = SearchDirectory(std::move(path));
        if (!path.empty() && std::none_of(paths.begin(), paths.end(),
            [&](const auto& other) { return EqualsIgnoreCase(path, other); }))
            paths.push_back(std::move(path));
    };
    for (const auto* id : {&FOLDERID_Windows, &FOLDERID_ProgramFiles,
            &FOLDERID_ProgramFilesX86, &FOLDERID_ProgramData, &FOLDERID_Profile})
    {
        PWSTR value = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(*id, KF_FLAG_DONT_VERIFY, nullptr, &value)))
        {
            std::wstring path(value);
            CoTaskMemFree(value);
            if (id == &FOLDERID_Profile) path += L"\\AppData";
            add(path);
        }
    }
    wchar_t windows[MAX_PATH]{};
    if (GetWindowsDirectoryW(windows, MAX_PATH))
    {
        for (auto name : {L"Recovery", L"PerfLogs", L"System Volume Information",
                          L"$Recycle.Bin", L"WindowsApps", L"WpSystem"})
            add(std::wstring(windows, 3) + name);
    }
    return paths;
}

namespace web
{
namespace
{
struct Provider
{
    const wchar_t* name;
    const wchar_t* search;
    const wchar_t* host;
    const wchar_t* suggest;
};

const Provider& Get(int engine)
{
    static constexpr Provider providers[kEngines] = {
        {L"Google", L"https://www.google.com/search?q=", L"suggestqueries.google.com",
         L"/complete/search?client=firefox&hl=zh-CN&q="},
        {L"Bing", L"https://www.bing.com/search?q=", L"api.bing.com",
         L"/osjson.aspx?market=zh-CN&query="},
        {L"百度", L"https://www.baidu.com/s?wd=", L"suggestion.baidu.com",
         L"/su?action=opensearch&ie=utf-8&oe=utf-8&wd="}
    };
    return providers[engine >= 0 && engine < kEngines ? engine : 0];
}

std::wstring Encode(const std::wstring& text)
{
    constexpr wchar_t hex[] = L"0123456789ABCDEF";
    std::wstring result;
    for (unsigned char ch : WideToUtf8(text))
    {
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' || ch == '~')
            result += ch;
        else
        {
            result += L'%';
            result += hex[ch >> 4];
            result += hex[ch & 15];
        }
    }
    return result;
}

struct Close { void operator()(HINTERNET h) const { WinHttpCloseHandle(h); } };
using Handle = std::unique_ptr<void, Close>;
} // namespace

const wchar_t* Name(int engine) { return Get(engine).name; }

bool CanSuggest(std::wstring_view text)
{
    return !text.empty() && text.size() <= 150 &&
        text.find_first_of(L"\\/:*?\r\n\t") == text.npos &&
        text.find_first_not_of(L' ') != text.npos;
}

std::wstring Url(int engine, const std::wstring& text)
{
    return Get(engine).search + Encode(text);
}

// All providers return OpenSearch arrays. Only labels are accepted from
// the response, never URLs or commands. This runs on a worker thread.
std::vector<std::wstring> Suggest(int engine, const std::wstring& text)
{
    if (!CanSuggest(text)) return {};
    const auto& provider = Get(engine);
    Handle session(WinHttpOpen(L"LightDock/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session) return {};
    WinHttpSetTimeouts(session.get(), 1200, 1500, 1500, 1800);
    Handle connection(WinHttpConnect(session.get(), provider.host, INTERNET_DEFAULT_HTTPS_PORT, 0));
    if (!connection) return {};
    const auto path = provider.suggest + Encode(text);
    Handle request(WinHttpOpenRequest(connection.get(), L"GET", path.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
    if (!request) return {};
    DWORD disable = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_AUTHENTICATION;
    if (!WinHttpSetOption(request.get(), WINHTTP_OPTION_DISABLE_FEATURE, &disable, sizeof(disable))
        || !WinHttpSendRequest(request.get(), nullptr, 0, nullptr, 0, 0, 0)
        || !WinHttpReceiveResponse(request.get(), nullptr)) return {};
    DWORD status = 0, size = sizeof(status);
    if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            nullptr, &status, &size, nullptr) || status != 200) return {};
    std::string body;
    for (;;)
    {
        char buffer[4096];
        DWORD got = 0;
        if (!WinHttpReadData(request.get(), buffer, sizeof(buffer), &got)) return {};
        if (!got) break;
        body.append(buffer, got);
        if (body.size() > 65536) return {};
    }
    auto response = json::Parse(body);
    const auto& root = response.value.Items();
    if (!response.ok || root.size() < 2 || !root[1].IsArray()) return {};
    std::vector<std::wstring> labels;
    for (const auto& entry : root[1].Items())
    {
        auto label = Utf8ToWide(entry.AsString());
        if (label.empty() || label.size() > 150 || EqualsIgnoreCase(label, text)
            || std::any_of(label.begin(), label.end(), [](wchar_t c) { return c < 32; })
            || std::find(labels.begin(), labels.end(), label) != labels.end()) continue;
        labels.push_back(std::move(label));
        if (labels.size() == 2) break;
    }
    return labels;
}
} // namespace web
} // namespace ld
