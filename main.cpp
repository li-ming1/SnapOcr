// SnapOcr — orb → select → OCR → clipboard
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ocr.h"

namespace {

constexpr wchar_t kOrbCls[] = L"SnapOcr.Orb", kSelCls[] = L"SnapOcr.Select", kToastCls[] = L"SnapOcr.Toast";
constexpr UINT kDone = WM_APP + 1, kTimer = 1, kIdleUnload = 2;
constexpr unsigned kDim = 140;
constexpr UINT kIdleUnloadMs = 8000; // free ORT after idle

HINSTANCE g_inst{};
HWND g_orb{}, g_sel{}, g_toast{};
std::atomic<uint32_t> g_gen{ 0 };

int Dpi(HWND h, int px) { return MulDiv(px, (int)GetDpiForWindow(h ? h : GetDesktopWindow()), 96); }

void CenterNear(HWND h, int w, int ht) {
	POINT p{}; GetCursorPos(&p);
	SetWindowPos(h, HWND_TOPMOST, p.x - w / 2, p.y - ht - Dpi(h, 24), w, ht, SWP_SHOWWINDOW | SWP_NOACTIVATE);
}

void ClipText(std::wstring_view t) {
	if (!OpenClipboard(nullptr)) return;
	EmptyClipboard();
	size_t n = (t.size() + 1) * sizeof(wchar_t);
	HGLOBAL m = GlobalAlloc(GMEM_MOVEABLE, n);
	if (!m) { CloseClipboard(); return; }
	if (void* p = GlobalLock(m)) {
		std::memcpy(p, t.data(), t.size() * sizeof(wchar_t));
		((wchar_t*)p)[t.size()] = 0;
		GlobalUnlock(m);
		SetClipboardData(CF_UNICODETEXT, m);
	} else GlobalFree(m);
	CloseClipboard();
}

void Opaque(uint8_t* d, size_t n) noexcept {
	for (auto *p = (uint32_t*)d, *e = p + n / 4; p != e; ++p) *p |= 0xFF000000u;
}

struct Dib {
	HBITMAP bmp{}; void* bits{}; int w{}, h{}; HDC dc{};
	~Dib() { reset(); }
	Dib() = default;
	Dib(const Dib&) = delete; Dib& operator=(const Dib&) = delete;
	Dib(Dib&& o) noexcept
		: bmp(std::exchange(o.bmp, nullptr)), bits(std::exchange(o.bits, nullptr)),
		  w(std::exchange(o.w, 0)), h(std::exchange(o.h, 0)), dc(std::exchange(o.dc, nullptr)) {}
	Dib& operator=(Dib&& o) noexcept {
		if (this != &o) {
			reset();
			bmp = std::exchange(o.bmp, nullptr); bits = std::exchange(o.bits, nullptr);
			w = std::exchange(o.w, 0); h = std::exchange(o.h, 0); dc = std::exchange(o.dc, nullptr);
		}
		return *this;
	}
	void reset() noexcept {
		if (dc) DeleteDC(dc);
		if (bmp) DeleteObject(bmp);
		bmp = nullptr; bits = nullptr; dc = nullptr; w = h = 0;
	}
	bool create(HDC ref, int W, int H) {
		reset();
		if (W <= 0 || H <= 0) return false;
		BITMAPINFO bi{}; bi.bmiHeader = { sizeof(BITMAPINFOHEADER), W, -H, 1, 32, BI_RGB };
		dc = CreateCompatibleDC(ref);
		if (!dc) return false;
		bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
		if (!bmp || !bits) { reset(); return false; }
		SelectObject(dc, bmp); w = W; h = H;
		return true;
	}
	uint8_t* px() const noexcept { return (uint8_t*)bits; }
	explicit operator bool() const noexcept { return bits != nullptr; }
};

bool Capture(const RECT& rc, std::vector<uint8_t>& out, int& ow, int& oh) {
	int W = rc.right - rc.left, H = rc.bottom - rc.top;
	if (W < 2 || H < 2) return false;
	HDC scr = GetDC(nullptr);
	if (!scr) return false;
	Dib d;
	if (!d.create(scr, W, H)) { ReleaseDC(nullptr, scr); return false; }
	BitBlt(d.dc, 0, 0, W, H, scr, rc.left, rc.top, SRCCOPY | CAPTUREBLT);
	ReleaseDC(nullptr, scr);
	out.resize((size_t)W * H * 4);
	std::memcpy(out.data(), d.bits, out.size());
	Opaque(out.data(), out.size());
	ow = W; oh = H;
	return true;
}

// ---- toast ----
void HideToast() { if (g_toast) { KillTimer(g_toast, kTimer); ShowWindow(g_toast, SW_HIDE); } }

LRESULT CALLBACK ToastProc(HWND h, UINT m, WPARAM w, LPARAM l) {
	if (m == WM_TIMER && w == kTimer) { HideToast(); return 0; }
	if (m == WM_PAINT) {
		PAINTSTRUCT ps; HDC hdc = BeginPaint(h, &ps);
		RECT rc; GetClientRect(h, &rc);
		HBRUSH br = CreateSolidBrush(RGB(32, 32, 36));
		FillRect(hdc, &rc, br); DeleteObject(br);
		SetBkMode(hdc, TRANSPARENT); SetTextColor(hdc, RGB(240, 240, 240));
		if (auto* t = (const wchar_t*)GetWindowLongPtrW(h, GWLP_USERDATA))
			DrawTextW(hdc, t, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
		EndPaint(h, &ps); return 0;
	}
	return m == WM_NCHITTEST ? HTTRANSPARENT : DefWindowProcW(h, m, w, l);
}

void Toast(const wchar_t* t) {
	if (!g_toast) {
		g_toast = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_NOACTIVATE,
			kToastCls, L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, g_inst, nullptr);
		SetLayeredWindowAttributes(g_toast, 0, 230, LWA_ALPHA);
	}
	SetWindowLongPtrW(g_toast, GWLP_USERDATA, (LONG_PTR)t);
	HDC hdc = GetDC(g_toast); SIZE sz{};
	GetTextExtentPoint32W(hdc, t, (int)wcslen(t), &sz); ReleaseDC(g_toast, hdc);
	CenterNear(g_toast, sz.cx + Dpi(g_toast, 28), sz.cy + Dpi(g_toast, 16));
	InvalidateRect(g_toast, nullptr, TRUE);
	SetTimer(g_toast, kTimer, 1800, nullptr);
}

void OcrToast(OcrStatus s) {
	Toast(s == OcrStatus::Ok ? L"已复制到剪贴板"
		: s == OcrStatus::Empty ? L"未识别到文字"
		: s == OcrStatus::Unavailable ? L"OCR 不可用" : L"OCR 识别失败");
}

// ---- selection ----
struct Sel {
	bool drag{}, has{};
	POINT a{}, b{};
	RECT last{};
	int ox{}, oy{};
	Dib desk, back;
} gS;

void ShowOrb(); void HideOrb();
void Finish(const RECT&); void Cancel();

RECT Norm(POINT p, POINT q) noexcept {
	return { (std::min)(p.x, q.x), (std::min)(p.y, q.y), (std::max)(p.x, q.x), (std::max)(p.y, q.y) };
}

void Inflate(RECT& r, int pad, int mw, int mh) noexcept {
	r.left = (std::max)(0L, r.left - pad);
	r.top = (std::max)(0L, r.top - pad);
	r.right = (std::min)((LONG)mw, r.right + pad);
	r.bottom = (std::min)((LONG)mh, r.bottom + pad);
}

void Dim(const RECT& a) {
	auto* d = (uint32_t*)gS.back.bits;
	auto* s = (const uint32_t*)gS.desk.bits;
	if (!d || !s) return;
	int st = gS.back.w;
	for (LONG y = a.top; y < a.bottom; ++y) {
		size_t row = (size_t)y * st;
		for (LONG x = a.left; x < a.right; ++x) {
			uint32_t c = s[row + x];
			d[row + x] = (c & 0xFF000000u)
				| ((((c >> 16) & 0xFF) * kDim) >> 8 << 16)
				| ((((c >> 8) & 0xFF) * kDim) >> 8 << 8)
				| (((c & 0xFF) * kDim) >> 8);
		}
	}
}

void Clear(const RECT& a) {
	auto* d = (uint32_t*)gS.back.bits;
	auto* s = (const uint32_t*)gS.desk.bits;
	if (!d || !s) return;
	size_t rb = (size_t)(a.right - a.left) * 4;
	for (LONG y = a.top; y < a.bottom; ++y) {
		size_t o = (size_t)y * gS.back.w + a.left;
		std::memcpy(d + o, s + o, rb);
	}
}

void Chrome(HDC hdc, const RECT& r, HWND h) {
	int bd = (std::max)(2, Dpi(h, 2));
	HPEN pen = CreatePen(PS_SOLID, bd, RGB(64, 158, 255));
	auto op = SelectObject(hdc, pen), ob = SelectObject(hdc, GetStockObject(NULL_BRUSH));
	Rectangle(hdc, r.left, r.top, r.right, r.bottom);
	SelectObject(hdc, ob); SelectObject(hdc, op); DeleteObject(pen);
	wchar_t lab[40];
	wsprintfW(lab, L"%d × %d", r.right - r.left, r.bottom - r.top);
	int n = lstrlenW(lab), ly = (std::max)((int)r.top - Dpi(h, 22), 4);
	SetBkMode(hdc, TRANSPARENT);
	SetTextColor(hdc, 0); TextOutW(hdc, r.left + 7, ly + 1, lab, n);
	SetTextColor(hdc, RGB(255, 255, 255)); TextOutW(hdc, r.left + 6, ly, lab, n);
}

void Present(HWND h) {
	if (!gS.desk || !gS.back) return;
	RECT sel{}; bool has = false;
	if (gS.drag || gS.has) {
		sel = Norm(gS.a, gS.b);
		has = sel.right > sel.left && sel.bottom > sel.top;
	}
	int pad = Dpi(h, 28);
	RECT dirty{}; bool ok = false;
	if (gS.has) { dirty = gS.last; Inflate(dirty, pad, gS.back.w, gS.back.h); ok = true; }
	if (has) {
		RECT n = sel; Inflate(n, pad, gS.back.w, gS.back.h);
		if (ok) {
			dirty.left = (std::min)(dirty.left, n.left); dirty.top = (std::min)(dirty.top, n.top);
			dirty.right = (std::max)(dirty.right, n.right); dirty.bottom = (std::max)(dirty.bottom, n.bottom);
		} else { dirty = n; ok = true; }
	}
	HDC hdc = GetDC(h); if (!hdc) return;
	if (ok && dirty.right > dirty.left) {
		Dim(dirty);
		if (has) {
			RECT c{ (std::max)(0L, sel.left), (std::max)(0L, sel.top),
				(std::min)((LONG)gS.back.w, sel.right), (std::min)((LONG)gS.back.h, sel.bottom) };
			if (c.right > c.left && c.bottom > c.top) { Clear(c); Chrome(gS.back.dc, sel, h); }
		}
		BitBlt(hdc, dirty.left, dirty.top, dirty.right - dirty.left, dirty.bottom - dirty.top,
			gS.back.dc, dirty.left, dirty.top, SRCCOPY);
	} else BitBlt(hdc, 0, 0, gS.back.w, gS.back.h, gS.back.dc, 0, 0, SRCCOPY);
	ReleaseDC(h, hdc);
	gS.has = has;
	gS.last = has ? sel : RECT{};
}

void Tear() {
	if (g_sel) { DestroyWindow(g_sel); g_sel = nullptr; }
	gS.desk.reset(); gS.back.reset();
}

LRESULT CALLBACK SelProc(HWND h, UINT m, WPARAM w, LPARAM l) {
	switch (m) {
	case WM_LBUTTONDOWN:
		gS.drag = true; gS.a = gS.b = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
		SetCapture(h); Present(h); return 0;
	case WM_MOUSEMOVE:
		if (gS.drag) { gS.b = { GET_X_LPARAM(l), GET_Y_LPARAM(l) }; Present(h); }
		return 0;
	case WM_LBUTTONUP:
		if (gS.drag) {
			gS.drag = false; ReleaseCapture();
			gS.b = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
			RECT r = Norm(gS.a, gS.b);
			RECT scr{ r.left + gS.ox, r.top + gS.oy, r.right + gS.ox, r.bottom + gS.oy };
			if (scr.right - scr.left >= 2 && scr.bottom - scr.top >= 2) Finish(scr);
			else Cancel();
		}
		return 0;
	case WM_RBUTTONUP: Cancel(); return 0;
	case WM_KEYDOWN: if (w == VK_ESCAPE) { Cancel(); return 0; } break;
	case WM_ERASEBKGND: return 1;
	case WM_PAINT: { PAINTSTRUCT ps; BeginPaint(h, &ps); Present(h); EndPaint(h, &ps); return 0; }
	case WM_SETCURSOR: SetCursor(LoadCursorW(nullptr, IDC_CROSS)); return TRUE;
	case WM_DESTROY: gS.desk.reset(); gS.back.reset(); g_sel = nullptr; return 0;
	}
	return DefWindowProcW(h, m, w, l);
}

void StartSel() {
	if (g_sel) return;
	// Only the monitor under cursor — avoids dual-4K virtual-screen 2× bitmaps (~100MB+).
	POINT cur{}; GetCursorPos(&cur);
	HMONITOR mon = MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST);
	MONITORINFO mi{ sizeof(mi) };
	GetMonitorInfoW(mon, &mi);
	const RECT& rc = mi.rcMonitor;
	int vx = rc.left, vy = rc.top, vw = rc.right - rc.left, vh = rc.bottom - rc.top;
	gS = {}; gS.ox = vx; gS.oy = vy;
	HDC scr = GetDC(nullptr);
	if (!scr) { ShowOrb(); return; }
	if (!gS.desk.create(scr, vw, vh) || !gS.back.create(scr, vw, vh)) {
		gS.desk.reset(); gS.back.reset();
		ReleaseDC(nullptr, scr); ShowOrb(); Toast(L"OCR 识别失败"); return;
	}
	BitBlt(gS.desk.dc, 0, 0, vw, vh, scr, vx, vy, SRCCOPY | CAPTUREBLT);
	ReleaseDC(nullptr, scr);
	g_sel = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kSelCls, L"", WS_POPUP,
		vx, vy, vw, vh, nullptr, nullptr, g_inst, nullptr);
	// Dim via GDI darken pass is heavy; still one-time full frame on single monitor.
	Dim({ 0, 0, gS.back.w, gS.back.h });
	ShowWindow(g_sel, SW_SHOW); UpdateWindow(g_sel);
	SetForegroundWindow(g_sel); SetFocus(g_sel);
}

