// DualRecorderLite — 原生 Win32 + Media Foundation 双路录像器
// 一次录制同时输出 screen_*.mp4 与 camera_*.mp4，零第三方依赖。
// 编译: g++ -std=c++17 -O2 -municode -mwindows dualrec_lite.cpp -o DualRecorderLite.exe \
//          -lmfplat -lmfreadwrite -lmfuuid -lole32 -loleaut32 -lgdi32 -lshlwapi -static-libgcc -static-libstdc++
#define WINVER 0x0A00
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <shlobj.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <crtdbg.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

template <class T>
struct Ptr {
    T* p = nullptr;
    Ptr() = default;
    ~Ptr() { if (p) p->Release(); }
    Ptr(const Ptr&) = delete;
    Ptr& operator=(const Ptr&) = delete;
    T** operator&() { return &p; }
    T* operator->() const { return p; }
    operator T*() const { return p; }
    explicit operator bool() const { return p != nullptr; }
    void reset(T* q = nullptr) { if (p) p->Release(); p = q; }
};

static UINT even_u(UINT v) { return v < 2 ? 2 : (v & ~1u); }

static std::wstring timestamp() {
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t buf[64];
    swprintf(buf, 64, L"%04d%02d%02d_%02d%02d%02d",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

static std::wstring dir_of(const wchar_t* path) {
    std::wstring s(path ? path : L"");
    size_t p = s.find_last_of(L"/\\");
    if (p != std::wstring::npos) {
        if (p == 2 && s[1] == L':') return s.substr(0, 3);
        return s.substr(0, p);
    }
    if (s.size() >= 2 && s[1] == L':') return s.substr(0, 2) + L"\\";
    return L".";
}

// ---------------------------- MP4 编码输出 (Media Foundation SinkWriter) ----------------------------
class Mp4Writer {
    Ptr<IMFSinkWriter> writer;
    DWORD stream = 0;
    UINT w = 0, h = 0, fps = 0;
    LONGLONG frame = 0;
public:
    bool open(const std::wstring& path, UINT width, UINT height, UINT framerate, UINT32 bitrate) {
        w = even_u(width); h = even_u(height); fps = framerate; frame = 0;
        Ptr<IMFAttributes> attrs;
        if (FAILED(MFCreateAttributes(&attrs, 1))) return false;
        attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        HRESULT hr = MFCreateSinkWriterFromURL(path.c_str(), nullptr, attrs, &writer);
        if (FAILED(hr)) return false;

        Ptr<IMFMediaType> out;
        MFCreateMediaType(&out);
        out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        out->SetUINT32(MF_MT_AVG_BITRATE, bitrate);
        out->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(out, MF_MT_FRAME_SIZE, w, h);
        MFSetAttributeRatio(out, MF_MT_FRAME_RATE, fps, 1);
        MFSetAttributeRatio(out, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        if (FAILED(writer->AddStream(out, &stream))) return false;

        Ptr<IMFMediaType> in;
        MFCreateMediaType(&in);
        in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        in->SetUINT32(MF_MT_DEFAULT_STRIDE, w * 4);
        MFSetAttributeSize(in, MF_MT_FRAME_SIZE, w, h);
        MFSetAttributeRatio(in, MF_MT_FRAME_RATE, fps, 1);
        MFSetAttributeRatio(in, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        if (FAILED(writer->SetInputMediaType(stream, in, nullptr))) return false;
        return SUCCEEDED(writer->BeginWriting());
    }

    bool write(const std::vector<BYTE>& bgra) {
        const DWORD len = w * h * 4;
        if (bgra.size() < len) return false;
        Ptr<IMFMediaBuffer> buf;
        if (FAILED(MFCreateMemoryBuffer(len, &buf))) return false;
        BYTE* dst = nullptr;
        if (FAILED(buf->Lock(&dst, nullptr, nullptr))) return false;
        memcpy(dst, bgra.data(), len);
        buf->Unlock();
        buf->SetCurrentLength(len);

        Ptr<IMFSample> sample;
        if (FAILED(MFCreateSample(&sample))) return false;
        sample->AddBuffer(buf);
        const LONGLONG dur = 10000000LL / fps;
        sample->SetSampleTime(frame * dur);
        sample->SetSampleDuration(dur);
        HRESULT hr = writer->WriteSample(stream, sample);
        if (FAILED(hr)) return false;
        ++frame;
        return true;
    }

    void finish() {
        if (writer) { writer->Finalize(); writer.reset(); }
    }
};

// ---------------------------- 摄像头枚举与采集 (Media Foundation SourceReader) ----------------------------
struct DevInfo {
    std::wstring name;
    std::wstring link;
    IMFActivate* act = nullptr; // 由 DeviceList 持有引用
};

struct DeviceList {
    std::vector<DevInfo> devs;
    DeviceList() {
        Ptr<IMFAttributes> attrs;
        MFCreateAttributes(&attrs, 1);
        attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
        IMFActivate** pp = nullptr; UINT32 count = 0;
        if (SUCCEEDED(MFEnumDeviceSources(attrs, &pp, &count))) {
            for (UINT32 i = 0; i < count; ++i) {
                DevInfo d; d.act = pp[i]; // 转移所有权
                wchar_t* name = nullptr; UINT32 len = 0;
                if (SUCCEEDED(pp[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &len))) {
                    d.name = name; CoTaskMemFree(name);
                }
                wchar_t* link = nullptr;
                if (SUCCEEDED(pp[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &link, &len))) {
                    d.link = link; CoTaskMemFree(link);
                }
                if (!d.name.empty()) devs.push_back(d);
                else pp[i]->Release();
            }
            CoTaskMemFree(pp);
        }
    }
    ~DeviceList() { for (auto& d : devs) if (d.act) d.act->Release(); }
};

static void scale_bgra(const BYTE* src, UINT sw, UINT sh, BYTE* dst, UINT dw, UINT dh) {
    for (UINT y = 0; y < dh; ++y) {
        UINT sy = (UINT)((uint64_t)y * sh / dh);
        const BYTE* srow = src + (size_t)sy * sw * 4;
        BYTE* drow = dst + (size_t)y * dw * 4;
        for (UINT x = 0; x < dw; ++x) {
            UINT sx = (UINT)((uint64_t)x * sw / dw);
            memcpy(drow + (size_t)x * 4, srow + (size_t)sx * 4, 4);
        }
    }
}

class CameraCapture {
    Ptr<IMFSourceReader> reader;
    std::thread th;
    std::atomic<bool> stop{false};
    std::mutex mtx;
    std::vector<BYTE> latest;
    std::wstring error;
    UINT sw = 0, sh = 0;
    UINT dw = 0, dh = 0;
    bool mirror = true;

    void loop() {
        while (!stop.load()) {
            DWORD idx = 0, flags = 0;
            LONGLONG ts = 0;
            Ptr<IMFSample> sample;
            HRESULT hr = reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0,
                                            &idx, &flags, &ts, &sample);
            if (FAILED(hr)) { set_error(L"摄像头读取失败"); break; }
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) { set_error(L"摄像头流已结束"); break; }
            if (!sample) continue;
            Ptr<IMFMediaBuffer> buf;
            if (FAILED(sample->ConvertToContiguousBuffer(&buf))) continue;
            BYTE* data = nullptr; DWORD maxLen = 0, curLen = 0;
            if (FAILED(buf->Lock(&data, &maxLen, &curLen))) continue;
            std::vector<BYTE> frame((size_t)sw * sh * 4);
            if (curLen >= frame.size()) {
                memcpy(frame.data(), data, frame.size());
            }
            buf->Unlock();
            if (curLen < frame.size()) continue;

            if (mirror) {
                for (UINT y = 0; y < sh; ++y) {
                    BYTE* row = frame.data() + (size_t)y * sw * 4;
                    for (UINT x = 0; x < sw / 2; ++x) {
                        BYTE* a = row + (size_t)x * 4;
                        BYTE* b = row + (size_t)(sw - 1 - x) * 4;
                        std::swap(a[0], b[0]); std::swap(a[1], b[1]);
                        std::swap(a[2], b[2]); std::swap(a[3], b[3]);
                    }
                }
            }
            std::vector<BYTE> out((size_t)dw * dh * 4);
            if (sw == dw && sh == dh) out.swap(frame);
            else scale_bgra(frame.data(), sw, sh, out.data(), dw, dh);
            {
                std::lock_guard<std::mutex> g(mtx);
                latest.swap(out);
            }
        }
    }

    void set_error(const std::wstring& e) {
        std::lock_guard<std::mutex> g(mtx);
        error = e;
    }
public:
    ~CameraCapture() { stop.store(true); if (th.joinable()) th.join(); }

    bool open(IMFActivate* act, UINT reqW, UINT reqH, UINT fps, bool mir) {
        mirror = mir;
        Ptr<IMFMediaSource> src;
        HRESULT hr = act->ActivateObject(IID_PPV_ARGS(&src));
        if (FAILED(hr)) { error = L"无法启动摄像头设备（可能被其他程序独占）"; return false; }

        Ptr<IMFAttributes> ra;
        MFCreateAttributes(&ra, 1);
        ra->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
        hr = MFCreateSourceReaderFromMediaSource(src, ra, &reader);
        if (FAILED(hr)) { error = L"无法创建摄像头读取器（设备可能被占用）"; return false; }

        Ptr<IMFMediaType> native;
        if (FAILED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &native))) {
            error = L"无法获取摄像头原生格式"; return false;
        }
        UINT32 nw = 0, nh = 0;
        MFGetAttributeSize(native, MF_MT_FRAME_SIZE, &nw, &nh);
        if (nw == 0 || nh == 0) { nw = 640; nh = 480; }
        sw = even_u(nw); sh = even_u(nh);

        Ptr<IMFMediaType> rgb;
        MFCreateMediaType(&rgb);
        rgb->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        rgb->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        rgb->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        rgb->SetUINT32(MF_MT_DEFAULT_STRIDE, sw * 4);
        MFSetAttributeSize(rgb, MF_MT_FRAME_SIZE, sw, sh);
        MFSetAttributeRatio(rgb, MF_MT_FRAME_RATE, fps, 1);
        MFSetAttributeRatio(rgb, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, rgb);
        if (FAILED(hr)) { error = L"摄像头不支持 RGB32 输出，或被占用"; return false; }

        Ptr<IMFMediaType> actual;
        reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &actual);
        MFGetAttributeSize(actual, MF_MT_FRAME_SIZE, &sw, &sh);
        sw = even_u(sw); sh = even_u(sh);
        dw = reqW ? even_u(reqW) : sw;
        dh = reqH ? even_u(reqH) : sh;

        stop.store(false);
        th = std::thread(&CameraCapture::loop, this);
        return true;
    }

    bool wait_first_frame(UINT ms) {
        auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < until) {
            {
                std::lock_guard<std::mutex> g(mtx);
                if (!latest.empty()) return true;
                if (!error.empty()) return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        set_error(L"摄像头无画面（超时，可能被其他程序独占）");
        return false;
    }

    bool take(std::vector<BYTE>& out, std::wstring& err) {
        std::lock_guard<std::mutex> g(mtx);
        if (!latest.empty()) { out = latest; err.clear(); return true; }
        err = error;
        return false;
    }
    std::wstring last_error() const {
        std::lock_guard<std::mutex> g(const_cast<std::mutex&>(mtx));
        return error;
    }
    UINT out_w() const { return dw; }
    UINT out_h() const { return dh; }
};

