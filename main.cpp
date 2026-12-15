#include <windows.h>
#include <shellapi.h>
#include <objbase.h>
#include <wincodec.h>
#include <deque>
#include <string>
#include <algorithm>
#include <memory>
#include <vector>
#include <cstdint>
#include <cstring>

constexpr UINT Tray = WM_APP + 1;
constexpr int DefaultWindowWidth = 480;
constexpr int DefaultWindowHeight = 380;
constexpr int MinWindowWidth = 280;
constexpr int MinWindowHeight = 220;

struct WindowBounds
{
    int x = 0;
    int y = 0;
    int width = DefaultWindowWidth;
    int height = DefaultWindowHeight;
    bool valid = false;

    bool operator==(const WindowBounds &other) const
    {
        return valid == other.valid && x == other.x && y == other.y && width == other.width &&
               height == other.height;
    }
    bool operator!=(const WindowBounds &other) const { return !(*this == other); }
};

HWND window, searchBox, listBox, previewBox, imagePreview, previous;
HFONT uiFont = nullptr;
bool ownsUiFont = false;
int searchHeight = 26;
WindowBounds windowBounds{};
WindowBounds persistedBounds{};
const wchar_t *settingsRegistrySubkey = L"Software\\MultiPaste";

template <typename T> class ComPtr
{
    T *ptr_ = nullptr;

  public:
    ComPtr() = default;
    ~ComPtr() { Reset(); }
    ComPtr(const ComPtr &) = delete;
    ComPtr &operator=(const ComPtr &) = delete;
    ComPtr(ComPtr &&other) noexcept : ptr_(other.ptr_) { other.ptr_ = nullptr; }
    ComPtr &operator=(ComPtr &&other) noexcept
    {
        if (this != &other)
        {
            Reset();
            ptr_ = other.ptr_;
            other.ptr_ = nullptr;
        }
        return *this;
    }
    void Reset()
    {
        if (ptr_)
        {
            ptr_->Release();
            ptr_ = nullptr;
        }
    }
    T *Get() const { return ptr_; }
    T **GetAddressOf()
    {
        Reset();
        return &ptr_;
    }
    T *operator->() const { return ptr_; }
    explicit operator bool() const { return ptr_ != nullptr; }
};

ComPtr<IWICImagingFactory> wicFactory;
bool comInitialized = false;
struct Entry
{
    UINT format = CF_UNICODETEXT;
    std::vector<BYTE> data;
    std::wstring label;
    std::wstring source;
    unsigned width = 0, height = 0;
};
using Item = std::shared_ptr<const Entry>;
Item previewItem;
ComPtr<IWICBitmap> previewBitmap;
unsigned previewImgW = 0, previewImgH = 0;
bool previewHasAlpha = false, previewFailed = false;
HBITMAP scaledBitmap = nullptr;
int scaledW = 0, scaledH = 0;
std::deque<Item> history;
// Shared immutable snapshots remain valid when live history changes.
std::deque<Item> visible;
DWORD ownSequence = 0;
constexpr size_t HistoryLimit = 32 * 1024 * 1024;
constexpr size_t ImageLimit = 16 * 1024 * 1024;
UINT pngFormat;

std::wstring clipboardSource()
{
    DWORD pid = 0;
    GetWindowThreadProcessId(GetClipboardOwner(), &pid);
    HANDLE process = pid ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) : nullptr;
    if (!process)
        return L"Unknown app";
    wchar_t path[32768]{};
    DWORD length = ARRAYSIZE(path);
    const BOOL found = QueryFullProcessImageNameW(process, 0, path, &length);
    CloseHandle(process);
    if (!found)
        return L"Unknown app";
    std::wstring name(path, length);
    auto slash = name.find_last_of(L"\\/");
    if (slash != std::wstring::npos)
        name.erase(0, slash + 1);
    if (name.size() > 4 && _wcsicmp(name.c_str() + name.size() - 4, L".exe") == 0)
        name.resize(name.size() - 4);
    return name.empty() ? L"Unknown app" : name;
}

void imageDimensions(Entry &entry)
{
    const auto &data = entry.data;
    if (entry.format == pngFormat)
    {
        const BYTE signature[] = {137, 80, 78, 71, 13, 10, 26, 10};
        if (data.size() < 24 || memcmp(data.data(), signature, 8) != 0 ||
            memcmp(data.data() + 8, "\0\0\0\rIHDR", 8) != 0)
            return;
        auto bigEndian = [&](size_t offset) {
            return (unsigned(data[offset]) << 24) | (unsigned(data[offset + 1]) << 16) |
                   (unsigned(data[offset + 2]) << 8) | unsigned(data[offset + 3]);
        };
        const unsigned width = bigEndian(16), height = bigEndian(20);
        if (width && height && width <= INT_MAX && height <= INT_MAX)
        {
            entry.width = width;
            entry.height = height;
        }
        return;
    }
    if (data.size() < sizeof(DWORD))
        return;
    DWORD headerSize;
    memcpy(&headerSize, data.data(), sizeof(headerSize));
    if (headerSize > data.size())
        return;
    if (headerSize == sizeof(BITMAPCOREHEADER) && data.size() >= sizeof(BITMAPCOREHEADER))
    {
        BITMAPCOREHEADER header{};
        memcpy(&header, data.data(), sizeof(header));
        if (header.bcWidth && header.bcHeight)
        {
            entry.width = header.bcWidth;
            entry.height = header.bcHeight;
        }
    }
    else if (headerSize >= sizeof(BITMAPINFOHEADER) && data.size() >= sizeof(BITMAPINFOHEADER))
    {
        BITMAPINFOHEADER header{};
        memcpy(&header, data.data(), sizeof(header));
        if (header.biWidth > 0 && header.biHeight && header.biHeight != LONG_MIN)
        {
            entry.width = static_cast<unsigned>(header.biWidth);
            entry.height =
                static_cast<unsigned>(header.biHeight < 0 ? -header.biHeight : header.biHeight);
        }
    }
}

NOTIFYICONDATAW tray{};
bool pendingPaste = false;
constexpr uint64_t MaxPreviewPixels = 64ULL * 1024 * 1024;
constexpr unsigned MaxPreviewDimension = 16384;

IWICImagingFactory *ensureWicFactory()
{
    if (wicFactory)
        return wicFactory.Get();
    if (!comInitialized)
    {
        const HRESULT initHr =
            CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        if (initHr == S_OK || initHr == S_FALSE)
            comInitialized = true;
        else if (initHr != RPC_E_CHANGED_MODE)
            return nullptr;
    }
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(wicFactory.GetAddressOf()))))
    {
        wicFactory.Reset();
        return nullptr;
    }
    return wicFactory.Get();
}