void Cancel() { Tear(); ShowOrb(); }

struct OcrJob {
	std::vector<uint8_t> px;
	int w, h;
	uint32_t gen;
};

DWORD WINAPI OcrThread(void* p) {
	auto* job = static_cast<OcrJob*>(p);
	// Keep UI/system responsive — one ORT thread already; lower this worker too.
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
	auto* heap = new OcrResult(RecognizeBgra(job->w, job->h, job->px.data(), job->px.size()));
	job->px.clear(); job->px.shrink_to_fit();
	if (!PostMessageW(g_orb, kDone, (WPARAM)job->gen, (LPARAM)heap)) delete heap;
	delete job;
	return 0;
}

void OcrAsync(std::vector<uint8_t> px, int w, int h) {
	if (g_orb) KillTimer(g_orb, kIdleUnload);
	auto* job = new OcrJob{ std::move(px), w, h, ++g_gen };
	// Small stack — OCR uses heap for tensors.
	if (HANDLE th = CreateThread(nullptr, 256 * 1024, OcrThread, job, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr))
		CloseHandle(th);
	else delete job;
}

void ScheduleIdleUnload() {
	if (g_orb) SetTimer(g_orb, kIdleUnload, kIdleUnloadMs, nullptr);
}

void Finish(const RECT& scr) {
	std::vector<uint8_t> px; int w = 0, h = 0;
	int L = scr.left - gS.ox, T = scr.top - gS.oy, R = scr.right - gS.ox, B = scr.bottom - gS.oy;
	w = R - L; h = B - T;
	bool ok = false;
	if (gS.desk && w >= 2 && h >= 2 && L >= 0 && T >= 0 && R <= gS.desk.w && B <= gS.desk.h) {
		px.resize((size_t)w * h * 4);
		size_t rb = (size_t)w * 4, ss = (size_t)gS.desk.w * 4;
		auto* dst = px.data();
		auto* row = gS.desk.px() + (size_t)T * ss + (size_t)L * 4;
		for (int y = 0; y < h; ++y) { std::memcpy(dst, row, rb); dst += rb; row += ss; }
		Opaque(px.data(), px.size());
		ok = true;
	}
	Tear();
	if (!ok) { Sleep(30); ok = Capture(scr, px, w, h); }
	ShowOrb();
	if (!ok) Toast(L"OCR 识别失败");
	else OcrAsync(std::move(px), w, h);
}

