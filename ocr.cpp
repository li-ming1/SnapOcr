// PP-OCR tiny via ONNX Runtime — ported from SnapForge PaddleOcrBackend.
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
#include <vector>

namespace {

struct Api {
	HMODULE module{ nullptr };
	const OrtApi* ort{ nullptr };
	[[nodiscard]] bool valid() const noexcept { return module && ort; }
};

constexpr int kDetMaxSide = 960;
constexpr int kDetStride = 32;
constexpr float kDetThreshold = 0.3f;
constexpr float kDetBoxScoreThresh = 0.4f;
constexpr int kDetMinArea = 12;
constexpr int kBoxPadBase = 5;
constexpr float kBoxPadRatioY = 0.22f;
constexpr float kBoxPadRatioX = 0.06f;
constexpr int kMaskDilate = 1;
constexpr int kRecHeight = 48;
constexpr int kRecMaxWidth = 1280;
constexpr int kIntraOpThreads = 2;
constexpr const char* kInName = "x";
constexpr const char* kOutName = "fetch_name_0";

std::mutex g_mutex;
Api g_api{};
OrtEnv* g_env{ nullptr };
OrtSession* g_detSession{ nullptr };
OrtSession* g_recSession{ nullptr };
OrtMemoryInfo* g_memoryInfo{ nullptr };
std::vector<std::string> g_dict;
bool g_loadAttempted{ false };
bool g_loadOk{ false };

std::vector<float> g_tensorBuf;
std::vector<uint8_t> g_mask;
std::vector<uint8_t> g_visited;
std::vector<int> g_queue;
std::string g_lineBuf;
std::string g_textBuf;

struct TextBox {
	int x0{ 0 }, y0{ 0 }, x1{ 0 }, y1{ 0 };
};

[[nodiscard]] std::wstring exeDir()
{
	wchar_t path[MAX_PATH]{};
	const DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
	if (n == 0 || n >= MAX_PATH) {
		return {};
	}
	return std::filesystem::path{ path }.parent_path().wstring();
}

[[nodiscard]] std::wstring utf8ToWide(std::string_view utf8)
{
	if (utf8.empty()) {
		return {};
	}
	const int need = MultiByteToWideChar(
		CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
	if (need <= 0) {
		return {};
	}
	std::wstring out(static_cast<size_t>(need), L'\0');
	MultiByteToWideChar(
		CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), need);
	return out;
}

void releaseStatus(OrtStatus* status)
{
	if (status && g_api.ort) {
		g_api.ort->ReleaseStatus(status);
	}
}

void clearScratchLocked()
{
	g_tensorBuf.clear();
	g_mask.clear();
	g_visited.clear();
	g_queue.clear();
	g_lineBuf.clear();
	g_textBuf.clear();
}

void freeScratchLocked()
{
	clearScratchLocked();
	g_tensorBuf.shrink_to_fit();
	g_mask.shrink_to_fit();
	g_visited.shrink_to_fit();
	g_queue.shrink_to_fit();
	g_lineBuf.shrink_to_fit();
	g_textBuf.shrink_to_fit();
}

void unloadLocked()
{
	if (g_api.ort) {
		if (g_memoryInfo) {
			g_api.ort->ReleaseMemoryInfo(g_memoryInfo);
			g_memoryInfo = nullptr;
		}
		if (g_recSession) {
			g_api.ort->ReleaseSession(g_recSession);
			g_recSession = nullptr;
		}
		if (g_detSession) {
			g_api.ort->ReleaseSession(g_detSession);
			g_detSession = nullptr;
		}
		if (g_env) {
			g_api.ort->ReleaseEnv(g_env);
			g_env = nullptr;
		}
	}
	if (g_api.module) {
		FreeLibrary(g_api.module);
	}
	g_api = {};
	g_loadOk = false;
	g_loadAttempted = false;
	freeScratchLocked();
}

bool loadDictFromKeysFile(const std::filesystem::path& path)
{
	std::ifstream file(path, std::ios::binary);
	if (!file) {
		return false;
	}
	g_dict.clear();
	g_dict.reserve(7000);
	std::string line;
	while (std::getline(file, line)) {
		if (!line.empty() && line.back() == '\r') {
			line.pop_back();
		}
		if (line.empty()) {
			g_dict.emplace_back(" ");
		}
		else {
			g_dict.push_back(std::move(line));
		}
	}
	return !g_dict.empty();
}

bool loadDict()
{
	if (!g_dict.empty()) {
		return true;
	}
	const auto dir = exeDir();
	if (dir.empty()) {
		return false;
	}
	return loadDictFromKeysFile(std::filesystem::path{ dir } / L"ppocr_keys.txt");
}

bool loadApiLocked()
{
	if (g_loadAttempted) {
		return g_loadOk;
	}
	g_loadAttempted = true;

	const auto dir = exeDir();
	if (dir.empty()) {
		return false;
	}
	const std::filesystem::path base{ dir };
	const auto ortPath = base / L"onnxruntime.dll";
	const auto detPath = base / L"tiny_det.onnx";
	const auto recPath = base / L"tiny_rec.onnx";

	if (!std::filesystem::exists(ortPath)
		|| !std::filesystem::exists(detPath)
		|| !std::filesystem::exists(recPath)) {
		return false;
	}
	if (!loadDict()) {
		return false;
	}

	SetDllDirectoryW(dir.c_str());
	HMODULE mod = LoadLibraryW(ortPath.c_str());
	SetDllDirectoryW(nullptr);
	if (!mod) {
		return false;
	}
	g_api.module = mod;

	using FnOrtGetApiBase = const OrtApiBase* (ORT_API_CALL*)();
	const auto ortGetApiBase =
		reinterpret_cast<FnOrtGetApiBase>(GetProcAddress(mod, "OrtGetApiBase"));
	if (!ortGetApiBase) {
		unloadLocked();
		return false;
	}
	const OrtApiBase* apiBase = ortGetApiBase();
	if (!apiBase || !apiBase->GetApi) {
		unloadLocked();
		return false;
	}
	g_api.ort = apiBase->GetApi(ORT_API_VERSION);
	if (!g_api.ort) {
		g_api.ort = apiBase->GetApi(1);
	}
	if (!g_api.ort) {
		unloadLocked();
		return false;
	}

	OrtStatus* status = g_api.ort->CreateEnv(ORT_LOGGING_LEVEL_ERROR, "ocr", &g_env);
	if (status || !g_env) {
		releaseStatus(status);
		unloadLocked();
		return false;
	}

	OrtSessionOptions* opts = nullptr;
	status = g_api.ort->CreateSessionOptions(&opts);
	if (status || !opts) {
		releaseStatus(status);
		unloadLocked();
		return false;
	}

	unsigned hc = std::thread::hardware_concurrency();
	const int threads = static_cast<int>(
		std::clamp(hc ? hc / 2u : 2u, 1u, static_cast<unsigned>(kIntraOpThreads)));
	g_api.ort->SetIntraOpNumThreads(opts, threads);
	g_api.ort->SetInterOpNumThreads(opts, 1);
	g_api.ort->SetSessionGraphOptimizationLevel(opts, ORT_ENABLE_BASIC);
	g_api.ort->EnableCpuMemArena(opts);
	g_api.ort->EnableMemPattern(opts);

	status = g_api.ort->CreateSession(g_env, detPath.c_str(), opts, &g_detSession);
	if (status || !g_detSession) {
		releaseStatus(status);
		g_api.ort->ReleaseSessionOptions(opts);
		unloadLocked();
		return false;
	}
	status = g_api.ort->CreateSession(g_env, recPath.c_str(), opts, &g_recSession);
	if (status || !g_recSession) {
		releaseStatus(status);
		g_api.ort->ReleaseSessionOptions(opts);
		unloadLocked();
		return false;
	}
	g_api.ort->ReleaseSessionOptions(opts);

	status = g_api.ort->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &g_memoryInfo);
	if (status || !g_memoryInfo) {
		releaseStatus(status);
		unloadLocked();
		return false;
	}