void clearScaledBitmap()
{
    if (scaledBitmap)
    {
        DeleteObject(scaledBitmap);
        scaledBitmap = nullptr;
    }
    scaledW = 0;
    scaledH = 0;
}

void clearImagePreview()
{
    previewItem.reset();
    previewBitmap.Reset();
    previewImgW = 0;
    previewImgH = 0;
    previewHasAlpha = false;
    previewFailed = false;
    clearScaledBitmap();
}

void shutdownCom()
{
    clearImagePreview();
    wicFactory.Reset();
    if (comInitialized)
    {
        CoUninitialize();
        comInitialized = false;
    }
}

RECT fitImageRect(int paneW, int paneH, unsigned imgW, unsigned imgH, int pad)
{
    RECT empty{};
    if (paneW <= 0 || paneH <= 0 || imgW == 0 || imgH == 0)
        return empty;
    pad = std::max(0, pad);
    const int availW = paneW - pad * 2;
    const int availH = paneH - pad * 2;
    if (availW <= 0 || availH <= 0)
        return empty;
    const double scaleX = static_cast<double>(availW) / static_cast<double>(imgW);
    const double scaleY = static_cast<double>(availH) / static_cast<double>(imgH);
    const double scale = std::min(1.0, std::min(scaleX, scaleY));
    const int destW = std::max(1, static_cast<int>(static_cast<double>(imgW) * scale + 0.5));
    const int destH = std::max(1, static_cast<int>(static_cast<double>(imgH) * scale + 0.5));
    const int left = (paneW - destW) / 2;
    const int top = (paneH - destH) / 2;
    return RECT{left, top, left + destW, top + destH};
}

BYTE extractChannel8(DWORD pixel, DWORD mask)
{
    if (mask == 0xFF000000u)
        return static_cast<BYTE>((pixel >> 24) & 0xFFu);
    if (mask == 0)
        return 255;
    unsigned shift = 0;
    DWORD shifted = mask;
    while ((shifted & 1u) == 0)
    {
        ++shift;
        shifted >>= 1;
    }
    unsigned bits = 0;
    DWORD countMask = shifted;
    while (countMask & 1u)
    {
        ++bits;
        countMask >>= 1;
    }
    if (bits == 0)
        return 255;
    const DWORD maxVal = (bits >= 32) ? 0xFFFFFFFFu : ((1u << bits) - 1u);
    const DWORD val = ((pixel & mask) >> shift) & maxVal;
    if (bits == 8)
        return static_cast<BYTE>(val);
    if (bits > 8)
        return static_cast<BYTE>(val >> (bits - 8));
    return static_cast<BYTE>((val * 255u + maxVal / 2u) / maxVal);
}

bool decodePngToWic(const std::vector<BYTE> &data, ComPtr<IWICBitmap> &outBitmap, unsigned &outW,
                    unsigned &outH, bool &outHasAlpha)
{
    outBitmap.Reset();
    outW = 0;
    outH = 0;
    outHasAlpha = false;
    if (data.empty() || data.size() > MAXDWORD)
        return false;
    IWICImagingFactory *factory = ensureWicFactory();
    if (!factory)
        return false;
    ComPtr<IWICStream> stream;
    if (FAILED(factory->CreateStream(stream.GetAddressOf())))
        return false;
    if (FAILED(stream->InitializeFromMemory(const_cast<BYTE *>(data.data()),
                                            static_cast<DWORD>(data.size()))))
        return false;
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr,
                                                WICDecodeMetadataCacheOnDemand,
                                                decoder.GetAddressOf())))
        return false;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, frame.GetAddressOf())))
        return false;
    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0 || w > MaxPreviewDimension ||
        h > MaxPreviewDimension || uint64_t(w) * h > MaxPreviewPixels)
        return false;
    ComPtr<IWICBitmapSource> converted;
    if (FAILED(WICConvertBitmapSource(GUID_WICPixelFormat32bppPBGRA, frame.Get(),
                                      converted.GetAddressOf())))
        return false;
    ComPtr<IWICBitmap> bitmap;
    if (FAILED(factory->CreateBitmapFromSource(converted.Get(), WICBitmapCacheOnLoad,
                                               bitmap.GetAddressOf())))
        return false;
    ComPtr<IWICBitmapLock> lock;
    WICRect rect{0, 0, static_cast<INT>(w), static_cast<INT>(h)};
    if (SUCCEEDED(bitmap->Lock(&rect, WICBitmapLockRead, lock.GetAddressOf())))
    {
        UINT bufSize = 0, stride = 0;
        BYTE *ptr = nullptr;
        if (SUCCEEDED(lock->GetStride(&stride)) &&
            SUCCEEDED(lock->GetDataPointer(&bufSize, &ptr)) && ptr)
        {
            for (UINT y = 0; y < h && !outHasAlpha; ++y)
            {
                const BYTE *row = ptr + static_cast<size_t>(y) * stride;
                for (UINT x = 0; x < w; ++x)
                {
                    if (row[x * 4 + 3] < 255)
                    {
                        outHasAlpha = true;
                        break;
                    }
                }
            }
        }
    }
    outW = w;
    outH = h;
    outBitmap = std::move(bitmap);
    return true;
}

struct DibInfo
{
    unsigned width = 0, height = 0;
    WORD bitCount = 0;
    DWORD compression = BI_RGB;
    DWORD alphaMask = 0;
    bool hasAlphaMask = false;
    bool topDown = false;
    size_t pixelOffset = 0;
};

