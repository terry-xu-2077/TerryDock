#include "TrayService.h"
#include "Utils.h"

#include <audiopolicy.h>
#include <dwmapi.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <memory>
#include <mutex>

namespace ld
{

namespace gsmtc
{

struct IInspectableRaw : IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE GetIids(ULONG*, IID**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetRuntimeClassName(void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetTrustLevel(int*) = 0;
};

struct IAsyncInfoRaw : IInspectableRaw
{
    virtual HRESULT STDMETHODCALLTYPE get_Id(UINT32*) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Status(int*) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ErrorCode(HRESULT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE Cancel() = 0;
    virtual HRESULT STDMETHODCALLTYPE Close() = 0;
};

template <typename TResult>
struct IAsyncOperationRaw : IInspectableRaw
{
    virtual HRESULT STDMETHODCALLTYPE put_Completed(IUnknown*) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Completed(IUnknown**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetResults(TResult*) = 0;
};

struct IRandomAccessStreamReferenceRaw : IInspectableRaw
{
    virtual HRESULT STDMETHODCALLTYPE OpenReadAsync(IAsyncOperationRaw<IUnknown*>**) = 0;
};

struct IMediaPropertiesRaw : IInspectableRaw
{
    virtual HRESULT STDMETHODCALLTYPE get_Title(void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Subtitle(void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_AlbumArtist(void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Artist(void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_AlbumTitle(void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_TrackNumber(INT32*) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Genres(IUnknown**) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_AlbumTrackCount(INT32*) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_PlaybackType(IUnknown**) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Thumbnail(IRandomAccessStreamReferenceRaw**) = 0;
};

struct IPlaybackInfoRaw : IInspectableRaw
{
    virtual HRESULT STDMETHODCALLTYPE get_Controls(IUnknown**) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_PlaybackStatus(INT32*) = 0;
};

struct ISessionRaw : IInspectableRaw
{
    virtual HRESULT STDMETHODCALLTYPE get_SourceAppUserModelId(void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE TryGetMediaPropertiesAsync(IAsyncOperationRaw<IMediaPropertiesRaw*>**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetTimelineProperties(IUnknown**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPlaybackInfo(IPlaybackInfoRaw**) = 0;
};

struct ISessionManagerRaw : IInspectableRaw
{
    virtual HRESULT STDMETHODCALLTYPE GetCurrentSession(ISessionRaw**) = 0;
};

struct ISessionManagerStaticsRaw : IInspectableRaw
{
    virtual HRESULT STDMETHODCALLTYPE RequestAsync(IAsyncOperationRaw<ISessionManagerRaw*>**) = 0;
};

} // namespace gsmtc

namespace
{

constexpr DWORD kShellTraySignature = 0x34753423u;
constexpr wchar_t kTrayPopupClass[] = L"LightDockTrayPopup";
constexpr UINT_PTR kTimerRefreshIcons = 1;
constexpr UINT_PTR kTimerMenuWatch = 2;
constexpr UINT_PTR kTimerOpenAnim = 3;
constexpr UINT_PTR kTimerMediaPoll = 4;
constexpr UINT kMsgAsyncTrayStatusReady = WM_APP + 31;

// Standard Windows SndVolSSO tray icon GUID: {7820AE73-23E3-4229-82C1-E41CB67D5B9C}
constexpr GUID kWindowsVolumeTrayGuid = {
    0x7820AE73, 0x23E3, 0x4229,
    {0x82, 0xC1, 0xE4, 0x1C, 0xB6, 0x7D, 0x5B, 0x9C}
};

#pragma pack(push, 1)
struct NotifyIconIdentifierWire
{
    DWORD cbSize;
    DWORD hWnd;
    UINT  uID;
    GUID  guidItem;
};
#pragma pack(pop)

// Core Audio helpers for direct system master volume control.
bool GetSystemAudioEndpoint(ComPtr<IAudioEndpointVolume>& outVol)
{
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                                CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(enumerator.AddressOf())))
        || !enumerator)
    {
        return false;
    }
    ComPtr<IMMDevice> device;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.AddressOf()))
        || !device)
    {
        return false;
    }
    return SUCCEEDED(device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL,
                                      nullptr, reinterpret_cast<void**>(outVol.AddressOf())))
        && outVol != nullptr;
}

bool QuerySystemVolume(float& level01, bool& muted)
{
    ComPtr<IAudioEndpointVolume> vol;
    if (!GetSystemAudioEndpoint(vol))
    {
        return false;
    }
    float lv = 0.0f;
    BOOL m = FALSE;
    if (FAILED(vol->GetMasterVolumeLevelScalar(&lv))) return false;
    vol->GetMute(&m);
    level01 = std::clamp(lv, 0.0f, 1.0f);
    muted = (m != FALSE);
    return true;
}

bool SetSystemVolumeLevel(float level01)
{
    ComPtr<IAudioEndpointVolume> vol;
    if (!GetSystemAudioEndpoint(vol))
    {
        return false;
    }
    const float clamped = std::clamp(level01, 0.0f, 1.0f);
    if (clamped > 0.001f)
    {
        vol->SetMute(FALSE, nullptr);
    }
    return SUCCEEDED(vol->SetMasterVolumeLevelScalar(clamped, nullptr));
}

bool ToggleSystemMute()
{
    ComPtr<IAudioEndpointVolume> vol;
    if (!GetSystemAudioEndpoint(vol))
    {
        return false;
    }
    BOOL m = FALSE;
    vol->GetMute(&m);
    return SUCCEEDED(vol->SetMute(m ? FALSE : TRUE, nullptr));
}

// --- Bluetooth live status via dynamic Bthprops.cpl ------------------------

struct BluetoothStatus
{
    bool available = false;
    bool enabled = false;
    std::wstring connectedDevice;
    int connectedCount = 0;
};

struct BthFindRadioParams
{
    DWORD dwSize;
};

struct BthDeviceSearchParams
{
    DWORD dwSize;
    BOOL  fReturnAuthenticated;
    BOOL  fReturnRemembered;
    BOOL  fReturnUnknown;
    BOOL  fReturnConnected;
    BOOL  fIssueInquiry;
    UCHAR cTimeoutMultiplier;
    HANDLE hRadio;
};

struct BthDeviceInfo
{
    DWORD dwSize;
    ULONGLONG Address;
    ULONG ulClassofDevice;
    BOOL  fConnected;
    BOOL  fRemembered;
    BOOL  fAuthenticated;
    SYSTEMTIME stLastSeen;
    SYSTEMTIME stLastUsed;
    WCHAR szName[248];
};

BluetoothStatus QueryBluetoothStatus()
{
    BluetoothStatus st;
    static HMODULE mod = LoadLibraryW(L"Bthprops.cpl");
    if (!mod)
    {
        return st;
    }

    using FindFirstRadioFn = HANDLE(WINAPI*)(const BthFindRadioParams*, HANDLE*);
    using FindRadioCloseFn = BOOL(WINAPI*)(HANDLE);
    using IsConnectableFn = BOOL(WINAPI*)(HANDLE);
    using FindFirstDeviceFn = HANDLE(WINAPI*)(const BthDeviceSearchParams*, BthDeviceInfo*);
    using FindNextDeviceFn = BOOL(WINAPI*)(HANDLE, BthDeviceInfo*);
    using FindDeviceCloseFn = BOOL(WINAPI*)(HANDLE);

    static auto findFirstRadio = reinterpret_cast<FindFirstRadioFn>(GetProcAddress(mod, "BluetoothFindFirstRadio"));
    static auto findRadioClose = reinterpret_cast<FindRadioCloseFn>(GetProcAddress(mod, "BluetoothFindRadioClose"));
    static auto isConnectable = reinterpret_cast<IsConnectableFn>(GetProcAddress(mod, "BluetoothIsConnectable"));
    static auto findFirstDev = reinterpret_cast<FindFirstDeviceFn>(GetProcAddress(mod, "BluetoothFindFirstDevice"));
    static auto findNextDev = reinterpret_cast<FindNextDeviceFn>(GetProcAddress(mod, "BluetoothFindNextDevice"));
    static auto findDevClose = reinterpret_cast<FindDeviceCloseFn>(GetProcAddress(mod, "BluetoothFindDeviceClose"));

    if (findFirstRadio && findRadioClose)
    {
        BthFindRadioParams rp{sizeof(BthFindRadioParams)};
        HANDLE hRadio = nullptr;
        HANDLE hFind = findFirstRadio(&rp, &hRadio);
        if (hFind)
        {
            st.available = true;
            st.enabled = isConnectable ? (isConnectable(hRadio) != FALSE) : true;

            if (findFirstDev && findNextDev && findDevClose)
            {
                BthDeviceSearchParams sp{};
                sp.dwSize = sizeof(sp);
                sp.fReturnAuthenticated = TRUE;
                sp.fReturnRemembered = TRUE;
                sp.fReturnConnected = TRUE;
                sp.hRadio = hRadio;

                BthDeviceInfo di{};
                di.dwSize = sizeof(di);
                HANDLE hDevFind = findFirstDev(&sp, &di);
                if (hDevFind)
                {
                    do
                    {
                        if (di.fConnected)
                        {
                            ++st.connectedCount;
                            if (st.connectedDevice.empty() && di.szName[0] != L'\0')
                            {
                                st.connectedDevice = di.szName;
                            }
                        }
                        di.dwSize = sizeof(di);
                    } while (findNextDev(hDevFind, &di));
                    findDevClose(hDevFind);
                }
            }
            if (hRadio) CloseHandle(hRadio);
            findRadioClose(hFind);
        }
    }
    return st;
}

// --- Active Media Playback status via WinRT GSMTC + Core Audio fallback ----

struct MediaPlaybackStatus
{
    bool playing = false;
    bool hasSession = false;
    std::wstring title;
    std::wstring artist;
    std::wstring appName;
    ComPtr<IWICBitmap> thumbnail;
};

namespace gsmtc_impl
{

using namespace ld::gsmtc;

constexpr GUID kIidAsyncInfo = {
    0x00000036, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}
};
constexpr GUID kIidManagerStatics = {
    0x2050c4ee, 0x11a0, 0x57de, {0xae, 0xd7, 0xc9, 0x7c, 0x70, 0x33, 0x82, 0x45}
};

using RoGetActivationFactoryFn = HRESULT(WINAPI*)(void*, REFIID, void**);
using WindowsCreateStringFn = HRESULT(WINAPI*)(LPCWSTR, UINT32, void**);
using WindowsDeleteStringFn = HRESULT(WINAPI*)(void*);
using WindowsGetStringRawBufferFn = PCWSTR(WINAPI*)(void*, UINT32*);
using CreateStreamOverRandomAccessStreamFn = HRESULT(WINAPI*)(IUnknown*, REFIID, void**);

template <typename TOp>
bool WaitAsyncOperation(TOp* op, DWORD timeoutMs = 300)
{
    if (!op) return false;
    ComPtr<IAsyncInfoRaw> info;
    if (FAILED(op->QueryInterface(kIidAsyncInfo, reinterpret_cast<void**>(info.AddressOf()))) || !info)
    {
        return false;
    }
    const ULONGLONG start = GetTickCount64();
    for (;;)
    {
        int status = 0;
        if (FAILED(info->get_Status(&status))) return false;
        if (status == 1) return true;  // Completed
        if (status != 0) return false; // Canceled / Error
        if (GetTickCount64() - start >= timeoutMs) return false;
        Sleep(2);
    }
}

std::vector<BYTE> ReadThumbnailBytes(IRandomAccessStreamReferenceRaw* thumbRef)
{
    if (!thumbRef) return {};
    HMODULE shcore = GetModuleHandleW(L"shcore.dll");
    if (!shcore) shcore = LoadLibraryW(L"shcore.dll");
    if (!shcore) return {};
    auto createStream = reinterpret_cast<CreateStreamOverRandomAccessStreamFn>(
        GetProcAddress(shcore, "CreateStreamOverRandomAccessStream"));
    if (!createStream) return {};

    std::vector<BYTE> bytes;
    ComPtr<IAsyncOperationRaw<IUnknown*>> op;
    if (SUCCEEDED(thumbRef->OpenReadAsync(op.AddressOf())) && op && WaitAsyncOperation(op.Get(), 250))
    {
        ComPtr<IUnknown> ras;
        if (SUCCEEDED(op->GetResults(ras.AddressOf())) && ras)
        {
            ComPtr<IStream> comStream;
            if (SUCCEEDED(createStream(ras.Get(), IID_IStream,
                                       reinterpret_cast<void**>(comStream.AddressOf())))
                && comStream)
            {
                STATSTG stg{};
                if (SUCCEEDED(comStream->Stat(&stg, STATFLAG_NONAME))
                    && stg.cbSize.QuadPart > 0 && stg.cbSize.QuadPart <= 4 * 1024 * 1024)
                {
                    bytes.resize(static_cast<size_t>(stg.cbSize.QuadPart));
                    ULONG total = 0;
                    while (total < bytes.size())
                    {
                        ULONG chunk = 0;
                        HRESULT hr = comStream->Read(
                            bytes.data() + total,
                            static_cast<ULONG>(bytes.size() - total), &chunk);
                        if (FAILED(hr) || chunk == 0) break;
                        total += chunk;
                    }
                    bytes.resize(total);
                }
            }
        }
    }
    return bytes;
}

ComPtr<IWICBitmap> DecodeBytesToWic(const std::vector<BYTE>& bytes, IWICImagingFactory* wic)
{
    if (bytes.empty() || !wic) return {};
    ComPtr<IWICStream> wicStream;
    if (FAILED(wic->CreateStream(wicStream.AddressOf())) || !wicStream) return {};
    if (FAILED(wicStream->InitializeFromMemory(
            const_cast<BYTE*>(bytes.data()), static_cast<DWORD>(bytes.size()))))
    {
        return {};
    }
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromStream(
            wicStream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, decoder.AddressOf()))
        || !decoder)
    {
        return {};
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, frame.AddressOf())) || !frame) return {};
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(conv.AddressOf()))
        || FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
                                   WICBitmapDitherTypeNone, nullptr, 0.0,
                                   WICBitmapPaletteTypeCustom)))
    {
        return {};
    }
    ComPtr<IWICBitmap> out;
    wic->CreateBitmapFromSource(conv.Get(), WICBitmapCacheOnLoad, out.AddressOf());
    return out;
}

struct GsmtcRawResult
{
    bool ok = false;
    bool playing = false;
    bool hasSession = false;
    std::wstring title;
    std::wstring artist;
    std::wstring appName;
    std::vector<BYTE> thumbBytes;
};