	g_loadOk = true;
	return true;
}

[[nodiscard]] inline uint8_t sampleBgraChannel(
	const uint8_t* bgra, int srcW, int srcH, float fx, float fy, int channel)
{
	fx = std::clamp(fx, 0.0f, static_cast<float>(srcW - 1));
	fy = std::clamp(fy, 0.0f, static_cast<float>(srcH - 1));
	const int x0 = static_cast<int>(fx);
	const int y0 = static_cast<int>(fy);
	const int x1 = std::min(x0 + 1, srcW - 1);
	const int y1 = std::min(y0 + 1, srcH - 1);
	const float dx = fx - static_cast<float>(x0);
	const float dy = fy - static_cast<float>(y0);
	const auto at = [&](int x, int y) -> float {
		return static_cast<float>(
			bgra[(static_cast<size_t>(y) * static_cast<size_t>(srcW) + static_cast<size_t>(x)) * 4
				+ static_cast<size_t>(channel)]);
	};
	const float v00 = at(x0, y0);
	const float v10 = at(x1, y0);
	const float v01 = at(x0, y1);
	const float v11 = at(x1, y1);
	const float v0 = v00 + (v10 - v00) * dx;
	const float v1 = v01 + (v11 - v01) * dx;
	return static_cast<uint8_t>(std::lround(v0 + (v1 - v0) * dy));
}

