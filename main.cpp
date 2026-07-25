// SnapOcr：悬浮球 → 框选 → OCR → 剪贴板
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
#include <intrin.h>
#include <string_view>
#include <utility>
#include <vector>
#include "ocr.h"

namespace {

constexpr wchar_t kOrbCls[] = L"SnapOcr.Orb", kSelCls[] = L"SnapOcr.Select", kToastCls[] = L"SnapOcr.Toast";
constexpr UINT kDone = WM_APP + 1, kTimer = 1, kIdleUnload = 2, kIdleMs = 8000;
constexpr unsigned kDim = 140;

HINSTANCE g_inst{}; HWND g_orb{}, g_sel{}, g_toast{}; std::atomic<uint32_t> g_gen{ 0 };

int Dpi(HWND h, int px) { return MulDiv(px, (int)GetDpiForWindow(h ? h : GetDesktopWindow()), 96); }
void CenterNear(HWND h, int w, int ht) {
	POINT p{}; GetCursorPos(&p);
	SetWindowPos(h, HWND_TOPMOST, p.x - w / 2, p.y - ht - Dpi(h, 24), w, ht, SWP_SHOWWINDOW | SWP_NOACTIVATE);
}
void ClipText(std::wstring_view t) {
	if (!OpenClipboard(nullptr)) return; EmptyClipboard();
	HGLOBAL m = GlobalAlloc(GMEM_MOVEABLE, (t.size() + 1) * sizeof(wchar_t));
	if (!m) { CloseClipboard(); return; }
	if (void* p = GlobalLock(m)) {
		std::memcpy(p, t.data(), t.size() * sizeof(wchar_t));
		((wchar_t*)p)[t.size()] = 0; GlobalUnlock(m); SetClipboardData(CF_UNICODETEXT, m);
	} else GlobalFree(m);
	CloseClipboard();
}
// SSE2 批量写 alpha 不透明
void Opaque(uint8_t* d, size_t n) noexcept {
    auto* p = (uint32_t*)d; size_t c = n / 4;
    for (const __m128i am = _mm_set1_epi32(0xFF000000); c >= 4; c -= 4, p += 4)
        _mm_storeu_si128((__m128i*)p, _mm_or_si128(_mm_loadu_si128((__m128i*)p), am));
    if (c >= 2) { *(uint64_t*)p |= 0xFF000000FF000000ull; p += 2; c -= 2; }
    if (c) *p |= 0xFF000000u;
}

struct Dib {
	HBITMAP bmp{}; void* bits{}; int w{}, h{}; HDC dc{};
	~Dib() { reset(); }
	Dib() = default;
	Dib(const Dib&) = delete; Dib& operator=(const Dib&) = delete;
	Dib(Dib&& o) noexcept : bmp(o.bmp), bits(o.bits), w(o.w), h(o.h), dc(o.dc) { o.bmp = nullptr; o.dc = nullptr; }
	Dib& operator=(Dib&& o) noexcept {
		if (this != &o) {
			reset();
			bmp = std::exchange(o.bmp, nullptr); bits = std::exchange(o.bits, nullptr);
			w = std::exchange(o.w, 0); h = std::exchange(o.h, 0); dc = std::exchange(o.dc, nullptr);
		} return *this;
	}
	void reset() noexcept {
		if (dc) DeleteDC(dc); if (bmp) DeleteObject(bmp);
		bmp = nullptr; bits = nullptr; dc = nullptr; w = h = 0;
	}
	bool create(HDC ref, int W, int H) {
		reset(); if (W <= 0 || H <= 0) return false;
		BITMAPINFO bi{}; bi.bmiHeader = { sizeof(BITMAPINFOHEADER), W, -H, 1, 32, BI_RGB };
		dc = CreateCompatibleDC(ref); if (!dc) return false;
		bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
		if (!bmp || !bits) { reset(); return false; }
		SelectObject(dc, bmp); w = W; h = H; return true;
	}
	uint8_t* px() const noexcept { return (uint8_t*)bits; }
	explicit operator bool() const noexcept { return bits != nullptr; }
};

bool Capture(const RECT& rc, std::vector<uint8_t>& out, int& ow, int& oh) {
	int W = rc.right - rc.left, H = rc.bottom - rc.top; if (W < 2 || H < 2) return false;
	HDC scr = GetDC(nullptr); if (!scr) return false;
	Dib d; if (!d.create(scr, W, H)) { ReleaseDC(nullptr, scr); return false; }
	BitBlt(d.dc, 0, 0, W, H, scr, rc.left, rc.top, SRCCOPY | CAPTUREBLT); ReleaseDC(nullptr, scr);
	out.resize((size_t)W * H * 4); std::memcpy(out.data(), d.bits, out.size());
	Opaque(out.data(), out.size()); ow = W; oh = H; return true;
}

void HideToast() { if (g_toast) { KillTimer(g_toast, kTimer); ShowWindow(g_toast, SW_HIDE); } }
	LRESULT CALLBACK ToastProc(HWND h, UINT m, WPARAM w, LPARAM l) {
		if (m == WM_TIMER && w == kTimer) { HideToast(); return 0; }
		if (m == WM_PAINT) {
			PAINTSTRUCT ps; HDC hdc = BeginPaint(h, &ps); RECT rc; GetClientRect(h, &rc);
			HBRUSH br = CreateSolidBrush(RGB(32, 32, 36)); FillRect(hdc, &rc, br); DeleteObject(br);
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
		HDC hdc = GetDC(g_toast); SIZE sz{}; GetTextExtentPoint32W(hdc, t, (int)wcslen(t), &sz); ReleaseDC(g_toast, hdc);
		CenterNear(g_toast, sz.cx + Dpi(g_toast, 28), sz.cy + Dpi(g_toast, 16));
		InvalidateRect(g_toast, nullptr, TRUE); SetTimer(g_toast, kTimer, 1200, nullptr);
	}
	void OcrToast(OcrStatus s) {
		if (s != OcrStatus::Ok) Toast(s == OcrStatus::Empty ? L"未识别到文字"
			: s == OcrStatus::Unavailable ? L"OCR 不可用" : L"OCR 识别失败");
	}

// 选区仅当前显示器
struct Sel { bool drag{}, has{}; POINT a{}, b{}; RECT last{}; int ox{}, oy{}; Dib desk, back; } gS;
void ShowOrb(); void HideOrb(); void Finish(const RECT&); void Cancel();

RECT Norm(POINT p, POINT q) noexcept {
	return { (std::min)(p.x, q.x), (std::min)(p.y, q.y), (std::max)(p.x, q.x), (std::max)(p.y, q.y) };
}
void Inflate(RECT& r, int pad, int mw, int mh) noexcept {
	r.left = (std::max)(0L, r.left - pad); r.top = (std::max)(0L, r.top - pad);
	r.right = (std::min)((LONG)mw, r.right + pad); r.bottom = (std::min)((LONG)mh, r.bottom + pad);
}
void Dim(const RECT& a) {
	auto* d = (uint32_t*)gS.back.bits; auto* s = (const uint32_t*)gS.desk.bits;
	if (!d || !s) return;
	const int st = gS.back.w; const LONG w = a.right - a.left, v4 = w & ~3;
	const __m128i mul = _mm_set1_epi16(kDim << 8), z = _mm_setzero_si128(), am = _mm_set1_epi32(0xFF000000);
	for (LONG y = a.top; y < a.bottom; ++y) {
		auto* dr = d + (size_t)y * st + a.left; auto* sr = s + (size_t)y * st + a.left;
		for (LONG x = 0; x < v4; x += 4, dr += 4, sr += 4) {
			__m128i sv = _mm_loadu_si128((const __m128i*)sr), al = _mm_and_si128(sv, am);
			__m128i dm = _mm_packus_epi16(_mm_mulhi_epu16(_mm_unpacklo_epi8(sv, z), mul),
				_mm_mulhi_epu16(_mm_unpackhi_epi8(sv, z), mul));
			_mm_storeu_si128((__m128i*)dr, _mm_or_si128(_mm_andnot_si128(am, dm), al));
		}
		for (LONG x = v4; x < w; ++x, ++dr, ++sr) {
			uint32_t c = *sr;
			*dr = (c & 0xFF000000u) | (uint32_t(((c >> 16 & 0xFF) * kDim) >> 8) << 16)
				| (uint32_t(((c >> 8 & 0xFF) * kDim) >> 8) << 8) | uint32_t((c & 0xFF) * kDim >> 8);
		}
	}
}
void Clear(const RECT& a) {
	auto* d = (uint32_t*)gS.back.bits; auto* s = (const uint32_t*)gS.desk.bits;
	if (!d || !s) return;
	size_t rb = (size_t)(a.right - a.left) * 4; int st = gS.back.w;
	for (LONG y = a.top; y < a.bottom; ++y) { size_t o = (size_t)y * st + a.left; std::memcpy(d + o, s + o, rb); }
}
void Chrome(HDC hdc, const RECT& r, HWND h) {
	int bd = (std::max)(2, Dpi(h, 2));
	HPEN pen = CreatePen(PS_SOLID, bd, RGB(64, 158, 255));
	auto op = SelectObject(hdc, pen), ob = SelectObject(hdc, GetStockObject(NULL_BRUSH));
	Rectangle(hdc, r.left, r.top, r.right, r.bottom);
	SelectObject(hdc, ob); SelectObject(hdc, op); DeleteObject(pen);
}
void Present(HWND h) {
	if (!gS.desk || !gS.back) return;
	RECT sel{}; bool has = false;
	if (gS.drag || gS.has) { sel = Norm(gS.a, gS.b); has = sel.right > sel.left && sel.bottom > sel.top; }
	int pad = Dpi(h, 6); RECT dirty{}; bool ok = false;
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
	ReleaseDC(h, hdc); gS.has = has; gS.last = has ? sel : RECT{};
}
void Tear() { if (g_sel) { DestroyWindow(g_sel); g_sel = nullptr; } gS.desk.reset(); gS.back.reset(); }
LRESULT CALLBACK SelProc(HWND h, UINT m, WPARAM w, LPARAM l) {
	switch (m) {
	case WM_LBUTTONDOWN:
		gS.drag = true; gS.a = gS.b = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
		SetCapture(h); Present(h); return 0;
	case WM_MOUSEMOVE:
		if (gS.drag) { gS.b = { GET_X_LPARAM(l), GET_Y_LPARAM(l) }; Present(h); } return 0;
	case WM_LBUTTONUP:
		if (gS.drag) {
			gS.drag = false; ReleaseCapture(); gS.b = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
			RECT r = Norm(gS.a, gS.b);
			RECT scr{ r.left + gS.ox, r.top + gS.oy, r.right + gS.ox, r.bottom + gS.oy };
			if (scr.right - scr.left >= 2 && scr.bottom - scr.top >= 2) Finish(scr); else Cancel();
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
	POINT cur{}; GetCursorPos(&cur); MONITORINFO mi{ sizeof(mi) };
	GetMonitorInfoW(MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST), &mi);
	const RECT& rc = mi.rcMonitor;
	int vx = rc.left, vy = rc.top, vw = rc.right - rc.left, vh = rc.bottom - rc.top;
	gS = {}; gS.ox = vx; gS.oy = vy;
	HDC scr = GetDC(nullptr); if (!scr) { ShowOrb(); return; }
	if (!gS.desk.create(scr, vw, vh) || !gS.back.create(scr, vw, vh)) {
		gS.desk.reset(); gS.back.reset(); ReleaseDC(nullptr, scr); ShowOrb(); Toast(L"OCR 识别失败"); return;
	}
	BitBlt(gS.desk.dc, 0, 0, vw, vh, scr, vx, vy, SRCCOPY | CAPTUREBLT); ReleaseDC(nullptr, scr);
	g_sel = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kSelCls, L"", WS_POPUP,
		vx, vy, vw, vh, nullptr, nullptr, g_inst, nullptr);
	Dim({ 0, 0, gS.back.w, gS.back.h });
	ShowWindow(g_sel, SW_SHOW); UpdateWindow(g_sel); SetForegroundWindow(g_sel); SetFocus(g_sel);
}
void Cancel() { Tear(); ShowOrb(); }

struct OcrJob { std::vector<uint8_t> px; int w, h; uint32_t gen; };
DWORD WINAPI OcrThread(void* p) {
	auto* job = static_cast<OcrJob*>(p);
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
	auto* heap = new OcrResult(RecognizeBgra(job->w, job->h, job->px.data(), job->px.size()));
		if (!PostMessageW(g_orb, kDone, (WPARAM)job->gen, (LPARAM)heap)) delete heap;
		delete job; return 0;
}
void OcrAsync(std::vector<uint8_t> px, int w, int h) {
	if (g_orb) KillTimer(g_orb, kIdleUnload);
	auto* job = new OcrJob{ std::move(px), w, h, ++g_gen };
	if (HANDLE th = CreateThread(nullptr, 256 * 1024, OcrThread, job, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr)) CloseHandle(th);
	else delete job;
}
void Finish(const RECT& scr) {
	std::vector<uint8_t> px;
	int L = scr.left - gS.ox, T = scr.top - gS.oy, R = scr.right - gS.ox, B = scr.bottom - gS.oy;
	int w = R - L, h = B - T; bool ok = false;
	if (gS.desk && w >= 2 && h >= 2 && L >= 0 && T >= 0 && R <= gS.desk.w && B <= gS.desk.h) {
		px.resize((size_t)w * h * 4);
		size_t rb = (size_t)w * 4, ss = (size_t)gS.desk.w * 4;
		auto* dst = px.data(); auto* row = gS.desk.px() + (size_t)T * ss + (size_t)L * 4;
		for (int y = 0; y < h; ++y) { std::memcpy(dst, row, rb); dst += rb; row += ss; }
		Opaque(px.data(), px.size()); ok = true;
	}
	Tear(); if (!ok) { Sleep(30); ok = Capture(scr, px, w, h); }
	ShowOrb(); if (!ok) Toast(L"OCR 识别失败"); else OcrAsync(std::move(px), w, h);
}

struct Orb { bool drag{}, moved{}, pending{}; POINT d0{}, w0{}; int dstX{}, dstY{}; Dib dib; bool ready{}; uint32_t lastT{}; } gO;

void RenderOrb(HWND h) {
	int sz = Dpi(h, 36);
	HDC scr = GetDC(nullptr);
	if (!gO.dib.create(scr, sz, sz)) { ReleaseDC(nullptr, scr); gO.ready = false; return; }
	ReleaseDC(nullptr, scr); std::memset(gO.dib.bits, 0, (size_t)sz * sz * 4);
	int cx = sz / 2, r = sz / 2 - 1; float rf = (float)r;
		auto* px = gO.dib.px();
		for (int y = 0; y < sz; ++y) {
			auto* row = px + (size_t)y * sz * 4;
			for (int x = 0; x < sz; ++x) {
				float d2 = (x + .5f - cx) * (x + .5f - cx) + (y + .5f - cx) * (y + .5f - cx);
				float a = std::clamp(rf + .5f - std::sqrt(d2), 0.f, 1.f);
				if (a <= 0.f) continue;
				unsigned ca = (unsigned)(a * 220.f);
				auto* p = row + x * 4;
				p[0] = (uint8_t)(200 * ca / 255); p[1] = (uint8_t)(128 * ca / 255); p[2] = (uint8_t)(64 * ca / 255); p[3] = (uint8_t)ca;
			}
		}
	gO.ready = (bool)gO.dib;
}
void PresentOrb(HWND h, int x, int y) {
	if (!gO.ready) return;
	uint32_t now = GetTickCount(), dt = now - gO.lastT;
	if (dt < 16) { gO.pending = true; return; }
	gO.lastT = now; gO.pending = false;
	int sz = gO.dib.w; POINT dst{ x, y }, src{}; SIZE ssz{ sz, sz };
	BLENDFUNCTION bf{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
	UpdateLayeredWindow(h, nullptr, &dst, &ssz, gO.dib.dc, &src, 0, &bf, ULW_ALPHA);
	}
void Snap(HWND h) {
	RECT wr; GetWindowRect(h, &wr);
	int w = wr.right - wr.left, ht = wr.bottom - wr.top, x = wr.left, y = wr.top, m = Dpi(h, 4), half = w / 2;
	MONITORINFO mi{ sizeof(mi) }; GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
	const RECT& wa = mi.rcWork;
	if (x + half < wa.left + half) x = wa.left - half + m;
	else if (x + half > wa.right - half) x = wa.right - half - m;
	if (y < wa.top + m) y = wa.top + m; else if (y + ht > wa.bottom - m) y = wa.bottom - ht - m;
	PresentOrb(h, x, y);
}
LRESULT CALLBACK OrbProc(HWND h, UINT m, WPARAM w, LPARAM l) {
	switch (m) {
	case WM_LBUTTONDOWN: {
			gO.drag = true; gO.moved = false; gO.pending = false; GetCursorPos(&gO.d0);
			RECT wr; GetWindowRect(h, &wr); gO.w0 = { wr.left, wr.top }; SetCapture(h); return 0;
	}
	case WM_MOUSEMOVE:
			if (gO.drag) {
				POINT p; GetCursorPos(&p);
				int dx = p.x - gO.d0.x, dy = p.y - gO.d0.y;
				if (std::abs(dx) + std::abs(dy) > Dpi(h, 3)) gO.moved = true;
				gO.dstX = gO.w0.x + dx; gO.dstY = gO.w0.y + dy;
				PresentOrb(h, gO.dstX, gO.dstY);
				if (gO.pending) SetTimer(h, 1, 1, nullptr);
			}
			return 0;
	case WM_LBUTTONUP:
			if (gO.drag) {
				gO.drag = false; ReleaseCapture(); KillTimer(h, 1);
				if (gO.pending) { gO.pending = false; gO.lastT = 0; PresentOrb(h, gO.dstX, gO.dstY); }
				if (gO.moved) Snap(h); else { HideOrb(); StartSel(); }
			}
			return 0;
	case WM_RBUTTONUP: PostQuitMessage(0); return 0;
	case WM_SETCURSOR:
			if (LOWORD(l) == HTCLIENT) { SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE; }
			break;
	case WM_NCHITTEST: {
				POINT p{ GET_X_LPARAM(l), GET_Y_LPARAM(l) }; ScreenToClient(h, &p);
				int c = gO.dib.w / 2, r = c - 2, dx = p.x - c, dy = p.y - c;
				return dx * dx + dy * dy <= r * r ? HTCLIENT : HTTRANSPARENT;
		}
	case kDone: {
			if (auto* r = (OcrResult*)l) {
				if ((uint32_t)w == g_gen.load()) { if (r->status == OcrStatus::Ok) ClipText(r->text); OcrToast(r->status); }
				delete r;
			}
			if (g_orb) SetTimer(g_orb, kIdleUnload, kIdleMs, nullptr); return 0;
	}
	case WM_TIMER:
			if (w == kIdleUnload) { KillTimer(h, kIdleUnload); OcrUnload(); }
			else if (w == 1 && gO.pending) { gO.pending = false; gO.lastT = 0; PresentOrb(h, gO.dstX, gO.dstY); KillTimer(h, 1); }
			return 0;
	case WM_DESTROY:
			KillTimer(h, kIdleUnload); KillTimer(h, 1); gO.dib.reset(); gO.ready = false; g_orb = nullptr; PostQuitMessage(0); return 0;
	}
	return DefWindowProcW(h, m, w, l);
}
void ShowOrb() {
	if (!g_orb) return; RECT wr; GetWindowRect(g_orb, &wr);
	PresentOrb(g_orb, wr.left, wr.top); ShowWindow(g_orb, SW_SHOWNOACTIVATE);
}
void HideOrb() { if (g_orb) ShowWindow(g_orb, SW_HIDE); }
void CreateOrb() {
		RenderOrb(nullptr); int sz = gO.dib.w;
		RECT work{}; SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
		int x = work.right - sz - Dpi(nullptr, 16), y = work.bottom - sz - Dpi(nullptr, 96);
		g_orb = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_NOACTIVATE,
			kOrbCls, L"SnapOcr", WS_POPUP, x, y, sz, sz, nullptr, nullptr, g_inst, nullptr);
		PresentOrb(g_orb, x, y); ShowWindow(g_orb, SW_SHOWNOACTIVATE);
	}
bool Reg(HINSTANCE inst) {
	WNDCLASSEXW wc{ sizeof(wc) }; wc.hInstance = inst; wc.hbrBackground = nullptr;
	auto reg = [&](WNDPROC p, const wchar_t* n, HCURSOR c, UINT st) {
		wc.lpfnWndProc = p; wc.lpszClassName = n; wc.hCursor = c; wc.style = st;
		return RegisterClassExW(&wc) != 0;
	};
	return reg(OrbProc, kOrbCls, LoadCursorW(nullptr, IDC_ARROW), 0)
		&& reg(SelProc, kSelCls, LoadCursorW(nullptr, IDC_CROSS), 0)
		&& reg(ToastProc, kToastCls, LoadCursorW(nullptr, IDC_ARROW), 0);
}

} // namespace

int APIENTRY wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
	g_inst = inst; SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	if (!Reg(inst)) return 1; CreateOrb();
	MSG msg{};
	while (GetMessageW(&msg, nullptr, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
	if (g_sel) DestroyWindow(g_sel); if (g_toast) DestroyWindow(g_toast);
	OcrShutdown(); return (int)msg.wParam;
}
