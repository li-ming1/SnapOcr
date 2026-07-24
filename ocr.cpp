// PP-OCR tiny (ONNX Runtime)
#include "ocr.h"
#include <windows.h>
#include "onnxruntime_c_api.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr int kDetMax = 960, kStride = 32, kMinArea = 12, kPad = 5;
constexpr float kDetT = 0.3f, kBoxT = 0.4f, kPadY = 0.22f, kPadX = 0.06f;
constexpr int kDilate = 1, kRecH = 48, kRecMaxW = 1280;
constexpr const char *kIn = "x", *kOut = "fetch_name_0";

struct Api { HMODULE mod{}; const OrtApi* ort{}; };
struct OrtVal {
	const OrtApi* a{}; OrtValue* v{};
	~OrtVal() { reset(); }
	OrtVal() = default;
	OrtVal(const OrtApi* api, OrtValue* x) : a(api), v(x) {}
	OrtVal(const OrtVal&) = delete;
	OrtVal& operator=(const OrtVal&) = delete;
	OrtVal(OrtVal&& o) noexcept : a(o.a), v(std::exchange(o.v, nullptr)) { o.a = nullptr; }
	OrtVal& operator=(OrtVal&& o) noexcept {
		if (this != &o) { reset(); a = o.a; v = std::exchange(o.v, nullptr); o.a = nullptr; }
		return *this;
	}
	void reset() { if (v && a) a->ReleaseValue(v); v = nullptr; a = nullptr; }
	OrtValue** put() { return &v; }
	explicit operator bool() const { return v != nullptr; }
};

std::mutex g_mu;
Api g_api;
OrtEnv* g_env{};
OrtSession *g_det{}, *g_rec{};
OrtMemoryInfo* g_mem{};
std::vector<std::string> g_dict;
bool g_tried{}, g_ready{};

std::vector<float> g_ten;
std::vector<uint8_t> g_mask, g_tmp, g_vis;
std::vector<int> g_q;
std::string g_line, g_text;

struct Box { int x0, y0, x1, y1; };
struct Bgr { float b, g, r; };
struct Meta { int th, tw, rh, rw; float s; };

void drop(OrtStatus* s) { if (s && g_api.ort) g_api.ort->ReleaseStatus(s); }

void wipe() {
	g_ten.clear(); g_mask.clear(); g_tmp.clear(); g_vis.clear();
	g_q.clear(); g_line.clear(); g_text.clear();
}

void unload() {
	if (auto* o = g_api.ort) {
		if (g_mem) o->ReleaseMemoryInfo(g_mem);
		if (g_rec) o->ReleaseSession(g_rec);
		if (g_det) o->ReleaseSession(g_det);
		if (g_env) o->ReleaseEnv(g_env);
	}
	if (g_api.mod) FreeLibrary(g_api.mod);
	g_api = {}; g_env = nullptr; g_det = g_rec = nullptr; g_mem = nullptr;
	g_ready = g_tried = false;
	wipe();
	g_ten.shrink_to_fit(); g_mask.shrink_to_fit(); g_tmp.shrink_to_fit();
	g_vis.shrink_to_fit(); g_q.shrink_to_fit(); g_line.shrink_to_fit(); g_text.shrink_to_fit();
	g_dict.clear(); g_dict.shrink_to_fit();
}

std::wstring exeDir() {
	wchar_t p[MAX_PATH]{};
	DWORD n = GetModuleFileNameW(nullptr, p, MAX_PATH);
	return (!n || n >= MAX_PATH) ? L"" : std::filesystem::path{ p }.parent_path().wstring();
}

std::wstring toWide(std::string_view u) {
	if (u.empty()) return {};
	int n = MultiByteToWideChar(CP_UTF8, 0, u.data(), (int)u.size(), nullptr, 0);
	if (n <= 0) return {};
	std::wstring o((size_t)n, 0);
	MultiByteToWideChar(CP_UTF8, 0, u.data(), (int)u.size(), o.data(), n);
	return o;
}