int fillRecTensorRoi(
	const uint8_t* bgra, int srcW, int srcH,
	int x0, int y0, int boxW, int boxH)
{
	if (boxW <= 0 || boxH <= 0 || !bgra) {
		return 0;
	}
	x0 = std::clamp(x0, 0, srcW);
	y0 = std::clamp(y0, 0, srcH);
	boxW = std::min(boxW, srcW - x0);
	boxH = std::min(boxH, srcH - y0);
	if (boxW <= 0 || boxH <= 0) {
		return 0;
	}

	const float aspect = static_cast<float>(boxW) / static_cast<float>(boxH);
	int recW = static_cast<int>(std::ceil(static_cast<float>(kRecHeight) * aspect));
	recW = std::clamp(recW, 8, kRecMaxWidth);

	const size_t plane = static_cast<size_t>(kRecHeight) * static_cast<size_t>(recW);
	g_tensorBuf.assign(plane * 3, 0.0f);

	constexpr float kScale = 2.0f / 255.0f;
	float* bPlane = g_tensorBuf.data();
	float* gPlane = g_tensorBuf.data() + plane;
	float* rPlane = g_tensorBuf.data() + 2 * plane;

	const float scaleX = static_cast<float>(boxW) / static_cast<float>(recW);
	const float scaleY = static_cast<float>(boxH) / static_cast<float>(kRecHeight);

	for (int y = 0; y < kRecHeight; ++y) {
		const float sy = static_cast<float>(y0) + (static_cast<float>(y) + 0.5f) * scaleY - 0.5f;
		const size_t yOff = static_cast<size_t>(y) * static_cast<size_t>(recW);
		for (int x = 0; x < recW; ++x) {
			const float sx = static_cast<float>(x0) + (static_cast<float>(x) + 0.5f) * scaleX - 0.5f;
			const size_t i = yOff + static_cast<size_t>(x);
			const float b = sampleBgraChannel(bgra, srcW, srcH, sx, sy, 0);
			const float g = sampleBgraChannel(bgra, srcW, srcH, sx, sy, 1);
			const float r = sampleBgraChannel(bgra, srcW, srcH, sx, sy, 2);
			bPlane[i] = b * kScale - 1.0f;
			gPlane[i] = g * kScale - 1.0f;
			rPlane[i] = r * kScale - 1.0f;
		}
	}
	return recW;
}

