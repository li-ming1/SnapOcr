// PP-OCR tiny：质量默认；空闲卸载降常驻
#include "ocr.h"
#include <windows.h>
#include "onnxruntime_c_api.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

struct Lock {
	CRITICAL_SECTION cs{};
	Lock() { InitializeCriticalSection(&cs); } ~Lock() { DeleteCriticalSection(&cs); }
};
struct Guard {
	Lock& L; explicit Guard(Lock& l) : L(l) { EnterCriticalSection(&L.cs); }
	~Guard() { LeaveCriticalSection(&L.cs); } Guard(const Guard&) = delete;
};

// 质量参数禁止下调
constexpr int kDetMax = 960, kStride = 32, kMinArea = 12, kPad = 5, kDilate = 1;
constexpr float kDetT = .3f, kBoxT = .4f, kPadY = .22f, kPadX = .06f;
constexpr int kRecH = 48, kRecMaxW = 1280;
constexpr const char *kIn = "x", *kOut = "fetch_name_0";

struct Api { HMODULE mod{}; const OrtApi* ort{}; };
struct OrtVal {
	const OrtApi* a{}; OrtValue* v{};
	~OrtVal() { reset(); }
	OrtVal() = default;
	OrtVal(const OrtApi* api, OrtValue* x) : a(api), v(x) {}
	OrtVal(const OrtVal&) = delete; OrtVal& operator=(const OrtVal&) = delete;
	OrtVal(OrtVal&& o) noexcept : a(o.a), v(std::exchange(o.v, nullptr)) { o.a = nullptr; }
	OrtVal& operator=(OrtVal&& o) noexcept {
		if (this != &o) { reset(); a = o.a; v = std::exchange(o.v, nullptr); o.a = nullptr; } return *this;
	}
	void reset() { if (v && a) a->ReleaseValue(v); v = nullptr; a = nullptr; }
	OrtValue** put() { return &v; } explicit operator bool() const { return v != nullptr; }
};

Lock g_mu; Api g_api; OrtEnv* g_env{}; OrtSession *g_det{}, *g_rec{}; OrtMemoryInfo* g_mem{}; bool g_ready{};
std::vector<float> g_ten; std::vector<uint8_t> g_mask, g_tmp, g_vis; std::vector<int> g_q;
std::string g_line, g_text, g_dictBlob; std::vector<uint32_t> g_dictOff;
struct Box { int x0, y0, x1, y1; };
struct Meta { int th, tw, rh, rw; float s; };
std::vector<Box> g_boxes;
// 双线性列预计算：字节偏移 + 权重，行内复用
struct Col { int o0, o1; float ix, dx; };
std::vector<Col> g_cols;

