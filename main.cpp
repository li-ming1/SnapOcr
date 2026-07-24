// SnapOcr — floating orb → region select → Paddle OCR → clipboard
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cmath>
#include <string>
#include <thread>
#include <vector>

#include "ocr.h"

namespace {

constexpr wchar_t kOrbClass[] = L"SnapOcr.Orb";
constexpr wchar_t kSelClass[] = L"SnapOcr.Select";
constexpr wchar_t kToastClass[] = L"SnapOcr.Toast";

constexpr UINT kOcrDoneMsg = WM_APP + 1;
constexpr UINT kToastTimerId = 1;

HINSTANCE g_inst = nullptr;
HWND g_orb = nullptr;
HWND g_sel = nullptr;
HWND g_toast = nullptr;

std::atomic<std::uint32_t> g_ocrGen{ 0 };

// ---- helpers ----

int DpiScale(HWND hwnd, int px)
{
	const UINT dpi = GetDpiForWindow(hwnd ? hwnd : GetDesktopWindow());
	return MulDiv(px, static_cast<int>(dpi), 96);
}

void CenterNearCursor(HWND hwnd, int w, int h)
{
	POINT pt{};
	GetCursorPos(&pt);
	const int x = pt.x - w / 2;
	const int y = pt.y - h - DpiScale(hwnd, 24);
	SetWindowPos(hwnd, HWND_TOPMOST, x, y, w, h, SWP_SHOWWINDOW | SWP_NOACTIVATE);
}

void SetClipboardText(std::wstring_view text)
{
	if (!OpenClipboard(nullptr)) {
		return;
	}
	EmptyClipboard();
	const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
	HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
	if (!mem) {
		CloseClipboard();
		return;
	}
	void* p = GlobalLock(mem);
	if (!p) {
		GlobalFree(mem);
		CloseClipboard();
		return;
	}
	memcpy(p, text.data(), text.size() * sizeof(wchar_t));
	static_cast<wchar_t*>(p)[text.size()] = L'\0';
	GlobalUnlock(mem);
	SetClipboardData(CF_UNICODETEXT, mem);
	CloseClipboard();
}

struct Dib {
	HBITMAP bmp{ nullptr };
	void* bits{ nullptr };
	int w{ 0 };
	int h{ 0 };
	HDC memDc{ nullptr };

	void reset()
	{
		if (memDc) {
			DeleteDC(memDc);
			memDc = nullptr;
		}
		if (bmp) {
			DeleteObject(bmp);
			bmp = nullptr;
		}
		bits = nullptr;
		w = h = 0;
	}

	bool create(HDC ref, int width, int height)
	{
		reset();
		if (width <= 0 || height <= 0) {
			return false;
		}
		BITMAPINFO bmi{};
		bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
		bmi.bmiHeader.biWidth = width;
		bmi.bmiHeader.biHeight = -height; // top-down
		bmi.bmiHeader.biPlanes = 1;
		bmi.bmiHeader.biBitCount = 32;
		bmi.bmiHeader.biCompression = BI_RGB;
		memDc = CreateCompatibleDC(ref);
		if (!memDc) {
			return false;
		}
		bmp = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
		if (!bmp || !bits) {
			reset();
			return false;
		}
		SelectObject(memDc, bmp);
		w = width;
		h = height;
		return true;
	}

