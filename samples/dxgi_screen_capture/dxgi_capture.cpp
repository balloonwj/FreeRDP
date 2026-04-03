/**
 * DXGI Desktop Duplication Screen Capture Viewer
 *
 * 利用 DXGI Desktop Duplication API 持续抓取屏幕数据并显示在 Win32 窗口中。
 *
 * 参考 FreeRDP: server/shadow/Win/win_dxgi.c
 *
 * 编译要求: Windows 8+ SDK, MSVC 或 MinGW-w64
 * 链接库: d3d11.lib dxgi.lib user32.lib gdi32.lib
 */

#define WIN32_LEAN_AND_MEAN
#define UNICODE
#define _UNICODE
#define _WIN32_WINNT 0x0602 /* Windows 8 — DXGI 1.2 Desktop Duplication 最低要求 */

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdio.h>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")

/* -------------------------------------------------------------------------
 * 数据结构
 * ---------------------------------------------------------------------- */

/**
 * 线程安全帧缓冲。
 * 捕获线程写入，主线程（WM_PAINT）读取。
 */
struct FrameBuffer
{
    CRITICAL_SECTION cs;
    BYTE* pixels;    /* BGRA32 像素数据，行优先，top-down */
    int width;
    int height;
    int stride;      /* 每行字节数 = width * 4 */
    BOOL updated;    /* 是否有新帧等待渲染 */
};

/**
 * DXGI 捕获上下文。
 * 仅由捕获线程访问（初始化/清理除外）。
 */
struct DXGIContext
{
    ID3D11Device*           device;
    ID3D11DeviceContext*    ctx;
    IDXGIOutputDuplication* duplication;
    ID3D11Texture2D*        stagingTex; /* CPU 可读暂存纹理 */
    int                     width;
    int                     height;
};

/* -------------------------------------------------------------------------
 * 全局状态
 * ---------------------------------------------------------------------- */

static FrameBuffer      g_frame    = {};
static DXGIContext      g_dxgi     = {};
static HANDLE           g_thread   = NULL;
static volatile BOOL    g_running  = FALSE;
static HWND             g_hwnd     = NULL;

/* -------------------------------------------------------------------------
 * DXGI 初始化
 * ---------------------------------------------------------------------- */

/**
 * 创建 D3D11 设备，依次尝试 HARDWARE → WARP → REFERENCE 驱动。
 */
static BOOL CreateD3D11Device()
{
    static const D3D_DRIVER_TYPE driverTypes[] = {
        D3D_DRIVER_TYPE_HARDWARE,
        D3D_DRIVER_TYPE_WARP,
        D3D_DRIVER_TYPE_REFERENCE,
    };
    static const D3D_FEATURE_LEVEL featureLevels[] = {
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
        D3D_FEATURE_LEVEL_9_1,
    };

    for (UINT i = 0; i < ARRAYSIZE(driverTypes); i++)
    {
        HRESULT hr = D3D11CreateDevice(
            nullptr,
            driverTypes[i],
            nullptr,
            0,
            featureLevels, ARRAYSIZE(featureLevels),
            D3D11_SDK_VERSION,
            &g_dxgi.device,
            nullptr,
            &g_dxgi.ctx);

        if (SUCCEEDED(hr))
        {
            fprintf(stderr, "[DXGI] D3D11 device created (driver=%d)\n", driverTypes[i]);
            return TRUE;
        }
    }
    fprintf(stderr, "[DXGI] Failed to create D3D11 device\n");
    return FALSE;
}

/**
 * 从已有 D3D11 Device 创建 IDXGIOutputDuplication，
 * 同时查询输出分辨率并创建 CPU-readable 暂存纹理。
 *
 * 对应 FreeRDP win_dxgi.c: win_shadow_dxgi_init_duplication()
 */
