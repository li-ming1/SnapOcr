#pragma once
#include <cstdint>
#include <string>

enum class OcrStatus : std::uint8_t { Ok, Empty, Unavailable, Failed };

struct OcrResult {
	OcrStatus status{ OcrStatus::Failed };
	std::wstring text;
};

// BGRA32 top-down. Lazy-loads ORT + models from exe dir.
[[nodiscard]] OcrResult RecognizeBgra(int w, int h, const std::uint8_t* bgra, std::size_t bytes);

// Drop sessions/dll (keeps ability to reload). Call when idle to free RAM.
void OcrUnload();
void OcrShutdown(); // same as unload (compat)
