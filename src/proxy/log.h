#pragma once
#include <string>

namespace r6v2 {
void LogOpen();
void Log(const char* fmt, ...);
void LogW(const wchar_t* fmt, ...);
}
