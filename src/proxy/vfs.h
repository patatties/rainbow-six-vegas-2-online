// Virtual filesystem for the repack: serves the vanilla game files straight from the
// repack .exe/.bin archive (raw stored data) without unpacking them to disk.
// Only the small loader subset (Binaries\, Engine\, KellerGame\Config\) is extracted by the stub;
// everything else (KellerGame, ~6.4 GB) is opened/read/mapped through these hooks.
#pragma once
#include "state.h"
#include <string>

namespace r6v2 {

bool VfsInit(const std::wstring& installRoot, const std::wstring& repackExe);
bool VfsActive();

// File hooks side (called from hooks.cpp for every process module's IAT).
bool VfsTryOpen(const wchar_t* path, DWORD access, DWORD disposition, DWORD flags, HANDLE* out);
bool VfsPrepareWrite(const wchar_t* path);      // materialize + create parents for a write-open
bool VfsEnsureParents(const wchar_t* path);     // create physical parent dirs in the temp root
bool VfsGetAttributes(const wchar_t* path, DWORD* attrs, uint64_t* size);
bool VfsIsHandle(HANDLE h);
bool VfsRead(HANDLE h, void* buf, DWORD n, DWORD* got);
bool VfsSeek(HANDLE h, int64_t dist, DWORD method, int64_t* newPos);
bool VfsSize(HANDLE h, uint64_t* size);
bool VfsInfo(HANDLE h, BY_HANDLE_FILE_INFORMATION* info);
bool VfsClose(HANDLE h);
bool VfsCreateMapping(HANDLE hFile, HANDLE* outMap);
bool VfsMapView(HANDLE hMap, uint64_t off, uint64_t bytes, void** outPtr);
bool VfsUnmapView(void* ptr);
bool VfsFindFirst(const wchar_t* pattern, WIN32_FIND_DATAW* out, HANDLE* outHandle);
bool VfsFindNext(HANDLE h, WIN32_FIND_DATAW* out);
bool VfsFindClose(HANDLE h);
bool VfsIsFindHandle(HANDLE h);
bool VfsIsMapHandle(HANDLE h);

} // namespace r6v2