void drop(OrtStatus* s) { if (s && g_api.ort) g_api.ort->ReleaseStatus(s); }
// 识别后仅 clear 复用容量；卸模型时 shrink 降常驻
void freeScratch(bool hard = false) {
	auto z = [&](auto& v) { v.clear(); if (hard) v.shrink_to_fit(); };
	z(g_ten); z(g_mask); z(g_tmp); z(g_vis); z(g_q); z(g_line); z(g_text); z(g_boxes); z(g_cols);
}
void zeroU8(std::vector<uint8_t>& v, size_t n) {
	if (v.size() != n) v.assign(n, 0); else std::memset(v.data(), 0, n);
}
void unloadSessions() {
	if (auto* o = g_api.ort) {
		if (g_mem) o->ReleaseMemoryInfo(g_mem); if (g_rec) o->ReleaseSession(g_rec);
		if (g_det) o->ReleaseSession(g_det); if (g_env) o->ReleaseEnv(g_env);
	}
	if (g_api.mod) FreeLibrary(g_api.mod);
	g_api = {}; g_env = nullptr; g_det = g_rec = nullptr; g_mem = nullptr; g_ready = false; freeScratch(true);
}
bool exeDir(wchar_t* o, size_t c) {
	DWORD n = GetModuleFileNameW(nullptr, o, (DWORD)c); if (!n || n >= c) return false;
	wchar_t* s = wcsrchr(o, L'\\'); if (!s) s = wcsrchr(o, L'/');
	if (!s) return false; *s = 0; return true;
}
void joinPath(wchar_t* o, size_t c, const wchar_t* d, const wchar_t* n) {
	lstrcpynW(o, d, (int)c); size_t k = wcslen(o);
	if (k + 1 < c) { o[k++] = L'\\'; o[k] = 0; }
	lstrcpynW(o + k, n, (int)(c - k));
}
bool fileOk(const wchar_t* p) {
	DWORD a = GetFileAttributesW(p);
	return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
std::wstring toWide(std::string_view u) {
	if (u.empty()) return {};
	int n = MultiByteToWideChar(CP_UTF8, 0, u.data(), (int)u.size(), nullptr, 0);
	if (n <= 0) return {}; std::wstring o((size_t)n, 0);
	MultiByteToWideChar(CP_UTF8, 0, u.data(), (int)u.size(), o.data(), n); return o;
}
bool loadDict(const wchar_t* path) {
	if (!g_dictOff.empty()) return true;
	HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE) return false;
	LARGE_INTEGER sz{};
	if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 8 << 20) { CloseHandle(h); return false; }
	std::string raw((size_t)sz.QuadPart, 0); DWORD rd = 0;
	BOOL ok = ReadFile(h, raw.data(), (DWORD)raw.size(), &rd, nullptr); CloseHandle(h);
	if (!ok || !rd) return false; raw.resize(rd);
	g_dictBlob.clear(); g_dictBlob.reserve(rd + 64); g_dictOff.clear(); g_dictOff.reserve(7000);
	const char* base = raw.data(); size_t N = raw.size(), i = 0;
	while (i < N) {
		const void* nl = std::memchr(base + i, '\n', N - i);
		size_t j = nl ? (size_t)((const char*)nl - base) : N;
		size_t len = j - i; if (len && base[i + len - 1] == '\r') --len;
		g_dictOff.push_back((uint32_t)g_dictBlob.size());
		if (!len) g_dictBlob.push_back(' '); else g_dictBlob.append(base + i, len);
		g_dictBlob.push_back(0); i = j < N ? j + 1 : j;
	}
	return !g_dictOff.empty();
}
std::string_view dictAt(int i) {
	return (i < 0 || i >= (int)g_dictOff.size()) ? std::string_view{} : g_dictBlob.data() + g_dictOff[(size_t)i];
}
bool load() {
	if (g_ready) return true;
	wchar_t dir[MAX_PATH]{}, p[4][MAX_PATH]{};
	if (!exeDir(dir, MAX_PATH)) return false;
	const wchar_t* names[] = { L"onnxruntime.dll", L"tiny_det.onnx", L"tiny_rec.onnx", L"ppocr_keys.txt" };
	for (int i = 0; i < 4; ++i) joinPath(p[i], MAX_PATH, dir, names[i]);
	if (!fileOk(p[0]) || !fileOk(p[1]) || !fileOk(p[2]) || !loadDict(p[3])) return false;
	SetDllDirectoryW(dir); g_api.mod = LoadLibraryW(p[0]); SetDllDirectoryW(nullptr);
	if (!g_api.mod) return false;
	using Fn = const OrtApiBase* (ORT_API_CALL*)();
	auto get = reinterpret_cast<Fn>(GetProcAddress(g_api.mod, "OrtGetApiBase"));
	auto* ab = get ? get() : nullptr;
	g_api.ort = ab && ab->GetApi ? ab->GetApi(ORT_API_VERSION) : nullptr;
	if (!g_api.ort && ab) g_api.ort = ab->GetApi(1);
	if (!g_api.ort) { unloadSessions(); return false; }
	OrtStatus* st = g_api.ort->CreateEnv(ORT_LOGGING_LEVEL_ERROR, "ocr", &g_env);
	if (st || !g_env) { drop(st); unloadSessions(); return false; }
	OrtSessionOptions* opts{}; st = g_api.ort->CreateSessionOptions(&opts);
	if (st || !opts) { drop(st); unloadSessions(); return false; }
	// 单线程降峰值 CPU；关 arena/pattern 降空闲
	g_api.ort->SetIntraOpNumThreads(opts, 1); g_api.ort->SetInterOpNumThreads(opts, 1);
	g_api.ort->SetSessionGraphOptimizationLevel(opts, ORT_ENABLE_BASIC);
	g_api.ort->DisableCpuMemArena(opts); g_api.ort->DisableMemPattern(opts);
	auto fail = [&](OrtStatus* s) { drop(s); if (opts) g_api.ort->ReleaseSessionOptions(opts); unloadSessions(); return false; };
	st = g_api.ort->CreateSession(g_env, p[1], opts, &g_det); if (st || !g_det) return fail(st);
	st = g_api.ort->CreateSession(g_env, p[2], opts, &g_rec);
	g_api.ort->ReleaseSessionOptions(opts); opts = nullptr; if (st || !g_rec) return fail(st);
	st = g_api.ort->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &g_mem);
	if (st || !g_mem) return fail(st); return g_ready = true;
}