bool parseDibInfo(const std::vector<BYTE> &data, DibInfo &info)
{
    if (data.size() < sizeof(DWORD))
        return false;
    DWORD headerSize = 0;
    memcpy(&headerSize, data.data(), sizeof(headerSize));
    if (headerSize > data.size())
        return false;

    uint64_t maskBytes = 0;
    uint64_t paletteBytes = 0;
    DWORD imageSize = 0;
    if (headerSize == sizeof(BITMAPCOREHEADER))
    {
        BITMAPCOREHEADER core{};
        memcpy(&core, data.data(), sizeof(core));
        if (core.bcPlanes != 1 || core.bcWidth == 0 || core.bcHeight == 0 ||
            core.bcWidth > MaxPreviewDimension || core.bcHeight > MaxPreviewDimension)
            return false;
        if (core.bcBitCount != 1 && core.bcBitCount != 4 && core.bcBitCount != 8 &&
            core.bcBitCount != 24)
            return false;
        info.width = core.bcWidth;
        info.height = core.bcHeight;
        info.bitCount = core.bcBitCount;
        info.compression = BI_RGB;
        info.topDown = false;
        const uint64_t paletteEntries = (core.bcBitCount <= 8) ? (1ULL << core.bcBitCount) : 0ULL;
        paletteBytes = paletteEntries * sizeof(RGBTRIPLE);
    }
    else if (headerSize >= sizeof(BITMAPINFOHEADER))
    {
        BITMAPINFOHEADER bih{};
        memcpy(&bih, data.data(), sizeof(bih));
        if (bih.biPlanes != 1 || bih.biWidth <= 0 ||
            static_cast<unsigned>(bih.biWidth) > MaxPreviewDimension || bih.biHeight == 0 ||
            bih.biHeight == LONG_MIN)
            return false;
        const unsigned absHeight =
            static_cast<unsigned>(bih.biHeight < 0 ? -bih.biHeight : bih.biHeight);
        if (absHeight == 0 || absHeight > MaxPreviewDimension)
            return false;
        info.width = static_cast<unsigned>(bih.biWidth);
        info.height = absHeight;
        info.bitCount = bih.biBitCount;
        info.compression = bih.biCompression;
        info.topDown = (bih.biHeight < 0);
        imageSize = bih.biSizeImage;

        if (info.compression == BI_RGB)
        {
            if (info.bitCount != 1 && info.bitCount != 4 && info.bitCount != 8 &&
                info.bitCount != 16 && info.bitCount != 24 && info.bitCount != 32)
                return false;
        }
        else if (info.compression == BI_BITFIELDS)
        {
            if (info.bitCount != 16 && info.bitCount != 32)
                return false;
            if (headerSize == sizeof(BITMAPINFOHEADER))
            {
                maskBytes = 3ULL * sizeof(DWORD);
            }
            else if (headerSize >= sizeof(BITMAPV4HEADER))
            {
                BITMAPV4HEADER v4{};
                memcpy(&v4, data.data(), sizeof(v4));
                info.alphaMask = (info.bitCount == 16) ? (v4.bV4AlphaMask & 0xFFFFu) : v4.bV4AlphaMask;
                if (info.alphaMask != 0)
                {
                    DWORD shifted = info.alphaMask;
                    while ((shifted & 1u) == 0)
                        shifted >>= 1;
                    if ((shifted & (shifted + 1u)) != 0)
                        return false;
                    info.hasAlphaMask = true;
                }
            }
        }
        else if (info.compression == BI_RLE8)
        {
            if (info.bitCount != 8 || info.topDown)
                return false;
        }
        else if (info.compression == BI_RLE4)
        {
            if (info.bitCount != 4 || info.topDown)
                return false;
        }
        else
        {
            return false;
        }

        uint64_t paletteEntries = 0;
        if (bih.biClrUsed == 0)
            paletteEntries = (info.bitCount <= 8) ? (1ULL << info.bitCount) : 0ULL;
        else if (info.bitCount <= 8)
            paletteEntries = std::min<uint64_t>(bih.biClrUsed, 256ULL);
        else
            paletteEntries = bih.biClrUsed;
        paletteBytes = paletteEntries * sizeof(RGBQUAD);
    }
    else
    {
        return false;
    }

    if (uint64_t(info.width) * info.height > MaxPreviewPixels)
        return false;

    uint64_t offset64 = headerSize;
    if (maskBytes > data.size() - offset64)
        return false;
    offset64 += maskBytes;
    if (paletteBytes > data.size() - offset64)
        return false;
    offset64 += paletteBytes;
    if (offset64 >= data.size())
        return false;

    const uint64_t remaining = data.size() - offset64;
    if (info.compression == BI_RLE8 || info.compression == BI_RLE4)
    {
        if (imageSize == 0 || imageSize > remaining)
            return false;
    }
    else
    {
        const uint64_t stride = ((uint64_t(info.width) * info.bitCount + 31ULL) / 32ULL) * 4ULL;
        const uint64_t required = stride * info.height;
        if (required > remaining)
            return false;
    }
    info.pixelOffset = static_cast<size_t>(offset64);
    return true;
}

bool decodeDibToWic(const std::vector<BYTE> &data, ComPtr<IWICBitmap> &outBitmap, unsigned &outW,
                    unsigned &outH, bool &outHasAlpha)
{
    outBitmap.Reset();
    outW = 0;
    outH = 0;
    outHasAlpha = false;
    DibInfo info{};
    if (!parseDibInfo(data, info))
        return false;
    IWICImagingFactory *factory = ensureWicFactory();
    if (!factory)
        return false;

    HDC screenDc = GetDC(nullptr);
    HDC memDc = CreateCompatibleDC(screenDc);
    if (!memDc)
    {
        if (screenDc)
            ReleaseDC(nullptr, screenDc);
        return false;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = static_cast<LONG>(info.width);
    bmi.bmiHeader.biHeight = -static_cast<LONG>(info.height);
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void *rawBits = nullptr;
    HBITMAP dib = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &rawBits, nullptr, 0);
    if (!dib || !rawBits)
    {
        if (dib)
            DeleteObject(dib);
        DeleteDC(memDc);
        if (screenDc)
            ReleaseDC(nullptr, screenDc);
        return false;
    }

    HGDIOBJ oldBmp = SelectObject(memDc, dib);
    SetStretchBltMode(memDc, COLORONCOLOR);
    const int drawn = StretchDIBits(
        memDc, 0, 0, static_cast<int>(info.width), static_cast<int>(info.height), 0, 0,
        static_cast<int>(info.width), static_cast<int>(info.height),
        data.data() + info.pixelOffset, reinterpret_cast<const BITMAPINFO *>(data.data()),
        DIB_RGB_COLORS, SRCCOPY);
    GdiFlush();

    bool ok = false;
    if (drawn != 0 && drawn != GDI_ERROR)
    {
        BYTE *dst = static_cast<BYTE *>(rawBits);
        const size_t totalPixels = static_cast<size_t>(info.width) * info.height;
        const bool inspectSourceAlpha =
            (info.bitCount == 32 &&
             (info.compression == BI_RGB ||
              (info.compression == BI_BITFIELDS && info.hasAlphaMask))) ||
            (info.bitCount == 16 && info.compression == BI_BITFIELDS && info.hasAlphaMask);

        if (!inspectSourceAlpha)
        {
            for (size_t i = 0; i < totalPixels; ++i)
                dst[i * 4 + 3] = 255;
        }
        else
        {
            const DWORD alphaMask =
                (info.compression == BI_BITFIELDS) ? info.alphaMask : 0xFF000000u;
            const BYTE *srcBase = data.data() + info.pixelOffset;
            const size_t srcBppBytes = info.bitCount / 8;
            const size_t srcStride = ((static_cast<size_t>(info.width) * info.bitCount + 31) / 32) * 4;
            const size_t dstStride = static_cast<size_t>(info.width) * 4;
            bool anyNonZero = false;
            bool anyPartial = false;
            for (unsigned y = 0; y < info.height; ++y)
            {
                const unsigned srcY = info.topDown ? y : (info.height - 1 - y);
                const BYTE *srcRow = srcBase + static_cast<size_t>(srcY) * srcStride;
                for (unsigned x = 0; x < info.width; ++x)
                {
                    DWORD srcPx = 0;
                    memcpy(&srcPx, srcRow + static_cast<size_t>(x) * srcBppBytes, srcBppBytes);
                    const BYTE a = extractChannel8(srcPx, alphaMask);
                    if (a != 0)
                        anyNonZero = true;
                    if (a < 255)
                        anyPartial = true;
                    if (anyNonZero && anyPartial)
                        break;
                }
                if (anyNonZero && anyPartial)
                    break;
            }
            if (!anyNonZero)
            {
                for (size_t i = 0; i < totalPixels; ++i)
                    dst[i * 4 + 3] = 255;
            }
            else
            {
                outHasAlpha = anyPartial;
                for (unsigned y = 0; y < info.height; ++y)
                {
                    const unsigned srcY = info.topDown ? y : (info.height - 1 - y);
                    const BYTE *srcRow = srcBase + static_cast<size_t>(srcY) * srcStride;
                    BYTE *dstRow = dst + static_cast<size_t>(y) * dstStride;
                    for (unsigned x = 0; x < info.width; ++x)
                    {
                        DWORD srcPx = 0;
                        memcpy(&srcPx, srcRow + static_cast<size_t>(x) * srcBppBytes, srcBppBytes);
                        const BYTE a = extractChannel8(srcPx, alphaMask);
                        BYTE *px = dstRow + static_cast<size_t>(x) * 4;
                        px[0] = static_cast<BYTE>((px[0] * a + 127) / 255);
                        px[1] = static_cast<BYTE>((px[1] * a + 127) / 255);
                        px[2] = static_cast<BYTE>((px[2] * a + 127) / 255);
                        px[3] = a;
                    }
                }
            }
        }

        const UINT byteSize = static_cast<UINT>(totalPixels * 4);
        if (SUCCEEDED(factory->CreateBitmapFromMemory(
                info.width, info.height, GUID_WICPixelFormat32bppPBGRA, info.width * 4, byteSize,
                dst, outBitmap.GetAddressOf())))
        {
            outW = info.width;
            outH = info.height;
            ok = true;
        }
    }

    SelectObject(memDc, oldBmp);
    DeleteObject(dib);
    DeleteDC(memDc);
    if (screenDc)
        ReleaseDC(nullptr, screenDc);
    return ok;
}

