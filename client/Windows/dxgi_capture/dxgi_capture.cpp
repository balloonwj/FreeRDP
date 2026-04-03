/**
 * DXGI Screen Capture Demo
 *
 * A standalone Win32 application that uses the DXGI Desktop Duplication API
 * (same interface used by FreeRDP's wf_dxgi / win_shadow_dxgi) to
 * continuously capture screen data and display it live in a window.
 *
 * Requirements: Windows 8 or later (DXGI 1.2 / IDXGIOutput1)
 *
 * Usage:
 *   dxgi-screen-capture [screen-index]
 *   screen-index defaults to 0 (primary monitor)
 *
 * Key bindings:
 *   ESC / Q   – exit
 *   +/-       – increase / decrease capture interval
 *   F         – toggle full-resolution vs. half-resolution display
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#ifndef WINVER
#define WINVER 0x0602 /* Windows 8 */
#endif

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <tchar.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

/* Link required libraries when building with MSVC */
#ifdef _MSC_VER
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#endif

/* -------------------------------------------------------------------------
 * Constants
 * ---------------------------------------------------------------------- */

static const TCHAR CLASS_NAME[] = TEXT("DXGICaptureWnd");
static const TCHAR WINDOW_TITLE[] = TEXT("DXGI Screen Capture");

/* Default target frame interval in milliseconds (~30 fps) */
#define DEFAULT_FRAME_INTERVAL_MS 33u

/* -------------------------------------------------------------------------
 * Shared state between the capture thread and the window thread
 * ---------------------------------------------------------------------- */

struct CaptureContext
{
	/* D3D11 objects */
	ID3D11Device* device;
	ID3D11DeviceContext* context;
	IDXGIOutputDuplication* duplication;

	/* CPU-side frame buffer (BGRA, top-down) */
	BYTE* frameBuffer;
	int frameWidth;
	int frameHeight;
	int framePitch; /* bytes per row = frameWidth * 4 */
	BOOL frameReady;

	/* Synchronization */
	CRITICAL_SECTION lock;
	HANDLE thread;
	volatile BOOL running;

	/* Window handle – set before the capture thread is started */
	HWND hwnd;

	/* Which monitor to duplicate (0 = primary) */
	int screenID;

	/* Capture interval hint passed to AcquireNextFrame (ms) */
	UINT frameIntervalMs;
};

static CaptureContext g_ctx = {};

/* -------------------------------------------------------------------------
 * Helper: reinitialise IDXGIOutputDuplication after ACCESS_LOST
 * ---------------------------------------------------------------------- */

static bool ReinitDuplication(CaptureContext* ctx)
{
	if (ctx->duplication)
	{
		ctx->duplication->Release();
		ctx->duplication = nullptr;
	}

	IDXGIDevice* dxgiDevice = nullptr;
	IDXGIAdapter* dxgiAdapter = nullptr;
	IDXGIOutput* dxgiOutput = nullptr;
	IDXGIOutput1* dxgiOutput1 = nullptr;
	bool ok = false;

	if (FAILED(ctx->device->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDevice)))
		goto done;

	if (FAILED(dxgiDevice->GetParent(__uuidof(IDXGIAdapter), (void**)&dxgiAdapter)))
		goto done;

	if (FAILED(dxgiAdapter->EnumOutputs(ctx->screenID, &dxgiOutput)))
		goto done;

	if (FAILED(dxgiOutput->QueryInterface(__uuidof(IDXGIOutput1), (void**)&dxgiOutput1)))
		goto done;

	if (FAILED(dxgiOutput1->DuplicateOutput(ctx->device, &ctx->duplication)))
		goto done;

	ok = true;

done:
	if (dxgiOutput1)
		dxgiOutput1->Release();
	if (dxgiOutput)
		dxgiOutput->Release();
	if (dxgiAdapter)
		dxgiAdapter->Release();
	if (dxgiDevice)
		dxgiDevice->Release();
	return ok;
}

/* -------------------------------------------------------------------------
 * Capture thread
 * ---------------------------------------------------------------------- */

