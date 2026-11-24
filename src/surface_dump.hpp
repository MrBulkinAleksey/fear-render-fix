#pragma once

#include <cstddef>
#include <cstring>

namespace surface_dump {

struct Snapshot {
    D3DSURFACE_DESC desc{};
    IDirect3DSurface9* staging = nullptr;
    HRESULT result = E_PENDING;
    bool queued = false;
};

inline bool CanRead(const D3DSURFACE_DESC& desc)
{
    return (desc.Format == D3DFMT_A8R8G8B8 || desc.Format == D3DFMT_X8R8G8B8) &&
        desc.MultiSampleType == D3DMULTISAMPLE_NONE && desc.Width && desc.Height &&
        static_cast<ULONGLONG>(desc.Width) * desc.Height <= 4096ull * 4096;
}

inline Snapshot Queue(IDirect3DDevice9* device, IDirect3DSurface9* source, const D3DSURFACE_DESC& desc)
{
    Snapshot snapshot{desc, nullptr, D3DERR_INVALIDCALL, true};
    if (!CanRead(desc)) return snapshot;

    snapshot.result = IDirect3DDevice9_CreateOffscreenPlainSurface(device, desc.Width, desc.Height,
        desc.Format, D3DPOOL_SYSTEMMEM, &snapshot.staging, nullptr);
    if (SUCCEEDED(snapshot.result)) {
        snapshot.result = IDirect3DDevice9_GetRenderTargetData(device, source, snapshot.staging);
    }
    return snapshot;
}

inline void Release(Snapshot& snapshot)
{
    if (snapshot.staging) IDirect3DSurface9_Release(snapshot.staging);
    snapshot = {};
}

inline bool Write(HANDLE file, const void* bytes, DWORD length)
{
    DWORD written = 0;
    return WriteFile(file, bytes, length, &written, nullptr) && written == length;
}

inline HRESULT CopyPixels(const Snapshot& snapshot, std::byte* output)
{
    if (FAILED(snapshot.result)) return snapshot.result;
    D3DLOCKED_RECT pixels{};
    const HRESULT result = IDirect3DSurface9_LockRect(snapshot.staging, &pixels, nullptr, D3DLOCK_READONLY);
    if (FAILED(result)) return result;
    const UINT rowBytes = snapshot.desc.Width * 4;
    const bool valid = pixels.pBits && pixels.Pitch >= 0 && static_cast<UINT>(pixels.Pitch) >= rowBytes;
    if (valid) {
        const auto* source = static_cast<const std::byte*>(pixels.pBits);
        for (UINT y = 0; y < snapshot.desc.Height; ++y) {
            std::memcpy(output + size_t(y) * rowBytes, source + size_t(y) * pixels.Pitch, rowBytes);
        }
    }
    IDirect3DSurface9_UnlockRect(snapshot.staging);
    return valid ? S_OK : E_FAIL;
}

inline HRESULT WriteBitmap(Snapshot& snapshot, const wchar_t* path)
{
    if (FAILED(snapshot.result)) return snapshot.result;

    D3DLOCKED_RECT pixels{};
    HRESULT result = IDirect3DSurface9_LockRect(snapshot.staging, &pixels, nullptr, D3DLOCK_READONLY);
    if (FAILED(result)) return result;

    const DWORD rowBytes = snapshot.desc.Width * 4;
    const DWORD imageBytes = rowBytes * snapshot.desc.Height;
    const DWORD offset = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    bool saved = false;
    if (pixels.pBits && pixels.Pitch >= 0 && static_cast<DWORD>(pixels.Pitch) >= rowBytes) {
        HANDLE file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            const BITMAPFILEHEADER fileHeader{0x4d42, offset + imageBytes, 0, 0, offset};
            const BITMAPINFOHEADER info{sizeof(BITMAPINFOHEADER), static_cast<LONG>(snapshot.desc.Width),
                -static_cast<LONG>(snapshot.desc.Height), 1, 32, BI_RGB, imageBytes, 0, 0, 0, 0};
            saved = Write(file, &fileHeader, sizeof(fileHeader)) && Write(file, &info, sizeof(info));
            const auto* data = static_cast<const char*>(pixels.pBits);
            if (saved && static_cast<DWORD>(pixels.Pitch) == rowBytes) {
                saved = Write(file, data, imageBytes);
            } else {
                for (UINT y = 0; saved && y < snapshot.desc.Height; ++y) {
                    saved = Write(file, data + static_cast<SIZE_T>(y) * pixels.Pitch, rowBytes);
                }
            }
            CloseHandle(file);
            if (!saved) DeleteFileW(path);
        }
    }
    IDirect3DSurface9_UnlockRect(snapshot.staging);
    return saved ? S_OK : E_FAIL;
}

} // namespace surface_dump