bool ensureScaledBitmap(int destW, int destH)
{
    if (!previewBitmap || destW <= 0 || destH <= 0)
        return false;
    if (scaledBitmap && scaledW == destW && scaledH == destH)
        return true;
    clearScaledBitmap();
    IWICImagingFactory *factory = ensureWicFactory();
    if (!factory)
        return false;
    ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(factory->CreateBitmapScaler(scaler.GetAddressOf())))
        return false;
    if (FAILED(scaler->Initialize(previewBitmap.Get(), static_cast<UINT>(destW),
                                  static_cast<UINT>(destH), WICBitmapInterpolationModeFant)))
        return false;

    HDC screenDc = GetDC(nullptr);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = destW;
    bmi.bmiHeader.biHeight = -destH;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void *bits = nullptr;
    HBITMAP dib = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (screenDc)
        ReleaseDC(nullptr, screenDc);
    if (!dib || !bits)
    {
        if (dib)
            DeleteObject(dib);
        return false;
    }
    const UINT stride = static_cast<UINT>(destW) * 4;
    const UINT totalBytes = stride * static_cast<UINT>(destH);
    if (FAILED(scaler->CopyPixels(nullptr, stride, totalBytes, static_cast<BYTE *>(bits))))
    {
        DeleteObject(dib);
        return false;
    }
    scaledBitmap = dib;
    scaledW = destW;
    scaledH = destH;
    return true;
}

void drawCheckerboard(HDC hdc, const RECT &rect, int cellSize)
{
    cellSize = std::max(4, cellSize);
    const COLORREF bg = GetSysColor(COLOR_WINDOW);
    const int luma = (GetRValue(bg) * 299 + GetGValue(bg) * 587 + GetBValue(bg) * 114) / 1000;
    const DWORD c1 = luma >= 128 ? 0x00FFFFFFu : 0x002E2E2Eu;
    const DWORD c2 = luma >= 128 ? 0x00E6E6E6u : 0x00404040u;
    const int patSize = cellSize * 2;
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = patSize;
    bmi.bmiHeader.biHeight = -patSize;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void *bits = nullptr;
    HBITMAP patBmp = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (patBmp && bits)
    {
        auto *px = static_cast<DWORD *>(bits);
        for (int y = 0; y < patSize; ++y)
        {
            const bool rowOdd = y >= cellSize;
            for (int x = 0; x < patSize; ++x)
                px[y * patSize + x] = (rowOdd != (x >= cellSize)) ? c2 : c1;
        }
        HBRUSH brush = CreatePatternBrush(patBmp);
        if (brush)
        {
            POINT oldOrg{};
            SetBrushOrgEx(hdc, rect.left, rect.top, &oldOrg);
            FillRect(hdc, &rect, brush);
            SetBrushOrgEx(hdc, oldOrg.x, oldOrg.y, nullptr);
            DeleteObject(brush);
        }
        DeleteObject(patBmp);
        return;
    }
    if (patBmp)
        DeleteObject(patBmp);
}