static DWORD WINAPI CaptureThreadFunc(LPVOID param)
{
	CaptureContext* ctx = static_cast<CaptureContext*>(param);

	while (ctx->running)
	{
		if (!ctx->duplication)
		{
			/* Wait a bit before retrying to avoid a tight spin */
			Sleep(500);
			ReinitDuplication(ctx);
			continue;
		}

		IDXGIResource* desktopResource = nullptr;
		DXGI_OUTDUPL_FRAME_INFO frameInfo = {};

		HRESULT hr =
		    ctx->duplication->AcquireNextFrame(ctx->frameIntervalMs, &frameInfo, &desktopResource);

		if (hr == static_cast<HRESULT>(DXGI_ERROR_WAIT_TIMEOUT))
		{
			/* No update within the timeout window – loop again */
			continue;
		}

		if (hr == static_cast<HRESULT>(DXGI_ERROR_ACCESS_LOST))
		{
			/* Desktop mode changed (resolution change, UAC prompt, …).
			 * Release and reinitialise on the next iteration. */
			ctx->duplication->Release();
			ctx->duplication = nullptr;
			continue;
		}

		if (FAILED(hr))
		{
			/* Unexpected error – release frame and keep running */
			ctx->duplication->ReleaseFrame();
			Sleep(16);
			continue;
		}

		/*
		 * AccumulatedFrames == 0 means the frame has not changed since the
		 * last call, but the duplication interface still requires us to
		 * release it.
		 */
		if (frameInfo.AccumulatedFrames == 0)
		{
			if (desktopResource)
				desktopResource->Release();
			ctx->duplication->ReleaseFrame();
			continue;
		}

		/* Get the texture from the acquired resource */
		ID3D11Texture2D* desktopImage = nullptr;
		hr = desktopResource->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&desktopImage);
		desktopResource->Release();
		desktopResource = nullptr;

		if (FAILED(hr))
		{
			ctx->duplication->ReleaseFrame();
			continue;
		}

		/*
		 * Create a CPU-readable (staging) texture and copy the GPU texture
		 * into it.  This mirrors what wf_dxgi_getPixelData() does in
		 * server/Windows/wf_dxgi.c.
		 */
		D3D11_TEXTURE2D_DESC stageDesc = {};
		stageDesc.Width = static_cast<UINT>(ctx->frameWidth);
		stageDesc.Height = static_cast<UINT>(ctx->frameHeight);
		stageDesc.MipLevels = 1;
		stageDesc.ArraySize = 1;
		stageDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
		stageDesc.SampleDesc.Count = 1;
		stageDesc.SampleDesc.Quality = 0;
		stageDesc.Usage = D3D11_USAGE_STAGING;
		stageDesc.BindFlags = 0;
		stageDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		stageDesc.MiscFlags = 0;

		ID3D11Texture2D* stageTex = nullptr;
		hr = ctx->device->CreateTexture2D(&stageDesc, nullptr, &stageTex);

		if (SUCCEEDED(hr))
		{
			/* Copy the full frame from GPU to staging texture */
			ctx->context->CopyResource(stageTex, desktopImage);

			IDXGISurface* surface = nullptr;
			hr = stageTex->QueryInterface(__uuidof(IDXGISurface), (void**)&surface);

			if (SUCCEEDED(hr))
			{
				DXGI_MAPPED_RECT mapped = {};
				hr = surface->Map(&mapped, DXGI_MAP_READ);

				if (SUCCEEDED(hr))
				{
					EnterCriticalSection(&ctx->lock);

					/* Row-by-row copy into our persistent frame buffer */
					for (int y = 0; y < ctx->frameHeight; ++y)
					{
						memcpy(ctx->frameBuffer + y * ctx->framePitch,
						       mapped.pBits + y * mapped.Pitch,
						       static_cast<size_t>(ctx->framePitch));
					}
					ctx->frameReady = TRUE;

					LeaveCriticalSection(&ctx->lock);

					surface->Unmap();

					/* Ask the window to repaint */
					InvalidateRect(ctx->hwnd, nullptr, FALSE);
				}

				surface->Release();
			}

			stageTex->Release();
		}

		desktopImage->Release();
		ctx->duplication->ReleaseFrame();
	}

	return 0;
}

/* -------------------------------------------------------------------------
 * Initialisation helpers
 * ---------------------------------------------------------------------- */

static bool CreateD3D11Device(CaptureContext* ctx)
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

	D3D_FEATURE_LEVEL featureLevel = {};
	HRESULT hr = E_FAIL;

	for (UINT i = 0; i < ARRAYSIZE(driverTypes); ++i)
	{
		hr = D3D11CreateDevice(nullptr, driverTypes[i], nullptr, 0, featureLevels,
		                       ARRAYSIZE(featureLevels), D3D11_SDK_VERSION, &ctx->device,
		                       &featureLevel, &ctx->context);
		if (SUCCEEDED(hr))
			break;
	}

	if (FAILED(hr))
	{
		MessageBox(nullptr, TEXT("Failed to create D3D11 device.\n")
		                    TEXT("DXGI screen capture requires Windows 8 or later."),
		           TEXT("Error"), MB_OK | MB_ICONERROR);
		return false;
	}

	return true;
}