bool loadDict(const std::filesystem::path& path) {
	if (!g_dict.empty()) return true;
	std::ifstream f(path, std::ios::binary);
	if (!f) return false;
	g_dict.reserve(7000);
	for (std::string line; std::getline(f, line);) {
		if (!line.empty() && line.back() == '\r') line.pop_back();
		g_dict.push_back(line.empty() ? " " : std::move(line));
	}
	return !g_dict.empty();
}

bool load() {
	if (g_tried) return g_ready;
	g_tried = true;
	auto dir = exeDir();
	if (dir.empty()) return false;
	std::filesystem::path base{ dir };
	auto ortP = base / L"onnxruntime.dll", detP = base / L"tiny_det.onnx", recP = base / L"tiny_rec.onnx";
	if (!std::filesystem::exists(ortP) || !std::filesystem::exists(detP)
		|| !std::filesystem::exists(recP) || !loadDict(base / L"ppocr_keys.txt"))
		return false;

	SetDllDirectoryW(dir.c_str());
	g_api.mod = LoadLibraryW(ortP.c_str());
	SetDllDirectoryW(nullptr);
	if (!g_api.mod) return false;

	using Fn = const OrtApiBase* (ORT_API_CALL*)();
	auto get = reinterpret_cast<Fn>(GetProcAddress(g_api.mod, "OrtGetApiBase"));
	auto* ab = get ? get() : nullptr;
	g_api.ort = ab && ab->GetApi ? ab->GetApi(ORT_API_VERSION) : nullptr;
	if (!g_api.ort && ab) g_api.ort = ab->GetApi(1);
	if (!g_api.ort) { unload(); return false; }

	OrtStatus* st = g_api.ort->CreateEnv(ORT_LOGGING_LEVEL_ERROR, "ocr", &g_env);
	if (st || !g_env) { drop(st); unload(); return false; }

	OrtSessionOptions* opts{};
	st = g_api.ort->CreateSessionOptions(&opts);
	if (st || !opts) { drop(st); unload(); return false; }
	unsigned hc = std::thread::hardware_concurrency();
	g_api.ort->SetIntraOpNumThreads(opts, (int)std::clamp(hc ? hc / 2u : 1u, 1u, 2u));
	g_api.ort->SetInterOpNumThreads(opts, 1);
	g_api.ort->SetSessionGraphOptimizationLevel(opts, ORT_ENABLE_BASIC);
	g_api.ort->EnableCpuMemArena(opts);
	g_api.ort->EnableMemPattern(opts);

	st = g_api.ort->CreateSession(g_env, detP.c_str(), opts, &g_det);
	if (st || !g_det) { drop(st); g_api.ort->ReleaseSessionOptions(opts); unload(); return false; }
	st = g_api.ort->CreateSession(g_env, recP.c_str(), opts, &g_rec);
	g_api.ort->ReleaseSessionOptions(opts);
	if (st || !g_rec) { drop(st); unload(); return false; }

	st = g_api.ort->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &g_mem);
	if (st || !g_mem) { drop(st); unload(); return false; }
	return g_ready = true;
}

// Bilinear BGR sample
inline Bgr sample(const uint8_t* p, int w, int h, float fx, float fy) noexcept {
	fx = std::clamp(fx, 0.f, (float)(w - 1));
	fy = std::clamp(fy, 0.f, (float)(h - 1));
	int x0 = (int)fx, y0 = (int)fy;
	int x1 = (std::min)(x0 + 1, w - 1), y1 = (std::min)(y0 + 1, h - 1);
	float dx = fx - x0, dy = fy - y0, ix = 1.f - dx, iy = 1.f - dy;
	auto at = [&](int x, int y) { return p + ((size_t)y * w + x) * 4; };
	auto *a = at(x0, y0), *b = at(x1, y0), *c = at(x0, y1), *d = at(x1, y1);
	float w00 = ix * iy, w10 = dx * iy, w01 = ix * dy, w11 = dx * dy;
	return { a[0]*w00+b[0]*w10+c[0]*w01+d[0]*w11,
	         a[1]*w00+b[1]*w10+c[1]*w01+d[1]*w11,
	         a[2]*w00+b[2]*w10+c[2]*w01+d[2]*w11 };
}