void QueryGsmtcOnMta(GsmtcRawResult& out)
{
    HMODULE combase = GetModuleHandleW(L"combase.dll");
    if (!combase) combase = LoadLibraryW(L"combase.dll");
    if (!combase) return;

    auto roGetFactory = reinterpret_cast<RoGetActivationFactoryFn>(
        GetProcAddress(combase, "RoGetActivationFactory"));
    auto winCreateStr = reinterpret_cast<WindowsCreateStringFn>(
        GetProcAddress(combase, "WindowsCreateString"));
    auto winDeleteStr = reinterpret_cast<WindowsDeleteStringFn>(
        GetProcAddress(combase, "WindowsDeleteString"));
    auto winGetBuf = reinterpret_cast<WindowsGetStringRawBufferFn>(
        GetProcAddress(combase, "WindowsGetStringRawBuffer"));

    if (!roGetFactory || !winCreateStr || !winDeleteStr || !winGetBuf) return;

    auto readHStr = [&](void* hs) -> std::wstring
    {
        if (!hs) return {};
        UINT32 len = 0;
        PCWSTR raw = winGetBuf(hs, &len);
        std::wstring s = (raw && len > 0) ? std::wstring(raw, len) : std::wstring{};
        winDeleteStr(hs);
        return s;
    };

    const wchar_t* className = L"Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager";
    void* classHs = nullptr;
    if (FAILED(winCreateStr(className, static_cast<UINT32>(wcslen(className)), &classHs)) || !classHs)
    {
        return;
    }

    ComPtr<ISessionManagerStaticsRaw> statics;
    HRESULT hr = roGetFactory(classHs, kIidManagerStatics,
                              reinterpret_cast<void**>(statics.AddressOf()));
    winDeleteStr(classHs);
    if (FAILED(hr) || !statics) return;

    ComPtr<IAsyncOperationRaw<ISessionManagerRaw*>> mgrOp;
    if (FAILED(statics->RequestAsync(mgrOp.AddressOf())) || !mgrOp
        || !WaitAsyncOperation(mgrOp.Get(), 300))
    {
        return;
    }

    ComPtr<ISessionManagerRaw> mgr;
    if (FAILED(mgrOp->GetResults(mgr.AddressOf())) || !mgr) return;

    ComPtr<ISessionRaw> session;
    if (FAILED(mgr->GetCurrentSession(session.AddressOf())) || !session) return;

    out.hasSession = true;

    ComPtr<IPlaybackInfoRaw> pbInfo;
    if (SUCCEEDED(session->GetPlaybackInfo(pbInfo.AddressOf())) && pbInfo)
    {
        INT32 status = 0;
        if (SUCCEEDED(pbInfo->get_PlaybackStatus(&status)))
        {
            out.playing = (status == 4); // Playing
        }
    }

    void* appHs = nullptr;
    if (SUCCEEDED(session->get_SourceAppUserModelId(&appHs)) && appHs)
    {
        out.appName = readHStr(appHs);
    }

    ComPtr<IAsyncOperationRaw<IMediaPropertiesRaw*>> propOp;
    if (SUCCEEDED(session->TryGetMediaPropertiesAsync(propOp.AddressOf())) && propOp
        && WaitAsyncOperation(propOp.Get(), 300))
    {
        ComPtr<IMediaPropertiesRaw> props;
        if (SUCCEEDED(propOp->GetResults(props.AddressOf())) && props)
        {
            void* titleHs = nullptr;
            if (SUCCEEDED(props->get_Title(&titleHs)) && titleHs)
            {
                out.title = readHStr(titleHs);
            }
            void* artistHs = nullptr;
            if (SUCCEEDED(props->get_Artist(&artistHs)) && artistHs)
            {
                out.artist = readHStr(artistHs);
            }
            if (out.artist.empty())
            {
                void* albumArtistHs = nullptr;
                if (SUCCEEDED(props->get_AlbumArtist(&albumArtistHs)) && albumArtistHs)
                {
                    out.artist = readHStr(albumArtistHs);
                }
            }
            ComPtr<IRandomAccessStreamReferenceRaw> thumbRef;
            if (SUCCEEDED(props->get_Thumbnail(thumbRef.AddressOf())) && thumbRef)
            {
                out.thumbBytes = ReadThumbnailBytes(thumbRef.Get());
            }
        }
    }

    out.ok = !out.title.empty() || !out.artist.empty();
}

bool QueryGsmtc(MediaPlaybackStatus& out, IWICImagingFactory* wic)
{
    struct SharedTask
    {
        GsmtcRawResult result{};
        HANDLE doneEvent = nullptr;
        ~SharedTask()
        {
            if (doneEvent)
            {
                CloseHandle(doneEvent);
            }
        }
    };

    auto shared = std::make_shared<SharedTask>();
    shared->doneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!shared->doneEvent)
    {
        return false;
    }

    auto* holder = new (std::nothrow) std::shared_ptr<SharedTask>(shared);
    if (!holder)
    {
        return false;
    }

    // Run WinRT GSMTC async calls on a pool MTA worker; std::shared_ptr guarantees
    // zero memory leaks on timeout and zero use-after-free.
    if (!QueueUserWorkItem([](LPVOID param) -> DWORD
        {
            std::unique_ptr<std::shared_ptr<SharedTask>> owned(
                static_cast<std::shared_ptr<SharedTask>*>(param));
            std::shared_ptr<SharedTask> task = *owned;
            const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            QueryGsmtcOnMta(task->result);
            if (SUCCEEDED(hr))
            {
                CoUninitialize();
            }
            SetEvent(task->doneEvent);
            return 0;
        }, holder, WT_EXECUTEDEFAULT))
    {
        delete holder;
        return false;
    }

    if (WaitForSingleObject(shared->doneEvent, 650) != WAIT_OBJECT_0)
    {
        return false;
    }

    const bool ok = shared->result.ok;
    if (ok)
    {
        out.playing = shared->result.playing;
        out.hasSession = shared->result.hasSession;
        out.title = std::move(shared->result.title);
        out.artist = std::move(shared->result.artist);
        out.appName = std::move(shared->result.appName);
        out.thumbnail = DecodeBytesToWic(shared->result.thumbBytes, wic);
    }
    return ok;
}

} // namespace gsmtc_impl

std::wstring MainWindowTitleForPid(DWORD targetPid)
{
    struct Search
    {
        DWORD pid = 0;
        std::wstring best;
    } search{targetPid, {}};

    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL
    {
        auto* s = reinterpret_cast<Search*>(lp);
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid != s->pid || !IsWindowVisible(hwnd))
        {
            return TRUE;
        }
        wchar_t buf[256]{};
        int len = GetWindowTextW(hwnd, buf, ARRAYSIZE(buf));
        if (len > 0)
        {
            std::wstring t(buf, static_cast<size_t>(len));
            if (t.size() > s->best.size())
            {
                s->best = std::move(t);
            }
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&search));

    return search.best;
}

std::wstring ProcessNameForPid(DWORD pid)
{
    if (pid == 0) return {};
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return {};
    wchar_t buf[MAX_PATH * 4]{};
    DWORD len = ARRAYSIZE(buf);
    const BOOL ok = QueryFullProcessImageNameW(proc, 0, buf, &len);
    CloseHandle(proc);
    return (ok && len > 0) ? GetFileStem(std::wstring(buf, len)) : std::wstring{};
}

MediaPlaybackStatus QueryActiveMediaStatus(IWICImagingFactory* wic)
{
    MediaPlaybackStatus out;
    if (gsmtc_impl::QueryGsmtc(out, wic))
    {
        return out;
    }

    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                                CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(enumerator.AddressOf())))
        || !enumerator)
    {
        return out;
    }
    ComPtr<IMMDevice> device;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.AddressOf()))
        || !device)
    {
        return out;
    }
    ComPtr<IAudioSessionManager2> mgr;
    if (FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL,
                                nullptr, reinterpret_cast<void**>(mgr.AddressOf())))
        || !mgr)
    {
        return out;
    }
    ComPtr<IAudioSessionEnumerator> sessionEnum;
    if (FAILED(mgr->GetSessionEnumerator(sessionEnum.AddressOf())) || !sessionEnum)
    {
        return out;
    }

    int count = 0;
    if (FAILED(sessionEnum->GetCount(&count))) return out;

    for (int i = 0; i < count; ++i)
    {
        ComPtr<IAudioSessionControl> ctrl;
        if (FAILED(sessionEnum->GetSession(i, ctrl.AddressOf())) || !ctrl) continue;

        AudioSessionState state = AudioSessionStateInactive;
        if (FAILED(ctrl->GetState(&state)) || state != AudioSessionStateActive) continue;

        ComPtr<IAudioSessionControl2> ctrl2;
        if (FAILED(ctrl->QueryInterface(__uuidof(IAudioSessionControl2),
                                        reinterpret_cast<void**>(ctrl2.AddressOf())))
            || !ctrl2)
        {
            continue;
        }
        if (ctrl2->IsSystemSoundsSession() == S_OK) continue;

        DWORD pid = 0;
        ctrl2->GetProcessId(&pid);
        if (pid == 0 || pid == GetCurrentProcessId()) continue;

        out.playing = true;
        out.appName = ProcessNameForPid(pid);
        out.title = MainWindowTitleForPid(pid);
        if (out.title.empty())
        {
            out.title = out.appName;
        }
        break;
    }
    return out;
}

void SendMediaKey(WORD vk)
{
    INPUT inputs[2]{};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = vk;
    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = vk;
    inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, inputs, sizeof(INPUT));
}

std::wstring ToLowerCopy(std::wstring s)
{
    for (wchar_t& ch : s)
    {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return s;
}

bool IsSystemVolumeEntry(const TrayIconEntry& e)
{
    if (e.hasGuid && std::memcmp(&e.guidItem, &kWindowsVolumeTrayGuid, sizeof(GUID)) == 0)
    {
        return true;
    }
    const std::wstring proc = ToLowerCopy(e.processName);
    if (proc == L"explorer" || proc == L"sndvol" || proc == L"sndvolsso")
    {
        const std::wstring tip = ToLowerCopy(e.tooltip);
        if (tip.find(L"扬声器") != std::wstring::npos
            || tip.find(L"耳机") != std::wstring::npos
            || tip.find(L"音量") != std::wstring::npos
            || tip.find(L"音频") != std::wstring::npos
            || tip.find(L"speakers") != std::wstring::npos
            || tip.find(L"headphones") != std::wstring::npos
            || tip.find(L"volume") != std::wstring::npos
            || tip.find(L"audio") != std::wstring::npos)
        {
            return true;
        }
    }
    return false;
}

// Wire format sent by shell32.dll via WM_COPYDATA (dwData == 1) on both
// 32-bit and 64-bit Windows: handles are always 32-bit DWORDs.
#pragma pack(push, 1)
struct ShellTrayHeader
{
    DWORD signature;
    DWORD dwMessage;
};

struct NotifyIconDataWireW
{
    DWORD cbSize;
    DWORD hWnd;
    UINT  uID;
    UINT  uFlags;
    UINT  uCallbackMessage;
    DWORD hIcon;
    wchar_t szTip[128];
    DWORD dwState;
    DWORD dwStateMask;
    wchar_t szInfo[256];
    UINT  uTimeoutOrVersion;
    wchar_t szInfoTitle[64];
    DWORD dwInfoFlags;
    GUID  guidItem;
    DWORD hBalloonIcon;
};

struct NotifyIconDataWireA
{
    DWORD cbSize;
    DWORD hWnd;
    UINT  uID;
    UINT  uFlags;
    UINT  uCallbackMessage;
    DWORD hIcon;
    char  szTip[128];
    DWORD dwState;
    DWORD dwStateMask;
    char  szInfo[256];
    UINT  uTimeoutOrVersion;
    char  szInfoTitle[64];
    DWORD dwInfoFlags;
    GUID  guidItem;
    DWORD hBalloonIcon;
};
#pragma pack(pop)

HWND SignExtendHwnd(DWORD raw)
{
    return reinterpret_cast<HWND>(static_cast<intptr_t>(static_cast<int32_t>(raw)));
}

HICON SignExtendHicon(DWORD raw)
{
    return reinterpret_cast<HICON>(static_cast<intptr_t>(static_cast<int32_t>(raw)));
}

bool IsZeroGuid(const GUID& g)
{
    static const GUID kZero{};
    return std::memcmp(&g, &kZero, sizeof(GUID)) == 0;
}

std::wstring ReadWideZ(const wchar_t* src, size_t maxChars)
{
    size_t len = 0;
    while (len < maxChars && src[len] != L'\0')
    {
        ++len;
    }
    return std::wstring(src, len);
}

std::wstring ReadAnsiZ(const char* src, size_t maxChars)
{
    size_t len = 0;
    while (len < maxChars && src[len] != '\0')
    {
        ++len;
    }
    if (len == 0)
    {
        return {};
    }
    const int wideLen = MultiByteToWideChar(
        CP_ACP, 0, src, static_cast<int>(len), nullptr, 0);
    if (wideLen <= 0)
    {
        return {};
    }
    std::wstring out(static_cast<size_t>(wideLen), L'\0');
    MultiByteToWideChar(
        CP_ACP, 0, src, static_cast<int>(len), out.data(), wideLen);
    return out;
}

std::wstring ProcessPathForHwnd(HWND hwnd)
{
    if (!hwnd || !IsWindow(hwnd))
    {
        return {};
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0)
    {
        return {};
    }
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc)
    {
        return {};
    }
    wchar_t buf[MAX_PATH * 4]{};
    DWORD len = ARRAYSIZE(buf);
    const BOOL ok = QueryFullProcessImageNameW(proc, 0, buf, &len);
    CloseHandle(proc);
    return (ok && len > 0) ? std::wstring(buf, len) : std::wstring{};
}

HWND FindRealExplorerTray()
{
    struct Search
    {
        DWORD selfPid = GetCurrentProcessId();
        HWND found = nullptr;
    } search;

    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL
    {
        auto* s = reinterpret_cast<Search*>(lp);
        wchar_t cls[64]{};
        if (GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) == 0
            || wcscmp(cls, L"Shell_TrayWnd") != 0)
        {
            return TRUE;
        }
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid != 0 && pid != s->selfPid)
        {
            s->found = hwnd;
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&search));

    return search.found;
}

// --- Custom Tray Popup Window ----------------------------------------------

std::mutex gCachedTrayStatusMutex;
BluetoothStatus gCachedBtStatus{};
MediaPlaybackStatus gCachedMediaStatus{};

struct AsyncTrayStatusPayload
{
    bool hasBluetooth = false;
    BluetoothStatus bt{};
    MediaPlaybackStatus media{};
};

struct AsyncPopupToken
{
    std::atomic<HWND> hwnd{nullptr};
    std::atomic<bool> inFlight{false};
};