static bool SetupOutputDuplication(CaptureContext* ctx)
{
	IDXGIDevice* dxgiDevice = nullptr;
	IDXGIAdapter* dxgiAdapter = nullptr;
	IDXGIOutput* dxgiOutput = nullptr;
	IDXGIOutput1* dxgiOutput1 = nullptr;
	bool ok = false;

	HRESULT hr = ctx->device->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDevice);
	if (FAILED(hr))
	{
		MessageBox(nullptr, TEXT("QueryInterface(IDXGIDevice) failed."), TEXT("Error"),
		           MB_OK | MB_ICONERROR);
		goto done;
	}

	hr = dxgiDevice->GetParent(__uuidof(IDXGIAdapter), (void**)&dxgiAdapter);
	dxgiDevice->Release();
	dxgiDevice = nullptr;
	if (FAILED(hr))
	{
		MessageBox(nullptr, TEXT("GetParent(IDXGIAdapter) failed."), TEXT("Error"),
		           MB_OK | MB_ICONERROR);
		goto done;
	}

	/* Enumerate available outputs so the user knows what is present */
	{
		IDXGIOutput* pOut = nullptr;
		UINT idx = 0;
		TCHAR enumMsg[512] = TEXT("Available monitors:\n");
		while (dxgiAdapter->EnumOutputs(idx, &pOut) != DXGI_ERROR_NOT_FOUND)
		{
			DXGI_OUTPUT_DESC d = {};
			pOut->GetDesc(&d);
			TCHAR line[128];
			_stprintf_s(line, ARRAYSIZE(line), TEXT("  [%u] %s  (%dx%d)\n"), idx, d.DeviceName,
			            d.DesktopCoordinates.right - d.DesktopCoordinates.left,
			            d.DesktopCoordinates.bottom - d.DesktopCoordinates.top);
			_tcscat_s(enumMsg, ARRAYSIZE(enumMsg), line);
			pOut->Release();
			++idx;
		}
		OutputDebugString(enumMsg);
	}

	hr = dxgiAdapter->EnumOutputs(static_cast<UINT>(ctx->screenID), &dxgiOutput);
	if (FAILED(hr))
	{
		TCHAR msg[256];
		_stprintf_s(msg, ARRAYSIZE(msg),
		            TEXT("EnumOutputs(%d) failed – invalid screen index?"), ctx->screenID);
		MessageBox(nullptr, msg, TEXT("Error"), MB_OK | MB_ICONERROR);
		goto done;
	}

	/* Retrieve the desktop dimensions for this output */
	{
		DXGI_OUTPUT_DESC outDesc = {};
		dxgiOutput->GetDesc(&outDesc);
		ctx->frameWidth = outDesc.DesktopCoordinates.right - outDesc.DesktopCoordinates.left;
		ctx->frameHeight = outDesc.DesktopCoordinates.bottom - outDesc.DesktopCoordinates.top;
	}

	hr = dxgiOutput->QueryInterface(__uuidof(IDXGIOutput1), (void**)&dxgiOutput1);
	dxgiOutput->Release();
	dxgiOutput = nullptr;
	if (FAILED(hr))
	{
		MessageBox(nullptr, TEXT("QueryInterface(IDXGIOutput1) failed.\n")
		                    TEXT("DXGI 1.2 requires Windows 8 or later."),
		           TEXT("Error"), MB_OK | MB_ICONERROR);
		goto done;
	}

	hr = dxgiOutput1->DuplicateOutput(ctx->device, &ctx->duplication);
	dxgiOutput1->Release();
	dxgiOutput1 = nullptr;

	if (FAILED(hr))
	{
		if (hr == static_cast<HRESULT>(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE))
		{
			MessageBox(nullptr,
			           TEXT("Desktop Duplication API not available.\n")
			           TEXT("The maximum number of duplication applications is already running."),
			           TEXT("Error"), MB_OK | MB_ICONERROR);
		}
		else
		{
			TCHAR msg[256];
			_stprintf_s(msg, ARRAYSIZE(msg), TEXT("DuplicateOutput failed: 0x%08lX"), hr);
			MessageBox(nullptr, msg, TEXT("Error"), MB_OK | MB_ICONERROR);
		}
		goto done;
	}

	/* Allocate the persistent CPU-side frame buffer */
	ctx->framePitch = ctx->frameWidth * 4; /* 4 bytes/pixel – BGRA */
	ctx->frameBuffer = static_cast<BYTE*>(malloc(static_cast<size_t>(ctx->framePitch) *
	                                             static_cast<size_t>(ctx->frameHeight)));
	if (!ctx->frameBuffer)
	{
		MessageBox(nullptr, TEXT("Out of memory allocating frame buffer."), TEXT("Error"),
		           MB_OK | MB_ICONERROR);
		goto done;
	}

	ok = true;