	[[nodiscard]] std::uint8_t* pixels() const noexcept
	{
		return static_cast<std::uint8_t*>(bits);
	}
};

bool CaptureRectBgra(const RECT& rc, std::vector<std::uint8_t>& out, int& outW, int& outH)
{
	const int w = rc.right - rc.left;
	const int h = rc.bottom - rc.top;
	if (w < 2 || h < 2) {
		return false;
	}

	HDC screen = GetDC(nullptr);
	if (!screen) {
		return false;
	}
	Dib dib;
	if (!dib.create(screen, w, h)) {
		ReleaseDC(nullptr, screen);
		return false;
	}
	BitBlt(dib.memDc, 0, 0, w, h, screen, rc.left, rc.top, SRCCOPY | CAPTUREBLT);
	ReleaseDC(nullptr, screen);

	out.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
	memcpy(out.data(), dib.bits, out.size());
	for (size_t i = 3; i < out.size(); i += 4) {
		out[i] = 255;
	}
	outW = w;
	outH = h;
	return true;
}

// ---- toast ----

void HideToast()
{
	if (g_toast) {
		KillTimer(g_toast, kToastTimerId);
		ShowWindow(g_toast, SW_HIDE);
	}
}

LRESULT CALLBACK ToastProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	switch (msg) {
	case WM_TIMER:
		if (wParam == kToastTimerId) {
			HideToast();
		}
		return 0;
	case WM_PAINT: {
		PAINTSTRUCT ps{};
		HDC hdc = BeginPaint(hwnd, &ps);
		RECT rc{};
		GetClientRect(hwnd, &rc);
		HBRUSH bg = CreateSolidBrush(RGB(32, 32, 36));
		FillRect(hdc, &rc, bg);
		DeleteObject(bg);
		SetBkMode(hdc, TRANSPARENT);
		SetTextColor(hdc, RGB(240, 240, 240));
		const wchar_t* text = reinterpret_cast<const wchar_t*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
		if (text) {
			DrawTextW(hdc, text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
		}
		EndPaint(hwnd, &ps);
		return 0;
	}
	case WM_NCHITTEST:
		return HTTRANSPARENT;
	default:
		return DefWindowProcW(hwnd, msg, wParam, lParam);
	}
}

void ShowToast(const wchar_t* text)
{
	if (!g_toast) {
		g_toast = CreateWindowExW(
			WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_NOACTIVATE,
			kToastClass, L"",
			WS_POPUP,
			0, 0, 0, 0,
			nullptr, nullptr, g_inst, nullptr);
		SetLayeredWindowAttributes(g_toast, 0, 230, LWA_ALPHA);
	}
	SetWindowLongPtrW(g_toast, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(text));

	HDC hdc = GetDC(g_toast);
	SIZE sz{};
	GetTextExtentPoint32W(hdc, text, static_cast<int>(wcslen(text)), &sz);
	ReleaseDC(g_toast, hdc);
	const int padX = DpiScale(g_toast, 28);
	const int padY = DpiScale(g_toast, 16);
	const int w = sz.cx + padX;
	const int h = sz.cy + padY;
	CenterNearCursor(g_toast, w, h);
	InvalidateRect(g_toast, nullptr, TRUE);
	SetTimer(g_toast, kToastTimerId, 1800, nullptr);
}

void ShowOcrToast(OcrStatus st)
{
	switch (st) {
	case OcrStatus::Ok:
		ShowToast(L"已复制到剪贴板");
		break;
	case OcrStatus::Empty:
		ShowToast(L"未识别到文字");
		break;
	case OcrStatus::Unavailable:
		ShowToast(L"OCR 不可用");
		break;
	default:
		ShowToast(L"OCR 识别失败");
		break;
	}
}

// ---- selection overlay (desktop snapshot + double buffer, no flicker) ----

struct SelState {
	bool dragging{ false };
	bool hasRect{ false };
	POINT start{ 0, 0 };
	POINT cur{ 0, 0 };
	RECT lastPaintRc{ 0, 0, 0, 0 };
	// Virtual-screen origin of the overlay window.
	int originX{ 0 };
	int originY{ 0 };
	Dib desktop; // frozen desktop under overlay
	Dib back;    // double-buffer
};

SelState g_selState{};

void ShowOrb();
void HideOrb();
void FinishSelection(const RECT& screenRc);
void CancelSelection();

RECT NormRect(POINT a, POINT b)
{
	return RECT{
		(std::min)(a.x, b.x),
		(std::min)(a.y, b.y),
		(std::max)(a.x, b.x),
		(std::max)(a.y, b.y),
	};
}

void InflateRectClamped(RECT& r, int pad, int maxW, int maxH)
{
	r.left = (std::max)(0L, r.left - pad);
	r.top = (std::max)(0L, r.top - pad);
	r.right = (std::min)(static_cast<LONG>(maxW), r.right + pad);
	r.bottom = (std::min)(static_cast<LONG>(maxH), r.bottom + pad);
}

void FillDimmedRect(Dib& dst, const RECT& area)
{
	auto* px = reinterpret_cast<std::uint32_t*>(dst.bits);
	const auto* src = reinterpret_cast<const std::uint32_t*>(g_selState.desktop.bits);
	if (!px || !src) {
		return;
	}
	const int stride = dst.w;
	for (LONG y = area.top; y < area.bottom; ++y) {
		const size_t row = static_cast<size_t>(y) * static_cast<size_t>(stride);
		for (LONG x = area.left; x < area.right; ++x) {
			const std::uint32_t c = src[row + static_cast<size_t>(x)];
			const unsigned b = c & 0xFF;
			const unsigned g = (c >> 8) & 0xFF;
			const unsigned r = (c >> 16) & 0xFF;
			const unsigned nb = (b * 140) >> 8;
			const unsigned ng = (g * 140) >> 8;
			const unsigned nr = (r * 140) >> 8;
			px[row + static_cast<size_t>(x)] = (c & 0xFF000000u) | (nr << 16) | (ng << 8) | nb;
		}
	}
}

void RestoreClearRect(Dib& dst, const RECT& area)
{
	auto* px = reinterpret_cast<std::uint32_t*>(dst.bits);
	const auto* src = reinterpret_cast<const std::uint32_t*>(g_selState.desktop.bits);
	if (!px || !src) {
		return;
	}
	const int stride = dst.w;
	const size_t rowBytes = static_cast<size_t>(area.right - area.left) * 4;
	for (LONG y = area.top; y < area.bottom; ++y) {
		const size_t off = (static_cast<size_t>(y) * static_cast<size_t>(stride)
			+ static_cast<size_t>(area.left));
		memcpy(px + off, src + off, rowBytes);
	}
}

void BuildDimmedBase()
{
	// One-time full-frame dim into back buffer.
	RECT full{ 0, 0, g_selState.back.w, g_selState.back.h };
	FillDimmedRect(g_selState.back, full);
	g_selState.lastPaintRc = {};
	g_selState.hasRect = false;
}

void DrawSelChrome(HDC hdc, const RECT& r, HWND hwnd)
{
	const int border = (std::max)(2, DpiScale(hwnd, 2));
	HPEN pen = CreatePen(PS_SOLID, border, RGB(64, 158, 255));
	HGDIOBJ oldPen = SelectObject(hdc, pen);
	HGDIOBJ oldBrush = SelectObject(hdc, GetStockObject(NULL_BRUSH));
	Rectangle(hdc, r.left, r.top, r.right, r.bottom);
	SelectObject(hdc, oldBrush);
	SelectObject(hdc, oldPen);
	DeleteObject(pen);

	wchar_t label[64];
	wsprintfW(label, L"%d × %d", r.right - r.left, r.bottom - r.top);
	SetBkMode(hdc, TRANSPARENT);
	const int labelY = (std::max)(static_cast<int>(r.top) - DpiScale(hwnd, 22), 4);
	SetTextColor(hdc, RGB(0, 0, 0));
	TextOutW(hdc, r.left + 7, labelY + 1, label, lstrlenW(label));
	SetTextColor(hdc, RGB(255, 255, 255));
	TextOutW(hdc, r.left + 6, labelY, label, lstrlenW(label));
}

void PresentSelection(HWND hwnd)
{
	if (!g_selState.desktop.bits || !g_selState.back.bits) {
		return;
	}

	RECT sel{};
	bool hasSel = false;
	if (g_selState.dragging || g_selState.hasRect) {
		sel = NormRect(g_selState.start, g_selState.cur);
		if (sel.right > sel.left && sel.bottom > sel.top) {
			hasSel = true;
		}
	}

	const int pad = DpiScale(hwnd, 28); // border + size label
	RECT dirty{};
	bool haveDirty = false;
	if (g_selState.hasRect) {
		dirty = g_selState.lastPaintRc;
		InflateRectClamped(dirty, pad, g_selState.back.w, g_selState.back.h);
		haveDirty = true;
	}
	if (hasSel) {
		RECT n = sel;
		InflateRectClamped(n, pad, g_selState.back.w, g_selState.back.h);
		if (haveDirty) {
			dirty.left = (std::min)(dirty.left, n.left);
			dirty.top = (std::min)(dirty.top, n.top);
			dirty.right = (std::max)(dirty.right, n.right);
			dirty.bottom = (std::max)(dirty.bottom, n.bottom);
		}
		else {
			dirty = n;
			haveDirty = true;
		}
	}

	if (haveDirty && dirty.right > dirty.left && dirty.bottom > dirty.top) {
		// Restore dimmed desktop under previous+new selection, then punch clear hole.
		FillDimmedRect(g_selState.back, dirty);
		if (hasSel) {
			RECT clear = sel;
			clear.left = (std::max)(0L, clear.left);
			clear.top = (std::max)(0L, clear.top);
			clear.right = (std::min)(static_cast<LONG>(g_selState.back.w), clear.right);
			clear.bottom = (std::min)(static_cast<LONG>(g_selState.back.h), clear.bottom);
			if (clear.right > clear.left && clear.bottom > clear.top) {
				RestoreClearRect(g_selState.back, clear);
				DrawSelChrome(g_selState.back.memDc, sel, hwnd);
			}
		}

		HDC hdc = GetDC(hwnd);
		BitBlt(hdc, dirty.left, dirty.top,
			dirty.right - dirty.left, dirty.bottom - dirty.top,
			g_selState.back.memDc, dirty.left, dirty.top, SRCCOPY);
		ReleaseDC(hwnd, hdc);
	}
	else {
		// Full present (first frame).
		HDC hdc = GetDC(hwnd);
		BitBlt(hdc, 0, 0, g_selState.back.w, g_selState.back.h,
			g_selState.back.memDc, 0, 0, SRCCOPY);
		ReleaseDC(hwnd, hdc);
	}

	if (hasSel) {
		g_selState.lastPaintRc = sel;
		g_selState.hasRect = true;
	}
	else {
		g_selState.lastPaintRc = {};
		g_selState.hasRect = false;
	}
}

LRESULT CALLBACK SelProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	switch (msg) {
	case WM_LBUTTONDOWN: {
		g_selState.dragging = true;
		g_selState.start = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
		g_selState.cur = g_selState.start;
		SetCapture(hwnd);
		PresentSelection(hwnd);
		return 0;
	}
	case WM_MOUSEMOVE: {
		if (g_selState.dragging) {
			g_selState.cur = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
			// Direct present — no InvalidateRect queue, no flicker.
			PresentSelection(hwnd);
		}
		return 0;
	}
	case WM_LBUTTONUP: {
		if (g_selState.dragging) {
			g_selState.dragging = false;
			ReleaseCapture();
			g_selState.cur = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
			RECT r = NormRect(g_selState.start, g_selState.cur);
			RECT screenRc{
				r.left + g_selState.originX,
				r.top + g_selState.originY,
				r.right + g_selState.originX,
				r.bottom + g_selState.originY,
			};
			if (screenRc.right - screenRc.left >= 2 && screenRc.bottom - screenRc.top >= 2) {
				FinishSelection(screenRc);
			}
			else {
				CancelSelection();
			}
		}
		return 0;
	}
	case WM_RBUTTONUP:
		CancelSelection();
		return 0;
	case WM_KEYDOWN:
		if (wParam == VK_ESCAPE) {
			CancelSelection();
			return 0;
		}
		break;
	case WM_ERASEBKGND:
		return 1; // we fully paint
	case WM_PAINT: {
		PAINTSTRUCT ps{};
		BeginPaint(hwnd, &ps);
		PresentSelection(hwnd);
		EndPaint(hwnd, &ps);
		return 0;
	}
	case WM_SETCURSOR:
		SetCursor(LoadCursorW(nullptr, IDC_CROSS));
		return TRUE;
	case WM_DESTROY:
		g_selState.desktop.reset();
		g_selState.back.reset();
		g_sel = nullptr;
		return 0;
	default:
		break;
	}
	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void StartSelection()
{
	if (g_sel) {
		return;
	}
	const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
	const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
	const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
	const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);