void ctcDecode(const float* data, int timeSteps, int numClasses)
{
	g_lineBuf.clear();
	if (!data || timeSteps <= 0 || numClasses <= 1 || g_dict.empty()) {
		return;
	}
	g_lineBuf.reserve(static_cast<size_t>(timeSteps));
	const int dictN = static_cast<int>(g_dict.size());
	int lastIdx = 0;
	for (int t = 0; t < timeSteps; ++t) {
		const float* row = data + static_cast<size_t>(t) * static_cast<size_t>(numClasses);
		int maxIdx = 0;
		float maxProb = row[0];
		for (int c = 1; c < numClasses; ++c) {
			if (row[c] > maxProb) {
				maxProb = row[c];
				maxIdx = c;
			}
		}
		if (maxIdx != 0 && maxIdx != lastIdx && maxIdx <= dictN) {
			g_lineBuf += g_dict[static_cast<size_t>(maxIdx - 1)];
		}
		lastIdx = maxIdx;
	}
}

bool runRecRoi(
	const uint8_t* bgra, int srcW, int srcH,
	int x0, int y0, int boxW, int boxH)
{
	const int recW = fillRecTensorRoi(bgra, srcW, srcH, x0, y0, boxW, boxH);
	if (recW <= 0) {
		g_lineBuf.clear();
		return false;
	}

	std::array<int64_t, 4> shape{ 1, 3, kRecHeight, recW };
	OrtValue* inVal = nullptr;
	OrtStatus* status = g_api.ort->CreateTensorWithDataAsOrtValue(
		g_memoryInfo,
		g_tensorBuf.data(),
		g_tensorBuf.size() * sizeof(float),
		shape.data(),
		shape.size(),
		ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT,
		&inVal);
	if (status || !inVal) {
		releaseStatus(status);
		g_lineBuf.clear();
		return false;
	}

	const char* inN[] = { kInName };
	const char* outN[] = { kOutName };
	OrtValue* outVal = nullptr;
	status = g_api.ort->Run(g_recSession, nullptr, inN, &inVal, 1, outN, 1, &outVal);
	g_api.ort->ReleaseValue(inVal);
	if (status || !outVal) {
		releaseStatus(status);
		g_lineBuf.clear();
		return false;
	}

	float* outData = nullptr;
	status = g_api.ort->GetTensorMutableData(outVal, reinterpret_cast<void**>(&outData));
	if (status || !outData) {
		releaseStatus(status);
		g_api.ort->ReleaseValue(outVal);
		g_lineBuf.clear();
		return false;
	}

	OrtTensorTypeAndShapeInfo* info = nullptr;
	status = g_api.ort->GetTensorTypeAndShape(outVal, &info);
	if (status || !info) {
		releaseStatus(status);
		g_api.ort->ReleaseValue(outVal);
		g_lineBuf.clear();
		return false;
	}
	size_t dimsN = 0;
	g_api.ort->GetDimensionsCount(info, &dimsN);
	std::array<int64_t, 4> dims{};
	if (dimsN > dims.size()) {
		dimsN = dims.size();
	}
	g_api.ort->GetDimensions(info, dims.data(), dimsN);
	g_api.ort->ReleaseTensorTypeAndShapeInfo(info);

	if (dimsN < 3 || dims[1] <= 0 || dims[2] <= 0) {
		g_api.ort->ReleaseValue(outVal);
		g_lineBuf.clear();
		return false;
	}
	ctcDecode(outData, static_cast<int>(dims[1]), static_cast<int>(dims[2]));
	g_api.ort->ReleaseValue(outVal);
	return !g_lineBuf.empty();
}

struct DetMeta {
	int tensorH{ 0 };
	int tensorW{ 0 };
	int resizedH{ 0 };
	int resizedW{ 0 };
	float scale{ 1.0f };
};