// ---------------------------- GDI 抓屏 (顶向下 DIB, BGRA) ----------------------------
class ScreenCapture {
    HDC hdcMem = nullptr;
    HBITMAP hbmp = nullptr;
    HGDIOBJ oldObj = nullptr;
    void* bits = nullptr;
    UINT w = 0, h = 0;
public:
    ~ScreenCapture() { close(); }
    bool open(UINT width, UINT height) {
        close();
        w = even_u(width); h = even_u(height);
        HDC screen = GetDC(nullptr);
        hdcMem = CreateCompatibleDC(screen);
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = (LONG)w;
        bmi.bmiHeader.biHeight = -(LONG)h; // 顶向下
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        hbmp = CreateDIBSection(hdcMem, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        oldObj = hbmp ? SelectObject(hdcMem, hbmp) : nullptr;
        ReleaseDC(nullptr, screen);
        return hbmp != nullptr && bits != nullptr;
    }
    void close() {
        if (hdcMem && oldObj) SelectObject(hdcMem, oldObj);
        if (hbmp) DeleteObject(hbmp);
        if (hdcMem) DeleteDC(hdcMem);
        hdcMem = nullptr; hbmp = nullptr; oldObj = nullptr; bits = nullptr;
    }
    bool grab(int x, int y, std::vector<BYTE>& out) {
        HDC screen = GetDC(nullptr);
        BOOL ok = BitBlt(hdcMem, 0, 0, w, h, screen, x, y, SRCCOPY);
        ReleaseDC(nullptr, screen);
        if (!ok) return false;
        out.assign((BYTE*)bits, (BYTE*)bits + (size_t)w * h * 4);
        return true;
    }
};

// ---------------------------- 录制配置与状态 ----------------------------
struct Config {
    std::wstring outDir = L"D:\\录屏";
    int x = 0, y = 0, w = 1920, h = 1080;
    UINT fps = 30;
    int camIndex = 0;
    UINT camW = 0, camH = 0; // 0 = 设备原生
    bool mirror = true;
};

static std::atomic<bool> g_recording{false};
static std::atomic<bool> g_stop{false};
static std::wstring g_status;
static std::wstring g_lastError;
static DeviceList* g_devices = nullptr;
static HWND g_hwnd = nullptr;
static const UINT WM_APP_STATUS = WM_APP + 1;

static void notify(const std::wstring& msg) {
    g_status = msg;
    if (g_hwnd) {
        wchar_t* copy = new wchar_t[msg.size() + 1];
        wcscpy(copy, msg.c_str());
        PostMessageW(g_hwnd, WM_APP_STATUS, 0, (LPARAM)copy);
    }
}

static void record_thread(Config cfg) {
    g_stop.store(false);
    g_lastError.clear();
    std::wstring ts = timestamp();
    std::wstring screenPath = cfg.outDir + L"\\screen_" + ts + L".mp4";
    std::wstring cameraPath = cfg.outDir + L"\\camera_" + ts + L".mp4";
    CreateDirectoryW(cfg.outDir.c_str(), nullptr);

    CameraCapture cam;
    if (!g_devices || cfg.camIndex < 0 || (size_t)cfg.camIndex >= g_devices->devs.size()) {
        g_lastError = L"未选择有效摄像头设备";
        notify(L"录制失败：" + g_lastError);
        g_recording.store(false);
        return;
    }
    if (!cam.open(g_devices->devs[cfg.camIndex].act, cfg.camW, cfg.camH, cfg.fps, cfg.mirror)) {
        std::wstring e = cam.last_error();
        g_lastError = e.empty() ? L"摄像头打开失败" : e;
        notify(L"录制失败：" + g_lastError);
        g_recording.store(false);
        return;
    }
    if (!cam.wait_first_frame(4000)) {
        std::wstring e = cam.last_error();
        g_lastError = e.empty() ? L"摄像头无画面" : e;
        notify(L"录制失败：" + g_lastError);
        g_recording.store(false);
        return;
    }

    UINT cw = cam.out_w(), ch = cam.out_h();
    UINT sw = even_u(cfg.w), sh = even_u(cfg.h);
    notify(L"录制中… 屏幕 " + std::to_wstring(sw) + L"x" + std::to_wstring(sh) +
           L" + 摄像头 " + std::to_wstring(cw) + L"x" + std::to_wstring(ch));

    Mp4Writer screenWriter, cameraWriter;
    if (!screenWriter.open(screenPath, sw, sh, cfg.fps, 4500000) ||
        !cameraWriter.open(cameraPath, cw, ch, cfg.fps, 1800000)) {
        g_lastError = L"MP4 编码器初始化失败";
        screenWriter.finish(); cameraWriter.finish();
        notify(L"录制失败：" + g_lastError);
        g_recording.store(false);
        return;
    }
    ScreenCapture sc;
    if (!sc.open(sw, sh)) {
        g_lastError = L"屏幕捕获初始化失败";
        screenWriter.finish(); cameraWriter.finish();
        notify(L"录制失败：" + g_lastError);
        g_recording.store(false);
        return;
    }

    std::vector<BYTE> sframe, cframe, blank((size_t)cw * ch * 4, 0);
    std::wstring camErr;
    auto start = std::chrono::steady_clock::now();
    UINT64 idx = 0;
    while (!g_stop.load()) {
        auto target = start + std::chrono::microseconds((int64_t)(idx * 1000000ULL / cfg.fps));
        if (!sc.grab(cfg.x, cfg.y, sframe)) { g_lastError = L"屏幕抓帧失败"; break; }
        if (!cam.take(cframe, camErr)) cframe = blank;
        if (!screenWriter.write(sframe) || !cameraWriter.write(cframe)) {
            g_lastError = L"MP4 写入失败（请检查磁盘空间）"; break;
        }
        ++idx;
        std::this_thread::sleep_until(target);
    }
    sc.close();
    screenWriter.finish();
    cameraWriter.finish();
    auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - start).count();