done:
	if (dxgiOutput1)
		dxgiOutput1->Release();
	if (dxgiOutput)
		dxgiOutput->Release();
	if (dxgiAdapter)
		dxgiAdapter->Release();
	if (dxgiDevice)
		dxgiDevice->Release();
	return ok;
}

/* -------------------------------------------------------------------------
 * Window procedure
 * ---------------------------------------------------------------------- */

static LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	switch (msg)
	{
		case WM_PAINT:
		{
			PAINTSTRUCT ps;
			HDC hdc = BeginPaint(hwnd, &ps);

			RECT clientRect;
			GetClientRect(hwnd, &clientRect);
			int clientW = clientRect.right - clientRect.left;
			int clientH = clientRect.bottom - clientRect.top;

			EnterCriticalSection(&g_ctx.lock);

			if (g_ctx.frameReady && g_ctx.frameBuffer && g_ctx.frameWidth > 0 &&
			    g_ctx.frameHeight > 0)
			{
				/*
				 * Use StretchDIBits to scale-fit the captured frame into the
				 * client area.  The BITMAPINFOHEADER specifies a negative
				 * biHeight so the bitmap is treated as top-down (matching the
				 * DXGI coordinate system).
				 */
				BITMAPINFO bmi = {};
				bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
				bmi.bmiHeader.biWidth = g_ctx.frameWidth;
				bmi.bmiHeader.biHeight = -g_ctx.frameHeight; /* top-down */
				bmi.bmiHeader.biPlanes = 1;
				bmi.bmiHeader.biBitCount = 32;
				bmi.bmiHeader.biCompression = BI_RGB;

				StretchDIBits(hdc, 0, 0, clientW, clientH, 0, 0, g_ctx.frameWidth,
				              g_ctx.frameHeight, g_ctx.frameBuffer, &bmi, DIB_RGB_COLORS,
				              SRCCOPY);
			}
			else
			{
				/* No frame yet – fill with black */
				FillRect(hdc, &clientRect,
				         static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
			}

			LeaveCriticalSection(&g_ctx.lock);

			EndPaint(hwnd, &ps);
			return 0;
		}

		case WM_SIZE:
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;

		case WM_KEYDOWN:
			switch (wParam)
			{
				case VK_ESCAPE:
				case 'Q':
					PostMessage(hwnd, WM_CLOSE, 0, 0);
					break;

				case VK_OEM_PLUS:
				case VK_ADD:
					/* Increase interval (lower frame rate) */
					if (g_ctx.frameIntervalMs < 500u)
						g_ctx.frameIntervalMs += 5u;
					break;

				case VK_OEM_MINUS:
				case VK_SUBTRACT:
					/* Decrease interval (higher frame rate) */
					if (g_ctx.frameIntervalMs > 5u)
						g_ctx.frameIntervalMs -= 5u;
					break;

				default:
					break;
			}
			return 0;

		case WM_DESTROY:
			PostQuitMessage(0);
			return 0;

		default:
			break;
	}

	return DefWindowProc(hwnd, msg, wParam, lParam);
}

