#pragma once

#include <cstdint>
#include <string>

enum class OcrStatus : std::uint8_t {
	Ok = 0,
	Empty,
	Unavailable,
	Failed,
};

struct OcrResult {
	OcrStatus status{ OcrStatus::Failed };
	std::wstring text;
};

// BGRA32 top-down. Loads onnxruntime.dll + tiny models from exe dir on first call.
[[nodiscard]] OcrResult RecognizeBgra(int w, int h, const std::uint8_t* bgra, std::size_t bytes);
void OcrShutdown();