	g_selState = {};
	g_selState.originX = vx;
	g_selState.originY = vy;

	HDC screen = GetDC(nullptr);
	if (!screen) {
		ShowOrb();
		return;
	}
	if (!g_selState.desktop.create(screen, vw, vh)
		|| !g_selState.back.create(screen, vw, vh)) {
		g_selState.desktop.reset();
		g_selState.back.reset();
		ReleaseDC(nullptr, screen);
		ShowOrb();
		ShowToast(L"OCR 识别失败");
		return;
	}
	// Freeze desktop before showing overlay (orb already hidden).
	BitBlt(g_selState.desktop.memDc, 0, 0, vw, vh, screen, vx, vy, SRCCOPY | CAPTUREBLT);
	ReleaseDC(nullptr, screen);

	// Opaque topmost window painted from snapshot — no LWA_ALPHA flicker.
	g_sel = CreateWindowExW(
		WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
		kSelClass, L"",
		WS_POPUP,
		vx, vy, vw, vh,
		nullptr, nullptr, g_inst, nullptr);
	BuildDimmedBase();
	ShowWindow(g_sel, SW_SHOW);
	UpdateWindow(g_sel);
	// First full blit of dimmed desktop.
	{
		HDC hdc = GetDC(g_sel);
		BitBlt(hdc, 0, 0, g_selState.back.w, g_selState.back.h,
			g_selState.back.memDc, 0, 0, SRCCOPY);
		ReleaseDC(g_sel, hdc);
	}
	SetForegroundWindow(g_sel);
	SetFocus(g_sel);
}