// Run session; out holds tensor for lifetime of `hold`.
bool ortRun(OrtSession* sess, std::array<int64_t, 4> shape, OrtVal& hold, float*& data, int64_t* dims, size_t& dn) {
	OrtVal in{ g_api.ort, nullptr };
	OrtStatus* st = g_api.ort->CreateTensorWithDataAsOrtValue(
		g_mem, g_ten.data(), g_ten.size() * sizeof(float),
		shape.data(), shape.size(), ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, in.put());
	if (st || !in) { drop(st); return false; }
	const char *inN[] = { kIn }, *outN[] = { kOut };
	hold = OrtVal{ g_api.ort, nullptr };
	st = g_api.ort->Run(sess, nullptr, inN, &in.v, 1, outN, 1, hold.put());
	in.reset();
	if (st || !hold) { drop(st); return false; }
	st = g_api.ort->GetTensorMutableData(hold.v, reinterpret_cast<void**>(&data));
	if (st || !data) { drop(st); return false; }
	OrtTensorTypeAndShapeInfo* info{};
	st = g_api.ort->GetTensorTypeAndShape(hold.v, &info);
	if (st || !info) { drop(st); return false; }
	g_api.ort->GetDimensionsCount(info, &dn);
	if (dn > 4) dn = 4;
	g_api.ort->GetDimensions(info, dims, dn);
	g_api.ort->ReleaseTensorTypeAndShapeInfo(info);
	return true;
}

int fillRec(const uint8_t* im, int sw, int sh, int x0, int y0, int bw, int bh) {
	if (!im || bw <= 0 || bh <= 0) return 0;
	x0 = std::clamp(x0, 0, sw); y0 = std::clamp(y0, 0, sh);
	bw = (std::min)(bw, sw - x0); bh = (std::min)(bh, sh - y0);
	if (bw <= 0 || bh <= 0) return 0;
	int recW = std::clamp((int)std::ceil(kRecH * (float)bw / bh), 8, kRecMaxW);
	size_t plane = (size_t)kRecH * recW;
	g_ten.assign(plane * 3, 0.f);
	float *bp = g_ten.data(), *gp = bp + plane, *rp = gp + plane;
	constexpr float kS = 2.f / 255.f;
	float sx = (float)bw / recW, sy = (float)bh / kRecH;
	for (int y = 0; y < kRecH; ++y) {
		float fy = y0 + (y + .5f) * sy - .5f;
		size_t yo = (size_t)y * recW;
		for (int x = 0; x < recW; ++x) {
			auto c = sample(im, sw, sh, x0 + (x + .5f) * sx - .5f, fy);
			size_t i = yo + x;
			bp[i] = c.b * kS - 1.f; gp[i] = c.g * kS - 1.f; rp[i] = c.r * kS - 1.f;
		}
	}
	return recW;
}

void ctc(const float* d, int T, int C) {
	g_line.clear();
	if (!d || T <= 0 || C <= 1 || g_dict.empty()) return;
	g_line.reserve((size_t)T);
	int n = (int)g_dict.size(), last = 0;
	for (int t = 0; t < T; ++t) {
		const float* row = d + (size_t)t * C;
		int mi = 0; float mp = row[0];
		for (int c = 1; c < C; ++c) if (row[c] > mp) { mp = row[c]; mi = c; }
		if (mi && mi != last && mi <= n) g_line += g_dict[(size_t)mi - 1];
		last = mi;
	}
}

bool runRec(const uint8_t* im, int sw, int sh, int x0, int y0, int bw, int bh) {
	int recW = fillRec(im, sw, sh, x0, y0, bw, bh);
	if (recW <= 0) { g_line.clear(); return false; }
	OrtVal hold; float* od{}; int64_t dims[4]{}; size_t dn{};
	if (!ortRun(g_rec, { 1, 3, kRecH, recW }, hold, od, dims, dn) || dn < 3 || dims[1] <= 0 || dims[2] <= 0) {
		g_line.clear(); return false;
	}
	ctc(od, (int)dims[1], (int)dims[2]);
	return !g_line.empty();
}