static BOOL CreateDuplication()
{
    HRESULT hr;

    /* 1. ID3D11Device → IDXGIDevice */
    IDXGIDevice* dxgiDevice = nullptr;
    hr = g_dxgi.device->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDevice);
    if (FAILED(hr)) { fprintf(stderr, "[DXGI] QueryInterface IDXGIDevice failed: 0x%08lX\n", hr); return FALSE; }

    /* 2. IDXGIDevice → IDXGIAdapter */
    IDXGIAdapter* adapter = nullptr;
    hr = dxgiDevice->GetParent(__uuidof(IDXGIAdapter), (void**)&adapter);
    dxgiDevice->Release();
    if (FAILED(hr)) { fprintf(stderr, "[DXGI] GetParent IDXGIAdapter failed: 0x%08lX\n", hr); return FALSE; }

    /* 3. 枚举 Output，取第一个附加到桌面的 */
    IDXGIOutput* output = nullptr;
    UINT outputIndex = 0;
    while (adapter->EnumOutputs(outputIndex, &output) != DXGI_ERROR_NOT_FOUND)
    {
        DXGI_OUTPUT_DESC desc = {};
        output->GetDesc(&desc);
        if (desc.AttachedToDesktop)
            break;
        output->Release();
        output = nullptr;
        outputIndex++;
    }
    /* 若没找到已连接显示器则取 index 0 */
    if (!output)
        adapter->EnumOutputs(0, &output);

    adapter->Release();
    if (!output) { fprintf(stderr, "[DXGI] No output found\n"); return FALSE; }

    /* 4. IDXGIOutput → IDXGIOutput1（Desktop Duplication 需要 DXGI 1.2） */
    IDXGIOutput1* output1 = nullptr;
    hr = output->QueryInterface(__uuidof(IDXGIOutput1), (void**)&output1);

    /* 读取输出描述以获取分辨率 */
    DXGI_OUTPUT_DESC outDesc = {};
    output->GetDesc(&outDesc);
    g_dxgi.width  = outDesc.DesktopCoordinates.right  - outDesc.DesktopCoordinates.left;
    g_dxgi.height = outDesc.DesktopCoordinates.bottom - outDesc.DesktopCoordinates.top;
    output->Release();

    if (FAILED(hr)) { fprintf(stderr, "[DXGI] QueryInterface IDXGIOutput1 failed: 0x%08lX\n", hr); return FALSE; }

    fprintf(stderr, "[DXGI] Desktop size: %d x %d\n", g_dxgi.width, g_dxgi.height);

    /* 5. IDXGIOutput1::DuplicateOutput — 创建桌面复制接口
     *    对应 win_dxgi.c:386 */
    hr = output1->DuplicateOutput(g_dxgi.device, &g_dxgi.duplication);
    output1->Release();
    if (FAILED(hr))
    {
        fprintf(stderr, "[DXGI] DuplicateOutput failed: 0x%08lX\n", hr);
        if (hr == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE)
            fprintf(stderr, "[DXGI] Too many apps using Desktop Duplication API\n");
        return FALSE;
    }

    /* 6. 创建 CPU-readable 暂存纹理（Staging Texture）
     *    对应 win_dxgi.c:402-415
     *    D3D11_USAGE_STAGING + D3D11_CPU_ACCESS_READ：GPU 渲染完后可被 CPU 读取 */
    D3D11_TEXTURE2D_DESC td = {};
    td.Width              = (UINT)g_dxgi.width;
    td.Height             = (UINT)g_dxgi.height;
    td.MipLevels          = 1;
    td.ArraySize          = 1;
    td.Format             = DXGI_FORMAT_B8G8R8A8_UNORM; /* Desktop Duplication 固定输出 BGRA32 */
    td.SampleDesc.Count   = 1;
    td.SampleDesc.Quality = 0;
    td.Usage              = D3D11_USAGE_STAGING;
    td.BindFlags          = 0;
    td.CPUAccessFlags     = D3D11_CPU_ACCESS_READ;
    td.MiscFlags          = 0;

    hr = g_dxgi.device->CreateTexture2D(&td, nullptr, &g_dxgi.stagingTex);
    if (FAILED(hr)) { fprintf(stderr, "[DXGI] CreateTexture2D (staging) failed: 0x%08lX\n", hr); return FALSE; }

    return TRUE;
}

/**
 * 完整初始化：设备 + 复制接口 + 暂存纹理。
 * 对应 win_dxgi.c: win_shadow_dxgi_init()
 */
static BOOL DXGIInit()
{
    if (!CreateD3D11Device())
        return FALSE;
    if (!CreateDuplication())
        return FALSE;

    /* 分配帧缓冲 */
    g_frame.width  = g_dxgi.width;
    g_frame.height = g_dxgi.height;
    g_frame.stride = g_dxgi.width * 4;
    g_frame.pixels = (BYTE*)malloc((size_t)g_frame.stride * g_frame.height);
    if (!g_frame.pixels) { fprintf(stderr, "[Frame] malloc failed\n"); return FALSE; }
    memset(g_frame.pixels, 0, (size_t)g_frame.stride * g_frame.height);
    return TRUE;
}

/**
 * 释放所有 DXGI/D3D11 资源。
 * 对应 win_dxgi.c: win_shadow_dxgi_uninit()
 */
static void DXGIUninit()
{
    if (g_dxgi.stagingTex)   { g_dxgi.stagingTex->Release();   g_dxgi.stagingTex   = nullptr; }
    if (g_dxgi.duplication)  { g_dxgi.duplication->Release();  g_dxgi.duplication  = nullptr; }
    if (g_dxgi.ctx)          { g_dxgi.ctx->Release();           g_dxgi.ctx          = nullptr; }
    if (g_dxgi.device)       { g_dxgi.device->Release();        g_dxgi.device       = nullptr; }
}