LRESULT CALLBACK imagePreviewProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m)
    {
    case WM_ERASEBKGND:
        return 1;
    case WM_SIZE:
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_PAINT:
    {
        PAINTSTRUCT ps{};
        HDC paintDc = BeginPaint(h, &ps);
        RECT rc{};
        GetClientRect(h, &rc);
        const int cw = std::max(0L, rc.right - rc.left);
        const int ch = std::max(0L, rc.bottom - rc.top);
        if (cw > 0 && ch > 0)
        {
            HDC backDc = CreateCompatibleDC(paintDc);
            HBITMAP backBmp = CreateCompatibleBitmap(paintDc, cw, ch);
            HGDIOBJ oldBack = backDc ? SelectObject(backDc, backBmp) : nullptr;
            HDC targetDc = (backDc && backBmp) ? backDc : paintDc;

            FillRect(targetDc, &rc, reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1));
            const int dpi = GetDeviceCaps(paintDc, LOGPIXELSX);
            const int pad = MulDiv(4, dpi > 0 ? dpi : 96, 96);

            bool drewImage = false;
            bool tooSmall = false;
            if (!previewFailed && previewBitmap)
            {
                const RECT dest = fitImageRect(cw, ch, previewImgW, previewImgH, pad);
                const int destW = dest.right - dest.left;
                const int destH = dest.bottom - dest.top;
                if (destW <= 0 || destH <= 0)
                {
                    tooSmall = true;
                }
                else if (ensureScaledBitmap(destW, destH))
                {
                    if (previewHasAlpha)
                        drawCheckerboard(targetDc, dest, MulDiv(8, dpi > 0 ? dpi : 96, 96));
                    HDC srcDc = CreateCompatibleDC(targetDc);
                    if (srcDc)
                    {
                        HGDIOBJ oldSrc = SelectObject(srcDc, scaledBitmap);
                        BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
                        AlphaBlend(targetDc, dest.left, dest.top, destW, destH, srcDc, 0, 0, destW,
                                   destH, bf);
                        SelectObject(srcDc, oldSrc);
                        DeleteDC(srcDc);
                        drewImage = true;
                    }
                }
            }
            if (!drewImage && !tooSmall)
            {
                RECT textRect = rc;
                InflateRect(&textRect, -pad, -pad);
                if (textRect.right > textRect.left && textRect.bottom > textRect.top)
                {
                    std::wstring message = L"Preview unavailable";
                    if (previewItem && !previewItem->label.empty())
                        message += L"\r\n" + previewItem->label;
                    HGDIOBJ oldFont = uiFont ? SelectObject(targetDc, uiFont) : nullptr;
                    SetBkMode(targetDc, TRANSPARENT);
                    SetTextColor(targetDc, GetSysColor(COLOR_GRAYTEXT));
                    DrawTextW(targetDc, message.c_str(), -1, &textRect,
                              DT_CENTER | DT_VCENTER | DT_WORDBREAK | DT_NOPREFIX);
                    if (oldFont)
                        SelectObject(targetDc, oldFont);
                }
            }

            if (targetDc == backDc)
            {
                BitBlt(paintDc, 0, 0, cw, ch, backDc, 0, 0, SRCCOPY);
                SelectObject(backDc, oldBack);
            }
            if (backBmp)
                DeleteObject(backBmp);
            if (backDc)
                DeleteDC(backDc);
        }
        EndPaint(h, &ps);
        return 0;
    }
    default:
        return DefWindowProcW(h, m, w, l);
    }
}

void registerImagePreviewClass(HINSTANCE instance)
{
    WNDCLASSEXW existing{sizeof(existing)};
    if (GetClassInfoExW(instance, L"MultiPasteImagePreview", &existing))
        return;
    WNDCLASSW wc{};
    wc.lpfnWndProc = imagePreviewProc;
    wc.hInstance = instance;
    wc.lpszClassName = L"MultiPasteImagePreview";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    RegisterClassW(&wc);
}

int minWindowHeight()
{
    return std::max(MinWindowHeight, searchHeight + 140);
}

WindowBounds clampWindowBounds(int x, int y, int width, int height, const RECT &workArea)
{
    const int64_t workW64 =
        std::max<int64_t>(1, static_cast<int64_t>(workArea.right) - workArea.left);
    const int64_t workH64 =
        std::max<int64_t>(1, static_cast<int64_t>(workArea.bottom) - workArea.top);
    const int workW = static_cast<int>(std::min<int64_t>(workW64, INT_MAX));
    const int workH = static_cast<int>(std::min<int64_t>(workH64, INT_MAX));
    const int minW = std::min(MinWindowWidth, workW);
    const int minH = std::min(minWindowHeight(), workH);
    WindowBounds result{};
    result.width = std::clamp(width, minW, workW);
    result.height = std::clamp(height, minH, workH);
    const int64_t maxX =
        std::max<int64_t>(workArea.left, static_cast<int64_t>(workArea.right) - result.width);
    const int64_t maxY =
        std::max<int64_t>(workArea.top, static_cast<int64_t>(workArea.bottom) - result.height);
    result.x = static_cast<int>(std::clamp<int64_t>(x, workArea.left, maxX));
    result.y = static_cast<int>(std::clamp<int64_t>(y, workArea.top, maxY));
    result.valid = true;
    return result;
}

RECT makeMonitorQueryRect(const WindowBounds &bounds)
{
    const int64_t left = bounds.x;
    const int64_t top = bounds.y;
    const int64_t right = std::clamp<int64_t>(left + bounds.width, LONG_MIN, LONG_MAX);
    const int64_t bottom = std::clamp<int64_t>(top + bounds.height, LONG_MIN, LONG_MAX);
    return RECT{static_cast<LONG>(std::clamp<int64_t>(left, LONG_MIN, LONG_MAX)),
                static_cast<LONG>(std::clamp<int64_t>(top, LONG_MIN, LONG_MAX)),
                static_cast<LONG>(right), static_cast<LONG>(bottom)};
}

bool resolveMonitorWorkArea(HMONITOR monitor, RECT &workArea)
{
    if (monitor)
    {
        MONITORINFO mi{sizeof(mi)};
        if (GetMonitorInfoW(monitor, &mi) && mi.rcWork.right > mi.rcWork.left &&
            mi.rcWork.bottom > mi.rcWork.top)
        {
            workArea = mi.rcWork;
            return true;
        }
    }
    RECT fallback{};
    if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &fallback, 0) &&
        fallback.right > fallback.left && fallback.bottom > fallback.top)
    {
        workArea = fallback;
        return true;
    }
    return false;
}

void clampSavedWindowBounds(bool clampUnresolvedSize)
{
    if (!windowBounds.valid)
        return;
    const RECT savedRc = makeMonitorQueryRect(windowBounds);
    RECT workArea{};
    if (resolveMonitorWorkArea(MonitorFromRect(&savedRc, MONITOR_DEFAULTTONEAREST), workArea))
    {
        windowBounds = clampWindowBounds(windowBounds.x, windowBounds.y, windowBounds.width,
                                         windowBounds.height, workArea);
    }
    else if (clampUnresolvedSize)
    {
        windowBounds.width = std::clamp(windowBounds.width, MinWindowWidth, 16384);
        windowBounds.height = std::clamp(windowBounds.height, minWindowHeight(), 16384);
    }
}

bool readRegistryInt32(HKEY key, const wchar_t *name, int &out)
{
    DWORD type = 0;
    DWORD raw = 0;
    DWORD size = sizeof(raw);
    if (RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE *>(&raw), &size) !=
            ERROR_SUCCESS ||
        type != REG_DWORD || size != sizeof(raw))
        return false;
    out = static_cast<int>(static_cast<int32_t>(raw));
    return true;
}

bool writeRegistryInt32(HKEY key, const wchar_t *name, int value)
{
    const DWORD raw = static_cast<DWORD>(static_cast<int32_t>(value));
    return RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE *>(&raw),
                          sizeof(raw)) == ERROR_SUCCESS;
}

