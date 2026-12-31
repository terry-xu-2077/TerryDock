#include "App.h"

#include <windows.h>
#include <cstdio>

namespace
{
LONG WINAPI LightDockCrashFilter(EXCEPTION_POINTERS* ep)
{
    wchar_t tempDir[MAX_PATH]{};
    if (GetTempPathW(ARRAYSIZE(tempDir), tempDir) > 0)
    {
        wchar_t path[MAX_PATH]{};
        swprintf_s(path, L"%lsLightDock_crash.log", tempDir);
        FILE* f = _wfopen(path, L"a");
        if (f && ep && ep->ExceptionRecord && ep->ContextRecord)
        {
            const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
            const auto rip = static_cast<uintptr_t>(ep->ContextRecord->Rip);
            const auto addr = reinterpret_cast<uintptr_t>(ep->ExceptionRecord->ExceptionAddress);
            const auto rsp = static_cast<uintptr_t>(ep->ContextRecord->Rsp);
            fprintf(f, "Code=0x%08lX Base=0x%llX RIP=0x%llX RSP=0x%llX Addr=0x%llX\n",
                    ep->ExceptionRecord->ExceptionCode,
                    static_cast<unsigned long long>(base),
                    static_cast<unsigned long long>(rip),
                    static_cast<unsigned long long>(rsp),
                    static_cast<unsigned long long>(addr));
            // Dump stack QWORDs to recover exact caller return address inside LightDock.exe.
            const auto* stack = reinterpret_cast<const uintptr_t*>(rsp);
            for (int i = 0; i < 24; ++i)
            {
                const uintptr_t v = stack[i];
                if (v >= base && v < base + 0x2000000)
                {
                    fprintf(f, "  stack[%d]=0x%llX (rva=0x%llX)\n",
                            i,
                            static_cast<unsigned long long>(v),
                            static_cast<unsigned long long>(v - base));
                }
            }
            fclose(f);
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int)
{
    SetUnhandledExceptionFilter(&LightDockCrashFilter);

    for (int i = 1; i < __argc; ++i)
    {
        const std::wstring arg = __wargv[i] ? __wargv[i] : L"";
        if (arg == L"--bench")
        {
            wchar_t exePath[MAX_PATH * 2]{};
            std::wstring outPath = L"bench-report.json";
            if (GetModuleFileNameW(nullptr, exePath, ARRAYSIZE(exePath)) > 0)
            {
                std::wstring dir(exePath);
                const size_t slash = dir.find_last_of(L"\\/");
                if (slash != std::wstring::npos)
                {
                    outPath = dir.substr(0, slash + 1) + L"bench-report.json";
                }
            }
            ld::App benchApp;
            return benchApp.RunBenchmarkSuite(instance, outPath);
        }
        const std::wstring prefix = L"--bench=";
        if (arg.rfind(prefix, 0) == 0 && arg.size() > prefix.size())
        {
            ld::App benchApp;
            return benchApp.RunBenchmarkSuite(instance, arg.substr(prefix.size()));
        }
    }

    ld::App app;
    return app.Run(instance);
}