void RequestAsyncTrayStatusRefresh(const std::shared_ptr<AsyncPopupToken>& token,
                                   bool includeBluetooth)
{
    if (!token)
    {
        return;
    }
    bool expected = false;
    if (!token->inFlight.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
    {
        return;
    }

    struct RequestArgs
    {
        std::shared_ptr<AsyncPopupToken> token;
        bool includeBluetooth = false;
    };
    auto* args = new (std::nothrow) RequestArgs{token, includeBluetooth};
    if (!args || !QueueUserWorkItem([](LPVOID param) -> DWORD
        {
            std::unique_ptr<RequestArgs> req(static_cast<RequestArgs*>(param));
            struct InFlightGuard
            {
                std::shared_ptr<AsyncPopupToken> tok;
                ~InFlightGuard()
                {
                    if (tok) tok->inFlight.store(false, std::memory_order_release);
                }
            } guard{req ? req->token : nullptr};

            if (!req || !req->token || !req->token->hwnd.load(std::memory_order_acquire))
            {
                return 0;
            }

            const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            ComPtr<IWICImagingFactory> localWic;
            CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                             IID_PPV_ARGS(localWic.AddressOf()));

            auto payload = std::make_unique<AsyncTrayStatusPayload>();
            if (req->includeBluetooth)
            {
                payload->hasBluetooth = true;
                payload->bt = QueryBluetoothStatus();
            }
            payload->media = QueryActiveMediaStatus(localWic.Get());

            {
                std::lock_guard<std::mutex> lock(gCachedTrayStatusMutex);
                if (payload->hasBluetooth)
                {
                    gCachedBtStatus = payload->bt;
                }
                gCachedMediaStatus = payload->media;
            }

            HWND target = req->token->hwnd.load(std::memory_order_acquire);
            if (target && IsWindow(target))
            {
                AsyncTrayStatusPayload* raw = payload.release();
                if (!PostMessageW(target, kMsgAsyncTrayStatusReady, 0,
                                  reinterpret_cast<LPARAM>(raw)))
                {
                    delete raw;
                }
            }

            localWic.Reset();
            if (SUCCEEDED(comHr))
            {
                CoUninitialize();
            }
            return 0;
        }, args, WT_EXECUTEDEFAULT))
    {
        delete args;
        token->inFlight.store(false, std::memory_order_release);
    }
}

struct TrayPopupState
{
    TrayService* service = nullptr;
    HWND hwnd = nullptr;
    std::shared_ptr<AsyncPopupToken> asyncToken = std::make_shared<AsyncPopupToken>();
    bool english = false;
    float dpi = 1.0f;
    std::vector<TrayIconEntry> entries;
    std::function<void()> onQuickSettings;
    std::function<void()> onNotifications;

    ComPtr<ID2D1Factory> d2d;
    ComPtr<IDWriteFactory> dwrite;
    ComPtr<ID2D1DCRenderTarget> rt;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<IDWriteTextFormat> titleFmt;
    ComPtr<IDWriteTextFormat> smallFmt;
    std::vector<ComPtr<ID2D1Bitmap>> bitmaps;
    ComPtr<ID2D1Bitmap> mediaThumbBmp;
    bool mediaThumbDirty = true;

    // 32-bit premultiplied DIB surface for WS_EX_LAYERED bubble + pointer arrow.
    HDC memDc = nullptr;
    HBITMAP dib = nullptr;
    HGDIOBJ oldBmp = nullptr;
    int surfaceW = 0;
    int surfaceH = 0;

    POINT winPos{};
    int anchorScreenX = 0;
    bool arrowAtBottom = true;
    D2D1_RECT_F bodyRect{};
    float arrowCenterX = 0.0f;
    float arrowH = 9.0f;
    float arrowHalfW = 9.0f;
    float shadowPad = 10.0f;

    int cols = 6;
    int width = 344;
    int height = 340;
    D2D1_RECT_F notifyBtn{};
    D2D1_RECT_F btCardRect{};
    D2D1_RECT_F netCardRect{};
    D2D1_RECT_F gridCardRect{};
    std::vector<D2D1_RECT_F> cellRects;

    // Live Bluetooth & Media status.
    BluetoothStatus btStatus{};
    MediaPlaybackStatus mediaStatus{};
    D2D1_RECT_F mediaCardRect{};
    D2D1_RECT_F mediaPrevBtn{};
    D2D1_RECT_F mediaPlayBtn{};
    D2D1_RECT_F mediaNextBtn{};

    // Always-visible macOS Control Center volume card.
    float volumeLevel = 0.5f;
    bool volumeMuted = false;
    bool draggingVolume = false;
    D2D1_RECT_F volPanelRect{};
    D2D1_RECT_F volLabelRect{};
    D2D1_RECT_F volTextRect{};
    D2D1_RECT_F volMuteBtn{};
    D2D1_RECT_F volTrackRect{};

    int hoveredCell = -1;
    // 0=notify(bell), 1=btCard, 2=netCard, 3=volMute, 4=mediaPrev, 5=mediaPlay, 6=mediaNext
    int hoveredAction = -1;
    bool trackingMouse = false;
    bool closing = false;
    ULONGLONG openedTick = 0;
    POINT targetWinPos{};
    BYTE openAlpha = 255;
    std::wstring statusNotice;

    // Context menu / click guard: keep popup open while an app's right-click menu
    // is active or while waiting for a potential double-click.
    bool suppressDeactivate = false;
    DWORD menuTargetPid = 0;
    ULONGLONG menuOpenedTick = 0;

    ~TrayPopupState()
    {
        mediaThumbBmp.Reset();
        bitmaps.clear();
        brush.Reset();
        rt.Reset();
        titleFmt.Reset();
        smallFmt.Reset();
        dwrite.Reset();
        d2d.Reset();
        if (memDc)
        {
            if (oldBmp) SelectObject(memDc, oldBmp);
            if (dib) DeleteObject(dib);
            DeleteDC(memDc);
        }
    }
};

void RebuildPopupLayout(TrayPopupState& s)
{
    const float sc = s.dpi;
    const float pad = 14.0f * sc;
    const float cardPad = 9.0f * sc;
    const float cardGap = 10.0f * sc;
    const float headerH = 30.0f * sc;
    const float footerH = 22.0f * sc;
    const float cell = 44.0f * sc;
    const float gap = 6.0f * sc;
    const float quickRowH = 56.0f * sc;
    const float volCardH = 62.0f * sc;
    const float mediaCardH = 58.0f * sc;

    s.shadowPad = std::round(10.0f * sc);
    s.arrowH = std::round(9.0f * sc);
    s.arrowHalfW = std::round(9.0f * sc);

    s.cols = 6;
    const int n = static_cast<int>(s.entries.size());
    const int rows = n > 0 ? ((n + s.cols - 1) / s.cols) : 1;
    const float gridW = static_cast<float>(s.cols) * cell
        + static_cast<float>(s.cols - 1) * gap;
    const float gridH = static_cast<float>(rows) * cell
        + static_cast<float>(rows - 1) * gap;
    const float cardW = gridW + cardPad * 2.0f;
    const float gridCardH = gridH + cardPad * 2.0f;

    const float bodyW = std::ceil(pad * 2.0f + cardW);
    const float bodyH = std::ceil(
        pad + headerH + 8.0f * sc
        + quickRowH + cardGap
        + gridCardH + cardGap
        + volCardH + cardGap
        + mediaCardH + 8.0f * sc
        + footerH + pad * 0.5f);

    const float bx = s.shadowPad;
    const float by = s.arrowAtBottom ? s.shadowPad : (s.shadowPad + s.arrowH);
    s.bodyRect = D2D1::RectF(bx, by, bx + bodyW, by + bodyH);

    s.width = static_cast<int>(std::ceil(bodyW + s.shadowPad * 2.0f));
    s.height = static_cast<int>(std::ceil(bodyH + s.shadowPad * 2.0f + s.arrowH));

    // Top-right Bell icon button (Notifications).
    const float bellSz = 26.0f * sc;
    const float bellY = by + pad + (headerH - bellSz) * 0.5f;
    s.notifyBtn = D2D1::RectF(
        s.bodyRect.right - pad - bellSz, bellY,
        s.bodyRect.right - pad, bellY + bellSz);

    // Row 1: 2-column Quick Cards (Bluetooth + Network/Quick Settings).
    const float quickTop = by + pad + headerH + 8.0f * sc;
    const float halfW = (cardW - cardGap) * 0.5f;
    s.btCardRect = D2D1::RectF(bx + pad, quickTop, bx + pad + halfW, quickTop + quickRowH);
    s.netCardRect = D2D1::RectF(s.btCardRect.right + cardGap, quickTop,
                                bx + pad + cardW, quickTop + quickRowH);

    // Row 2: Tray icons grid card.
    const float cardTop = s.btCardRect.bottom + cardGap;
    s.gridCardRect = D2D1::RectF(bx + pad, cardTop, bx + pad + cardW, cardTop + gridCardH);

    s.cellRects.clear();
    s.cellRects.reserve(s.entries.size());
    const float gridTop = cardTop + cardPad;
    const float gridLeft = bx + pad + cardPad;
    for (int i = 0; i < n; ++i)
    {
        const int col = i % s.cols;
        const int row = i / s.cols;
        const float x = gridLeft + static_cast<float>(col) * (cell + gap);
        const float y = gridTop + static_cast<float>(row) * (cell + gap);
        s.cellRects.push_back(D2D1::RectF(x, y, x + cell, y + cell));
    }

    // Row 3: Always-visible macOS Control Center volume card.
    const float volTop = s.gridCardRect.bottom + cardGap;
    s.volPanelRect = D2D1::RectF(bx + pad, volTop, bx + pad + cardW, volTop + volCardH);
    const float innerPadX = 12.0f * sc;
    s.volLabelRect = D2D1::RectF(
        s.volPanelRect.left + innerPadX, s.volPanelRect.top + 6.0f * sc,
        s.volPanelRect.right - 64.0f * sc, s.volPanelRect.top + 24.0f * sc);
    s.volTextRect = D2D1::RectF(
        s.volPanelRect.right - 64.0f * sc, s.volPanelRect.top + 6.0f * sc,
        s.volPanelRect.right - innerPadX, s.volPanelRect.top + 24.0f * sc);

    const float barTop = s.volPanelRect.top + 28.0f * sc;
    const float barH = 24.0f * sc;
    s.volTrackRect = D2D1::RectF(
        s.volPanelRect.left + innerPadX, barTop,
        s.volPanelRect.right - innerPadX, barTop + barH);
    s.volMuteBtn = D2D1::RectF(
        s.volTrackRect.left, s.volTrackRect.top,
        s.volTrackRect.left + barH + 2.0f * sc, s.volTrackRect.bottom);

    // Row 4: Media playback card.
    const float mediaTop = s.volPanelRect.bottom + cardGap;
    s.mediaCardRect = D2D1::RectF(bx + pad, mediaTop, bx + pad + cardW, mediaTop + mediaCardH);
    const float mBtnSz = 28.0f * sc;
    const float mBtnGap = 4.0f * sc;
    const float mBtnY = (s.mediaCardRect.top + s.mediaCardRect.bottom - mBtnSz) * 0.5f;
    float mx = s.mediaCardRect.right - 10.0f * sc;
    s.mediaNextBtn = D2D1::RectF(mx - mBtnSz, mBtnY, mx, mBtnY + mBtnSz);
    mx = s.mediaNextBtn.left - mBtnGap;
    s.mediaPlayBtn = D2D1::RectF(mx - mBtnSz, mBtnY, mx, mBtnY + mBtnSz);
    mx = s.mediaPlayBtn.left - mBtnGap;
    s.mediaPrevBtn = D2D1::RectF(mx - mBtnSz, mBtnY, mx, mBtnY + mBtnSz);
}

void UpdateArrowCenter(TrayPopupState& s)
{
    const float cornerR = 13.0f * s.dpi;
    const float minX = s.bodyRect.left + cornerR + s.arrowHalfW + 4.0f * s.dpi;
    const float maxX = s.bodyRect.right - cornerR - s.arrowHalfW - 4.0f * s.dpi;
    const float desired = static_cast<float>(s.anchorScreenX - s.winPos.x);
    s.arrowCenterX = std::clamp(desired, minX, (std::max)(minX, maxX));
}

void PaintTrayPopup(TrayPopupState& s);

void ResizePopupKeepBottom(TrayPopupState& s)
{
    if (!s.hwnd) return;
    const int oldW = s.width;
    const int oldH = s.height;
    RebuildPopupLayout(s);
    if (s.width != oldW || s.height != oldH)
    {
        if (s.arrowAtBottom)
        {
            s.winPos.y = (s.winPos.y + oldH) - s.height;
        }
        UpdateArrowCenter(s);
    }
    PaintTrayPopup(s);
}

bool EnsureLayeredSurface(TrayPopupState& s)
{
    if (s.memDc && s.dib && s.surfaceW == s.width && s.surfaceH == s.height)
    {
        return true;
    }
    if (s.memDc)
    {
        if (s.oldBmp) SelectObject(s.memDc, s.oldBmp);
        if (s.dib) DeleteObject(s.dib);
        DeleteDC(s.memDc);
        s.memDc = nullptr;
        s.dib = nullptr;
        s.oldBmp = nullptr;
    }
    HDC screen = GetDC(nullptr);
    s.memDc = CreateCompatibleDC(screen);
    ReleaseDC(nullptr, screen);
    if (!s.memDc) return false;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = s.width;
    bmi.bmiHeader.biHeight = -s.height; // top-down DIB
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    s.dib = CreateDIBSection(s.memDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!s.dib)
    {
        DeleteDC(s.memDc);
        s.memDc = nullptr;
        return false;
    }
    s.oldBmp = SelectObject(s.memDc, s.dib);
    s.surfaceW = s.width;
    s.surfaceH = s.height;
    return true;
}

ComPtr<ID2D1PathGeometry> BuildBubbleGeometry(ID2D1Factory* d2d,
                                              const D2D1_RECT_F& body,
                                              float r,
                                              float arrowCx,
                                              float arrowHalfW,
                                              float arrowH,
                                              bool arrowAtBottom)
{
    ComPtr<ID2D1PathGeometry> geo;
    if (!d2d || FAILED(d2d->CreatePathGeometry(geo.AddressOf())) || !geo)
    {
        return {};
    }
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geo->Open(sink.AddressOf())) || !sink)
    {
        return {};
    }

    const float l = body.left;
    const float t = body.top;
    const float ri = body.right;
    const float b = body.bottom;
    const D2D1_SIZE_F arcSz = D2D1::SizeF(r, r);

    sink->BeginFigure(D2D1::Point2F(l + r, t), D2D1_FIGURE_BEGIN_FILLED);

    // Top edge (with optional upward pointer).
    if (!arrowAtBottom)
    {
        sink->AddLine(D2D1::Point2F(arrowCx - arrowHalfW, t));
        sink->AddLine(D2D1::Point2F(arrowCx, t - arrowH));
        sink->AddLine(D2D1::Point2F(arrowCx + arrowHalfW, t));
    }
    sink->AddLine(D2D1::Point2F(ri - r, t));
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(ri, t + r), arcSz, 0.0f,
                                  D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));

    // Right edge.
    sink->AddLine(D2D1::Point2F(ri, b - r));
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(ri - r, b), arcSz, 0.0f,
                                  D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));

    // Bottom edge (with downward pointer arrow).
    if (arrowAtBottom)
    {
        sink->AddLine(D2D1::Point2F(arrowCx + arrowHalfW, b));
        sink->AddLine(D2D1::Point2F(arrowCx, b + arrowH));
        sink->AddLine(D2D1::Point2F(arrowCx - arrowHalfW, b));
    }
    sink->AddLine(D2D1::Point2F(l + r, b));
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(l, b - r), arcSz, 0.0f,
                                  D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));

    // Left edge.
    sink->AddLine(D2D1::Point2F(l, t + r));
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(l + r, t), arcSz, 0.0f,
                                  D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));

    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    return geo;
}