Meta fillDet(const uint8_t* im, int w, int h) {
	Meta m{};
	if (w <= 0 || h <= 0) return m;
	int ms = (std::max)(w, h);
	float s = ms > kDetMax ? (float)kDetMax / ms : 1.f;
	int rw = (std::max)(1, (int)std::lround(w * s));
	int rh = (std::max)(1, (int)std::lround(h * s));
	int tw = ((rw + kStride - 1) / kStride) * kStride;
	int th = ((rh + kStride - 1) / kStride) * kStride;
	size_t plane = (size_t)th * tw;
	g_ten.assign(plane * 3, 0.f);
	m = { th, tw, rh, rw, s };

	constexpr float rM = 1.f/(255.f*.229f), gM = 1.f/(255.f*.224f), bM = 1.f/(255.f*.225f);
	constexpr float rA = -.485f/.229f, gA = -.456f/.224f, bA = -.406f/.225f;
	float *rP = g_ten.data(), *gP = rP + plane, *bP = gP + plane;

	// scale==1: direct path, no bilinear
	if (s == 1.f && rw == w && rh == h) {
		for (int y = 0; y < rh; ++y) {
			const uint8_t* row = im + (size_t)y * w * 4;
			size_t yo = (size_t)y * tw;
			for (int x = 0; x < rw; ++x) {
				const uint8_t* p = row + (size_t)x * 4;
				size_t i = yo + x;
				rP[i] = p[2] * rM + rA; gP[i] = p[1] * gM + gA; bP[i] = p[0] * bM + bA;
			}
		}
		return m;
	}
	float inv = 1.f / s;
	for (int y = 0; y < rh; ++y) {
		float sy = (y + .5f) * inv - .5f;
		size_t yo = (size_t)y * tw;
		for (int x = 0; x < rw; ++x) {
			auto c = sample(im, w, h, (x + .5f) * inv - .5f, sy);
			size_t i = yo + x;
			rP[i] = c.r * rM + rA; gP[i] = c.g * gM + gA; bP[i] = c.b * bM + bA;
		}
	}
	return m;
}