// ---- orb ----
struct Orb {
	bool drag{}, moved{};
	POINT d0{}, w0{};
	int size{ 52 };
	Dib dib;
	bool ready{};
} gO;

void BlendText(uint8_t* px, const uint8_t* tp, int n) {
	for (int i = 0, N = n * n; i < N; ++i) {
		size_t o = (size_t)i * 4;
		unsigned lum = tp[o] | tp[o + 1] | tp[o + 2];
		if (!lum || !px[o + 3]) continue;
		unsigned ta = (std::min)(255u, lum), oa = px[o + 3], inv = 255 - ta;
		px[o] = (uint8_t)((ta * ta + px[o] * inv) / 255);
		px[o + 1] = (uint8_t)((ta * ta + px[o + 1] * inv) / 255);
		px[o + 2] = (uint8_t)((ta * ta + px[o + 2] * inv) / 255);
		px[o + 3] = (uint8_t)(ta + oa * inv / 255);
	}
}

void RenderOrb(int size) {
	HDC scr = GetDC(nullptr);
	if (!gO.dib.create(scr, size, size)) { ReleaseDC(nullptr, scr); gO.ready = false; return; }
	ReleaseDC(nullptr, scr);
	std::memset(gO.dib.bits, 0, (size_t)size * size * 4);
	int cx = size / 2, cy = size / 2, r = size / 2 - Dpi(nullptr, 2);
	auto* px = gO.dib.px(); float rf = (float)r, r2 = rf * rf;
	// Soft circle: only visit bbox
	int x0 = (std::max)(0, cx - r - 1), x1 = (std::min)(size, cx + r + 2);
	int y0 = (std::max)(0, cy - r - 1), y1 = (std::min)(size, cy + r + 2);
	for (int y = y0; y < y1; ++y)
		for (int x = x0; x < x1; ++x) {
			float dx = x + .5f - cx, dy = y + .5f - cy, d2 = dx * dx + dy * dy;
			if (d2 > (rf + .5f) * (rf + .5f)) continue;
			float d = std::sqrt(d2), a = d <= rf - 1.f ? 1.f : std::clamp(rf + .5f - d, 0.f, 1.f);
			if (a <= 0.f) continue;
			float e = std::clamp((rf - d) / rf, 0.f, 1.f);
			unsigned ca = (unsigned)(a * 230.f);
			unsigned cr = (unsigned)(45 + 40 * e), cg = (unsigned)(120 + 50 * e);
			size_t i = ((size_t)y * size + x) * 4;
			px[i] = (uint8_t)((220 * ca) / 255); px[i + 1] = (uint8_t)((cg * ca) / 255);
			px[i + 2] = (uint8_t)((cr * ca) / 255); px[i + 3] = (uint8_t)ca;
		}
	(void)r2;
	HFONT font = CreateFontW(Dpi(nullptr, 20), 0, 0, 0, FW_BOLD, 0, 0, 0,
		DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
	Dib text; HDC s2 = GetDC(nullptr); bool ok = text.create(s2, size, size); ReleaseDC(nullptr, s2);
	if (ok) {
		std::memset(text.bits, 0, (size_t)size * size * 4);
		SetBkMode(text.dc, TRANSPARENT); SetTextColor(text.dc, RGB(255, 255, 255));
		auto of = SelectObject(text.dc, font);
		RECT tr{ 0, 0, size, size };
		DrawTextW(text.dc, L"文", -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
		SelectObject(text.dc, of);
		BlendText(px, text.px(), size);
	}
	DeleteObject(font);
	gO.ready = (bool)gO.dib; gO.size = size;
}

void PresentOrb(HWND h, int x, int y) {
	if (!gO.ready) return;
	POINT dst{ x, y }, src{};
	SIZE sz{ gO.size, gO.size };
	BLENDFUNCTION bf{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
	UpdateLayeredWindow(h, nullptr, &dst, &sz, gO.dib.dc, &src, 0, &bf, ULW_ALPHA);
}

void Snap(HWND h) {
	RECT wr; GetWindowRect(h, &wr);
	int w = wr.right - wr.left, ht = wr.bottom - wr.top;
	MONITORINFO mi{ sizeof(mi) };
	GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
	const RECT& wa = mi.rcWork;
	int x = wr.left, y = wr.top, m = Dpi(h, 4), half = w / 2;
	if (x + half < wa.left + half) x = wa.left - half + m;
	else if (x + half > wa.right - half) x = wa.right - half - m;
	if (y < wa.top + m) y = wa.top + m;
	else if (y + ht > wa.bottom - m) y = wa.bottom - ht - m;
	PresentOrb(h, x, y);
}

LRESULT CALLBACK OrbProc(HWND h, UINT m, WPARAM w, LPARAM l) {
	switch (m) {
	case WM_LBUTTONDOWN: {
		gO.drag = true; gO.moved = false; GetCursorPos(&gO.d0);
		RECT wr; GetWindowRect(h, &wr); gO.w0 = { wr.left, wr.top };
		SetCapture(h); return 0;
	}
	case WM_MOUSEMOVE:
		if (gO.drag) {
			POINT p; GetCursorPos(&p);
			int dx = p.x - gO.d0.x, dy = p.y - gO.d0.y;
			if (std::abs(dx) + std::abs(dy) > Dpi(h, 3)) gO.moved = true;
			PresentOrb(h, gO.w0.x + dx, gO.w0.y + dy);
		}
		return 0;
	case WM_LBUTTONUP:
		if (gO.drag) {
			gO.drag = false; ReleaseCapture();
			if (gO.moved) Snap(h); else { HideOrb(); StartSel(); }
		}
		return 0;
	case WM_RBUTTONUP: PostQuitMessage(0); return 0;
	case WM_SETCURSOR:
		if (LOWORD(l) == HTCLIENT) { SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE; }
		break;
	case WM_NCHITTEST: {
		POINT p{ GET_X_LPARAM(l), GET_Y_LPARAM(l) }; ScreenToClient(h, &p);
		int c = gO.size / 2, r = c - 2, dx = p.x - c, dy = p.y - c;
		return dx * dx + dy * dy <= r * r ? HTCLIENT : HTTRANSPARENT;
	}
	case kDone: {
		auto* r = (OcrResult*)l;
		if (r) {
			if ((uint32_t)w == g_gen.load()) {
				if (r->status == OcrStatus::Ok) ClipText(r->text);
				OcrToast(r->status);
			}
			delete r;
		}
		ScheduleIdleUnload();
		return 0;
	}
	case WM_TIMER:
		if (w == kIdleUnload) {
			KillTimer(h, kIdleUnload);
			OcrUnload(); // free models/dll while idle
		}
		return 0;
	case WM_DESTROY:
		KillTimer(h, kIdleUnload);
		gO.dib.reset(); gO.ready = false; g_orb = nullptr; PostQuitMessage(0); return 0;
	}
	return DefWindowProcW(h, m, w, l);
}

void ShowOrb() {
	if (!g_orb) return;
	RECT wr; GetWindowRect(g_orb, &wr);
	PresentOrb(g_orb, wr.left, wr.top);
	ShowWindow(g_orb, SW_SHOWNOACTIVATE);
}
void HideOrb() { if (g_orb) ShowWindow(g_orb, SW_HIDE); }

void CreateOrb() {
	int size = Dpi(nullptr, 52);
	RenderOrb(size);
	RECT work{}; SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
	int x = work.right - size - Dpi(nullptr, 16);
	int y = work.bottom - size - Dpi(nullptr, 96);
	g_orb = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_NOACTIVATE,
		kOrbCls, L"SnapOcr", WS_POPUP, x, y, size, size, nullptr, nullptr, g_inst, nullptr);
	PresentOrb(g_orb, x, y);
	ShowWindow(g_orb, SW_SHOWNOACTIVATE);
}

bool Reg(HINSTANCE inst) {
	WNDCLASSEXW wc{ sizeof(wc) };
	wc.hInstance = inst; wc.hbrBackground = nullptr;
	wc.lpfnWndProc = OrbProc; wc.lpszClassName = kOrbCls;
	wc.hCursor = LoadCursorW(nullptr, IDC_ARROW); wc.style = CS_HREDRAW | CS_VREDRAW;
	if (!RegisterClassExW(&wc)) return false;
	wc.lpfnWndProc = SelProc; wc.lpszClassName = kSelCls;
	wc.hCursor = LoadCursorW(nullptr, IDC_CROSS); wc.style = 0;
	if (!RegisterClassExW(&wc)) return false;
	wc.lpfnWndProc = ToastProc; wc.lpszClassName = kToastCls;
	wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	return RegisterClassExW(&wc) != 0;
}

} // namespace

int APIENTRY wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
	g_inst = inst;
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	if (!Reg(inst)) return 1;
	CreateOrb();
	MSG msg{};
	while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
		TranslateMessage(&msg); DispatchMessageW(&msg);
	}
	if (g_sel) DestroyWindow(g_sel);
	if (g_toast) DestroyWindow(g_toast);
	OcrShutdown();
	return (int)msg.wParam;
}