DetMeta fillDetTensor(const uint8_t* bgra, int w, int h)
{
	DetMeta m;
	if (w <= 0 || h <= 0) {
		return m;
	}

	const int maxSide = std::max(w, h);
	float scale = 1.0f;
	if (maxSide > kDetMaxSide) {
		scale = static_cast<float>(kDetMaxSide) / static_cast<float>(maxSide);
	}
	const int resizedW = std::max(1, static_cast<int>(std::lround(w * scale)));
	const int resizedH = std::max(1, static_cast<int>(std::lround(h * scale)));
	const int tensorW = ((resizedW + kDetStride - 1) / kDetStride) * kDetStride;
	const int tensorH = ((resizedH + kDetStride - 1) / kDetStride) * kDetStride;

	const size_t plane = static_cast<size_t>(tensorH) * static_cast<size_t>(tensorW);
	g_tensorBuf.assign(plane * 3, 0.0f);

	m.tensorH = tensorH;
	m.tensorW = tensorW;
	m.resizedH = resizedH;
	m.resizedW = resizedW;
	m.scale = scale;

	constexpr float kRMul = 1.0f / (255.0f * 0.229f);
	constexpr float kGMul = 1.0f / (255.0f * 0.224f);
	constexpr float kBMul = 1.0f / (255.0f * 0.225f);
	constexpr float kRAdd = -0.485f / 0.229f;
	constexpr float kGAdd = -0.456f / 0.224f;
	constexpr float kBAdd = -0.406f / 0.225f;

	float* rP = g_tensorBuf.data();
	float* gP = g_tensorBuf.data() + plane;
	float* bP = g_tensorBuf.data() + 2 * plane;

	const float inv = (scale > 0.f) ? (1.0f / scale) : 1.0f;
	for (int y = 0; y < resizedH; ++y) {
		const float sy = (static_cast<float>(y) + 0.5f) * inv - 0.5f;
		const size_t yOff = static_cast<size_t>(y) * static_cast<size_t>(tensorW);
		for (int x = 0; x < resizedW; ++x) {
			const float sx = (static_cast<float>(x) + 0.5f) * inv - 0.5f;
			const size_t i = yOff + static_cast<size_t>(x);
			const float b = sampleBgraChannel(bgra, w, h, sx, sy, 0);
			const float g = sampleBgraChannel(bgra, w, h, sx, sy, 1);
			const float r = sampleBgraChannel(bgra, w, h, sx, sy, 2);
			rP[i] = r * kRMul + kRAdd;
			gP[i] = g * kGMul + kGAdd;
			bP[i] = b * kBMul + kBAdd;
		}
	}
	return m;
}