void EnsurePopupResources(TrayPopupState& s)
{
    if (!s.d2d)
    {
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, s.d2d.AddressOf());
    }
    if (!s.dwrite)
    {
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                            reinterpret_cast<IUnknown**>(s.dwrite.AddressOf()));
    }
    if (!s.d2d || !s.dwrite || !s.hwnd) return;

    if (!s.rt)
    {
        const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        if (SUCCEEDED(s.d2d->CreateDCRenderTarget(&props, s.rt.AddressOf())) && s.rt)
        {
            s.rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), s.brush.AddressOf());
        }
        s.bitmaps.clear();
    }

    if (!s.titleFmt)
    {
        s.dwrite->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            13.0f * s.dpi, L"", s.titleFmt.AddressOf());
        if (s.titleFmt)
        {
            s.titleFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            s.titleFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            ComPtr<IDWriteInlineObject> ellipsis;
            s.dwrite->CreateEllipsisTrimmingSign(s.titleFmt.Get(), ellipsis.AddressOf());
            s.titleFmt->SetTrimming(&trim, ellipsis.Get());
        }
    }
    if (!s.smallFmt)
    {
        s.dwrite->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            11.0f * s.dpi, L"", s.smallFmt.AddressOf());
        if (s.smallFmt)
        {
            s.smallFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            s.smallFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            ComPtr<IDWriteInlineObject> ellipsis;
            s.dwrite->CreateEllipsisTrimmingSign(s.smallFmt.Get(), ellipsis.AddressOf());
            s.smallFmt->SetTrimming(&trim, ellipsis.Get());
        }
    }

    if (s.rt && s.bitmaps.size() != s.entries.size())
    {
        s.bitmaps.clear();
        s.bitmaps.resize(s.entries.size());
        for (size_t i = 0; i < s.entries.size(); ++i)
        {
            if (s.entries[i].icon)
            {
                s.rt->CreateBitmapFromWicBitmap(
                    s.entries[i].icon.Get(), nullptr, s.bitmaps[i].AddressOf());
            }
        }
    }

    if (s.rt && s.mediaThumbDirty)
    {
        s.mediaThumbDirty = false;
        s.mediaThumbBmp.Reset();
        if (s.mediaStatus.thumbnail)
        {
            s.rt->CreateBitmapFromWicBitmap(
                s.mediaStatus.thumbnail.Get(), nullptr, s.mediaThumbBmp.AddressOf());
        }
    }
}