// 行固定 y 的双线性 + 列预计算
struct YSamp {
	const uint8_t *r0{}, *r1{}; float iy{}, dy{};
	void set(const uint8_t* p, int w, int h, float fy) noexcept {
		fy = std::clamp(fy, 0.f, (float)(h - 1)); int y0 = (int)fy; dy = fy - y0; iy = 1.f - dy;
		const size_t s = (size_t)w * 4;
		r0 = p + (size_t)y0 * s; r1 = p + (size_t)(std::min)(y0 + 1, h - 1) * s;
	}
	__forceinline void sample(const Col& c, float& b, float& g, float& r) const noexcept {
		const uint8_t *a = r0 + c.o0, *b0 = r0 + c.o1, *c0 = r1 + c.o0, *d = r1 + c.o1;
		float w00 = c.ix * iy, w10 = c.dx * iy, w01 = c.ix * dy, w11 = c.dx * dy;
		b = a[0]*w00+b0[0]*w10+c0[0]*w01+d[0]*w11;
		g = a[1]*w00+b0[1]*w10+c0[1]*w01+d[1]*w11;
		r = a[2]*w00+b0[2]*w10+c0[2]*w01+d[2]*w11;
	}
};
void buildCols(int n, float xBase, float sx, int sw) {
	g_cols.resize((size_t)n); const float lim = (float)(sw - 1);
	for (int x = 0; x < n; ++x) {
		float fx = std::clamp(xBase + (x + .5f) * sx - .5f, 0.f, lim);
		int x0 = (int)fx, x1 = (std::min)(x0 + 1, sw - 1); float dx = fx - x0;
		g_cols[(size_t)x] = { x0 * 4, x1 * 4, 1.f - dx, dx };
	}
}