/* -------------------------------------------------------------------------
 * 捕获线程
 * ---------------------------------------------------------------------- */

/**
 * 捕获线程主循环：
 *   1. AcquireNextFrame       — 等待下一帧（最多 16ms）
 *   2. QueryInterface Tex2D   — 获取 GPU 纹理
 *   3. CopyResource           — GPU Tex → Staging Tex
 *   4. Map / memcpy / Unmap   — 读取像素到 CPU 帧缓冲
 *   5. ReleaseFrame           — 还给 DXGI
 *   6. InvalidateRect         — 触发 WM_PAINT
 *
 * 对应 win_dxgi.c: win_shadow_dxgi_get_next_frame() + win_shadow_dxgi_fetch_frame_data()
 */
static DWORD WINAPI CaptureThreadProc(LPVOID /*param*/)
{
    fprintf(stderr, "[Capture] Thread started\n");

    while (g_running)
    {
        DXGI_OUTDUPL_FRAME_INFO frameInfo = {};
        IDXGIResource* resource = nullptr;

        /* --- 1. AcquireNextFrame (对应 win_dxgi.c:609) --- */
        HRESULT hr = g_dxgi.duplication->AcquireNextFrame(16, &frameInfo, &resource);

        if (hr == DXGI_ERROR_WAIT_TIMEOUT)
            continue; /* 16ms 内无桌面更新，继续等待 */

        if (hr == DXGI_ERROR_ACCESS_LOST)
        {
            /* 桌面模式切换（锁屏、UAC、切换用户等），重新初始化复制接口
             * 对应 win_dxgi.c:627-643 */
            fprintf(stderr, "[Capture] ACCESS_LOST — reinitializing duplication\n");
            if (g_dxgi.stagingTex)  { g_dxgi.stagingTex->Release();  g_dxgi.stagingTex  = nullptr; }
            if (g_dxgi.duplication) { g_dxgi.duplication->Release(); g_dxgi.duplication = nullptr; }
            Sleep(500);
            CreateDuplication();
            continue;
        }

        if (FAILED(hr))
        {
            fprintf(stderr, "[Capture] AcquireNextFrame failed: 0x%08lX\n", hr);
            break;
        }

        /* 仅当有实际帧更新时才处理（AccumulatedFrames > 0） */
        if (frameInfo.AccumulatedFrames == 0)
        {
            g_dxgi.duplication->ReleaseFrame();
            continue;
        }

        /* --- 2. IDXGIResource → ID3D11Texture2D (对应 win_dxgi.c:665) --- */
        ID3D11Texture2D* gpuTex = nullptr;
        hr = resource->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&gpuTex);
        resource->Release();
        resource = nullptr;

        if (FAILED(hr))
        {
            fprintf(stderr, "[Capture] QueryInterface ID3D11Texture2D failed: 0x%08lX\n", hr);
            g_dxgi.duplication->ReleaseFrame();
            continue;
        }

        /* --- 3. GPU Texture → Staging Texture (对应 win_dxgi.c:517)
         *        CopyResource 复制整张纹理（也可用 CopySubresourceRegion 复制脏区域） --- */
        g_dxgi.ctx->CopyResource(g_dxgi.stagingTex, gpuTex);
        gpuTex->Release();

        /* --- 4. Map Staging Texture → 读取 CPU 可访问像素 (对应 win_dxgi.c:531) --- */
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        hr = g_dxgi.ctx->Map(g_dxgi.stagingTex, 0, D3D11_MAP_READ, 0, &mapped);

        if (SUCCEEDED(hr))
        {
            /* 写入帧缓冲（持锁） */
            EnterCriticalSection(&g_frame.cs);

            const BYTE* src = (const BYTE*)mapped.pData;
            BYTE*       dst = g_frame.pixels;
            int copyStride  = min((int)mapped.RowPitch, g_frame.stride);

            for (int y = 0; y < g_frame.height; y++)
            {
                memcpy(dst + (size_t)y * g_frame.stride,
                       src + (size_t)y * mapped.RowPitch,
                       (size_t)copyStride);
            }
            g_frame.updated = TRUE;

            LeaveCriticalSection(&g_frame.cs);

            g_dxgi.ctx->Unmap(g_dxgi.stagingTex, 0);
        }
        else
        {
            fprintf(stderr, "[Capture] Map staging texture failed: 0x%08lX\n", hr);
        }

        /* --- 5. ReleaseFrame — 归还帧给 DXGI (对应 win_dxgi.c:578) --- */
        g_dxgi.duplication->ReleaseFrame();

        /* --- 6. 触发窗口重绘 --- */
        if (g_hwnd)
            InvalidateRect(g_hwnd, nullptr, FALSE);
    }

    fprintf(stderr, "[Capture] Thread exiting\n");
    return 0;
}