void PaintTrayPopup(TrayPopupState& s)
{
    EnsurePopupResources(s);
    if (!s.rt || !s.brush || !s.hwnd) return;
    if (!EnsureLayeredSurface(s)) return;

    const RECT bindRc{0, 0, s.width, s.height};
    if (FAILED(s.rt->BindDC(s.memDc, &bindRc))) return;

    const float sc = s.dpi;
    const float pad = 12.0f * sc;
    const float headerH = 28.0f * sc;
    const float cornerR = 13.0f * sc;

    s.rt->BeginDraw();
    s.rt->Clear(D2D1::ColorF(0, 0, 0, 0));

    // Soft outer drop shadow behind the bubble + pointer arrow.
    for (int pass = 3; pass >= 1; --pass)
    {
        const float spread = static_cast<float>(pass) * 2.2f * sc;
        const D2D1_RECT_F shadowBody = D2D1::RectF(
            s.bodyRect.left - spread * 0.5f,
            s.bodyRect.top - spread * 0.25f + 2.0f * sc,
            s.bodyRect.right + spread * 0.5f,
            s.bodyRect.bottom + spread * 0.55f + 2.0f * sc);
        if (auto shadowGeo = BuildBubbleGeometry(
                s.d2d.Get(), shadowBody, cornerR + spread * 0.35f,
                s.arrowCenterX, s.arrowHalfW + spread * 0.3f, s.arrowH, s.arrowAtBottom))
        {
            s.brush->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.11f / static_cast<float>(pass)));
            s.rt->FillGeometry(shadowGeo.Get(), s.brush.Get());
        }
    }

    // Main Control Center bubble with speech-bubble pointer arrow.
    ComPtr<ID2D1PathGeometry> bubbleGeo = BuildBubbleGeometry(
        s.d2d.Get(), s.bodyRect, cornerR,
        s.arrowCenterX, s.arrowHalfW, s.arrowH, s.arrowAtBottom);
    if (bubbleGeo)
    {
        s.brush->SetColor(D2D1::ColorF(0.125f, 0.133f, 0.155f, 0.94f));
        s.rt->FillGeometry(bubbleGeo.Get(), s.brush.Get());
    }

    // Title.
    if (s.titleFmt)
    {
        std::wstring title = s.english ? L"Control Center" : L"控制中心";
        s.brush->SetColor(D2D1::ColorF(0.95f, 0.96f, 0.98f, 0.95f));
        s.rt->DrawTextW(
            title.c_str(), static_cast<UINT32>(title.size()),
            s.titleFmt.Get(),
            D2D1::RectF(s.bodyRect.left + pad, s.bodyRect.top + pad,
                        s.notifyBtn.left - 8.0f * sc, s.bodyRect.top + pad + headerH),
            s.brush.Get());
    }

    // Top-right Bell icon button (Notification Center).
    {
        const bool bellHover = (s.hoveredAction == 0);
        const float bcx = (s.notifyBtn.left + s.notifyBtn.right) * 0.5f;
        const float bcy = (s.notifyBtn.top + s.notifyBtn.bottom) * 0.5f;
        const float br = (s.notifyBtn.right - s.notifyBtn.left) * 0.5f;
        s.brush->SetColor(bellHover
            ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f)
            : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f));
        s.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bcx, bcy), br, br), s.brush.Get());

        // Crisp bell glyph.
        s.brush->SetColor(D2D1::ColorF(0.94f, 0.96f, 1.0f, bellHover ? 1.0f : 0.86f));
        // Bell dome (rounded top + flared skirt).
        const D2D1_RECT_F dome = D2D1::RectF(
            bcx - 4.4f * sc, bcy - 5.2f * sc,
            bcx + 4.4f * sc, bcy + 2.8f * sc);
        s.rt->FillRoundedRectangle(D2D1::RoundedRect(dome, 4.2f * sc, 4.2f * sc), s.brush.Get());
        // Bell rim bar.
        s.rt->DrawLine(D2D1::Point2F(bcx - 6.0f * sc, bcy + 2.8f * sc),
                       D2D1::Point2F(bcx + 6.0f * sc, bcy + 2.8f * sc),
                       s.brush.Get(), 1.8f * sc);
        // Bell top knob & bottom clapper.
        s.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bcx, bcy - 6.0f * sc), 1.3f * sc, 1.3f * sc),
                          s.brush.Get());
        s.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bcx, bcy + 5.2f * sc), 1.7f * sc, 1.7f * sc),
                          s.brush.Get());
    }

    // Row 1: 2-column Quick Cards (Bluetooth + Quick Settings).
    auto drawQuickCard = [&](const D2D1_RECT_F& rc, bool hovered, bool activeBlue,
                             const std::wstring& mainText, const std::wstring& subText,
                             bool isBluetooth)
    {
        s.brush->SetColor(hovered
            ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.11f)
            : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.065f));
        s.rt->FillRoundedRectangle(D2D1::RoundedRect(rc, 11.0f * sc, 11.0f * sc), s.brush.Get());
        s.brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f));
        s.rt->DrawRoundedRectangle(D2D1::RoundedRect(rc, 11.0f * sc, 11.0f * sc), s.brush.Get(), 1.0f);

        // Circular icon badge on left.
        const float badgeR = 15.0f * sc;
        const float icx = rc.left + 12.0f * sc + badgeR;
        const float icy = (rc.top + rc.bottom) * 0.5f;
        s.brush->SetColor(activeBlue
            ? D2D1::ColorF(0.04f, 0.52f, 1.0f, 0.95f)
            : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f));
        s.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(icx, icy), badgeR, badgeR), s.brush.Get());

        s.brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, activeBlue ? 0.98f : 0.72f));
        if (isBluetooth)
        {
            // Classic Bluetooth rune glyph.
            const float sw = 1.6f * sc;
            s.rt->DrawLine(D2D1::Point2F(icx, icy - 7.0f * sc),
                           D2D1::Point2F(icx, icy + 7.0f * sc), s.brush.Get(), sw);
            s.rt->DrawLine(D2D1::Point2F(icx, icy - 7.0f * sc),
                           D2D1::Point2F(icx + 4.8f * sc, icy - 3.2f * sc), s.brush.Get(), sw);
            s.rt->DrawLine(D2D1::Point2F(icx + 4.8f * sc, icy - 3.2f * sc),
                           D2D1::Point2F(icx - 4.4f * sc, icy + 3.2f * sc), s.brush.Get(), sw);
            s.rt->DrawLine(D2D1::Point2F(icx, icy + 7.0f * sc),
                           D2D1::Point2F(icx + 4.8f * sc, icy + 3.2f * sc), s.brush.Get(), sw);
            s.rt->DrawLine(D2D1::Point2F(icx + 4.8f * sc, icy + 3.2f * sc),
                           D2D1::Point2F(icx - 4.4f * sc, icy - 3.2f * sc), s.brush.Get(), sw);
        }
        else
        {
            // Wi-Fi / Quick settings waves glyph.
            s.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(icx, icy + 4.8f * sc), 1.6f * sc, 1.6f * sc),
                              s.brush.Get());
            for (int wIdx = 1; wIdx <= 2; ++wIdx)
            {
                const float wr = static_cast<float>(wIdx) * 3.6f * sc;
                const float wy = icy + 4.2f * sc;
                s.rt->DrawLine(D2D1::Point2F(icx - wr * 0.9f, wy - wr * 0.7f),
                               D2D1::Point2F(icx, wy - wr * 1.15f), s.brush.Get(), 1.6f * sc);
                s.rt->DrawLine(D2D1::Point2F(icx, wy - wr * 1.15f),
                               D2D1::Point2F(icx + wr * 0.9f, wy - wr * 0.7f), s.brush.Get(), 1.6f * sc);
            }
        }

        const float textLeft = icx + badgeR + 10.0f * sc;
        const float textRight = rc.right - 8.0f * sc;
        if (s.titleFmt)
        {
            s.brush->SetColor(D2D1::ColorF(0.95f, 0.96f, 0.99f, 0.95f));
            s.rt->DrawTextW(mainText.c_str(), static_cast<UINT32>(mainText.size()),
                            s.titleFmt.Get(),
                            D2D1::RectF(textLeft, rc.top + 8.0f * sc, textRight, rc.top + 28.0f * sc),
                            s.brush.Get());
        }
        if (s.smallFmt)
        {
            s.brush->SetColor(D2D1::ColorF(0.76f, 0.80f, 0.86f, 0.78f));
            s.rt->DrawTextW(subText.c_str(), static_cast<UINT32>(subText.size()),
                            s.smallFmt.Get(),
                            D2D1::RectF(textLeft, rc.top + 28.0f * sc, textRight, rc.bottom - 8.0f * sc),
                            s.brush.Get());
        }
    };

    {
        std::wstring btSub;
        if (!s.btStatus.available)
        {
            btSub = s.english ? L"Unavailable" : L"未检测到";
        }
        else if (!s.btStatus.connectedDevice.empty())
        {
            btSub = s.btStatus.connectedDevice;
        }
        else if (s.btStatus.enabled)
        {
            btSub = s.english ? L"On" : L"已开启";
        }
        else
        {
            btSub = s.english ? L"Off" : L"已关闭";
        }
        drawQuickCard(s.btCardRect, s.hoveredAction == 1, s.btStatus.available && s.btStatus.enabled,
                      s.english ? L"Bluetooth" : L"蓝牙", btSub, true);

        drawQuickCard(s.netCardRect, s.hoveredAction == 2, true,
                      s.english ? L"Quick Panel" : L"网络与快捷",
                      s.english ? L"Wi-Fi · Display" : L"Wi-Fi · 亮度", false);
    }

    // Tray icons card container.
    s.brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.06f));
    s.rt->FillRoundedRectangle(
        D2D1::RoundedRect(s.gridCardRect, 10.0f * sc, 10.0f * sc), s.brush.Get());
    s.brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.09f));
    s.rt->DrawRoundedRectangle(
        D2D1::RoundedRect(s.gridCardRect, 10.0f * sc, 10.0f * sc), s.brush.Get(), 1.0f);

    // Icon grid or empty message.
    if (s.entries.empty())
    {
        if (s.smallFmt)
        {
            const wchar_t* empty = s.english
                ? L"No tray icons yet (click Sync)"
                : L"暂未捕获到后台图标（可点“刷新”）";
            s.smallFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            s.brush->SetColor(D2D1::ColorF(0.75f, 0.78f, 0.84f, 0.72f));
            s.rt->DrawTextW(empty, static_cast<UINT32>(wcslen(empty)),
                            s.smallFmt.Get(), s.gridCardRect, s.brush.Get());
            s.smallFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }
    }
    else
    {
        for (size_t i = 0; i < s.entries.size(); ++i)
        {
            const D2D1_RECT_F& rc = s.cellRects[i];
            const bool hovered = static_cast<int>(i) == s.hoveredCell;
            if (hovered)
            {
                s.brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f));
                s.rt->FillRoundedRectangle(
                    D2D1::RoundedRect(rc, 8.0f * sc, 8.0f * sc), s.brush.Get());
            }

            const float iconSize = 24.0f * sc;
            const float cx = (rc.left + rc.right) * 0.5f;
            const float cy = (rc.top + rc.bottom) * 0.5f;
            const D2D1_RECT_F iconRc = D2D1::RectF(
                cx - iconSize * 0.5f, cy - iconSize * 0.5f,
                cx + iconSize * 0.5f, cy + iconSize * 0.5f);

            if (i < s.bitmaps.size() && s.bitmaps[i])
            {
                s.rt->DrawBitmap(s.bitmaps[i].Get(), iconRc, 1.0f,
                                 D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            }
            else
            {
                s.brush->SetColor(D2D1::ColorF(0.6f, 0.65f, 0.72f, 0.45f));
                s.rt->FillRoundedRectangle(
                    D2D1::RoundedRect(iconRc, 5.0f * sc, 5.0f * sc), s.brush.Get());
            }
        }
    }

    // Always-visible macOS Control Center volume card.
    {
        s.brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.065f));
        s.rt->FillRoundedRectangle(
            D2D1::RoundedRect(s.volPanelRect, 10.0f * sc, 10.0f * sc), s.brush.Get());
        s.brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f));
        s.rt->DrawRoundedRectangle(
            D2D1::RoundedRect(s.volPanelRect, 10.0f * sc, 10.0f * sc), s.brush.Get(), 1.0f);

        if (s.smallFmt)
        {
            const wchar_t* lbl = s.english ? L"Sound" : L"声音";
            s.brush->SetColor(D2D1::ColorF(0.92f, 0.94f, 0.98f, 0.88f));
            s.rt->DrawTextW(lbl, static_cast<UINT32>(wcslen(lbl)),
                            s.smallFmt.Get(), s.volLabelRect, s.brush.Get());

            const int pct = s.volumeMuted ? 0 : static_cast<int>(std::lround(s.volumeLevel * 100.0f));
            const std::wstring pctStr = s.volumeMuted
                ? (s.english ? L"Muted" : L"静音")
                : (std::to_wstring(pct) + L"%");
            s.smallFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            s.brush->SetColor(s.volumeMuted
                ? D2D1::ColorF(1.0f, 0.48f, 0.48f, 0.92f)
                : D2D1::ColorF(0.82f, 0.86f, 0.92f, 0.82f));
            s.rt->DrawTextW(pctStr.c_str(), static_cast<UINT32>(pctStr.size()),
                            s.smallFmt.Get(), s.volTextRect, s.brush.Get());
            s.smallFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }

        // macOS capsule volume slider bar.
        const float barH = s.volTrackRect.bottom - s.volTrackRect.top;
        const float barR = barH * 0.5f;
        const float trackW = (std::max)(barH, s.volTrackRect.right - s.volTrackRect.left);

        // Capsule background.
        s.brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f));
        s.rt->FillRoundedRectangle(
            D2D1::RoundedRect(s.volTrackRect, barR, barR), s.brush.Get());

        // Bright white fill pill (minimum width = barH so left speaker & thumb stay crisp).
        const float frac = s.volumeMuted ? 0.0f : std::clamp(s.volumeLevel, 0.0f, 1.0f);
        const float fillW = barH + (trackW - barH) * frac;
        const D2D1_RECT_F fillRect = D2D1::RectF(
            s.volTrackRect.left, s.volTrackRect.top,
            s.volTrackRect.left + fillW, s.volTrackRect.bottom);
        s.brush->SetColor(s.volumeMuted
            ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f)
            : D2D1::ColorF(0.96f, 0.97f, 0.99f, 0.96f));
        s.rt->FillRoundedRectangle(
            D2D1::RoundedRect(fillRect, barR, barR), s.brush.Get());

        // Circular thumb on right end of fill pill.
        const float thumbCx = fillRect.right - barR;
        const float thumbCy = (s.volTrackRect.top + s.volTrackRect.bottom) * 0.5f;
        const D2D1_ELLIPSE thumb = D2D1::Ellipse(D2D1::Point2F(thumbCx, thumbCy), barR - 1.0f * sc, barR - 1.0f * sc);
        s.brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, s.volumeMuted ? 0.85f : 1.0f));
        s.rt->FillEllipse(thumb, s.brush.Get());
        s.brush->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.16f));
        s.rt->DrawEllipse(thumb, s.brush.Get(), 0.9f);

        // Speaker mute button glyph on the left side of the capsule.
        const float mcx = s.volTrackRect.left + barR + 1.0f * sc;
        const float mcy = thumbCy;
        s.brush->SetColor(s.volumeMuted
            ? D2D1::ColorF(0.95f, 0.32f, 0.32f, 1.0f)
            : D2D1::ColorF(0.24f, 0.27f, 0.32f, 0.92f));
        s.rt->FillRectangle(
            D2D1::RectF(mcx - 6.0f * sc, mcy - 2.6f * sc, mcx - 3.0f * sc, mcy + 2.6f * sc),
            s.brush.Get());
        s.rt->DrawLine(D2D1::Point2F(mcx - 3.0f * sc, mcy - 2.6f * sc),
                       D2D1::Point2F(mcx + 0.6f * sc, mcy - 5.2f * sc), s.brush.Get(), 1.5f * sc);
        s.rt->DrawLine(D2D1::Point2F(mcx - 3.0f * sc, mcy + 2.6f * sc),
                       D2D1::Point2F(mcx + 0.6f * sc, mcy + 5.2f * sc), s.brush.Get(), 1.5f * sc);
        s.rt->DrawLine(D2D1::Point2F(mcx + 0.6f * sc, mcy - 5.2f * sc),
                       D2D1::Point2F(mcx + 0.6f * sc, mcy + 5.2f * sc), s.brush.Get(), 1.5f * sc);
        if (s.volumeMuted)
        {
            s.rt->DrawLine(D2D1::Point2F(mcx + 2.5f * sc, mcy - 2.6f * sc),
                           D2D1::Point2F(mcx + 6.4f * sc, mcy + 2.6f * sc), s.brush.Get(), 1.5f * sc);
            s.rt->DrawLine(D2D1::Point2F(mcx + 6.4f * sc, mcy - 2.6f * sc),
                           D2D1::Point2F(mcx + 2.5f * sc, mcy + 2.6f * sc), s.brush.Get(), 1.5f * sc);
        }
        else
        {
            if (s.volumeLevel > 0.05f)
            {
                s.rt->DrawLine(D2D1::Point2F(mcx + 3.0f * sc, mcy - 2.3f * sc),
                               D2D1::Point2F(mcx + 3.0f * sc, mcy + 2.3f * sc), s.brush.Get(), 1.4f * sc);
            }
            if (s.volumeLevel > 0.45f)
            {
                s.rt->DrawLine(D2D1::Point2F(mcx + 5.4f * sc, mcy - 4.0f * sc),
                               D2D1::Point2F(mcx + 5.4f * sc, mcy + 4.0f * sc), s.brush.Get(), 1.4f * sc);
            }
        }
    }

    // Row 4: Media Playback card.
    {
        s.brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.065f));
        s.rt->FillRoundedRectangle(
            D2D1::RoundedRect(s.mediaCardRect, 11.0f * sc, 11.0f * sc), s.brush.Get());
        s.brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f));
        s.rt->DrawRoundedRectangle(
            D2D1::RoundedRect(s.mediaCardRect, 11.0f * sc, 11.0f * sc), s.brush.Get(), 1.0f);

        // Left album cover (if GSMTC provided a thumbnail) or music note badge.
        const float artSz = 36.0f * sc;
        const float artX = s.mediaCardRect.left + 11.0f * sc;
        const float artY = (s.mediaCardRect.top + s.mediaCardRect.bottom - artSz) * 0.5f;
        const D2D1_RECT_F artRc = D2D1::RectF(artX, artY, artX + artSz, artY + artSz);
        if (s.mediaThumbBmp)
        {
            ComPtr<ID2D1RoundedRectangleGeometry> clipGeo;
            if (SUCCEEDED(s.d2d->CreateRoundedRectangleGeometry(
                    D2D1::RoundedRect(artRc, 8.0f * sc, 8.0f * sc), clipGeo.AddressOf()))
                && clipGeo)
            {
                s.rt->PushLayer(D2D1::LayerParameters(artRc, clipGeo.Get()), nullptr);
                s.rt->DrawBitmap(s.mediaThumbBmp.Get(), artRc, 1.0f,
                                 D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                s.rt->PopLayer();
            }
            else
            {
                s.rt->DrawBitmap(s.mediaThumbBmp.Get(), artRc, 1.0f,
                                 D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            }
        }
        else
        {
            s.brush->SetColor(s.mediaStatus.playing
                ? D2D1::ColorF(0.96f, 0.24f, 0.40f, 0.92f)
                : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f));
            s.rt->FillRoundedRectangle(D2D1::RoundedRect(artRc, 8.0f * sc, 8.0f * sc), s.brush.Get());

            // Crisp double musical note glyph inside badge.
            const float ncx = artX + artSz * 0.5f;
            const float ncy = artY + artSz * 0.5f;
            s.brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, s.mediaStatus.playing ? 0.98f : 0.72f));
            s.rt->DrawLine(D2D1::Point2F(ncx - 3.5f * sc, ncy + 4.5f * sc),
                           D2D1::Point2F(ncx - 3.5f * sc, ncy - 5.5f * sc), s.brush.Get(), 1.7f * sc);
            s.rt->DrawLine(D2D1::Point2F(ncx + 5.0f * sc, ncy + 3.0f * sc),
                           D2D1::Point2F(ncx + 5.0f * sc, ncy - 7.0f * sc), s.brush.Get(), 1.7f * sc);
            s.rt->DrawLine(D2D1::Point2F(ncx - 3.5f * sc, ncy - 5.5f * sc),
                           D2D1::Point2F(ncx + 5.0f * sc, ncy - 7.0f * sc), s.brush.Get(), 2.2f * sc);
            s.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ncx - 5.4f * sc, ncy + 5.0f * sc), 2.5f * sc, 2.0f * sc),
                              s.brush.Get());
            s.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ncx + 3.1f * sc, ncy + 3.5f * sc), 2.5f * sc, 2.0f * sc),
                              s.brush.Get());
        }

        // Track title & artist / player app subtitle.
        const float mTextL = artRc.right + 10.0f * sc;
        const float mTextR = s.mediaPrevBtn.left - 8.0f * sc;
        const std::wstring mTitle = !s.mediaStatus.title.empty()
            ? s.mediaStatus.title
            : (s.english ? L"Media Playback" : L"媒体播放");
        std::wstring mSub;
        if (!s.mediaStatus.artist.empty())
        {
            mSub = s.mediaStatus.artist;
        }
        else if (s.mediaStatus.playing)
        {
            mSub = !s.mediaStatus.appName.empty() ? s.mediaStatus.appName
                                                  : (s.english ? L"Playing" : L"正在播放");
        }
        else if (s.mediaStatus.hasSession)
        {
            mSub = s.english ? L"Paused" : L"已暂停";
        }
        else
        {
            mSub = s.english ? L"Ready to control" : L"支持切歌与播放暂停";
        }
        if (s.titleFmt)
        {
            s.brush->SetColor(D2D1::ColorF(0.95f, 0.96f, 0.99f, 0.95f));
            s.rt->DrawTextW(mTitle.c_str(), static_cast<UINT32>(mTitle.size()),
                            s.titleFmt.Get(),
                            D2D1::RectF(mTextL, s.mediaCardRect.top + 9.0f * sc,
                                        mTextR, s.mediaCardRect.top + 29.0f * sc),
                            s.brush.Get());
        }
        if (s.smallFmt)
        {
            s.brush->SetColor(D2D1::ColorF(0.76f, 0.80f, 0.86f, 0.76f));
            s.rt->DrawTextW(mSub.c_str(), static_cast<UINT32>(mSub.size()),
                            s.smallFmt.Get(),
                            D2D1::RectF(mTextL, s.mediaCardRect.top + 29.0f * sc,
                                        mTextR, s.mediaCardRect.bottom - 8.0f * sc),
                            s.brush.Get());
        }

        // Prev / Play-Pause / Next buttons.
        auto drawMediaBtn = [&](const D2D1_RECT_F& rc, bool hovered, int kind)
        {
            const float cx = (rc.left + rc.right) * 0.5f;
            const float cy = (rc.top + rc.bottom) * 0.5f;
            if (hovered)
            {
                s.brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f));
                s.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy),
                                                (rc.right - rc.left) * 0.5f,
                                                (rc.bottom - rc.top) * 0.5f),
                                  s.brush.Get());
            }
            s.brush->SetColor(D2D1::ColorF(0.95f, 0.96f, 1.0f, hovered ? 1.0f : 0.86f));
            if (kind == 0) // Prev: |<
            {
                s.rt->DrawLine(D2D1::Point2F(cx - 4.8f * sc, cy - 4.5f * sc),
                               D2D1::Point2F(cx - 4.8f * sc, cy + 4.5f * sc), s.brush.Get(), 1.7f * sc);
                s.rt->DrawLine(D2D1::Point2F(cx + 4.5f * sc, cy - 4.5f * sc),
                               D2D1::Point2F(cx - 2.6f * sc, cy), s.brush.Get(), 1.8f * sc);
                s.rt->DrawLine(D2D1::Point2F(cx - 2.6f * sc, cy),
                               D2D1::Point2F(cx + 4.5f * sc, cy + 4.5f * sc), s.brush.Get(), 1.8f * sc);
                s.rt->DrawLine(D2D1::Point2F(cx + 4.5f * sc, cy - 4.5f * sc),
                               D2D1::Point2F(cx + 4.5f * sc, cy + 4.5f * sc), s.brush.Get(), 1.6f * sc);
            }
            else if (kind == 1) // Play/Pause
            {
                if (s.mediaStatus.playing)
                {
                    s.rt->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(cx - 4.2f * sc, cy - 5.2f * sc,
                                                      cx - 1.2f * sc, cy + 5.2f * sc), 1.0f, 1.0f),
                        s.brush.Get());
                    s.rt->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(cx + 1.2f * sc, cy - 5.2f * sc,
                                                      cx + 4.2f * sc, cy + 5.2f * sc), 1.0f, 1.0f),
                        s.brush.Get());
                }
                else
                {
                    ComPtr<ID2D1PathGeometry> tri;
                    if (SUCCEEDED(s.d2d->CreatePathGeometry(tri.AddressOf())) && tri)
                    {
                        ComPtr<ID2D1GeometrySink> sink;
                        if (SUCCEEDED(tri->Open(sink.AddressOf())) && sink)
                        {
                            sink->BeginFigure(D2D1::Point2F(cx - 3.6f * sc, cy - 5.6f * sc),
                                              D2D1_FIGURE_BEGIN_FILLED);
                            sink->AddLine(D2D1::Point2F(cx + 5.4f * sc, cy));
                            sink->AddLine(D2D1::Point2F(cx - 3.6f * sc, cy + 5.6f * sc));
                            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                            sink->Close();
                            s.rt->FillGeometry(tri.Get(), s.brush.Get());
                        }
                    }
                }
            }
            else // Next: >|
            {
                s.rt->DrawLine(D2D1::Point2F(cx + 4.8f * sc, cy - 4.5f * sc),
                               D2D1::Point2F(cx + 4.8f * sc, cy + 4.5f * sc), s.brush.Get(), 1.7f * sc);
                s.rt->DrawLine(D2D1::Point2F(cx - 4.5f * sc, cy - 4.5f * sc),
                               D2D1::Point2F(cx + 2.6f * sc, cy), s.brush.Get(), 1.8f * sc);
                s.rt->DrawLine(D2D1::Point2F(cx + 2.6f * sc, cy),
                               D2D1::Point2F(cx - 4.5f * sc, cy + 4.5f * sc), s.brush.Get(), 1.8f * sc);
                s.rt->DrawLine(D2D1::Point2F(cx - 4.5f * sc, cy - 4.5f * sc),
                               D2D1::Point2F(cx - 4.5f * sc, cy + 4.5f * sc), s.brush.Get(), 1.6f * sc);
            }
        };
        drawMediaBtn(s.mediaPrevBtn, s.hoveredAction == 4, 0);
        drawMediaBtn(s.mediaPlayBtn, s.hoveredAction == 5, 1);
        drawMediaBtn(s.mediaNextBtn, s.hoveredAction == 6, 2);
    }

    // Footer tooltip strip.
    const float footerTop = s.bodyRect.bottom - pad * 0.5f - 22.0f * sc;
    const float fDivY = std::floor(footerTop - 2.0f * sc) + 0.5f;
    s.brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f));
    s.rt->DrawLine(D2D1::Point2F(s.bodyRect.left + pad, fDivY),
                   D2D1::Point2F(s.bodyRect.right - pad, fDivY), s.brush.Get(), 1.0f);

    if (s.smallFmt)
    {
        std::wstring footerText;
        if (!s.statusNotice.empty())
        {
            footerText = s.statusNotice;
        }
        else if (s.hoveredCell >= 0 && static_cast<size_t>(s.hoveredCell) < s.entries.size())
        {
            const auto& e = s.entries[static_cast<size_t>(s.hoveredCell)];
            footerText = !e.tooltip.empty() ? e.tooltip : e.processName;
            for (wchar_t& ch : footerText)
            {
                if (ch == L'\r' || ch == L'\n') ch = L' ';
            }
        }
        else
        {
            footerText = s.english
                ? L"Click / Double-click to open · Right-click for menu"
                : L"单击/双击打开应用 · 右键弹出原生菜单";
        }
        s.brush->SetColor(!s.statusNotice.empty()
            ? D2D1::ColorF(1.0f, 0.72f, 0.36f, 0.95f)
            : D2D1::ColorF(0.82f, 0.85f, 0.90f, s.hoveredCell >= 0 ? 0.95f : 0.62f));
        s.rt->DrawTextW(
            footerText.c_str(), static_cast<UINT32>(footerText.size()),
            s.smallFmt.Get(),
            D2D1::RectF(s.bodyRect.left + pad, footerTop,
                        s.bodyRect.right - pad, s.bodyRect.bottom - pad * 0.35f),
            s.brush.Get());
    }

    // Crisp outer hairline stroke around the entire bubble + pointer arrow.
    if (bubbleGeo)
    {
        s.brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.17f));
        s.rt->DrawGeometry(bubbleGeo.Get(), s.brush.Get(), 1.0f);
    }

    if (s.rt->EndDraw() == D2DERR_RECREATE_TARGET)
    {
        s.rt.Reset();
        s.brush.Reset();
        s.bitmaps.clear();
        return;
    }

    POINT srcPt{0, 0};
    SIZE winSz{s.width, s.height};
    BLENDFUNCTION blend{};
    blend.BlendOp = AC_SRC_OVER;
    blend.SourceConstantAlpha = s.openAlpha;
    blend.AlphaFormat = AC_SRC_ALPHA;
    HDC screen = GetDC(nullptr);
    UpdateLayeredWindow(s.hwnd, screen, &s.winPos, &winSz, s.memDc, &srcPt, 0, &blend, ULW_ALPHA);
    ReleaseDC(nullptr, screen);
}