void CancelSelection()
{
	if (g_sel) {
		DestroyWindow(g_sel);
		g_sel = nullptr;
	}
	g_selState.desktop.reset();
	g_selState.back.reset();
	ShowOrb();
}

void RunOcrAsync(std::vector<std::uint8_t> pixels, int w, int h)
{
	const std::uint32_t gen = ++g_ocrGen;
	std::thread([pixels = std::move(pixels), w, h, gen]() mutable {
		OcrResult result = RecognizeBgra(w, h, pixels.data(), pixels.size());
		pixels.clear();
		pixels.shrink_to_fit();
		auto* heap = new OcrResult(std::move(result));
		if (!PostMessageW(g_orb, kOcrDoneMsg, static_cast<WPARAM>(gen), reinterpret_cast<LPARAM>(heap))) {
			delete heap;
		}
	}).detach();
}

void FinishSelection(const RECT& screenRc)
{
	// Prefer pixels already in the frozen desktop snapshot (no overlay in shot).
	std::vector<std::uint8_t> pixels;
	int w = 0, h = 0;
	const int localL = screenRc.left - g_selState.originX;
	const int localT = screenRc.top - g_selState.originY;
	const int localR = screenRc.right - g_selState.originX;
	const int localB = screenRc.bottom - g_selState.originY;
	w = localR - localL;
	h = localB - localT;

	bool ok = false;
	if (g_selState.desktop.bits && w >= 2 && h >= 2
		&& localL >= 0 && localT >= 0
		&& localR <= g_selState.desktop.w && localB <= g_selState.desktop.h) {
		pixels.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
		const auto* src = g_selState.desktop.pixels();
		for (int y = 0; y < h; ++y) {
			const std::uint8_t* row = src
				+ (static_cast<size_t>(localT + y) * static_cast<size_t>(g_selState.desktop.w)
					+ static_cast<size_t>(localL)) * 4;
			memcpy(pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(w) * 4,
				row, static_cast<size_t>(w) * 4);
		}
		for (size_t i = 3; i < pixels.size(); i += 4) {
			pixels[i] = 255;
		}
		ok = true;
	}

	if (g_sel) {
		DestroyWindow(g_sel);
		g_sel = nullptr;
	}
	g_selState.desktop.reset();
	g_selState.back.reset();

	if (!ok) {
		// Fallback live capture after overlay is gone.
		Sleep(30);
		ok = CaptureRectBgra(screenRc, pixels, w, h);
	}

	ShowOrb();
	if (!ok) {
		ShowToast(L"OCR 识别失败");
		return;
	}
	RunOcrAsync(std::move(pixels), w, h);
}