std::vector<TextBox> boxesFromProb(
	const float* prob, int mapH, int mapW,
	const DetMeta& meta, int origW, int origH)
{
	std::vector<TextBox> boxes;
	const int rh = std::min(meta.resizedH, mapH);
	const int rw = std::min(meta.resizedW, mapW);
	if (rh <= 0 || rw <= 0 || !prob) {
		return boxes;
	}

	const size_t n = static_cast<size_t>(mapH) * static_cast<size_t>(mapW);
	g_mask.assign(n, 0);
	g_visited.assign(n, 0);

	for (int y = 0; y < rh; ++y) {
		const float* row = prob + static_cast<size_t>(y) * mapW;
		uint8_t* mrow = g_mask.data() + static_cast<size_t>(y) * mapW;
		for (int x = 0; x < rw; ++x) {
			mrow[x] = (row[x] > kDetThreshold) ? 1 : 0;
		}
	}

	if (kMaskDilate > 0) {
		std::vector<uint8_t> dilated(n, 0);
		for (int y = 0; y < rh; ++y) {
			for (int x = 0; x < rw; ++x) {
				const size_t i = static_cast<size_t>(y) * mapW + x;
				if (!g_mask[i]) {
					continue;
				}
				for (int dy = -kMaskDilate; dy <= kMaskDilate; ++dy) {
					for (int dx = -kMaskDilate; dx <= kMaskDilate; ++dx) {
						const int ny = y + dy;
						const int nx = x + dx;
						if (static_cast<unsigned>(ny) >= static_cast<unsigned>(rh)
							|| static_cast<unsigned>(nx) >= static_cast<unsigned>(rw)) {
							continue;
						}
						dilated[static_cast<size_t>(ny) * mapW + nx] = 1;
					}
				}
			}
		}
		g_mask.swap(dilated);
	}

	const float invScale = (meta.scale > 0.f) ? (1.0f / meta.scale) : 1.0f;
	g_queue.clear();
	g_queue.reserve(1024);

	for (int y = 0; y < rh; ++y) {
		for (int x = 0; x < rw; ++x) {
			const size_t start = static_cast<size_t>(y) * mapW + x;
			if (!g_mask[start] || g_visited[start]) {
				continue;
			}

			int minX = x, maxX = x, minY = y, maxY = y;
			int area = 0;
			float scoreSum = 0.0f;
			g_queue.clear();
			g_queue.push_back(static_cast<int>(start));
			g_visited[start] = 1;

			for (size_t qi = 0; qi < g_queue.size(); ++qi) {
				const int idx = g_queue[qi];
				const int cy = idx / mapW;
				const int cx = idx - cy * mapW;
				++area;
				const float p = prob[static_cast<size_t>(cy) * mapW + cx];
				if (p > 0.0f) {
					scoreSum += p;
				}
				minX = std::min(minX, cx);
				maxX = std::max(maxX, cx);
				minY = std::min(minY, cy);
				maxY = std::max(maxY, cy);

				for (int dy = -1; dy <= 1; ++dy) {
					for (int dx = -1; dx <= 1; ++dx) {
						if (dx == 0 && dy == 0) {
							continue;
						}
						const int ny = cy + dy;
						const int nx = cx + dx;
						if (static_cast<unsigned>(ny) >= static_cast<unsigned>(rh)
							|| static_cast<unsigned>(nx) >= static_cast<unsigned>(rw)) {
							continue;
						}
						const size_t ni = static_cast<size_t>(ny) * mapW + nx;
						if (!g_mask[ni] || g_visited[ni]) {
							continue;
						}
						g_visited[ni] = 1;
						g_queue.push_back(static_cast<int>(ni));
					}
				}
			}

			if (area < kDetMinArea) {
				continue;
			}
			const float meanScore = scoreSum / static_cast<float>(std::max(area, 1));
			if (meanScore < kDetBoxScoreThresh) {
				continue;
			}

			const int boxH = maxY - minY + 1;
			const int boxW = maxX - minX + 1;
			const int padY = std::max(kBoxPadBase, static_cast<int>(std::lround(boxH * kBoxPadRatioY)));
			const int padX = std::max(kBoxPadBase, static_cast<int>(std::lround(boxW * kBoxPadRatioX)));

			TextBox box;
			box.x0 = static_cast<int>(std::floor((minX - padX) * invScale));
			box.y0 = static_cast<int>(std::floor((minY - padY) * invScale));
			box.x1 = static_cast<int>(std::ceil((maxX + 1 + padX) * invScale));
			box.y1 = static_cast<int>(std::ceil((maxY + 1 + padY) * invScale));
			box.x0 = std::clamp(box.x0, 0, origW);
			box.y0 = std::clamp(box.y0, 0, origH);
			box.x1 = std::clamp(box.x1, 0, origW);
			box.y1 = std::clamp(box.y1, 0, origH);
			if (box.x1 - box.x0 >= 2 && box.y1 - box.y0 >= 2) {
				boxes.push_back(box);
			}
		}
	}

	std::sort(boxes.begin(), boxes.end(), [](const TextBox& a, const TextBox& b) {
		const int ay = (a.y0 + a.y1) / 2;
		const int by = (b.y0 + b.y1) / 2;
		if (std::abs(ay - by) > 10) {
			return ay < by;
		}
		return a.x0 < b.x0;
	});
	return boxes;
}