/* -------------------------------------------------------------------------
 * Win32 窗口
 * ---------------------------------------------------------------------- */

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);

        EnterCriticalSection(&g_frame.cs);

        if (g_frame.pixels && g_frame.updated)
        {
            /* 用 StretchDIBits 将 BGRA32 帧缓冲拉伸绘制到客户区
             * biHeight 为负数 → top-down DIB，与 DXGI 输出方向一致 */
            BITMAPINFO bmi        = {};
            BITMAPINFOHEADER& bih = bmi.bmiHeader;
            bih.biSize          = sizeof(BITMAPINFOHEADER);
            bih.biWidth         = g_frame.width;
            bih.biHeight        = -g_frame.height; /* 负值 = top-down */
            bih.biPlanes        = 1;
            bih.biBitCount      = 32;
            bih.biCompression   = BI_RGB;

            RECT rc;
            GetClientRect(hwnd, &rc);

            StretchDIBits(
                hdc,
                0, 0, rc.right, rc.bottom,           /* 目标矩形（客户区） */
                0, 0, g_frame.width, g_frame.height,  /* 源矩形（全屏） */
                g_frame.pixels,
                &bmi,
                DIB_RGB_COLORS,
                SRCCOPY);
        }

        LeaveCriticalSection(&g_frame.cs);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE)
            DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        g_running = FALSE;
        PostQuitMessage(0);
        return 0;

    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

/**
 * 创建并显示预览窗口（初始大小为桌面的 50%，可自由缩放）。
 */
static HWND CreatePreviewWindow(HINSTANCE hInst, int desktopW, int desktopH)
{
    const wchar_t* className = L"DXGICapture";

    WNDCLASSEXW wc    = {};
    wc.cbSize         = sizeof(wc);
    wc.style          = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc    = WndProc;
    wc.hInstance      = hInst;
    wc.hCursor        = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground  = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName  = className;
    RegisterClassExW(&wc);

    /* 初始窗口大小：桌面的 50% */
    int winW = desktopW / 2;
    int winH = desktopH / 2;

    RECT rc = { 0, 0, winW, winH };
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);

    HWND hwnd = CreateWindowExW(
        0,
        className,
        L"DXGI Screen Capture Viewer  [ESC to exit]",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT,
        rc.right - rc.left,
        rc.bottom - rc.top,
        nullptr, nullptr, hInst, nullptr);

    if (hwnd)
    {
        ShowWindow(hwnd, SW_SHOWDEFAULT);
        UpdateWindow(hwnd);
    }
    return hwnd;
}

/* -------------------------------------------------------------------------
 * 入口
 * ---------------------------------------------------------------------- */

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR, int)
{
    /* 分配控制台用于调试输出 */
    AllocConsole();
    FILE* fp = nullptr;
    freopen_s(&fp, "CONOUT$", "w", stderr);

    fprintf(stderr, "=== DXGI Screen Capture Viewer ===\n");
    fprintf(stderr, "Press ESC in the preview window to exit.\n\n");

    /* 初始化帧缓冲临界区 */
    InitializeCriticalSection(&g_frame.cs);

    /* 初始化 DXGI */
    if (!DXGIInit())
    {
        MessageBoxW(nullptr, L"DXGI 初始化失败，请检查系统是否支持 Desktop Duplication API（需要 Windows 8+）。",
                    L"错误", MB_ICONERROR);
        goto cleanup;
    }

    /* 创建预览窗口 */
    g_hwnd = CreatePreviewWindow(hInst, g_dxgi.width, g_dxgi.height);
    if (!g_hwnd)
    {
        fprintf(stderr, "CreateWindow failed: %lu\n", GetLastError());
        goto cleanup;
    }

    /* 启动捕获线程 */
    g_running = TRUE;
    g_thread  = CreateThread(nullptr, 0, CaptureThreadProc, nullptr, 0, nullptr);
    if (!g_thread)
    {
        fprintf(stderr, "CreateThread failed: %lu\n", GetLastError());
        g_running = FALSE;
        goto cleanup;
    }

    /* 主消息循环 */
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0))
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    /* 等待捕获线程退出 */
    g_running = FALSE;
    if (g_thread)
    {
        WaitForSingleObject(g_thread, 3000);
        CloseHandle(g_thread);
        g_thread = nullptr;
    }

cleanup:
    DXGIUninit();

    EnterCriticalSection(&g_frame.cs);
    free(g_frame.pixels);
    g_frame.pixels = nullptr;
    LeaveCriticalSection(&g_frame.cs);
    DeleteCriticalSection(&g_frame.cs);

    fprintf(stderr, "Exited cleanly.\n");
    return 0;
}