    if (!g_lastError.empty()) {
        notify(L"录制失败：" + g_lastError);
    } else {
        notify(L"已保存 " + std::to_wstring(idx) + L" 帧 / " + std::to_wstring(elapsed) +
               L" 秒：\n" + screenPath + L"\n" + cameraPath);
    }
    g_recording.store(false);
}

// ---------------------------- Win32 GUI ----------------------------
enum {
    ID_OUT = 100, ID_BROWSE, ID_AREA, ID_X, ID_Y, ID_W, ID_H,
    ID_FPS, ID_CAM, ID_CAMSIZE, ID_MIRROR, ID_START, ID_STATUS, ID_OPEN
};

static HWND hOut, hArea, hX, hY, hW, hH, hFps, hCam, hCamSize, hMirror, hStart, hStatus;
static std::wstring g_defaultOut = L".";

static std::wstring get_text(HWND h) {
    int n = GetWindowTextLengthW(h);
    std::wstring s(n, L'\0');
    if (n > 0) GetWindowTextW(h, &s[0], n + 1);
    return s;
}
static void set_text(HWND h, const std::wstring& s) { SetWindowTextW(h, s.c_str()); }

static Config read_config() {
    Config c;
    c.outDir = get_text(hOut);
    if (c.outDir.empty()) c.outDir = L"D:\\录屏";
    if (get_text(hArea) == L"自定义") {
        c.x = _wtoi(get_text(hX).c_str()); c.y = _wtoi(get_text(hY).c_str());
        c.w = _wtoi(get_text(hW).c_str()); c.h = _wtoi(get_text(hH).c_str());
    } else {
        c.x = GetSystemMetrics(SM_XVIRTUALSCREEN);
        c.y = GetSystemMetrics(SM_YVIRTUALSCREEN);
        c.w = GetSystemMetrics(SM_CXVIRTUALSCREEN);
        c.h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    }
    c.w = even_u(c.w); c.h = even_u(c.h);
    c.fps = (UINT)_wtoi(get_text(hFps).c_str());
    if (c.fps == 0) c.fps = 30;
    c.camIndex = (int)SendMessageW(hCam, CB_GETCURSEL, 0, 0);
    std::wstring cs = get_text(hCamSize);
    if (cs == L"640x480") { c.camW = 640; c.camH = 480; }
    else if (cs == L"1280x720") { c.camW = 1280; c.camH = 720; }
    else if (cs == L"320x240") { c.camW = 320; c.camH = 240; }
    c.mirror = SendMessageW(hMirror, BM_GETCHECK, 0, 0) == BST_CHECKED;
    return c;
}