bool ortRun(OrtSession* sess, const int64_t shape[4], OrtVal& hold, float*& data, int64_t* dims, size_t& dn) {
	OrtVal in{ g_api.ort, nullptr };
	OrtStatus* st = g_api.ort->CreateTensorWithDataAsOrtValue(
		g_mem, g_ten.data(), g_ten.size() * sizeof(float),
		shape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, in.put());
	if (st || !in) { drop(st); return false; }
	const char *inN[] = { kIn }, *outN[] = { kOut };
	hold = OrtVal{ g_api.ort, nullptr };
	st = g_api.ort->Run(sess, nullptr, inN, &in.v, 1, outN, 1, hold.put());
	in.reset(); if (st || !hold) { drop(st); return false; }
	st = g_api.ort->GetTensorMutableData(hold.v, reinterpret_cast<void**>(&data));
	if (st || !data) { drop(st); return false; }
	OrtTensorTypeAndShapeInfo* info{};
	st = g_api.ort->GetTensorTypeAndShape(hold.v, &info); if (st || !info) { drop(st); return false; }
	g_api.ort->GetDimensionsCount(info, &dn); if (dn > 4) dn = 4;
	g_api.ort->GetDimensions(info, dims, dn); g_api.ort->ReleaseTensorTypeAndShapeInfo(info);
	return true;
}
// rec 全像素写满，无需清零；列权重预计算
int fillRec(const uint8_t* im, int sw, int sh, int x0, int y0, int bw, int bh) {
	if (!im || bw <= 0 || bh <= 0) return 0;
	x0 = std::clamp(x0, 0, sw); y0 = std::clamp(y0, 0, sh);
	bw = (std::min)(bw, sw - x0); bh = (std::min)(bh, sh - y0); if (bw <= 0 || bh <= 0) return 0;
	int recW = std::clamp((int)std::ceil(kRecH * (float)bw / bh), 8, kRecMaxW);
	size_t plane = (size_t)kRecH * recW; g_ten.resize(plane * 3);
	float *bp = g_ten.data(), *gp = bp + plane, *rp = gp + plane; constexpr float kS = 2.f / 255.f;
	float sx = (float)bw / recW, sy = (float)bh / kRecH;
	buildCols(recW, (float)x0, sx, sw); YSamp ys; const Col* cols = g_cols.data();
	for (int y = 0; y < kRecH; ++y) {
		ys.set(im, sw, sh, y0 + (y + .5f) * sy - .5f);
		float *bpo = bp + (size_t)y * recW, *gpo = gp + (size_t)y * recW, *rpo = rp + (size_t)y * recW;
		for (int x = 0; x < recW; ++x) {
			float b, g, r; ys.sample(cols[x], b, g, r);
			bpo[x] = b * kS - 1.f; gpo[x] = g * kS - 1.f; rpo[x] = r * kS - 1.f;
		}
	}
	return recW;
}
void ctc(const float* d, int T, int C) {
	g_line.clear(); if (!d || T <= 0 || C <= 1 || g_dictOff.empty()) return;
	g_line.reserve((size_t)T); int n = (int)g_dictOff.size(), last = 0;
	for (const float* row = d, *end = d + (size_t)T * C; row < end; row += C) {
		int mi = 0; float mp = row[0];
		const float* p = row + 1;
		for (int c = 1; c < C; ++c, ++p) if (*p > mp) { mp = *p; mi = c; }
		if (mi && mi != last && mi <= n) g_line += dictAt(mi - 1); last = mi;
	}
}
bool runRec(const uint8_t* im, int sw, int sh, int x0, int y0, int bw, int bh) {
	int recW = fillRec(im, sw, sh, x0, y0, bw, bh);
	if (recW <= 0) { g_line.clear(); return false; }
	const int64_t shape[4] = { 1, 3, kRecH, recW };
	OrtVal hold; float* od{}; int64_t dims[4]{}; size_t dn{};
	if (!ortRun(g_rec, shape, hold, od, dims, dn) || dn < 3 || dims[1] <= 0 || dims[2] <= 0) {
		g_line.clear(); return false;
	}
	ctc(od, (int)dims[1], (int)dims[2]); return !g_line.empty();
}
Meta fillDet(const uint8_t* im, int w, int h) {
	Meta m{}; if (w <= 0 || h <= 0) return m;
	int ms = (std::max)(w, h); float s = ms > kDetMax ? (float)kDetMax / ms : 1.f;
	int rw = (std::max)(1, (int)std::lround(w * s)), rh = (std::max)(1, (int)std::lround(h * s));
	int tw = ((rw + kStride - 1) / kStride) * kStride, th = ((rh + kStride - 1) / kStride) * kStride;
	size_t plane = (size_t)th * tw; g_ten.resize(plane * 3);
	// 无 stride pad 时整块写满，跳过清零
	if (tw != rw || th != rh) std::memset(g_ten.data(), 0, plane * 3 * sizeof(float));
	m = { th, tw, rh, rw, s };
	// ImageNet 归一化 CHW
	constexpr float rM = 1.f/(255.f*.229f), gM = 1.f/(255.f*.224f), bM = 1.f/(255.f*.225f);
	constexpr float rA = -.485f/.229f, gA = -.456f/.224f, bA = -.406f/.225f;
	float *rP = g_ten.data(), *gP = rP + plane, *bP = gP + plane;
	if (s == 1.f && rw == w && rh == h) {
		for (int y = 0; y < rh; ++y) {
			const uint8_t* p = im + (size_t)y * w * 4; size_t i = (size_t)y * tw;
			for (int x = 0; x < rw; ++x, p += 4, ++i) {
				rP[i] = p[2]*rM+rA; gP[i] = p[1]*gM+gA; bP[i] = p[0]*bM+bA;
			}
		}
		return m;
	}
	float inv = 1.f / s; buildCols(rw, 0.f, inv, w); YSamp ys; const Col* cols = g_cols.data();
	for (int y = 0; y < rh; ++y) {
		ys.set(im, w, h, (y + .5f) * inv - .5f);
		float *rpo = rP + (size_t)y * tw, *gpo = gP + (size_t)y * tw, *bpo = bP + (size_t)y * tw;
		for (int x = 0; x < rw; ++x) {
			float b, g, r; ys.sample(cols[x], b, g, r);
			rpo[x] = r*rM+rA; gpo[x] = g*gM+gA; bpo[x] = b*bM+bA;
		}
	}
	return m;
}
void fromProb(const float* prob, int mh, int mw, const Meta& meta, int ow, int oh) {
	g_boxes.clear();
	int rh = (std::min)(meta.rh, mh), rw = (std::min)(meta.rw, mw);
	// 仅 rh×mw 会被访问（x 用 mw 跨度），不必按 mh 分配/清零
	if (rh <= 0 || rw <= 0 || !prob) return; size_t n = (size_t)rh * mw;
	if (g_mask.size() != n) g_mask.resize(n); zeroU8(g_vis, n);
	for (int y = 0; y < rh; ++y) {
		const float* pr = prob + (size_t)y * mw; uint8_t* mr = g_mask.data() + (size_t)y * mw;
		for (int x = 0; x < rw; ++x) mr[x] = pr[x] > kDetT;
	}
	// 可分 3×3 方形膨胀（kDilate==1 与全核等价）
	static_assert(kDilate == 1, "only dilate=1 specialized");
	if (g_tmp.size() != n) g_tmp.resize(n);
	for (int y = 0; y < rh; ++y) {
		auto* s = g_mask.data() + (size_t)y * mw; auto* d = g_tmp.data() + (size_t)y * mw;
		if (rw == 1) { d[0] = s[0]; continue; }
		d[0] = s[0] | s[1];
		for (int x = 1; x < rw - 1; ++x) d[x] = s[x - 1] | s[x] | s[x + 1];
		d[rw - 1] = s[rw - 2] | s[rw - 1];
	}
	// 垂直：边界特化，中间无分支
	auto* md = g_mask.data(); const auto* td = g_tmp.data();
	if (rh == 1) {
		for (int x = 0; x < rw; ++x) md[x] = td[x];
	} else {
		for (int x = 0; x < rw; ++x) md[x] = td[x] | td[x + mw];
		for (int y = 1; y < rh - 1; ++y) {
			auto* d = md + (size_t)y * mw; const auto* c = td + (size_t)y * mw;
			for (int x = 0; x < rw; ++x) d[x] = c[x - mw] | c[x] | c[x + mw];
		}
		auto* d = md + (size_t)(rh - 1) * mw; const auto* c = td + (size_t)(rh - 1) * mw;
		for (int x = 0; x < rw; ++x) d[x] = c[x - mw] | c[x];
	}

	float inv = meta.s > 0.f ? 1.f / meta.s : 1.f;
	g_q.clear(); g_q.reserve(1024); g_boxes.reserve(32);
	auto* mask = g_mask.data(); auto* vis = g_vis.data();
	static constexpr int dx[] = {-1,0,1,-1,1,-1,0,1}, dy[] = {-1,-1,-1,0,0,1,1,1};
	// 队列 (y<<16)|x，免每步除法
	for (int y = 0; y < rh; ++y)
		for (int x = 0; x < rw; ++x) {
			size_t st = (size_t)y * mw + x;
			if (!mask[st] || vis[st]) continue;
			int minX = x, maxX = x, minY = y, maxY = y, area = 0; float sc = 0.f;
			g_q.clear(); g_q.push_back((y << 16) | x); vis[st] = 1;
			for (size_t qi = 0; qi < g_q.size(); ++qi) {
				int pk = g_q[qi], cy = pk >> 16, cx = pk & 0xFFFF, idx = cy * mw + cx; ++area;
				float p = prob[idx]; if (p > 0.f) sc += p;
				minX = (std::min)(minX, cx); maxX = (std::max)(maxX, cx);
				minY = (std::min)(minY, cy); maxY = (std::max)(maxY, cy);
				for (int k = 0; k < 8; ++k) {
					int ny = cy + dy[k], nx = cx + dx[k];
					if ((unsigned)ny >= (unsigned)rh || (unsigned)nx >= (unsigned)rw) continue;
					int ni = ny * mw + nx;
					if (mask[ni] && !vis[ni]) { vis[ni] = 1; g_q.push_back((ny << 16) | nx); }
				}
			}
			if (area < kMinArea || sc / (std::max)(area, 1) < kBoxT) continue;
			int bh = maxY - minY + 1, bw = maxX - minX + 1;
			int py = (std::max)(kPad, (int)std::lround(bh * kPadY));
			int px = (std::max)(kPad, (int)std::lround(bw * kPadX));
			Box b{ std::clamp((int)std::floor((minX - px) * inv), 0, ow), std::clamp((int)std::floor((minY - py) * inv), 0, oh),
				std::clamp((int)std::ceil((maxX + 1 + px) * inv), 0, ow), std::clamp((int)std::ceil((maxY + 1 + py) * inv), 0, oh) };
			if (b.x1 - b.x0 >= 2 && b.y1 - b.y0 >= 2) g_boxes.push_back(b);
		}
	for (size_t i = 1; i < g_boxes.size(); ++i) {
		Box key = g_boxes[i]; int ky = (key.y0 + key.y1) / 2; size_t j = i;
		while (j > 0) {
			Box& p = g_boxes[j - 1]; int py = (p.y0 + p.y1) / 2;
			if (!(std::abs(py - ky) > 10 ? ky < py : key.x0 < p.x0)) break;
			g_boxes[j] = p; --j;
		}
		g_boxes[j] = key;
	}
}
bool detect(const uint8_t* im, int w, int h) {
	g_boxes.clear(); if (!g_det || !g_api.ort) return false;
	auto meta = fillDet(im, w, h); if (meta.th <= 0) return false;
	const int64_t shape[4] = { 1, 3, meta.th, meta.tw };
	OrtVal hold; float* od{}; int64_t dims[4]{}; size_t dn{};
	if (!ortRun(g_det, shape, hold, od, dims, dn) || dn < 4 || dims[2] <= 0 || dims[3] <= 0) return false;
	fromProb(od, (int)dims[2], (int)dims[3], meta, w, h); return !g_boxes.empty();
}

} // namespace

