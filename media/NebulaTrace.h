#pragma once
#include <windows.h>
#include <atomic>

namespace Nebula {
inline void writeTrace(const char* label, DWORD bytes)
{
    wchar_t file[MAX_PATH];
    auto length = GetEnvironmentVariableW(L"NEBULA_GPU_TRACE", file, MAX_PATH);
    if (!length || length >= MAX_PATH) return;
    HANDLE output = CreateFileW(file, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (output == INVALID_HANDLE_VALUE) return;
    DWORD written;
    WriteFile(output, label, bytes, &written, nullptr);
    CloseHandle(output);
}
template<size_t N> inline void traceFrame(const char (&label)[N], std::atomic<unsigned>& counter)
{
    static const bool enabled = GetEnvironmentVariableW(L"NEBULA_GPU_TRACE", nullptr, 0) != 0;
    if (!enabled) return;
    unsigned index = ++counter;
    if (index == 1 || !(index % 120)) writeTrace(label, N-1);
}
}