// ---- floating orb (UpdateLayeredWindow, drag without repaint) ----

struct OrbState {
	bool dragging{ false };
	bool moved{ false };
	POINT dragStartScreen{ 0, 0 };
	POINT winOrigin{ 0, 0 };
	int size{ 52 };
	Dib dib;
	bool dibReady{ false };
};

OrbState g_orbState{};

void RenderOrbBitmap(int size)
{
	HDC screen = GetDC(nullptr);
	if (!g_orbState.dib.create(screen, size, size)) {
		ReleaseDC(nullptr, screen);
		g_orbState.dibReady = false;
		return;
	}
	ReleaseDC(nullptr, screen);

	// Clear transparent.
	memset(g_orbState.dib.bits, 0, static_cast<size_t>(size) * static_cast<size_t>(size) * 4);

	const int cx = size / 2;
	const int cy = size / 2;
	const int r = size / 2 - DpiScale(nullptr, 2);

	// Soft circle with premultiplied alpha in BGRA.
	auto* px = g_orbState.dib.pixels();
	const float rf = static_cast<float>(r);
	for (int y = 0; y < size; ++y) {
		for (int x = 0; x < size; ++x) {
			const float dx = static_cast<float>(x) + 0.5f - static_cast<float>(cx);
			const float dy = static_cast<float>(y) + 0.5f - static_cast<float>(cy);
			const float d = std::sqrt(dx * dx + dy * dy);
			float a = 0.f;
			if (d <= rf - 1.0f) {
				a = 1.f;
			}
			else if (d < rf + 0.5f) {
				a = std::clamp(rf + 0.5f - d, 0.f, 1.f);
			}
			if (a <= 0.f) {
				continue;
			}
			// Blue glass-ish fill.
			const float edge = std::clamp((rf - d) / rf, 0.f, 1.f);
			const unsigned cr = static_cast<unsigned>(45 + 40 * edge);
			const unsigned cg = static_cast<unsigned>(120 + 50 * edge);
			const unsigned cb = static_cast<unsigned>(220);
			const unsigned ca = static_cast<unsigned>(a * 230.f); // slightly translucent
			// Premultiplied
			const unsigned pr = (cr * ca) / 255;
			const unsigned pg = (cg * ca) / 255;
			const unsigned pb = (cb * ca) / 255;
			const size_t i = (static_cast<size_t>(y) * static_cast<size_t>(size) + static_cast<size_t>(x)) * 4;
			px[i + 0] = static_cast<std::uint8_t>(pb);
			px[i + 1] = static_cast<std::uint8_t>(pg);
			px[i + 2] = static_cast<std::uint8_t>(pr);
			px[i + 3] = static_cast<std::uint8_t>(ca);
		}
	}

	// Draw "文" with GDI then fix alpha (simple center stamp).
	SetBkMode(g_orbState.dib.memDc, TRANSPARENT);
	SetTextColor(g_orbState.dib.memDc, RGB(255, 255, 255));
	HFONT font = CreateFontW(
		DpiScale(nullptr, 20), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
		DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
	HGDIOBJ oldF = SelectObject(g_orbState.dib.memDc, font);
	RECT tr{ 0, 0, size, size };
	// GDI text writes opaque RGB with alpha 0 on DIB — re-premultiply white text over ball.
	// Simpler approach: draw text to temp, then composite.
	Dib textDib;
	HDC scr2 = GetDC(nullptr);
	textDib.create(scr2, size, size);
	ReleaseDC(nullptr, scr2);
	if (textDib.bits) {
		memset(textDib.bits, 0, static_cast<size_t>(size) * size * 4);
		SetBkMode(textDib.memDc, TRANSPARENT);
		SetTextColor(textDib.memDc, RGB(255, 255, 255));
		HGDIOBJ oldF2 = SelectObject(textDib.memDc, font);
		DrawTextW(textDib.memDc, L"文", -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
		SelectObject(textDib.memDc, oldF2);
		auto* tp = textDib.pixels();
		for (int y = 0; y < size; ++y) {
			for (int x = 0; x < size; ++x) {
				const size_t i = (static_cast<size_t>(y) * size + x) * 4;
				// GDI leaves text as non-zero RGB on zero bg roughly.
				const unsigned lum = tp[i] | tp[i + 1] | tp[i + 2];
				if (!lum) {
					continue;
				}
				// Only stamp where orb already has alpha.
				if (px[i + 3] == 0) {
					continue;
				}
				const unsigned ta = (std::min)(255u, lum);
				// Over white premultiplied onto existing premultiplied pixel.
				const unsigned oa = px[i + 3];
				const unsigned outA = ta + (oa * (255 - ta)) / 255;
				const auto blend = [&](unsigned src, unsigned dst) {
					return static_cast<std::uint8_t>((src * ta + dst * (255 - ta)) / 255);
				};
				// white source premultiplied = ta
				px[i + 0] = blend(ta, px[i + 0]);
				px[i + 1] = blend(ta, px[i + 1]);
				px[i + 2] = blend(ta, px[i + 2]);
				px[i + 3] = static_cast<std::uint8_t>(outA);
			}
		}
	}
	SelectObject(g_orbState.dib.memDc, oldF);
	DeleteObject(font);
	g_orbState.dibReady = g_orbState.dib.bits != nullptr;
	g_orbState.size = size;
}

void PresentOrb(HWND hwnd, int x, int y)
{
	if (!g_orbState.dibReady) {
		return;
	}
	POINT ptDst{ x, y };
	SIZE size{ g_orbState.size, g_orbState.size };
	POINT ptSrc{ 0, 0 };
	BLENDFUNCTION bf{};
	bf.BlendOp = AC_SRC_OVER;
	bf.SourceConstantAlpha = 255;
	bf.AlphaFormat = AC_SRC_ALPHA;
	UpdateLayeredWindow(
		hwnd, nullptr, &ptDst, &size,
		g_orbState.dib.memDc, &ptSrc,
		0, &bf, ULW_ALPHA);
}

void SnapOrbToEdge(HWND hwnd)
{
	RECT wr{};
	GetWindowRect(hwnd, &wr);
	const int w = wr.right - wr.left;
	const int h = wr.bottom - wr.top;
	HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
	MONITORINFO mi{ sizeof(mi) };
	GetMonitorInfoW(mon, &mi);
	const RECT& wa = mi.rcWork;

	int x = wr.left;
	int y = wr.top;
	const int margin = DpiScale(hwnd, 4);
	const int half = w / 2;

	if (x + half < wa.left + half) {
		x = wa.left - half + margin;
	}
	else if (x + half > wa.right - half) {
		x = wa.right - half - margin;
	}
	if (y < wa.top + margin) {
		y = wa.top + margin;
	}
	else if (y + h > wa.bottom - margin) {
		y = wa.bottom - h - margin;
	}
	PresentOrb(hwnd, x, y);
}

LRESULT CALLBACK OrbProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	switch (msg) {
	case WM_LBUTTONDOWN: {
		g_orbState.dragging = true;
		g_orbState.moved = false;
		GetCursorPos(&g_orbState.dragStartScreen);
		RECT wr{};
		GetWindowRect(hwnd, &wr);
		g_orbState.winOrigin = { wr.left, wr.top };
		SetCapture(hwnd);
		return 0;
	}
	case WM_MOUSEMOVE: {
		if (g_orbState.dragging) {
			POINT pt{};
			GetCursorPos(&pt);
			const int dx = pt.x - g_orbState.dragStartScreen.x;
			const int dy = pt.y - g_orbState.dragStartScreen.y;
			if (std::abs(dx) + std::abs(dy) > DpiScale(hwnd, 3)) {
				g_orbState.moved = true;
			}
			// Move layered window via UpdateLayeredWindow only — no WM_PAINT.
			PresentOrb(hwnd, g_orbState.winOrigin.x + dx, g_orbState.winOrigin.y + dy);
		}
		return 0;
	}
	case WM_LBUTTONUP: {
		if (g_orbState.dragging) {
			g_orbState.dragging = false;
			ReleaseCapture();
			if (g_orbState.moved) {
				SnapOrbToEdge(hwnd);
			}
			else {
				HideOrb();
				StartSelection();
			}
		}
		return 0;
	}
	case WM_RBUTTONUP:
		PostQuitMessage(0);
		return 0;
	case WM_SETCURSOR:
		if (LOWORD(lParam) == HTCLIENT) {
			SetCursor(LoadCursorW(nullptr, IDC_HAND));
			return TRUE;
		}
		break;
	case WM_NCHITTEST: {
		// Only the circular area is interactive.
		POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
		ScreenToClient(hwnd, &pt);
		const int cx = g_orbState.size / 2;
		const int cy = g_orbState.size / 2;
		const int dx = pt.x - cx;
		const int dy = pt.y - cy;
		const int r = g_orbState.size / 2 - 2;
		if (dx * dx + dy * dy <= r * r) {
			return HTCLIENT;
		}
		return HTTRANSPARENT;
	}
	case kOcrDoneMsg: {
		const auto gen = static_cast<std::uint32_t>(wParam);
		auto* result = reinterpret_cast<OcrResult*>(lParam);
		if (!result) {
			return 0;
		}
		if (gen == g_ocrGen.load()) {
			if (result->status == OcrStatus::Ok) {
				SetClipboardText(result->text);
			}
			ShowOcrToast(result->status);
		}
		delete result;
		return 0;
	}
	case WM_DESTROY:
		g_orbState.dib.reset();
		g_orbState.dibReady = false;
		g_orb = nullptr;
		PostQuitMessage(0);
		return 0;
	default:
		break;
	}
	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void ShowOrb()
{
	if (!g_orb) {
		return;
	}
	RECT wr{};
	GetWindowRect(g_orb, &wr);
	PresentOrb(g_orb, wr.left, wr.top);
	ShowWindow(g_orb, SW_SHOWNOACTIVATE);
}

void HideOrb()
{
	if (g_orb) {
		ShowWindow(g_orb, SW_HIDE);
	}
}

void CreateOrb()
{
	const int size = DpiScale(nullptr, 52);
	RenderOrbBitmap(size);

	RECT work{};
	SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
	const int x = work.right - size - DpiScale(nullptr, 16);
	const int y = work.bottom - size - DpiScale(nullptr, 96);

	g_orb = CreateWindowExW(
		WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_NOACTIVATE,
		kOrbClass, L"SnapOcr",
		WS_POPUP,
		x, y, size, size,
		nullptr, nullptr, g_inst, nullptr);
	PresentOrb(g_orb, x, y);
	ShowWindow(g_orb, SW_SHOWNOACTIVATE);
}

bool RegisterClasses(HINSTANCE inst)
{
	WNDCLASSEXW wc{ sizeof(wc) };
	wc.hInstance = inst;
	wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	wc.hbrBackground = nullptr;
	wc.style = CS_HREDRAW | CS_VREDRAW;

	wc.lpfnWndProc = OrbProc;
	wc.lpszClassName = kOrbClass;
	if (!RegisterClassExW(&wc)) {
		return false;
	}

	wc.lpfnWndProc = SelProc;
	wc.lpszClassName = kSelClass;
	wc.hCursor = LoadCursorW(nullptr, IDC_CROSS);
	// No CS_HREDRAW/VREDRAW for selection — we present ourselves.
	wc.style = 0;
	if (!RegisterClassExW(&wc)) {
		return false;
	}

	wc.lpfnWndProc = ToastProc;
	wc.lpszClassName = kToastClass;
	wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	wc.style = 0;
	if (!RegisterClassExW(&wc)) {
		return false;
	}
	return true;
}

} // namespace

int APIENTRY wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int)
{
	g_inst = inst;
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

	if (!RegisterClasses(inst)) {
		return 1;
	}
	CreateOrb();

	MSG msg{};
	while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}

	if (g_sel) {
		DestroyWindow(g_sel);
	}
	if (g_toast) {
		DestroyWindow(g_toast);
	}
	OcrShutdown();
	return static_cast<int>(msg.wParam);
}