std::vector<Box> fromProb(const float* prob, int mh, int mw, const Meta& meta, int ow, int oh) {
	std::vector<Box> boxes;
	int rh = (std::min)(meta.rh, mh), rw = (std::min)(meta.rw, mw);
	if (rh <= 0 || rw <= 0 || !prob) return boxes;
	size_t n = (size_t)mh * mw;
	g_mask.assign(n, 0); g_vis.assign(n, 0);
	for (int y = 0; y < rh; ++y) {
		const float* pr = prob + (size_t)y * mw;
		uint8_t* mr = g_mask.data() + (size_t)y * mw;
		for (int x = 0; x < rw; ++x) mr[x] = pr[x] > kDetT;
	}
	if constexpr (kDilate > 0) {
		g_tmp.assign(n, 0);
		for (int y = 0; y < rh; ++y)
			for (int x = 0; x < rw; ++x) {
				if (!g_mask[(size_t)y * mw + x]) continue;
				int y0 = (std::max)(0, y - kDilate), y1 = (std::min)(rh - 1, y + kDilate);
				int x0 = (std::max)(0, x - kDilate), x1 = (std::min)(rw - 1, x + kDilate);
				for (int ny = y0; ny <= y1; ++ny)
					for (int nx = x0; nx <= x1; ++nx)
						g_tmp[(size_t)ny * mw + nx] = 1;
			}
		g_mask.swap(g_tmp);
	}
	float inv = meta.s > 0.f ? 1.f / meta.s : 1.f;
	g_q.clear(); g_q.reserve(1024); boxes.reserve(32);
	static constexpr int dx[] = {-1,0,1,-1,1,-1,0,1}, dy[] = {-1,-1,-1,0,0,1,1,1};
	for (int y = 0; y < rh; ++y)
		for (int x = 0; x < rw; ++x) {
			size_t st = (size_t)y * mw + x;
			if (!g_mask[st] || g_vis[st]) continue;
			int minX = x, maxX = x, minY = y, maxY = y, area = 0;
			float sc = 0.f;
			g_q.assign(1, (int)st); g_vis[st] = 1;
			for (size_t qi = 0; qi < g_q.size(); ++qi) {
				int idx = g_q[qi], cy = idx / mw, cx = idx - cy * mw;
				++area;
				float p = prob[(size_t)cy * mw + cx];
				if (p > 0.f) sc += p;
				minX = (std::min)(minX, cx); maxX = (std::max)(maxX, cx);
				minY = (std::min)(minY, cy); maxY = (std::max)(maxY, cy);
				for (int k = 0; k < 8; ++k) {
					int ny = cy + dy[k], nx = cx + dx[k];
					if ((unsigned)ny >= (unsigned)rh || (unsigned)nx >= (unsigned)rw) continue;
					size_t ni = (size_t)ny * mw + nx;
					if (g_mask[ni] && !g_vis[ni]) { g_vis[ni] = 1; g_q.push_back((int)ni); }
				}
			}
			if (area < kMinArea || sc / (std::max)(area, 1) < kBoxT) continue;
			int bh = maxY - minY + 1, bw = maxX - minX + 1;
			int py = (std::max)(kPad, (int)std::lround(bh * kPadY));
			int px = (std::max)(kPad, (int)std::lround(bw * kPadX));
			Box b{
				std::clamp((int)std::floor((minX - px) * inv), 0, ow),
				std::clamp((int)std::floor((minY - py) * inv), 0, oh),
				std::clamp((int)std::ceil((maxX + 1 + px) * inv), 0, ow),
				std::clamp((int)std::ceil((maxY + 1 + py) * inv), 0, oh)
			};
			if (b.x1 - b.x0 >= 2 && b.y1 - b.y0 >= 2) boxes.push_back(b);
		}
	std::sort(boxes.begin(), boxes.end(), [](const Box& a, const Box& b) {
		int ay = (a.y0 + a.y1) / 2, by = (b.y0 + b.y1) / 2;
		return std::abs(ay - by) > 10 ? ay < by : a.x0 < b.x0;
	});
	return boxes;
}

std::vector<Box> detect(const uint8_t* im, int w, int h) {
	if (!g_det || !g_api.ort) return {};
	auto meta = fillDet(im, w, h);
	if (meta.th <= 0) return {};
	OrtVal hold; float* od{}; int64_t dims[4]{}; size_t dn{};
	if (!ortRun(g_det, { 1, 3, meta.th, meta.tw }, hold, od, dims, dn) || dn < 4 || dims[2] <= 0 || dims[3] <= 0)
		return {};
	return fromProb(od, (int)dims[2], (int)dims[3], meta, w, h);
}

} // namespace

void OcrShutdown() { std::lock_guard lock{ g_mu }; unload(); }

OcrResult RecognizeBgra(int w, int h, const uint8_t* bgra, size_t bytes) {
	OcrResult out;
	if (w <= 0 || h <= 0 || !bgra || bytes < (size_t)w * h * 4) {
		out.status = OcrStatus::Failed; return out;
	}
	std::lock_guard lock{ g_mu };
	if (!load()) { out.status = OcrStatus::Unavailable; return out; }
	g_text.clear();
	for (auto& b : detect(bgra, w, h)) {
		int bw = b.x1 - b.x0, bh = b.y1 - b.y0;
		if (bw < 2 || bh < 2 || !runRec(bgra, w, h, b.x0, b.y0, bw, bh) || g_line.empty()) continue;
		if (!g_text.empty()) g_text.push_back('\n');
		g_text += g_line;
	}
	if (g_text.empty() && runRec(bgra, w, h, 0, 0, w, h) && !g_line.empty())
		g_text = g_line;
	if (g_text.empty()) { wipe(); out.status = OcrStatus::Empty; return out; }
	out.status = OcrStatus::Ok;
	out.text = toWide(g_text);
	wipe();
	return out;
}