/* -------------------------------------------------------------------------
 * Entry point
 * ---------------------------------------------------------------------- */

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE /*hPrevInstance*/,
                   LPSTR lpCmdLine, int nCmdShow)
{
	/* Parse optional screen index from command line */
	int screenID = 0;
	if (lpCmdLine && lpCmdLine[0] != '\0')
		screenID = atoi(lpCmdLine);

	/* Initialise shared state */
	InitializeCriticalSection(&g_ctx.lock);
	g_ctx.screenID = screenID;
	g_ctx.running = TRUE;
	g_ctx.frameIntervalMs = DEFAULT_FRAME_INTERVAL_MS;

	/* Create the D3D11 device (mirrors wf_dxgi_createDevice) */
	if (!CreateD3D11Device(&g_ctx))
	{
		DeleteCriticalSection(&g_ctx.lock);
		return 1;
	}

	/* Set up desktop duplication (mirrors wf_dxgi_getDuplication) */
	if (!SetupOutputDuplication(&g_ctx))
	{
		if (g_ctx.context)
		{
			g_ctx.context->Release();
			g_ctx.context = nullptr;
		}
		if (g_ctx.device)
		{
			g_ctx.device->Release();
			g_ctx.device = nullptr;
		}
		DeleteCriticalSection(&g_ctx.lock);
		return 1;
	}

	/* Register window class */
	WNDCLASSEX wc = {};
	wc.cbSize = sizeof(WNDCLASSEX);
	wc.style = CS_HREDRAW | CS_VREDRAW;
	wc.lpfnWndProc = WindowProc;
	wc.hInstance = hInstance;
	wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
	wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
	wc.lpszClassName = CLASS_NAME;
	if (!RegisterClassEx(&wc))
	{
		MessageBox(nullptr, TEXT("RegisterClassEx failed."), TEXT("Error"),
		           MB_OK | MB_ICONERROR);
		return 1;
	}

	/*
	 * Create the window at roughly half the captured resolution so it
	 * fits on screen even when capturing a high-DPI display.
	 */
	int wndW = g_ctx.frameWidth / 2;
	int wndH = g_ctx.frameHeight / 2;
	if (wndW < 640)
		wndW = 640;
	if (wndH < 480)
		wndH = 480;

	/* Account for window chrome so the client area matches wndW x wndH */
	RECT adjustedRect = { 0, 0, wndW, wndH };
	AdjustWindowRectEx(&adjustedRect, WS_OVERLAPPEDWINDOW, FALSE, 0);
	int totalW = adjustedRect.right - adjustedRect.left;
	int totalH = adjustedRect.bottom - adjustedRect.top;

	HWND hwnd =
	    CreateWindowEx(0, CLASS_NAME, WINDOW_TITLE, WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
	                   CW_USEDEFAULT, totalW, totalH, nullptr, nullptr, hInstance, nullptr);
	if (!hwnd)
	{
		MessageBox(nullptr, TEXT("CreateWindowEx failed."), TEXT("Error"),
		           MB_OK | MB_ICONERROR);
		return 1;
	}

	g_ctx.hwnd = hwnd;

	/* Start the background capture thread */
	g_ctx.thread = CreateThread(nullptr, 0, CaptureThreadFunc, &g_ctx, 0, nullptr);
	if (!g_ctx.thread)
	{
		MessageBox(nullptr, TEXT("Failed to create capture thread."), TEXT("Error"),
		           MB_OK | MB_ICONERROR);
		DestroyWindow(hwnd);
		return 1;
	}

	ShowWindow(hwnd, nCmdShow);
	UpdateWindow(hwnd);

	/* Update title bar with capture info */
	TCHAR title[256];
	_stprintf_s(title, ARRAYSIZE(title),
	            TEXT("DXGI Screen Capture  –  Monitor %d  (%d × %d)  |  ESC = exit"),
	            screenID, g_ctx.frameWidth, g_ctx.frameHeight);
	SetWindowText(hwnd, title);

	/* Standard Win32 message loop */
	MSG msgItem = {};
	while (GetMessage(&msgItem, nullptr, 0, 0))
	{
		TranslateMessage(&msgItem);
		DispatchMessage(&msgItem);
	}

	/* Signal the capture thread to stop and wait for it */
	g_ctx.running = FALSE;
	if (g_ctx.thread)
	{
		WaitForSingleObject(g_ctx.thread, 3000);
		CloseHandle(g_ctx.thread);
		g_ctx.thread = nullptr;
	}

	/* Release DXGI / D3D11 resources (mirrors wf_dxgi_cleanup) */
	if (g_ctx.duplication)
	{
		g_ctx.duplication->Release();
		g_ctx.duplication = nullptr;
	}
	if (g_ctx.context)
	{
		g_ctx.context->Release();
		g_ctx.context = nullptr;
	}
	if (g_ctx.device)
	{
		g_ctx.device->Release();
		g_ctx.device = nullptr;
	}
	if (g_ctx.frameBuffer)
	{
		free(g_ctx.frameBuffer);
		g_ctx.frameBuffer = nullptr;
	}

	DeleteCriticalSection(&g_ctx.lock);

	return static_cast<int>(msgItem.wParam);
}
