#pragma once
#include <cstdint>
#include <string>

enum class OcrStatus : std::uint8_t { Ok, Empty, Unavailable, Failed };
struct OcrResult { OcrStatus status{ OcrStatus::Failed }; std::wstring text; };

// BGRA32 自上而下；首次识别时从 exe 目录懒加载 ORT 与模型
[[nodiscard]] OcrResult RecognizeBgra(int w, int h, const std::uint8_t* bgra, std::size_t bytes);
void OcrUnload();   // 释放会话与 dll，下次识别再加载
void OcrShutdown(); // 卸载并清空字典