void OcrUnload() {
	Guard lock{ g_mu }; unloadSessions();
	SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
}
void OcrShutdown() { OcrUnload(); g_dictBlob.clear(); g_dictOff.clear(); }

OcrResult RecognizeBgra(int w, int h, const uint8_t* bgra, size_t bytes) {
	OcrResult out;
	if (w <= 0 || h <= 0 || !bgra || bytes < (size_t)w * h * 4) { out.status = OcrStatus::Failed; return out; }
	Guard lock{ g_mu };
	if (!load()) { out.status = OcrStatus::Unavailable; return out; }
	g_text.clear(); g_text.reserve(256); detect(bgra, w, h);
	for (auto& b : g_boxes) {
		int bw = b.x1 - b.x0, bh = b.y1 - b.y0;
		if (bw < 2 || bh < 2 || !runRec(bgra, w, h, b.x0, b.y0, bw, bh) || g_line.empty()) continue;
		if (!g_text.empty()) g_text.push_back('\n'); g_text += g_line;
	}
	if (g_text.empty() && runRec(bgra, w, h, 0, 0, w, h) && !g_line.empty()) g_text = g_line;
	if (g_text.empty()) { freeScratch(); out.status = OcrStatus::Empty; return out; }
	out.status = OcrStatus::Ok; out.text = toWide(g_text); freeScratch(); return out;
}