bool loadWindowBounds(HKEY root, const wchar_t *subkey, WindowBounds &out)
{
    out = WindowBounds{};
    if (!subkey || !*subkey)
        return false;
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, subkey, 0, KEY_READ, &key) != ERROR_SUCCESS)
        return false;
    int x = 0, y = 0, w = 0, h = 0;
    const bool ok = readRegistryInt32(key, L"WindowX", x) &&
                    readRegistryInt32(key, L"WindowY", y) &&
                    readRegistryInt32(key, L"WindowWidth", w) &&
                    readRegistryInt32(key, L"WindowHeight", h) && w > 0 && h > 0;
    RegCloseKey(key);
    if (!ok)
        return false;
    out.x = x;
    out.y = y;
    out.width = w;
    out.height = h;
    out.valid = true;
    return true;
}

bool saveWindowBounds(HKEY root, const wchar_t *subkey, const WindowBounds &bounds)
{
    if (!bounds.valid || !subkey || !*subkey || bounds.width <= 0 || bounds.height <= 0)
        return false;
    HKEY key = nullptr;
    if (RegCreateKeyExW(root, subkey, 0, nullptr, REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &key,
                        nullptr) != ERROR_SUCCESS)
        return false;
    const bool ok = writeRegistryInt32(key, L"WindowX", bounds.x) &&
                    writeRegistryInt32(key, L"WindowY", bounds.y) &&
                    writeRegistryInt32(key, L"WindowWidth", bounds.width) &&
                    writeRegistryInt32(key, L"WindowHeight", bounds.height);
    RegCloseKey(key);
    return ok;
}

void captureWindowBounds()
{
    if (!IsWindow(window) || !IsWindowVisible(window) || IsIconic(window) || IsZoomed(window))
        return;
    RECT rc{};
    if (!GetWindowRect(window, &rc))
        return;
    const int w = static_cast<int>(rc.right - rc.left);
    const int h = static_cast<int>(rc.bottom - rc.top);
    if (w <= 0 || h <= 0)
        return;
    windowBounds.x = static_cast<int>(rc.left);
    windowBounds.y = static_cast<int>(rc.top);
    windowBounds.width = w;
    windowBounds.height = h;
    windowBounds.valid = true;
}

void persistWindowBoundsIfChanged()
{
    if (!settingsRegistrySubkey || !windowBounds.valid || windowBounds == persistedBounds)
        return;
    if (saveWindowBounds(HKEY_CURRENT_USER, settingsRegistrySubkey, windowBounds))
        persistedBounds = windowBounds;
}

void hidePopup()
{
    captureWindowBounds();
    persistWindowBoundsIfChanged();
    ShowWindow(window, SW_HIDE);
    clearImagePreview();
}
std::wstring normalizeNewlines(const std::wstring &text, size_t maxChars = 16384)
{
    std::wstring out;
    size_t limit = std::min(text.size(), maxChars);
    if (limit > 0 && limit < text.size() && text[limit - 1] >= 0xD800 &&
        text[limit - 1] <= 0xDBFF && text[limit] >= 0xDC00 && text[limit] <= 0xDFFF)
        --limit;
    out.reserve(limit);
    for (size_t i = 0; i < limit; ++i)
    {
        wchar_t c = text[i];
        if (c == L'\r')
        {
            out += L"\r\n";
            if (i + 1 < limit && text[i + 1] == L'\n')
                ++i;
        }
        else if (c == L'\n')
        {
            out += L"\r\n";
        }
        else
        {
            out.push_back(c);
        }
    }
    return out;
}
void updatePreview()
{
    if (!previewBox)
        return;
    LRESULT n = SendMessageW(listBox, LB_GETCURSEL, 0, 0);
    if (n < 0 || static_cast<size_t>(n) >= visible.size())
    {
        clearImagePreview();
        if (imagePreview)
            ShowWindow(imagePreview, SW_HIDE);
        ShowWindow(previewBox, SW_SHOW);
        SetWindowTextW(previewBox, L"");
        return;
    }
    const Item &item = visible[n];
    if (item->format == CF_UNICODETEXT)
    {
        clearImagePreview();
        if (imagePreview)
            ShowWindow(imagePreview, SW_HIDE);
        ShowWindow(previewBox, SW_SHOW);
        SetWindowTextW(previewBox, normalizeNewlines(item->label).c_str());
        return;
    }
    if (previewItem != item)
    {
        clearImagePreview();
        previewItem = item;
        bool decoded = false;
        if (item->format == pngFormat)
            decoded =
                decodePngToWic(item->data, previewBitmap, previewImgW, previewImgH, previewHasAlpha);
        else if (item->format == CF_DIB || item->format == CF_DIBV5)
            decoded =
                decodeDibToWic(item->data, previewBitmap, previewImgW, previewImgH, previewHasAlpha);
        previewFailed = !decoded;
    }
    ShowWindow(previewBox, SW_HIDE);
    SetWindowTextW(previewBox, L"");
    if (imagePreview)
    {
        ShowWindow(imagePreview, SW_SHOW);
        InvalidateRect(imagePreview, nullptr, FALSE);
    }
}
void layoutControls(int clientW, int clientH)
{
    const int pad = 8;
    const int gap = 8;
    const int width = std::max(0, clientW - pad * 2);
    const int availH = std::max(0, clientH - pad * 2 - searchHeight - gap * 2);
    const int listH = std::max(60, availH * 55 / 100);
    const int previewH = std::max(0, availH - listH);
    const int previewY = pad + searchHeight + gap + listH + gap;
    MoveWindow(searchBox, pad, pad, width, searchHeight, TRUE);
    MoveWindow(listBox, pad, pad + searchHeight + gap, width, listH, TRUE);
    MoveWindow(previewBox, pad, previewY, width, previewH, TRUE);
    if (imagePreview)
        MoveWindow(imagePreview, pad, previewY, width, previewH, TRUE);
}
void refresh()
{
    wchar_t query[1024]{};
    GetWindowTextW(searchBox, query, 1024);
    SendMessageW(listBox, LB_RESETCONTENT, 0, 0);
    visible.clear();
    for (size_t i = 0; i < history.size(); ++i)
    {
        if (*query &&
            FindStringOrdinal(FIND_FROMSTART, history[i]->label.c_str(), -1, query, -1, TRUE) < 0)
            continue;
        auto preview = history[i]->label.substr(0, 160);
        for (auto &c : preview)
            if (c == L'\r' || c == L'\n' || c == L'\t')
                c = L' ';
        SendMessageW(listBox, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(preview.c_str()));
        visible.push_back(history[i]);
    }
    if (!visible.empty())
        SendMessageW(listBox, LB_SETCURSEL, 0, 0);
    updatePreview();
}
void capture()
{
    if (!OpenClipboard(window))
    {
        SetTimer(window, 2, 40, nullptr);
        return;
    }
    KillTimer(window, 2);
    const DWORD sequence = GetClipboardSequenceNumber();
    if (ownSequence && sequence == ownSequence)
    {
        CloseClipboard();
        return;
    }
    ownSequence = 0;
    auto entry = std::make_shared<Entry>();
    // Try each representation in order; a large or unavailable bitmap must not
    // hide a smaller PNG offered by the same clipboard copy.
    const UINT formats[] = {CF_DIBV5, CF_DIB, pngFormat, CF_UNICODETEXT};
    for (UINT format : formats)
    {
        if (!format || !IsClipboardFormatAvailable(format))
            continue;
        entry->format = format;
        HANDLE data = GetClipboardData(format);
        if (data)
        {
            size_t bytes = GlobalSize(data);
            const size_t limit = format == CF_UNICODETEXT ? 256 * 1024 : ImageLimit;
            if (bytes && bytes <= limit)
            {
                auto p = static_cast<const BYTE *>(GlobalLock(data));
                if (p)
                {
                    if (format == CF_UNICODETEXT)
                    {
                        auto text = reinterpret_cast<const wchar_t *>(p);
                        size_t n = 0;
                        while (n < bytes / sizeof(wchar_t) && text[n])
                            ++n;
                        if (n && n < bytes / sizeof(wchar_t))
                        {
                            entry->label.assign(text, n);
                            entry->data.assign(p, p + (n + 1) * sizeof(wchar_t));
                        }
                    }
                    else
                    {
                        // Preserve the original clipboard payload, including palettes and alpha.
                        entry->data.assign(p, p + bytes);
                        entry->source = clipboardSource();
                        imageDimensions(*entry);
                        const auto dimensions = entry->width && entry->height
                                                    ? std::to_wstring(entry->width) + L" x " +
                                                          std::to_wstring(entry->height) + L" px"
                                                    : L"Unknown dimensions";
                        entry->label = L"[Image] " + entry->source + L" | " + dimensions + L" | " +
                                       std::to_wstring((bytes + 1023) / 1024) + L" KiB";
                    }
                    GlobalUnlock(data);
                }
            }
        }
        if (!entry->data.empty())
            break;
    }
    CloseClipboard();
    if (entry->data.empty())
        return;
    history.erase(std::remove_if(history.begin(), history.end(),
                                 [&](const Item &item) {
                                     return item->format == entry->format &&
                                            item->data == entry->data;
                                 }),
                  history.end());
    history.push_front(entry);
    size_t total = 0;
    for (const auto &item : history)
        total += item->data.size();
    while (history.size() > 50 || total > HistoryLimit)
    {
        total -= history.back()->data.size();
        history.pop_back();
    }
}