std::vector<TextBox> detectBoxes(const uint8_t* bgra, int w, int h)
{
	std::vector<TextBox> none;
	if (!g_detSession || !g_api.ort) {
		return none;
	}

	const DetMeta meta = fillDetTensor(bgra, w, h);
	if (meta.tensorH <= 0) {
		return none;
	}

	std::array<int64_t, 4> shape{ 1, 3, meta.tensorH, meta.tensorW };
	OrtValue* inVal = nullptr;
	OrtStatus* status = g_api.ort->CreateTensorWithDataAsOrtValue(
		g_memoryInfo,
		g_tensorBuf.data(),
		g_tensorBuf.size() * sizeof(float),
		shape.data(),
		shape.size(),
		ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT,
		&inVal);
	if (status || !inVal) {
		releaseStatus(status);
		return none;
	}

	const char* inN[] = { kInName };
	const char* outN[] = { kOutName };
	OrtValue* outVal = nullptr;
	status = g_api.ort->Run(g_detSession, nullptr, inN, &inVal, 1, outN, 1, &outVal);
	g_api.ort->ReleaseValue(inVal);
	if (status || !outVal) {
		releaseStatus(status);
		return none;
	}

	float* outData = nullptr;
	status = g_api.ort->GetTensorMutableData(outVal, reinterpret_cast<void**>(&outData));
	if (status || !outData) {
		releaseStatus(status);
		g_api.ort->ReleaseValue(outVal);
		return none;
	}

	OrtTensorTypeAndShapeInfo* info = nullptr;
	status = g_api.ort->GetTensorTypeAndShape(outVal, &info);
	if (status || !info) {
		releaseStatus(status);
		g_api.ort->ReleaseValue(outVal);
		return none;
	}
	size_t dimsN = 0;
	g_api.ort->GetDimensionsCount(info, &dimsN);
	std::array<int64_t, 4> dims{};
	if (dimsN > dims.size()) {
		dimsN = dims.size();
	}
	g_api.ort->GetDimensions(info, dims.data(), dimsN);
	g_api.ort->ReleaseTensorTypeAndShapeInfo(info);

	if (dimsN < 4 || dims[2] <= 0 || dims[3] <= 0) {
		g_api.ort->ReleaseValue(outVal);
		return none;
	}

	auto boxes = boxesFromProb(
		outData,
		static_cast<int>(dims[2]),
		static_cast<int>(dims[3]),
		meta, w, h);
	g_api.ort->ReleaseValue(outVal);
	return boxes;
}

} // namespace

void OcrShutdown()
{
	std::lock_guard lock{ g_mutex };
	unloadLocked();
}

OcrResult RecognizeBgra(int w, int h, const std::uint8_t* bgra, std::size_t bytes)
{
	OcrResult out;
	if (w <= 0 || h <= 0 || !bgra) {
		out.status = OcrStatus::Failed;
		return out;
	}
	const size_t need = static_cast<size_t>(w) * static_cast<size_t>(h) * 4;
	if (bytes < need) {
		out.status = OcrStatus::Failed;
		return out;
	}

	std::lock_guard lock{ g_mutex };
	if (!loadApiLocked()) {
		out.status = OcrStatus::Unavailable;
		return out;
	}

	g_textBuf.clear();
	const uint8_t* px = bgra;

	std::vector<TextBox> boxes = detectBoxes(px, w, h);
	if (!boxes.empty()) {
		g_textBuf.reserve(boxes.size() * 16);
		for (const auto& b : boxes) {
			const int bw = b.x1 - b.x0;
			const int bh = b.y1 - b.y0;
			if (bw < 2 || bh < 2) {
				continue;
			}
			if (!runRecRoi(px, w, h, b.x0, b.y0, bw, bh) || g_lineBuf.empty()) {
				continue;
			}
			if (!g_textBuf.empty()) {
				g_textBuf.push_back('\n');
			}
			g_textBuf += g_lineBuf;
		}
	}

	if (g_textBuf.empty()) {
		if (runRecRoi(px, w, h, 0, 0, w, h) && !g_lineBuf.empty()) {
			g_textBuf = g_lineBuf;
		}
	}

	if (g_textBuf.empty()) {
		clearScratchLocked();
		out.status = OcrStatus::Empty;
		return out;
	}
	out.status = OcrStatus::Ok;
	out.text = utf8ToWide(g_textBuf);
	clearScratchLocked();
	return out;
}