static void start_or_stop() {
    if (!g_recording.load()) {
        Config c = read_config();
        g_recording.store(true);
        set_text(hStart, L"停止并保存 (F9)");
        std::thread(record_thread, c).detach();
    } else {
        set_text(hStart, L"正在保存…");
        EnableWindow(hStart, FALSE);
        g_stop.store(true);
        std::thread([] {
            while (g_recording.load()) std::this_thread::sleep_for(std::chrono::milliseconds(50));
            PostMessageW(g_hwnd, WM_APP_STATUS, 1, 0);
        }).detach();
    }
}

static void add_label(HWND parent, const wchar_t* text, int x, int y, int w) {
    HWND h = CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE, x, y, w, 22,
                             parent, nullptr, nullptr, nullptr);
    (void)h;
}
static HWND add_combo(HWND parent, int id, int x, int y, int w, const std::vector<std::wstring>& items, int sel = 0) {
    HWND h = CreateWindowExW(0, L"COMBOBOX", nullptr,
                             WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                             x, y, w, 200, parent, (HMENU)(INT_PTR)id, nullptr, nullptr);
    for (auto& s : items) SendMessageW(h, CB_ADDSTRING, 0, (LPARAM)s.c_str());
    SendMessageW(h, CB_SETCURSEL, sel, 0);
    return h;
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        g_hwnd = hwnd;
        int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
        int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
        int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
        int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        wchar_t num[32];

        add_label(hwnd, L"输出目录", 12, 22, 70);
        hOut = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", g_defaultOut.c_str(),
                               WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 90, 20, 310, 22,
                               hwnd, (HMENU)(INT_PTR)ID_OUT, nullptr, nullptr);
        CreateWindowExW(0, L"BUTTON", L"…", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                        408, 20, 32, 22, hwnd, (HMENU)(INT_PTR)ID_BROWSE, nullptr, nullptr);

        add_label(hwnd, L"录制区域", 12, 58, 70);
        hArea = add_combo(hwnd, ID_AREA, 90, 56, 110, {L"全屏", L"自定义"});

        add_label(hwnd, L"x", 12, 92, 16);
        swprintf(num, 32, L"%d", vx);
        hX = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", num, WS_CHILD | WS_VISIBLE | ES_NUMBER,
                             30, 90, 55, 22, hwnd, (HMENU)(INT_PTR)ID_X, nullptr, nullptr);
        add_label(hwnd, L"y", 92, 92, 16);
        swprintf(num, 32, L"%d", vy);
        hY = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", num, WS_CHILD | WS_VISIBLE | ES_NUMBER,
                             110, 90, 55, 22, hwnd, (HMENU)(INT_PTR)ID_Y, nullptr, nullptr);
        add_label(hwnd, L"宽", 172, 92, 22);
        swprintf(num, 32, L"%d", vw);
        hW = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", num, WS_CHILD | WS_VISIBLE | ES_NUMBER,
                             198, 90, 65, 22, hwnd, (HMENU)(INT_PTR)ID_W, nullptr, nullptr);
        add_label(hwnd, L"高", 270, 92, 22);
        swprintf(num, 32, L"%d", vh);
        hH = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", num, WS_CHILD | WS_VISIBLE | ES_NUMBER,
                             296, 90, 65, 22, hwnd, (HMENU)(INT_PTR)ID_H, nullptr, nullptr);

        add_label(hwnd, L"帧率 FPS", 12, 126, 70);
        hFps = add_combo(hwnd, ID_FPS, 90, 124, 110, {L"15", L"24", L"30", L"60"}, 2);

        add_label(hwnd, L"摄像头", 12, 160, 70);
        std::vector<std::wstring> cams;
        if (g_devices) for (auto& d : g_devices->devs) cams.push_back(d.name);
        if (cams.empty()) cams.push_back(L"(未检测到摄像头)");
        hCam = add_combo(hwnd, ID_CAM, 90, 158, 350, cams);

        add_label(hwnd, L"摄像头输出", 12, 194, 70);
        hCamSize = add_combo(hwnd, ID_CAMSIZE, 90, 192, 110,
                             {L"设备原生", L"640x480", L"1280x720", L"320x240"}, 1);

        hMirror = CreateWindowExW(0, L"BUTTON", L"摄像头画面镜像",
                                  WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX | BST_CHECKED,
                                  90, 226, 150, 22, hwnd, (HMENU)(INT_PTR)ID_MIRROR, nullptr, nullptr);

        hStart = CreateWindowExW(0, L"BUTTON", L"开始录制 (F9)",
                                 WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                 12, 264, 340, 30, hwnd, (HMENU)(INT_PTR)ID_START, nullptr, nullptr);
        CreateWindowExW(0, L"BUTTON", L"打开输出目录", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                        360, 264, 120, 30, hwnd, (HMENU)(INT_PTR)ID_OPEN, nullptr, nullptr);

        hStatus = CreateWindowExW(WS_EX_CLIENTEDGE, L"STATIC",
                                  L"就绪：一次录制生成 screen_*.mp4 与 camera_*.mp4",
                                  WS_CHILD | WS_VISIBLE | SS_LEFT,
                                  12, 308, 468, 52, hwnd, (HMENU)(INT_PTR)ID_STATUS, nullptr, nullptr);

        RegisterHotKey(hwnd, 1, 0, VK_F9);
        return 0;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case ID_START: start_or_stop(); break;
        case ID_BROWSE: {
            wchar_t dir[MAX_PATH] = {};
            BROWSEINFOW bi{}; bi.hwndOwner = hwnd; bi.lpszTitle = L"选择输出目录";
            bi.ulFlags = BIF_RETURNONLYFSDIRS;
            PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
            if (pidl) {
                SHGetPathFromIDListW(pidl, dir);
                CoTaskMemFree(pidl);
                set_text(hOut, dir);
            }
            break;
        }
        case ID_OPEN: {
            std::wstring d = get_text(hOut);
            if (!d.empty()) ShellExecuteW(hwnd, L"open", d.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            break;
        }
        case ID_AREA: {
            BOOL custom = SendMessageW(hArea, CB_GETCURSEL, 0, 0) == 1;
            EnableWindow(hX, custom); EnableWindow(hY, custom);
            EnableWindow(hW, custom); EnableWindow(hH, custom);
            break;
        }
        }
        return 0;
    case WM_HOTKEY:
        if (wp == 1) start_or_stop();
        return 0;
    case WM_APP_STATUS:
        if (wp == 1) {
            EnableWindow(hStart, TRUE);
            set_text(hStart, L"开始录制 (F9)");
        } else {
            wchar_t* s = (wchar_t*)lp;
            if (s) { set_text(hStatus, s); delete[] s; }
        }
        return 0;
    case WM_DESTROY:
        UnregisterHotKey(hwnd, 1);
        g_stop.store(true);
        g_hwnd = nullptr;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nCmdShow) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    g_devices = new DeviceList();

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    bool testMode = argc > 1 && wcscmp(argv[1], L"--test") == 0;
    int seconds = (argc > 2) ? _wtoi(argv[2]) : 3;
    if (seconds < 1) seconds = 1;

    if (testMode) {
        Config c;
        c.x = GetSystemMetrics(SM_XVIRTUALSCREEN);
        c.y = GetSystemMetrics(SM_YVIRTUALSCREEN);
        c.w = GetSystemMetrics(SM_CXVIRTUALSCREEN);
        c.h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        c.w = even_u(c.w); c.h = even_u(c.h);
        c.outDir = dir_of(argv[0]);
        c.camIndex = 0;
        c.camW = 640; c.camH = 480;
        c.fps = 30;
        g_recording.store(true);
        std::thread([seconds] {
            std::this_thread::sleep_for(std::chrono::seconds(seconds));
            g_stop.store(true);
        }).detach();
        record_thread(c); // 同步执行
        const std::wstring& result = g_lastError.empty() ? g_status : g_lastError;
        int n = WideCharToMultiByte(CP_UTF8, 0, result.c_str(), -1, nullptr, 0, nullptr, nullptr);
        std::string utf8(n > 0 ? (size_t)n : 1, '\0');
        if (n > 0) WideCharToMultiByte(CP_UTF8, 0, result.c_str(), -1, &utf8[0], n, nullptr, nullptr);
        FILE* f = _wfopen((c.outDir + L"\\lite_result.txt").c_str(), L"wb");
        if (f) { fwrite(utf8.c_str(), 1, strlen(utf8.c_str()), f); fwrite("\n", 1, 1, f); fclose(f); }
        LocalFree(argv);
        delete g_devices;
        MFShutdown(); CoUninitialize();
        return g_lastError.empty() ? 0 : 2;
    }

    g_defaultOut = dir_of(argv[0]);
    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"DualRecorderLiteClass";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(0, wc.lpszClassName,
                                L"双路录制器 Lite · 屏幕 + 摄像头（零依赖）",
                                WS_OVERLAPPEDWINDOW & ~WS_THICKFRAME & ~WS_MAXIMIZEBOX,
                                CW_USEDEFAULT, CW_USEDEFAULT, 500, 400,
                                nullptr, nullptr, hInst, nullptr);
    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    LocalFree(argv);
    delete g_devices;
    MFShutdown();
    CoUninitialize();
    return 0;
}