void show()
{
    previous = GetForegroundWindow();
    captureWindowBounds();
    if (windowBounds.valid)
    {
        clampSavedWindowBounds(false);
    }
    else
    {
        POINT p{};
        GetCursorPos(&p);
        RECT workArea{};
        if (resolveMonitorWorkArea(MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST), workArea))
        {
            windowBounds =
                clampWindowBounds(p.x, p.y, DefaultWindowWidth, DefaultWindowHeight, workArea);
        }
        else
        {
            windowBounds = WindowBounds{0, 0, DefaultWindowWidth, DefaultWindowHeight, true};
        }
    }
    SetWindowPos(window, HWND_TOPMOST, windowBounds.x, windowBounds.y, windowBounds.width,
                 windowBounds.height, SWP_SHOWWINDOW);
    RECT clientRc{};
    GetClientRect(window, &clientRc);
    layoutControls(clientRc.right - clientRc.left, clientRc.bottom - clientRc.top);
    SetWindowTextW(searchBox, L"");
    refresh();
    SetForegroundWindow(window);
    SetFocus(searchBox);
}
void paste()
{
    LRESULT n = SendMessageW(listBox, LB_GETCURSEL, 0, 0);
    if (n < 0 || size_t(n) >= visible.size())
        return;
    auto item = visible[n];
    if (!OpenClipboard(window))
        return;
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, item->data.size());
    if (!mem)
    {
        CloseClipboard();
        return;
    }
    void *p = GlobalLock(mem);
    if (!p)
    {
        GlobalFree(mem);
        CloseClipboard();
        return;
    }
    memcpy(p, item->data.data(), item->data.size());
    GlobalUnlock(mem);
    if (!EmptyClipboard() || !SetClipboardData(item->format, mem))
    {
        GlobalFree(mem);
        CloseClipboard();
        return;
    }
    ownSequence = GetClipboardSequenceNumber();
    CloseClipboard();
    hidePopup();
    if (IsWindow(previous) && SetForegroundWindow(previous))
    {
        pendingPaste = true;
        SetTimer(window, 3, 30, nullptr);
    }
}
LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m)
    {
    case WM_CREATE:
    {
        NONCLIENTMETRICSW ncm{sizeof(ncm)};
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0))
        {
            uiFont = CreateFontIndirectW(&ncm.lfMessageFont);
            ownsUiFont = uiFont != nullptr;
        }
        if (!uiFont)
            uiFont = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
        HDC hdc = GetDC(h);
        if (hdc)
        {
            HGDIOBJ old = SelectObject(hdc, uiFont);
            TEXTMETRICW tm{};
            if (GetTextMetricsW(hdc, &tm))
                searchHeight = std::max(26, static_cast<int>(tm.tmHeight) + 10);
            SelectObject(hdc, old);
            ReleaseDC(h, hdc);
        }
        searchBox =
            CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                            8, 8, 448, searchHeight, h, (HMENU)1, nullptr, nullptr);
        listBox = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"",
                                  WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY, 8,
                                  16 + searchHeight, 448, 180, h, (HMENU)2, nullptr, nullptr);
        previewBox = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                     WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE |
                                         ES_READONLY | ES_AUTOVSCROLL,
                                     8, 204 + searchHeight, 448, 120, h, (HMENU)3, nullptr, nullptr);
        HINSTANCE inst = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(h, GWLP_HINSTANCE));
        registerImagePreviewClass(inst);
        imagePreview = CreateWindowExW(WS_EX_CLIENTEDGE, L"MultiPasteImagePreview", L"", WS_CHILD,
                                       8, 204 + searchHeight, 448, 120, h, (HMENU)4, inst, nullptr);
        for (HWND ctrl : {searchBox, listBox, previewBox})
            SendMessageW(ctrl, WM_SETFONT, reinterpret_cast<WPARAM>(uiFont), TRUE);
        SendMessageW(previewBox, EM_SETLIMITTEXT, 0, 0);
        RECT rc{};
        GetClientRect(h, &rc);
        layoutControls(rc.right - rc.left, rc.bottom - rc.top);
        break;
    }
    case WM_GETMINMAXINFO:
    {
        auto *mmi = reinterpret_cast<MINMAXINFO *>(l);
        if (mmi)
        {
            mmi->ptMinTrackSize.x = MinWindowWidth;
            mmi->ptMinTrackSize.y = minWindowHeight();
        }
        return 0;
    }
    case WM_SIZE:
        layoutControls(LOWORD(l), HIWORD(l));
        break;
    case WM_EXITSIZEMOVE:
        captureWindowBounds();
        persistWindowBoundsIfChanged();
        break;
    case WM_COMMAND:
        if (LOWORD(w) == 1 && HIWORD(w) == EN_CHANGE)
            refresh();
        if (LOWORD(w) == 2 && HIWORD(w) == LBN_SELCHANGE)
            updatePreview();
        if (LOWORD(w) == 2 && HIWORD(w) == LBN_DBLCLK)
            paste();
        break;
    case WM_HOTKEY:
        show();
        break;
    case WM_CLIPBOARDUPDATE:
        capture();
        break;
    case WM_TIMER:
        if (w == 2)
        {
            KillTimer(h, 2);
            capture();
        }
        if (w == 3 && pendingPaste && !(GetAsyncKeyState(VK_CONTROL) & 0x8000) &&
            !(GetAsyncKeyState(VK_SHIFT) & 0x8000) && !(GetAsyncKeyState('V') & 0x8000))
        {
            KillTimer(h, 3);
            pendingPaste = false;
            if (GetForegroundWindow() == previous)
            {
                INPUT in[4]{};
                for (auto &i : in)
                    i.type = INPUT_KEYBOARD;
                in[0].ki.wVk = VK_CONTROL;
                in[1].ki.wVk = 'V';
                in[2].ki.wVk = 'V';
                in[2].ki.dwFlags = KEYEVENTF_KEYUP;
                in[3].ki.wVk = VK_CONTROL;
                in[3].ki.dwFlags = KEYEVENTF_KEYUP;
                SendInput(4, in, sizeof(INPUT));
            }
        }
        break;
    case WM_ACTIVATE:
        if (LOWORD(w) == WA_INACTIVE)
            hidePopup();
        break;
    case Tray:
        if (l == WM_LBUTTONUP)
            show();
        if (l == WM_RBUTTONUP)
        {
            HMENU menu = CreatePopupMenu();
            AppendMenuW(menu, MF_STRING, 10, L"Open history");
            AppendMenuW(menu, MF_STRING, 11, L"Clear history");
            AppendMenuW(menu, MF_STRING, 12, L"Exit");
            POINT p;
            GetCursorPos(&p);
            SetForegroundWindow(h);
            int cmd =
                TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, h, nullptr);
            DestroyMenu(menu);
            if (cmd == 10)
                show();
            if (cmd == 11)
            {
                history.clear();
                ownSequence = 0;
                refresh();
            }
            if (cmd == 12)
                DestroyWindow(h);
        }
        break;
    case WM_CLOSE:
        hidePopup();
        return 0;
    case WM_ENDSESSION:
        if (w)
        {
            captureWindowBounds();
            persistWindowBoundsIfChanged();
        }
        break;
    case WM_DESTROY:
        captureWindowBounds();
        persistWindowBoundsIfChanged();
        clearImagePreview();
        wicFactory.Reset();
        imagePreview = nullptr;
        previewBox = nullptr;
        if (ownsUiFont && uiFont)
        {
            DeleteObject(uiFont);
            uiFont = nullptr;
            ownsUiFont = false;
        }
        Shell_NotifyIconW(NIM_DELETE, &tray);
        RemoveClipboardFormatListener(h);
        UnregisterHotKey(h, 1);
        PostQuitMessage(0);
        break;
    default:
        return DefWindowProcW(h, m, w, l);
    }
    return 0;
}
int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int)
{
    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\MultiPaste.Singleton");
    if (!mutex || GetLastError() == ERROR_ALREADY_EXISTS)
        return 0;
    pngFormat = RegisterClipboardFormatW(L"PNG");
    SetProcessDPIAware();
    WNDCLASSW wc{};
    wc.lpfnWndProc = proc;
    wc.hInstance = instance;
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(101));
    wc.lpszClassName = L"MultiPaste";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    RegisterClassW(&wc);
    if (loadWindowBounds(HKEY_CURRENT_USER, settingsRegistrySubkey, windowBounds))
    {
        persistedBounds = windowBounds;
        clampSavedWindowBounds(true);
    }
    const int initX = windowBounds.valid ? windowBounds.x : 0;
    const int initY = windowBounds.valid ? windowBounds.y : 0;
    const int initW = windowBounds.valid ? windowBounds.width : DefaultWindowWidth;
    const int initH = windowBounds.valid ? windowBounds.height : DefaultWindowHeight;
    window = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"MultiPaste",
                             WS_OVERLAPPED | WS_CAPTION | WS_THICKFRAME, initX, initY, initW,
                             initH, nullptr, nullptr, instance, nullptr);
    if (!window)
    {
        CloseHandle(mutex);
        shutdownCom();
        return 1;
    }
    tray.cbSize = sizeof(tray);
    tray.hWnd = window;
    tray.uID = 1;
    tray.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    tray.uCallbackMessage = Tray;
    tray.hIcon = wc.hIcon;
    lstrcpyW(tray.szTip, L"MultiPaste - Ctrl+Shift+V");
    Shell_NotifyIconW(NIM_ADD, &tray);
    AddClipboardFormatListener(window);
    if (!RegisterHotKey(window, 1, MOD_CONTROL | MOD_SHIFT | MOD_NOREPEAT, 'V'))
        MessageBoxW(nullptr, L"Ctrl+Shift+V is already in use. Use the tray icon to open history.",
                    L"MultiPaste", MB_OK);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        if (IsWindowVisible(window) && msg.message == WM_KEYDOWN)
        {
            if (msg.wParam == VK_ESCAPE)
            {
                hidePopup();
                continue;
            }
            if (msg.wParam == VK_RETURN)
            {
                paste();
                continue;
            }
            if (msg.hwnd == searchBox && (msg.wParam == VK_DOWN || msg.wParam == VK_UP))
            {
                int n = (int)SendMessageW(listBox, LB_GETCURSEL, 0, 0);
                n += msg.wParam == VK_DOWN ? 1 : -1;
                if (!visible.empty())
                {
                    SendMessageW(listBox, LB_SETCURSEL, std::clamp(n, 0, (int)visible.size() - 1),
                                 0);
                    updatePreview();
                }
                continue;
            }
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    CloseHandle(mutex);
    shutdownCom();
    return 0;
}