bool PtInRectF(const D2D1_RECT_F& rc, float x, float y)
{
    return x >= rc.left && x <= rc.right && y >= rc.top && y <= rc.bottom;
}

LRESULT CALLBACK TrayPopupWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    auto* s = reinterpret_cast<TrayPopupState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE)
    {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        s = static_cast<TrayPopupState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(s));
        if (s) s->hwnd = hwnd;
        return TRUE;
    }
    if (!s)
    {
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    switch (msg)
    {
    case WM_PAINT:
    {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd, &ps);
        PaintTrayPopup(*s);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;

    case WM_LBUTTONDOWN:
    {
        const float x = static_cast<float>(GET_X_LPARAM(lParam));
        const float y = static_cast<float>(GET_Y_LPARAM(lParam));
        // Clicking the speaker icon on the left of the volume bar toggles mute on button up;
        // clicking anywhere else along the slider bar drags volume immediately.
        if (PtInRectF(s->volTrackRect, x, y) && !PtInRectF(s->volMuteBtn, x, y))
        {
            s->draggingVolume = true;
            SetCapture(hwnd);
            const float barH = s->volTrackRect.bottom - s->volTrackRect.top;
            const float usable = (std::max)(1.0f, (s->volTrackRect.right - s->volTrackRect.left) - barH);
            s->volumeLevel = std::clamp((x - (s->volTrackRect.left + barH * 0.5f)) / usable, 0.0f, 1.0f);
            s->volumeMuted = false;
            SetSystemVolumeLevel(s->volumeLevel);
            PaintTrayPopup(*s);
            return 0;
        }
        return 0;
    }

    case WM_MOUSEMOVE:
    {
        if (s->draggingVolume)
        {
            const float x = static_cast<float>(GET_X_LPARAM(lParam));
            const float barH = s->volTrackRect.bottom - s->volTrackRect.top;
            const float usable = (std::max)(1.0f, (s->volTrackRect.right - s->volTrackRect.left) - barH);
            s->volumeLevel = std::clamp((x - (s->volTrackRect.left + barH * 0.5f)) / usable, 0.0f, 1.0f);
            s->volumeMuted = false;
            SetSystemVolumeLevel(s->volumeLevel);
            PaintTrayPopup(*s);
            return 0;
        }
        if (!s->trackingMouse)
        {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            s->trackingMouse = true;
        }
        const float x = static_cast<float>(GET_X_LPARAM(lParam));
        const float y = static_cast<float>(GET_Y_LPARAM(lParam));
        int nextAction = -1;
        if (PtInRectF(s->notifyBtn, x, y)) nextAction = 0;
        else if (PtInRectF(s->btCardRect, x, y)) nextAction = 1;
        else if (PtInRectF(s->netCardRect, x, y)) nextAction = 2;
        else if (PtInRectF(s->volMuteBtn, x, y)) nextAction = 3;
        else if (PtInRectF(s->mediaPrevBtn, x, y)) nextAction = 4;
        else if (PtInRectF(s->mediaPlayBtn, x, y)) nextAction = 5;
        else if (PtInRectF(s->mediaNextBtn, x, y)) nextAction = 6;

        int nextCell = -1;
        if (nextAction < 0)
        {
            for (size_t i = 0; i < s->cellRects.size(); ++i)
            {
                if (PtInRectF(s->cellRects[i], x, y))
                {
                    nextCell = static_cast<int>(i);
                    break;
                }
            }
        }
        if (nextAction != s->hoveredAction || nextCell != s->hoveredCell)
        {
            s->hoveredAction = nextAction;
            s->hoveredCell = nextCell;
            PaintTrayPopup(*s);
        }
        return 0;
    }

    case WM_MOUSEWHEEL:
    {
        const short delta = GET_WHEEL_DELTA_WPARAM(wParam);
        const float step = (delta > 0 ? 0.04f : -0.04f);
        s->volumeLevel = std::clamp(s->volumeLevel + step, 0.0f, 1.0f);
        s->volumeMuted = false;
        SetSystemVolumeLevel(s->volumeLevel);
        PaintTrayPopup(*s);
        return 0;
    }

    case WM_MOUSELEAVE:
        s->trackingMouse = false;
        if (s->hoveredAction != -1 || s->hoveredCell != -1)
        {
            s->hoveredAction = -1;
            s->hoveredCell = -1;
            PaintTrayPopup(*s);
        }
        return 0;

    case WM_LBUTTONUP:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONUP:
    {
        if (msg == WM_LBUTTONUP && s->draggingVolume)
        {
            s->draggingVolume = false;
            ReleaseCapture();
            return 0;
        }

        const float x = static_cast<float>(GET_X_LPARAM(lParam));
        const float y = static_cast<float>(GET_Y_LPARAM(lParam));
        POINT screenPt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        ClientToScreen(hwnd, &screenPt);

        // Right-clicking the volume card opens Sound quick actions while keeping popup open.
        if (msg == WM_RBUTTONUP && PtInRectF(s->volPanelRect, x, y))
        {
            QuerySystemVolume(s->volumeLevel, s->volumeMuted);
            HMENU hMenu = CreatePopupMenu();
            AppendMenuW(hMenu, MF_STRING, 1,
                        s->volumeMuted
                            ? (s->english ? L"Unmute" : L"取消静音")
                            : (s->english ? L"Mute" : L"静音"));
            AppendMenuW(hMenu, MF_STRING, 2,
                        s->english ? L"Open Volume Mixer" : L"打开音量合成器");
            AppendMenuW(hMenu, MF_STRING, 3,
                        s->english ? L"Sound Settings…" : L"声音设置…");
            s->suppressDeactivate = true;
            const UINT cmd = TrackPopupMenuEx(
                hMenu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
                screenPt.x, screenPt.y, hwnd, nullptr);
            DestroyMenu(hMenu);
            s->suppressDeactivate = false;
            if (cmd == 1)
            {
                ToggleSystemMute();
                QuerySystemVolume(s->volumeLevel, s->volumeMuted);
                PaintTrayPopup(*s);
            }
            else if (cmd == 2)
            {
                ShellExecuteW(nullptr, L"open", L"sndvol.exe", nullptr, nullptr, SW_SHOWNORMAL);
            }
            else if (cmd == 3)
            {
                ShellExecuteW(nullptr, L"open", L"ms-settings:sound", nullptr, nullptr, SW_SHOWNORMAL);
            }
            return 0;
        }

        if (msg == WM_RBUTTONUP && PtInRectF(s->netCardRect, x, y))
        {
            ShellExecuteW(nullptr, L"open", L"ms-settings:network", nullptr, nullptr, SW_SHOWNORMAL);
            return 0;
        }

        if (msg == WM_LBUTTONUP)
        {
            if (PtInRectF(s->volMuteBtn, x, y))
            {
                ToggleSystemMute();
                QuerySystemVolume(s->volumeLevel, s->volumeMuted);
                PaintTrayPopup(*s);
                return 0;
            }
            if (PtInRectF(s->btCardRect, x, y))
            {
                s->closing = true;
                DestroyWindow(hwnd);
                ShellExecuteW(nullptr, L"open", L"ms-settings:bluetooth", nullptr, nullptr, SW_SHOWNORMAL);
                return 0;
            }
            if (PtInRectF(s->netCardRect, x, y))
            {
                auto cb = s->onQuickSettings;
                s->closing = true;
                DestroyWindow(hwnd);
                if (cb) cb();
                return 0;
            }
            if (PtInRectF(s->notifyBtn, x, y))
            {
                auto cb = s->onNotifications;
                s->closing = true;
                DestroyWindow(hwnd);
                if (cb) cb();
                return 0;
            }
            if (PtInRectF(s->mediaPrevBtn, x, y))
            {
                SendMediaKey(VK_MEDIA_PREV_TRACK);
                SetTimer(hwnd, kTimerRefreshIcons, 250, nullptr);
                return 0;
            }
            if (PtInRectF(s->mediaPlayBtn, x, y))
            {
                SendMediaKey(VK_MEDIA_PLAY_PAUSE);
                s->mediaStatus.playing = !s->mediaStatus.playing;
                PaintTrayPopup(*s);
                // Give players (e.g. NetEase Cloud Music) enough time to update GSMTC.
                SetTimer(hwnd, kTimerRefreshIcons, 550, nullptr);
                return 0;
            }
            if (PtInRectF(s->mediaNextBtn, x, y))
            {
                SendMediaKey(VK_MEDIA_NEXT_TRACK);
                SetTimer(hwnd, kTimerRefreshIcons, 250, nullptr);
                return 0;
            }
        }

        for (size_t i = 0; i < s->cellRects.size(); ++i)
        {
            if (PtInRectF(s->cellRects[i], x, y))
            {
                TrayIconEntry chosen = s->entries[i];
                TrayService* svc = s->service;
                s->statusNotice.clear();

                // Convert cell rect to screen coordinates for Shell_NotifyIconGetRect.
                POINT tl{static_cast<LONG>(std::lround(s->cellRects[i].left)),
                         static_cast<LONG>(std::lround(s->cellRects[i].top))};
                POINT br{static_cast<LONG>(std::lround(s->cellRects[i].right)),
                         static_cast<LONG>(std::lround(s->cellRects[i].bottom))};
                ClientToScreen(hwnd, &tl);
                ClientToScreen(hwnd, &br);
                RECT cellScreenRc{tl.x, tl.y, br.x, br.y};

                if (svc)
                {
                    svc->SetLastClickedIconRect(chosen, cellScreenRc);
                }

                DWORD targetPid = 0;
                if (chosen.hwnd && IsWindow(chosen.hwnd))
                {
                    GetWindowThreadProcessId(chosen.hwnd, &targetPid);
                }

                const TrayClickKind kind = (msg == WM_RBUTTONUP)
                    ? TrayClickKind::RightClick
                    : (msg == WM_LBUTTONDBLCLK ? TrayClickKind::DoubleClick
                                               : TrayClickKind::LeftClick);

                if (kind == TrayClickKind::RightClick)
                {
                    // Keep Control Center open briefly on RightClick so the app's
                    // context menu can anchor cleanly and dismiss us once closed.
                    s->menuTargetPid = targetPid;
                    s->menuOpenedTick = GetTickCount64();
                    SetTimer(hwnd, kTimerMenuWatch, 120, nullptr);
                }

                DWORD err = 0;
                const bool sent = svc ? svc->SendClick(chosen, kind, screenPt, &err) : false;
                if (!sent && err == ERROR_ACCESS_DENIED)
                {
                    s->statusNotice = s->english
                        ? L"Elevated app: Windows blocks click forwarding"
                        : L"该应用以管理员运行，系统限制无法直接转发点击";
                    PaintTrayPopup(*s);
                }
                else if (kind != TrayClickKind::RightClick && sent)
                {
                    // Hide Control Center immediately after waking the app window.
                    s->closing = true;
                    DestroyWindow(hwnd);
                }
                return 0;
            }
        }
        return 0;
    }

    case WM_TIMER:
        if (wParam == kTimerOpenAnim)
        {
            const float t = (std::min)(
                1.0f, static_cast<float>(GetTickCount64() - s->openedTick) / 210.0f);
            const float inv = 1.0f - t;
            const float easeAlpha = 1.0f - inv * inv * inv;
            constexpr float c1 = 1.6f;
            constexpr float c3 = c1 + 1.0f;
            const float easeMove = 1.0f + c3 * (-inv * inv * inv) + c1 * (inv * inv);
            if (t >= 1.0f)
            {
                KillTimer(hwnd, kTimerOpenAnim);
                s->openAlpha = 255;
                s->winPos = s->targetWinPos;
            }
            else
            {
                s->openAlpha = static_cast<BYTE>(std::lround(easeAlpha * 255.0f));
                s->winPos.x = s->targetWinPos.x;
                s->winPos.y = s->targetWinPos.y
                    + static_cast<LONG>(std::lround((1.0f - easeMove) * 16.0f));
            }
            BLENDFUNCTION blend{AC_SRC_OVER, 0, s->openAlpha, AC_SRC_ALPHA};
            UpdateLayeredWindow(hwnd, nullptr, &s->winPos, nullptr, nullptr, nullptr, 0,
                                &blend, ULW_ALPHA);
            return 0;
        }
        if (wParam == kTimerMediaPoll)
        {
            if (s->closing)
            {
                KillTimer(hwnd, kTimerMediaPoll);
                return 0;
            }
            RequestAsyncTrayStatusRefresh(s->asyncToken, false);
            return 0;
        }
        if (wParam == kTimerRefreshIcons)
        {
            KillTimer(hwnd, kTimerRefreshIcons);
            RequestAsyncTrayStatusRefresh(s->asyncToken, true);
            if (s->service)
            {
                s->entries = s->service->VisibleEntries();
                s->bitmaps.clear();
                ResizePopupKeepBottom(*s);
            }
            else
            {
                PaintTrayPopup(*s);
            }
        }
        else if (wParam == kTimerMenuWatch)
        {
            if (s->menuTargetPid == 0 || s->closing)
            {
                KillTimer(hwnd, kTimerMenuWatch);
                return 0;
            }
            // Allow 600ms grace period for the target app to construct its menu.
            if (GetTickCount64() - s->menuOpenedTick < 600)
            {
                return 0;
            }
            HWND fg = GetForegroundWindow();
            if (fg == hwnd)
            {
                s->menuTargetPid = 0;
                KillTimer(hwnd, kTimerMenuWatch);
                return 0;
            }
            // If a standard Win32 popup menu (#32768) is visible, stay open.
            HWND menuWnd = FindWindowW(L"#32768", nullptr);
            if (menuWnd && IsWindowVisible(menuWnd))
            {
                return 0;
            }
            DWORD fgPid = 0;
            if (fg)
            {
                GetWindowThreadProcessId(fg, &fgPid);
            }
            // Stay open while the target tray app itself holds focus (e.g. custom menu).
            if (fgPid != 0 && fgPid == s->menuTargetPid)
            {
                return 0;
            }
            // User clicked away onto an unrelated window: dismiss cleanly.
            KillTimer(hwnd, kTimerMenuWatch);
            s->menuTargetPid = 0;
            s->closing = true;
            DestroyWindow(hwnd);
        }
        return 0;

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE && !s->closing)
        {
            s->closing = true;
            DestroyWindow(hwnd);
            return 0;
        }
        break;

    case WM_ACTIVATE:
        if (LOWORD(wParam) != WA_INACTIVE)
        {
            s->menuTargetPid = 0;
            KillTimer(hwnd, kTimerMenuWatch);
            return 0;
        }
        if (!s->closing && !s->suppressDeactivate && s->menuTargetPid == 0)
        {
            s->closing = true;
            DestroyWindow(hwnd);
            return 0;
        }
        break;

    case kMsgAsyncTrayStatusReady:
    {
        std::unique_ptr<AsyncTrayStatusPayload> payload(
            reinterpret_cast<AsyncTrayStatusPayload*>(lParam));
        if (!payload || s->closing)
        {
            return 0;
        }
        bool changed = false;
        const bool sessionLayoutChanged =
            (payload->media.hasSession != s->mediaStatus.hasSession);
        if (payload->hasBluetooth)
        {
            if (payload->bt.available != s->btStatus.available
                || payload->bt.enabled != s->btStatus.enabled
                || payload->bt.connectedCount != s->btStatus.connectedCount
                || payload->bt.connectedDevice != s->btStatus.connectedDevice)
            {
                s->btStatus = std::move(payload->bt);
                changed = true;
            }
        }
        if (payload->media.playing != s->mediaStatus.playing
            || payload->media.hasSession != s->mediaStatus.hasSession
            || payload->media.title != s->mediaStatus.title
            || payload->media.artist != s->mediaStatus.artist
            || payload->media.appName != s->mediaStatus.appName
            || (payload->media.thumbnail != nullptr) != (s->mediaStatus.thumbnail != nullptr))
        {
            s->mediaStatus = std::move(payload->media);
            s->mediaThumbDirty = true;
            changed = true;
        }
        if (sessionLayoutChanged)
        {
            ResizePopupKeepBottom(*s);
        }
        else if (changed)
        {
            PaintTrayPopup(*s);
        }
        return 0;
    }

    case WM_NCDESTROY:
        if (s->asyncToken)
        {
            s->asyncToken->hwnd.store(nullptr, std::memory_order_release);
        }
        if (s->service)
        {
            s->service->OnPopupDestroyed(hwnd);
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        delete s;
        return 0;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

TrayService* TrayService::activeInstance_ = nullptr;

TrayService::~TrayService()
{
    Shutdown();
}

HWND TrayService::RealExplorerTray()
{
    if (activeInstance_ && activeInstance_->realExplorerTray_
        && IsWindow(activeInstance_->realExplorerTray_))
    {
        return activeInstance_->realExplorerTray_;
    }
    HWND real = FindRealExplorerTray();
    if (activeInstance_ && real)
    {
        activeInstance_->realExplorerTray_ = real;
    }
    return real;
}

UINT_PTR TrayService::AppBarMessage(DWORD dwMessage, PAPPBARDATA pData)
{
    TrayService* self = activeInstance_;
    if (!self || !self->proxyHwnd_ || !IsWindow(self->proxyHwnd_))
    {
        return SHAppBarMessage(dwMessage, pData);
    }

    const bool outermost = (self->appBarBypassDepth_ == 0);
    ++self->appBarBypassDepth_;
    if (outermost)
    {
        if (!self->realExplorerTray_ || !IsWindow(self->realExplorerTray_))
        {
            self->realExplorerTray_ = FindRealExplorerTray();
        }
        // Temporarily demote our Shell_TrayWnd proxy below Explorer's real
        // Shell_TrayWnd so shell32.dll's FindWindowW("Shell_TrayWnd") targets
        // Explorer's process when allocating SHAllocShared memory.
        SetWindowPos(self->proxyHwnd_, HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        SetWindowPos(self->proxyHwnd_, HWND_BOTTOM, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        if (self->realExplorerTray_ && IsWindow(self->realExplorerTray_)
            && FindWindowW(L"Shell_TrayWnd", nullptr) == self->proxyHwnd_)
        {
            SetWindowPos(self->proxyHwnd_, self->realExplorerTray_, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
    }

    const UINT_PTR result = SHAppBarMessage(dwMessage, pData);

    --self->appBarBypassDepth_;
    if (outermost && self->proxyHwnd_ && IsWindow(self->proxyHwnd_))
    {
        SetWindowPos(self->proxyHwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        if (FindWindowW(L"Shell_TrayWnd", nullptr) != self->proxyHwnd_)
        {
            self->EnsureProxyFirst();
        }
    }
    return result;
}

bool TrayService::Initialize(HINSTANCE instance,
                             IWICImagingFactory* wic,
                             IconLoader* icons)
{
    if (proxyHwnd_)
    {
        return true;
    }
    instance_ = instance;
    wic_ = wic;
    icons_ = icons;
    taskbarCreatedMsg_ = RegisterWindowMessageW(L"TaskbarCreated");

    // Save the real Explorer Shell_TrayWnd before creating our proxy so every
    // Shell_NotifyIconW message can be forwarded cleanly.
    realExplorerTray_ = FindRealExplorerTray();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &TrayService::ProxyWndProc;
    wc.hInstance = instance_;
    wc.lpszClassName = L"Shell_TrayWnd";
    RegisterClassExW(&wc);

    proxyHwnd_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
        L"Shell_TrayWnd",
        L"",
        WS_POPUP,
        -32000, -32000, 0, 0,
        nullptr,
        nullptr,
        instance_,
        this);
    if (!proxyHwnd_)
    {
        return false;
    }

    // Make the 0x0 proxy technically visible (alpha=0, click-through) so win32k
    // honors HWND_TOPMOST Z-order placement ahead of Explorer's hidden Shell_TrayWnd.
    SetLayeredWindowAttributes(proxyHwnd_, 0, 0, LWA_ALPHA);
    ShowWindow(proxyHwnd_, SW_SHOWNOACTIVATE);
    activeInstance_ = this;
    EnsureProxyFirst();

    // Keep our proxy ahead of Explorer's Shell_TrayWnd even after Explorer
    // temporarily raises its taskbar (Start / Quick Settings / Notifications).
    SetTimer(proxyHwnd_, 10, 2000, nullptr);

    // Ask already-running tray apps to re-register their NotifyIcons.
    RefreshIcons();
    return true;
}

bool TrayService::EnsureProxyFirst()
{
    if (!proxyHwnd_ || !IsWindow(proxyHwnd_))
    {
        return false;
    }
    if (!realExplorerTray_ || !IsWindow(realExplorerTray_))
    {
        realExplorerTray_ = FindRealExplorerTray();
    }

    const bool explorerValid = realExplorerTray_ && IsWindow(realExplorerTray_);
    const bool explorerHidden = explorerValid && !IsWindowVisible(realExplorerTray_);
    const bool explorerTopmost = explorerValid
        && ((GetWindowLongW(realExplorerTray_, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0);

    if (FindWindowW(L"Shell_TrayWnd", nullptr) == proxyHwnd_
        && (!explorerHidden || !explorerTopmost))
    {
        return true;
    }

    SetWindowPos(proxyHwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);

    // On Windows 10, Explorer's hidden Shell_TrayWnd keeps WS_EX_TOPMOST and
    // repeatedly reclaims Z-order ahead of our proxy whenever any window changes.
    // Demote it with SWP_NOSENDCHANGING (bypassing Explorer's WM_WINDOWPOSCHANGING
    // override) so FindWindowW(L"Shell_TrayWnd", nullptr) stays on proxyHwnd_.
    if (explorerHidden)
    {
        SetWindowPos(realExplorerTray_, HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
        SetWindowPos(realExplorerTray_, HWND_BOTTOM, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
    }
    else if (explorerValid && FindWindowW(L"Shell_TrayWnd", nullptr) != proxyHwnd_)
    {
        SetWindowPos(realExplorerTray_, proxyHwnd_, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
    }

    return FindWindowW(L"Shell_TrayWnd", nullptr) == proxyHwnd_;
}

void TrayService::Shutdown()
{
    if (activeInstance_ == this)
    {
        activeInstance_ = nullptr;
    }
    ClosePopup();
    if (proxyHwnd_)
    {
        KillTimer(proxyHwnd_, 10);
        DestroyWindow(proxyHwnd_);
        proxyHwnd_ = nullptr;
    }
    if (realExplorerTray_ && IsWindow(realExplorerTray_))
    {
        SetWindowPos(realExplorerTray_, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }
    entries_.clear();
}

void TrayService::RefreshIcons()
{
    PruneDeadIcons();
    EnsureProxyFirst();
    if (taskbarCreatedMsg_ != 0)
    {
        PostMessageW(HWND_BROADCAST, taskbarCreatedMsg_, 0, 0);

        // Some apps (notably Electron / Chromium / Qt) host their tray icon
        // callback on an HWND_MESSAGE window, which HWND_BROADCAST skips.
        const DWORD selfPid = GetCurrentProcessId();
        HWND msgWnd = nullptr;
        while ((msgWnd = FindWindowExW(HWND_MESSAGE, msgWnd, nullptr, nullptr)) != nullptr)
        {
            DWORD pid = 0;
            GetWindowThreadProcessId(msgWnd, &pid);
            if (pid != 0 && pid != selfPid)
            {
                PostMessageW(msgWnd, taskbarCreatedMsg_, 0, 0);
            }
        }
    }
}

void TrayService::PruneDeadIcons()
{
    std::erase_if(entries_, [](const TrayIconEntry& e)
    {
        return !e.hwnd || !IsWindow(e.hwnd);
    });
}

std::vector<TrayIconEntry> TrayService::VisibleEntries()
{
    PruneDeadIcons();
    std::vector<TrayIconEntry> out;
    out.reserve(entries_.size());
    for (const TrayIconEntry& e : entries_)
    {
        if (!e.hidden && !IsSystemVolumeEntry(e))
        {
            out.push_back(e);
        }
    }
    return out;
}

bool TrayService::SendClick(const TrayIconEntry& entry,
                            TrayClickKind kind,
                            POINT screenPt,
                            DWORD* outLastError) const
{
    if (outLastError) *outLastError = 0;
    if (!entry.hwnd || !IsWindow(entry.hwnd) || entry.uCallbackMessage == 0)
    {
        return false;
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(entry.hwnd, &pid);
    if (pid != 0)
    {
        AllowSetForegroundWindow(pid);
    }
    SetForegroundWindow(entry.hwnd);

    bool anyOk = false;
    DWORD lastErr = 0;
    auto postEvent = [&](UINT mouseMsg)
    {
        SetLastError(0);
        BOOL ok = FALSE;
        if (entry.uVersion >= NOTIFYICON_VERSION_4)
        {
            const WPARAM wp = MAKEWPARAM(
                static_cast<WORD>(screenPt.x), static_cast<WORD>(screenPt.y));
            const LPARAM lp = MAKELPARAM(
                static_cast<WORD>(mouseMsg), static_cast<WORD>(entry.uID));
            ok = PostMessageW(entry.hwnd, entry.uCallbackMessage, wp, lp);
        }
        else
        {
            ok = PostMessageW(entry.hwnd, entry.uCallbackMessage,
                              static_cast<WPARAM>(entry.uID),
                              static_cast<LPARAM>(mouseMsg));
        }
        if (ok)
        {
            anyOk = true;
        }
        else if (lastErr == 0)
        {
            lastErr = GetLastError();
        }
    };

    postEvent(WM_MOUSEMOVE);
    if (kind == TrayClickKind::RightClick)
    {
        postEvent(WM_RBUTTONDOWN);
        postEvent(WM_RBUTTONUP);
        if (entry.uVersion == 0)
        {
            // Apps that registered NOTIFYICON_VERSION_4 before LightDock started
            // may only re-send NIM_ADD on TaskbarCreated without NIM_SETVERSION.
            // Sending WM_CONTEXTMENU in V4 format passes the click screen coords
            // in wParam (instead of uID=0 -> top-left) while legacy V0 apps
            // already handled WM_RBUTTONUP above.
            const WPARAM wp = MAKEWPARAM(
                static_cast<WORD>(screenPt.x), static_cast<WORD>(screenPt.y));
            const LPARAM lp = MAKELPARAM(
                static_cast<WORD>(WM_CONTEXTMENU), static_cast<WORD>(entry.uID));
            if (PostMessageW(entry.hwnd, entry.uCallbackMessage, wp, lp))
            {
                anyOk = true;
            }
        }
        else
        {
            postEvent(WM_CONTEXTMENU);
        }
    }
    else if (kind == TrayClickKind::DoubleClick)
    {
        postEvent(WM_LBUTTONDBLCLK);
        postEvent(WM_LBUTTONUP);
        if (entry.uVersion >= NOTIFYICON_VERSION_4)
        {
            postEvent(NIN_SELECT);
        }
    }
    else
    {
        // Wake both single-click and classic double-click tray apps on one
        // left-click: sending a single LBUTTONUP plus LBUTTONDBLCLK activates
        // double-click-only apps without double-toggling single-click apps.
        postEvent(WM_LBUTTONDOWN);
        postEvent(WM_LBUTTONUP);
        postEvent(WM_LBUTTONDBLCLK);
        if (entry.uVersion >= NOTIFYICON_VERSION_4)
        {
            postEvent(NIN_SELECT);
        }
    }

    if (outLastError) *outLastError = lastErr;
    return anyOk;
}

void TrayService::SetLastClickedIconRect(const TrayIconEntry& entry, const RECT& screenRect)
{
    EnsureProxyFirst();
    lastRectHwnd_ = entry.hwnd;
    lastRectUid_ = entry.uID;
    lastRectGuid_ = entry.guidItem;
    lastRectHasGuid_ = entry.hasGuid;
    lastRectScreen_ = screenRect;
    lastRectTick_ = GetTickCount64();
}

bool TrayService::TryGetIconScreenRect(HWND ownerHwnd, UINT uID,
                                       const GUID& guid, bool hasGuid,
                                       RECT& outRect) const
{
    if (lastRectTick_ == 0 || GetTickCount64() - lastRectTick_ > 8000)
    {
        return false;
    }
    if (hasGuid && lastRectHasGuid_
        && std::memcmp(&guid, &lastRectGuid_, sizeof(GUID)) == 0)
    {
        outRect = lastRectScreen_;
        return true;
    }
    if (ownerHwnd && ownerHwnd == lastRectHwnd_ && uID == lastRectUid_)
    {
        outRect = lastRectScreen_;
        return true;
    }
    return false;
}

void TrayService::ClosePopup()
{
    HWND h = popupHwnd_;
    popupHwnd_ = nullptr;
    if (h && IsWindow(h))
    {
        DestroyWindow(h);
    }
}

void TrayService::OnPopupDestroyed(HWND hwnd)
{
    if (popupHwnd_ == hwnd)
    {
        popupHwnd_ = nullptr;
    }
}

bool TrayService::IsPopupOpen() const
{
    return popupHwnd_ != nullptr && IsWindow(popupHwnd_);
}

void TrayService::TogglePopup(HWND owner,
                              POINT anchorScreen,
                              const RECT& workArea,
                              bool english,
                              std::function<void()> onQuickSettings,
                              std::function<void()> onNotifications,
                              bool arrowAtBottom)
{
    if (IsPopupOpen())
    {
        ClosePopup();
        return;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = &TrayPopupWndProc;
    wc.hInstance = instance_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kTrayPopupClass;
    RegisterClassExW(&wc);

    auto* state = new TrayPopupState();
    state->service = this;
    state->english = english;
    state->dpi = owner ? static_cast<float>(GetDpiForWindow(owner)) / 96.0f : 1.0f;
    if (state->dpi < 0.75f) state->dpi = 1.0f;
    state->entries = VisibleEntries();
    QuerySystemVolume(state->volumeLevel, state->volumeMuted);
    {
        std::lock_guard<std::mutex> lock(gCachedTrayStatusMutex);
        state->btStatus = gCachedBtStatus;
        state->mediaStatus = gCachedMediaStatus;
    }
    state->mediaThumbDirty = true;
    state->onQuickSettings = std::move(onQuickSettings);
    state->onNotifications = std::move(onNotifications);
    state->anchorScreenX = anchorScreen.x;
    state->arrowAtBottom = arrowAtBottom;
    RebuildPopupLayout(*state);

    const int margin = static_cast<int>(std::lround(8.0f * state->dpi));
    const int shadowPx = static_cast<int>(std::lround(state->shadowPad));
    int x = anchorScreen.x - state->width / 2;
    int y = 0;
    if (state->arrowAtBottom)
    {
        // Place the bottom arrow tip at the exact bubble tip height (anchorScreen.y).
        const int tipLocalY = static_cast<int>(std::lround(state->bodyRect.bottom + state->arrowH));
        y = anchorScreen.y - tipLocalY;
        if (y + shadowPx < workArea.top + margin)
        {
            state->arrowAtBottom = false;
            RebuildPopupLayout(*state);
            const int topTipLocalY = static_cast<int>(std::lround(state->bodyRect.top - state->arrowH));
            y = anchorScreen.y - topTipLocalY;
        }
    }
    else
    {
        // Place the top arrow tip at the exact bubble tip height (anchorScreen.y).
        const int topTipLocalY = static_cast<int>(std::lround(state->bodyRect.top - state->arrowH));
        y = anchorScreen.y - topTipLocalY;
    }
    const int minX = static_cast<int>(workArea.left) + margin - shadowPx;
    const int maxX = (std::max)(minX, static_cast<int>(workArea.right) - state->width - margin + shadowPx);
    x = std::clamp(x, minX, maxX);
    state->winPos = POINT{x, y};
    UpdateArrowCenter(*state);

    HWND popup = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kTrayPopupClass,
        L"",
        WS_POPUP,
        x, y, state->width, state->height,
        owner,
        nullptr,
        instance_,
        state);
    if (!popup)
    {
        delete state;
        return;
    }

    popupHwnd_ = popup;
    state->asyncToken->hwnd.store(popup, std::memory_order_release);
    RequestAsyncTrayStatusRefresh(state->asyncToken, true);
    state->targetWinPos = state->winPos;
    state->openedTick = GetTickCount64();
    state->openAlpha = 0;
    state->winPos.y = state->targetWinPos.y + 16;
    PaintTrayPopup(*state);
    ShowWindow(popup, SW_SHOW);
    SetForegroundWindow(popup);
    SetTimer(popup, kTimerOpenAnim, 16, nullptr);
    SetTimer(popup, kTimerMediaPoll, 1200, nullptr);

    // If Explorer temporarily reclaimed #1 Z-order since last check, reclaim it
    // and trigger a quiet background re-sync so any newly launched apps appear.
    if (proxyHwnd_ && FindWindowW(L"Shell_TrayWnd", nullptr) != proxyHwnd_)
    {
        RefreshIcons();
        SetTimer(popup, kTimerRefreshIcons, 260, nullptr);
    }
}

int TrayService::FindEntryIndex(HWND ownerHwnd, UINT uID,
                                const GUID& guid, bool hasGuid) const
{
    for (size_t i = 0; i < entries_.size(); ++i)
    {
        const TrayIconEntry& e = entries_[i];
        if (hasGuid && e.hasGuid && std::memcmp(&e.guidItem, &guid, sizeof(GUID)) == 0)
        {
            return static_cast<int>(i);
        }
        if (e.hwnd == ownerHwnd && e.uID == uID)
        {
            return static_cast<int>(i);
        }
    }
    return -1;
}

ComPtr<IWICBitmap> TrayService::DecodeHIcon(HICON hIcon, HWND ownerHwnd) const
{
    if (wic_ && hIcon)
    {
        ComPtr<IWICBitmap> raw;
        if (SUCCEEDED(wic_->CreateBitmapFromHICON(hIcon, raw.AddressOf())) && raw)
        {
            ComPtr<IWICFormatConverter> conv;
            if (SUCCEEDED(wic_->CreateFormatConverter(conv.AddressOf()))
                && SUCCEEDED(conv->Initialize(raw.Get(),
                                              GUID_WICPixelFormat32bppPBGRA,
                                              WICBitmapDitherTypeNone,
                                              nullptr, 0.0,
                                              WICBitmapPaletteTypeCustom)))
            {
                ComPtr<IWICBitmap> out;
                if (SUCCEEDED(wic_->CreateBitmapFromSource(
                        conv.Get(), WICBitmapCacheOnLoad, out.AddressOf()))
                    && out)
                {
                    return out;
                }
            }
        }
    }

    if (icons_ && ownerHwnd)
    {
        const std::wstring exePath = ProcessPathForHwnd(ownerHwnd);
        if (!exePath.empty())
        {
            return icons_->Inspect(exePath, 48).icon;
        }
    }
    return {};
}

LRESULT TrayService::HandleCopyData(WPARAM wParam, LPARAM lParam)
{
    const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lParam);
    // Handle Shell_NotifyIconGetRect (dwData == 3) so apps anchor their flyouts/menus
    // directly at the icon cell inside our custom tray popup.
    if (cds && cds->dwData == 3 && cds->lpData
        && cds->cbData >= sizeof(ShellTrayHeader) + sizeof(NotifyIconIdentifierWire))
    {
        const auto* hdr = static_cast<const ShellTrayHeader*>(cds->lpData);
        if (hdr->signature == kShellTraySignature && (hdr->dwMessage == 1 || hdr->dwMessage == 2))
        {
            NotifyIconIdentifierWire idWire{};
            std::memcpy(&idWire,
                        static_cast<const BYTE*>(cds->lpData) + sizeof(ShellTrayHeader),
                        sizeof(idWire));
            HWND ownerHwnd = SignExtendHwnd(idWire.hWnd);
            const bool hasGuid = !IsZeroGuid(idWire.guidItem);
            RECT iconRc{};
            if (TryGetIconScreenRect(ownerHwnd, idWire.uID, idWire.guidItem, hasGuid, iconRc))
            {
                if (hdr->dwMessage == 1)
                {
                    return static_cast<LRESULT>(MAKELONG(iconRc.left, iconRc.top));
                }
                return static_cast<LRESULT>(MAKELONG(iconRc.right, iconRc.bottom));
            }
        }
    }

    if (cds && cds->dwData == 1 && cds->lpData
        && cds->cbData >= sizeof(ShellTrayHeader) + 24)
    {
        const auto* hdr = static_cast<const ShellTrayHeader*>(cds->lpData);
        if (hdr->signature == kShellTraySignature)
        {
            const BYTE* payload = static_cast<const BYTE*>(cds->lpData) + sizeof(ShellTrayHeader);
            const size_t payloadBytes = cds->cbData - sizeof(ShellTrayHeader);

            DWORD cbSize = 0;
            std::memcpy(&cbSize, payload, sizeof(cbSize));

            HWND ownerHwnd = nullptr;
            UINT uID = 0;
            UINT uFlags = 0;
            UINT uCallbackMessage = 0;
            HICON hIcon = nullptr;
            DWORD dwState = 0;
            DWORD dwStateMask = 0;
            UINT uVersion = 0;
            GUID guidItem{};
            std::wstring tip;

            const bool isWide = cbSize >= 528;
            if (isWide && payloadBytes >= 24)
            {
                NotifyIconDataWireW wire{};
                std::memcpy(&wire, payload, (std::min)(payloadBytes, sizeof(wire)));
                ownerHwnd = SignExtendHwnd(wire.hWnd);
                uID = wire.uID;
                uFlags = wire.uFlags;
                uCallbackMessage = wire.uCallbackMessage;
                hIcon = SignExtendHicon(wire.hIcon);
                dwState = wire.dwState;
                dwStateMask = wire.dwStateMask;
                uVersion = wire.uTimeoutOrVersion;
                guidItem = wire.guidItem;
                if (uFlags & NIF_TIP)
                {
                    tip = ReadWideZ(wire.szTip, ARRAYSIZE(wire.szTip));
                }
            }
            else if (!isWide && payloadBytes >= 24)
            {
                NotifyIconDataWireA wire{};
                std::memcpy(&wire, payload, (std::min)(payloadBytes, sizeof(wire)));
                ownerHwnd = SignExtendHwnd(wire.hWnd);
                uID = wire.uID;
                uFlags = wire.uFlags;
                uCallbackMessage = wire.uCallbackMessage;
                hIcon = SignExtendHicon(wire.hIcon);
                dwState = wire.dwState;
                dwStateMask = wire.dwStateMask;
                uVersion = wire.uTimeoutOrVersion;
                guidItem = wire.guidItem;
                if (uFlags & NIF_TIP)
                {
                    tip = ReadAnsiZ(wire.szTip, ARRAYSIZE(wire.szTip));
                }
            }

            DWORD ownerPid = 0;
            if (ownerHwnd && IsWindow(ownerHwnd))
            {
                GetWindowThreadProcessId(ownerHwnd, &ownerPid);
            }

            // Ignore LightDock's own tray icon so we never show ourselves in the popup.
            if (ownerHwnd && ownerPid != GetCurrentProcessId())
            {
                const bool hasGuid = ((uFlags & NIF_GUID) != 0) && !IsZeroGuid(guidItem);
                const int idx = FindEntryIndex(ownerHwnd, uID, guidItem, hasGuid);

                if (hdr->dwMessage == NIM_DELETE)
                {
                    if (idx >= 0)
                    {
                        entries_.erase(entries_.begin() + idx);
                    }
                }
                else if (hdr->dwMessage == NIM_ADD || hdr->dwMessage == NIM_MODIFY)
                {
                    TrayIconEntry* target = nullptr;
                    if (idx >= 0)
                    {
                        target = &entries_[static_cast<size_t>(idx)];
                    }
                    else
                    {
                        TrayIconEntry fresh;
                        fresh.hwnd = ownerHwnd;
                        fresh.uID = uID;
                        fresh.guidItem = guidItem;
                        fresh.hasGuid = hasGuid;
                        const std::wstring exePath = ProcessPathForHwnd(ownerHwnd);
                        if (!exePath.empty())
                        {
                            fresh.processName = GetFileStem(exePath);
                        }
                        entries_.push_back(std::move(fresh));
                        target = &entries_.back();
                    }

                    target->hwnd = ownerHwnd;
                    target->uID = uID;
                    if (hasGuid)
                    {
                        target->guidItem = guidItem;
                        target->hasGuid = true;
                        if (target->uVersion == 0)
                        {
                            // NIF_GUID icons (e.g. Windows stobject.dll Safely Remove Hardware)
                            // use NOTIFYICON_VERSION_4; preserve that even if TaskbarCreated
                            // only re-sends NIM_ADD without NIM_SETVERSION.
                            target->uVersion = NOTIFYICON_VERSION_4;
                        }
                    }
                    if (target->uVersion == 0 && uVersion == NOTIFYICON_VERSION_4)
                    {
                        target->uVersion = NOTIFYICON_VERSION_4;
                    }
                    if (uFlags & NIF_MESSAGE)
                    {
                        target->uCallbackMessage = uCallbackMessage;
                    }
                    if (uFlags & NIF_TIP)
                    {
                        target->tooltip = tip;
                    }
                    if (uFlags & NIF_STATE)
                    {
                        if (dwStateMask & NIS_HIDDEN)
                        {
                            target->hidden = (dwState & NIS_HIDDEN) != 0;
                        }
                    }
                    if ((uFlags & NIF_ICON) || !target->icon)
                    {
                        if (ComPtr<IWICBitmap> decoded = DecodeHIcon(hIcon, ownerHwnd))
                        {
                            target->icon = std::move(decoded);
                        }
                    }
                }
                else if (hdr->dwMessage == NIM_SETVERSION)
                {
                    if (idx >= 0)
                    {
                        entries_[static_cast<size_t>(idx)].uVersion = uVersion;
                    }
                }
            }
        }
    }

    // Forward to the real Explorer Shell_TrayWnd so native taskbar stays in sync.
    if (realExplorerTray_ && IsWindow(realExplorerTray_))
    {
        DWORD_PTR fwdResult = 0;
        if (SendMessageTimeoutW(realExplorerTray_, WM_COPYDATA, wParam, lParam,
                                SMTO_ABORTIFHUNG | SMTO_NORMAL, 150, &fwdResult))
        {
            return static_cast<LRESULT>(fwdResult);
        }
    }
    return TRUE;
}

LRESULT TrayService::HandleProxyMessage(UINT message, WPARAM wParam, LPARAM lParam)
{
    if (message == WM_COPYDATA)
    {
        return HandleCopyData(wParam, lParam);
    }
    if (message == WM_TIMER && wParam == 10 && proxyHwnd_)
    {
        if (appBarBypassDepth_ == 0
            && FindWindowW(L"Shell_TrayWnd", nullptr) != proxyHwnd_)
        {
            if (EnsureProxyFirst())
            {
                const ULONGLONG now = GetTickCount64();
                if (now - lastReclaimRefreshTick_ >= 10000)
                {
                    lastReclaimRefreshTick_ = now;
                    RefreshIcons();
                }
            }
        }
        return 0;
    }
    return DefWindowProcW(proxyHwnd_, message, wParam, lParam);
}

LRESULT CALLBACK TrayService::ProxyWndProc(HWND hwnd, UINT message,
                                           WPARAM wParam, LPARAM lParam)
{
    auto* self = reinterpret_cast<TrayService*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE)
    {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<TrayService*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self) self->proxyHwnd_ = hwnd;
        return TRUE;
    }
    if (self)
    {
        return self->HandleProxyMessage(message, wParam, lParam);
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

} // namespace ld
