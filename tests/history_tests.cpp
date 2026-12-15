#include <windows.h>
#include <shellapi.h>
#include <array>
#include <cassert>
#include <iostream>
#include <map>
#include <vector>

static std::map<UINT, HGLOBAL> payloads;
static std::vector<UINT> requested;
static DWORD sequence = 1;
static bool locked = false, retry = false;
static BOOL WINAPI testOpen(HWND)
{
    return !locked;
}
static BOOL WINAPI testClose()
{
    return TRUE;
}
static HANDLE WINAPI testData(UINT format)
{
    requested.push_back(format);
    return payloads.at(format);
}
static BOOL WINAPI testAvailable(UINT format)
{
    return payloads.count(format) != 0;
}
static DWORD WINAPI testSequence()
{
    return sequence;
}
static UINT_PTR WINAPI testTimer(HWND, UINT_PTR id, UINT, TIMERPROC)
{
    if (id == 2)
        retry = true;
    return id;
}
static BOOL WINAPI testKill(HWND, UINT_PTR id)
{
    if (id == 2)
        retry = false;
    return TRUE;
}
#define OpenClipboard testOpen
#define CloseClipboard testClose
#define GetClipboardData testData
#define IsClipboardFormatAvailable testAvailable
#define GetClipboardSequenceNumber testSequence
#define SetTimer testTimer
#define KillTimer testKill
#include "../main.cpp"

static void clearPayloads()
{
    for (auto &pair : payloads)
        if (pair.second)
            GlobalFree(pair.second);
    payloads.clear();
    requested.clear();
}
static void offerPayload(UINT format, const void *data, size_t size)
{
    HGLOBAL payload = GlobalAlloc(GMEM_MOVEABLE, size);
    assert(payload);
    if (size)
    {
        auto p = GlobalLock(payload);
        assert(p);
        memcpy(p, data, size);
        GlobalUnlock(payload);
    }
    payloads.emplace(format, payload);
}
static void copyPayload(UINT format, const void *data, size_t size)
{
    clearPayloads();
    offerPayload(format, data, size);
    ++sequence;
    capture();
}
int main()
{
    pngFormat = 0xC001;
    const wchar_t text[] = L"Unicode text \u03a9";
    copyPayload(CF_UNICODETEXT, text, sizeof(text));
    assert(history.size() == 1 && history.front()->label == text);
    visible = history;
    const BYTE png[] = {137, 80, 78, 71, 13, 10, 26, 10};
    copyPayload(pngFormat, png, sizeof(png));
    assert(history.size() == 2 && history.front()->format == pngFormat);
    assert(history.front()->data == std::vector<BYTE>(png, png + sizeof(png)));
    assert(visible.front()->label == text);
    assert(history.front()->label.find(L"KiB") != std::wstring::npos);
    assert(!history.front()->source.empty());
    assert(history.front()->width == 0); // Truncated PNG header is safe.
    copyPayload(pngFormat, png, sizeof(png));
    assert(history.size() == 2);
    Entry dimensions;
    dimensions.format = pngFormat;
    dimensions.data = {137, 80, 78, 71, 13, 10, 26, 10,  0, 0, 0, 13,
                       73,  72, 68, 82, 0,  0,  7,  128, 0, 0, 4, 56};
    imageDimensions(dimensions);
    assert(dimensions.width == 1920 && dimensions.height == 1080);
    BITMAPINFOHEADER bitmap{};
    bitmap.biSize = sizeof(bitmap);
    bitmap.biWidth = 640;
    bitmap.biHeight = -480;
    dimensions = Entry{};
    dimensions.format = CF_DIBV5;
    auto bytes = reinterpret_cast<const BYTE *>(&bitmap);
    dimensions.data.assign(bytes, bytes + sizeof(bitmap));
    imageDimensions(dimensions);
    assert(dimensions.width == 640 && dimensions.height == 480);
    bitmap.biHeight = LONG_MIN;
    memcpy(dimensions.data.data(), &bitmap, sizeof(bitmap));
    dimensions.width = dimensions.height = 0;
    imageDimensions(dimensions);
    assert(dimensions.width == 0 && dimensions.height == 0);
    ownSequence = sequence;
    capture();
    assert(history.size() == 2);
    locked = true;
    proc(nullptr, WM_TIMER, 2, 0);
    assert(retry);
    proc(nullptr, WM_TIMER, 2, 0);
    assert(retry);
    locked = false;
    capture();
    assert(!retry);
    std::vector<BYTE> large(ImageLimit, 0);
    for (int i = 0; i < 4; ++i)
    {
        large[0] = static_cast<BYTE>(i);
        copyPayload(CF_DIB, large.data(), large.size());
    }
    assert(history.size() == 2);
    assert(visible.front()->label == text);
    large.push_back(0);
    auto front = history.front();
    copyPayload(CF_DIBV5, large.data(), large.size());
    assert(history.front() == front);
    // A 4K DIB is too large, but the same copy's PNG fits.
    clearPayloads();
    history.clear();
    std::vector<BYTE> screenshot(3840 * 2160 * 4 + sizeof(BITMAPINFOHEADER), 0);
    const BYTE png4k[] = {137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13,
                          73,  72, 68, 82, 0,  0,  15, 0,  0, 0, 8, 112};
    offerPayload(CF_DIBV5, screenshot.data(), screenshot.size());
    offerPayload(CF_DIB, screenshot.data(), screenshot.size());
    offerPayload(pngFormat, png4k, sizeof(png4k));
    offerPayload(CF_UNICODETEXT, text, sizeof(text));
    ++sequence;
    capture();
    assert(history.size() == 1 && history.front()->format == pngFormat);
    assert(history.front()->width == 3840 && history.front()->height == 2160);
    assert(history.front()->data == std::vector<BYTE>(png4k, png4k + sizeof(png4k)));
    assert((requested == std::vector<UINT>{CF_DIBV5, CF_DIB, pngFormat}));

    // A failed GetClipboardData for V5 still allows a normal DIB.
    clearPayloads();
    payloads.emplace(CF_DIBV5, nullptr);
    bitmap.biHeight = 480;
    offerPayload(CF_DIB, &bitmap, sizeof(bitmap));
    offerPayload(pngFormat, png4k, sizeof(png4k));
    ++sequence;
    capture();
    assert(history.front()->format == CF_DIB && history.front()->width == 640);
    assert((requested == std::vector<UINT>{CF_DIBV5, CF_DIB}));

    // If all offered representations exceed the limit, history is unchanged.
    clearPayloads();
    front = history.front();
    const auto count = history.size();
    offerPayload(CF_DIBV5, large.data(), large.size());
    offerPayload(CF_DIB, large.data(), large.size());
    offerPayload(pngFormat, large.data(), large.size());
    ++sequence;
    capture();
    assert(history.size() == count && history.front() == front);
    assert(requested.size() == 3);

    // Text is the last fallback, including after a failed image retrieval.
    clearPayloads();
    payloads.emplace(CF_DIBV5, nullptr);
    offerPayload(CF_UNICODETEXT, text, sizeof(text));
    ++sequence;
    capture();
    assert(history.front()->format == CF_UNICODETEXT && history.front()->label == text);
    clearPayloads();

    // Newline normalization, surrogate-pair boundary truncation, and full multi-line Unicode preview.
    assert(normalizeNewlines(L"a\nb\r\nc\rd") == L"a\r\nb\r\nc\r\nd");
    assert(normalizeNewlines(L"abcdef", 4) == L"abcd");
    const std::wstring emojiBoundary = L"abc\U0001F600xyz";
    assert(normalizeNewlines(emojiBoundary, 0).empty());
    assert(normalizeNewlines(emojiBoundary, 4) == L"abc");
    assert(normalizeNewlines(emojiBoundary, 5) == L"abc\U0001F600");
    const std::wstring longCyrillic =
        L"Изучи репозиторий и папку docs/.\n"
        L"Знания, которых не видно в коде, но которые нужны для работы: "
        L"архитектурные подходы, дизайн-токены и правила вёрстки,\n"
        L"продуктовые принципы, правила безопасности, соглашения по коду.\r\n"
        L"Ничего не создавай, пока я не соглашусь.";
    assert(longCyrillic.front() == L'\u0418');
    copyPayload(CF_UNICODETEXT, longCyrillic.c_str(),
                (longCyrillic.size() + 1) * sizeof(wchar_t));
    assert(history.front()->label == longCyrillic);

    WNDCLASSW wc{};
    wc.lpfnWndProc = proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"MultiPasteTestWindow";
    RegisterClassW(&wc);
    window = CreateWindowExW(0, wc.lpszClassName, L"MultiPasteTest", WS_OVERLAPPEDWINDOW, 0, 0,
                             480, 380, nullptr, nullptr, wc.hInstance, nullptr);
    assert(window && searchBox && listBox && previewBox);
    assert(SendMessageW(searchBox, WM_GETFONT, 0, 0) != 0);
    assert(SendMessageW(listBox, WM_GETFONT, 0, 0) != 0);
    assert(SendMessageW(previewBox, WM_GETFONT, 0, 0) != 0);
    refresh();
    assert(SendMessageW(listBox, LB_GETTEXTLEN, 0, 0) == 160);
    wchar_t previewText[1024]{};
    GetWindowTextW(previewBox, previewText, ARRAYSIZE(previewText));
    assert(std::wstring(previewText) == normalizeNewlines(longCyrillic));

    // Geometry: fitImageRect preserves aspect ratio without upscaling small images.
    {
        const RECT smallFit = fitImageRect(400, 200, 64, 32, 4);
        assert((smallFit.right - smallFit.left) == 64 && (smallFit.bottom - smallFit.top) == 32);
        const RECT wideFit = fitImageRect(208, 108, 400, 100, 4);
        assert((wideFit.right - wideFit.left) == 200 && (wideFit.bottom - wideFit.top) == 50);
        const RECT tallFit = fitImageRect(208, 108, 100, 400, 4);
        assert((tallFit.right - tallFit.left) == 25 && (tallFit.bottom - tallFit.top) == 100);
        const RECT emptyFit = fitImageRect(8, 8, 100, 100, 4);
        assert(emptyFit.right == 0 && emptyFit.bottom == 0);
    }

    auto makeTestPng2x2 = []() -> std::vector<BYTE> {
        auto pushU32BE = [](std::vector<BYTE> &out, uint32_t v) {
            out.push_back(static_cast<BYTE>((v >> 24) & 0xFF));
            out.push_back(static_cast<BYTE>((v >> 16) & 0xFF));
            out.push_back(static_cast<BYTE>((v >> 8) & 0xFF));
            out.push_back(static_cast<BYTE>(v & 0xFF));
        };
        auto crc32 = [](const BYTE *buf, size_t len) -> uint32_t {
            uint32_t c = 0xFFFFFFFFu;
            for (size_t i = 0; i < len; ++i)
            {
                c ^= buf[i];
                for (int b = 0; b < 8; ++b)
                    c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            return c ^ 0xFFFFFFFFu;
        };
        auto addChunk = [&](std::vector<BYTE> &out, const char type[4],
                            const std::vector<BYTE> &body) {
            pushU32BE(out, static_cast<uint32_t>(body.size()));
            const size_t typePos = out.size();
            out.insert(out.end(), type, type + 4);
            out.insert(out.end(), body.begin(), body.end());
            pushU32BE(out, crc32(out.data() + typePos, 4 + body.size()));
        };
        std::vector<BYTE> png = {137, 80, 78, 71, 13, 10, 26, 10};
        std::vector<BYTE> ihdr;
        pushU32BE(ihdr, 2);
        pushU32BE(ihdr, 2);
        ihdr.push_back(8); // bit depth
        ihdr.push_back(6); // RGBA
        ihdr.push_back(0);
        ihdr.push_back(0);
        ihdr.push_back(0);
        addChunk(png, "IHDR", ihdr);
        // Uncompressed zlib stream for 2 rows of: filter(0) + 2 RGBA pixels.
        const BYTE raw[] = {0, 255, 0,   0, 255, 0, 255, 0, 128,
                            0, 0,   0, 255, 255, 0, 0,   0, 0};
        uint32_t s1 = 1, s2 = 0;
        for (BYTE b : raw)
        {
            s1 = (s1 + b) % 65521u;
            s2 = (s2 + s1) % 65521u;
        }
        std::vector<BYTE> idat = {0x78, 0x01, 0x01, sizeof(raw), 0x00,
                                  static_cast<BYTE>(~sizeof(raw)), 0xFF};
        idat.insert(idat.end(), raw, raw + sizeof(raw));
        pushU32BE(idat, (s2 << 16) | s1);
        addChunk(png, "IDAT", idat);
        addChunk(png, "IEND", {});
        return png;
    };

    // PNG decode: valid RGBA PNG & truncated PNG fallback.
    const std::vector<BYTE> validPng = makeTestPng2x2();
    {
        ComPtr<IWICBitmap> bmp;
        unsigned w = 0, h = 0;
        bool hasAlpha = false;
        assert(decodePngToWic(validPng, bmp, w, h, hasAlpha));
        assert(bmp && w == 2 && h == 2 && hasAlpha);

        std::vector<BYTE> truncatedPng = {137, 80, 78, 71, 13, 10, 26, 10};
        assert(!decodePngToWic(truncatedPng, bmp, w, h, hasAlpha));
        assert(!bmp);
    }

    // DIB & DIBV5 decoding edge cases.
    {
        ComPtr<IWICBitmap> bmp;
        unsigned w = 0, h = 0;
        bool hasAlpha = false;
        auto readTopLeftPixel = [](IWICBitmap *b) -> std::array<BYTE, 4> {
            std::array<BYTE, 4> px{};
            WICRect r{0, 0, 1, 1};
            b->CopyPixels(&r, 4, 4, px.data());
            return px;
        };

        // 1. 2x2 24-bpp bottom-up CF_DIB (stride = 8 bytes per row, 2 bytes padding).
        BITMAPINFOHEADER bih24{};
        bih24.biSize = sizeof(bih24);
        bih24.biWidth = 2;
        bih24.biHeight = 2;
        bih24.biPlanes = 1;
        bih24.biBitCount = 24;
        bih24.biCompression = BI_RGB;
        std::vector<BYTE> dib24(sizeof(bih24) + 16, 0);
        memcpy(dib24.data(), &bih24, sizeof(bih24));
        // Bottom row (y=1): blue, green; Top row (y=0): red (B=0, G=0, R=255), white.
        dib24[sizeof(bih24) + 8 + 2] = 255;
        assert(decodeDibToWic(dib24, bmp, w, h, hasAlpha));
        assert(bmp && w == 2 && h == 2 && !hasAlpha);
        auto p0 = readTopLeftPixel(bmp.Get());
        assert(p0[2] == 255 && p0[3] == 255); // Alpha forced to 255 on <32-bpp DIB.

        // 2. 2x2 24-bpp top-down (biHeight < 0) CF_DIB.
        bih24.biHeight = -2;
        std::vector<BYTE> dib24Top(sizeof(bih24) + 16, 0);
        memcpy(dib24Top.data(), &bih24, sizeof(bih24));
        dib24Top[sizeof(bih24) + 1] = 200; // Top-left pixel (y=0) G=200.
        assert(decodeDibToWic(dib24Top, bmp, w, h, hasAlpha));
        assert(bmp && w == 2 && h == 2 && !hasAlpha);
        p0 = readTopLeftPixel(bmp.Get());
        assert(p0[1] == 200 && p0[3] == 255);

        // 3. 2x2 32-bpp BI_RGB with all-zero alpha bytes -> treated as opaque.
        BITMAPINFOHEADER bih32{};
        bih32.biSize = sizeof(bih32);
        bih32.biWidth = 2;
        bih32.biHeight = -2;
        bih32.biPlanes = 1;
        bih32.biBitCount = 32;
        bih32.biCompression = BI_RGB;
        std::vector<BYTE> dib32ZeroAlpha(sizeof(bih32) + 16, 0);
        memcpy(dib32ZeroAlpha.data(), &bih32, sizeof(bih32));
        dib32ZeroAlpha[sizeof(bih32) + 0] = 42; // B=42, A=0
        assert(decodeDibToWic(dib32ZeroAlpha, bmp, w, h, hasAlpha));
        assert(bmp && !hasAlpha);
        p0 = readTopLeftPixel(bmp.Get());
        assert(p0[0] == 42 && p0[3] == 255);

        // 4. 2x2 32-bpp BITMAPV5HEADER with BI_BITFIELDS and bV5AlphaMask == 0 -> opaque.
        BITMAPV5HEADER v5NoAlpha{};
        v5NoAlpha.bV5Size = sizeof(v5NoAlpha);
        v5NoAlpha.bV5Width = 2;
        v5NoAlpha.bV5Height = -2;
        v5NoAlpha.bV5Planes = 1;
        v5NoAlpha.bV5BitCount = 32;
        v5NoAlpha.bV5Compression = BI_BITFIELDS;
        v5NoAlpha.bV5RedMask = 0x00FF0000;
        v5NoAlpha.bV5GreenMask = 0x0000FF00;
        v5NoAlpha.bV5BlueMask = 0x000000FF;
        v5NoAlpha.bV5AlphaMask = 0;
        std::vector<BYTE> dibV5NoAlpha(sizeof(v5NoAlpha) + 16, 0);
        memcpy(dibV5NoAlpha.data(), &v5NoAlpha, sizeof(v5NoAlpha));
        dibV5NoAlpha[sizeof(v5NoAlpha) + 2] = 180; // R=180
        dibV5NoAlpha[sizeof(v5NoAlpha) + 3] = 17;  // Padding byte != 0 should be ignored.
        assert(decodeDibToWic(dibV5NoAlpha, bmp, w, h, hasAlpha));
        assert(bmp && !hasAlpha);
        p0 = readTopLeftPixel(bmp.Get());
        assert(p0[2] == 180 && p0[3] == 255);

        // 5. 2x2 32-bpp BITMAPV5HEADER with bV5AlphaMask = 0xFF000000 and semi-transparent alpha.
        BITMAPV5HEADER v5Alpha = v5NoAlpha;
        v5Alpha.bV5AlphaMask = 0xFF000000;
        std::vector<BYTE> dibV5Alpha(sizeof(v5Alpha) + 16, 0);
        memcpy(dibV5Alpha.data(), &v5Alpha, sizeof(v5Alpha));
        dibV5Alpha[sizeof(v5Alpha) + 2] = 200; // R=200
        dibV5Alpha[sizeof(v5Alpha) + 3] = 128; // A=128 -> premultiplied R = (200*128+127)/255 = 100
        assert(decodeDibToWic(dibV5Alpha, bmp, w, h, hasAlpha));
        assert(bmp && hasAlpha);
        p0 = readTopLeftPixel(bmp.Get());
        assert(p0[2] == 100 && p0[3] == 128 && p0[0] <= p0[3] && p0[1] <= p0[3] && p0[2] <= p0[3]);

        // 5b. Bottom-up (bV5Height > 0) 2x2 BITMAPV5HEADER alpha row-flip alignment.
        BITMAPV5HEADER v5BottomUp = v5Alpha;
        v5BottomUp.bV5Height = 2;
        std::vector<BYTE> dibV5BottomUp(sizeof(v5BottomUp) + 16, 0);
        memcpy(dibV5BottomUp.data(), &v5BottomUp, sizeof(v5BottomUp));
        // Bottom row (file row 0 = image y=1): B=255, A=255.
        dibV5BottomUp[sizeof(v5BottomUp) + 0] = 255;
        dibV5BottomUp[sizeof(v5BottomUp) + 3] = 255;
        // Top row (file row 1 = image y=0): R=200, A=128 -> premultiplied R=100, A=128.
        dibV5BottomUp[sizeof(v5BottomUp) + 8 + 2] = 200;
        dibV5BottomUp[sizeof(v5BottomUp) + 8 + 3] = 128;
        assert(decodeDibToWic(dibV5BottomUp, bmp, w, h, hasAlpha));
        assert(bmp && hasAlpha);
        p0 = readTopLeftPixel(bmp.Get());
        assert(p0[2] == 100 && p0[3] == 128 && p0[0] == 0);
        std::array<BYTE, 4> pBottom{};
        WICRect rBottom{0, 1, 1, 1};
        bmp->CopyPixels(&rBottom, 4, 4, pBottom.data());
        assert(pBottom[0] == 255 && pBottom[3] == 255);

        // 5c. 40-byte BITMAPINFOHEADER with BI_BITFIELDS (3 DWORD masks before pixels).
        BITMAPINFOHEADER bihBitfields{};
        bihBitfields.biSize = sizeof(bihBitfields);
        bihBitfields.biWidth = 2;
        bihBitfields.biHeight = -2;
        bihBitfields.biPlanes = 1;
        bihBitfields.biBitCount = 32;
        bihBitfields.biCompression = BI_BITFIELDS;
        const DWORD bfMasks[3] = {0x00FF0000u, 0x0000FF00u, 0x000000FFu};
        std::vector<BYTE> dibBf40(sizeof(bihBitfields) + sizeof(bfMasks) + 16, 0);
        memcpy(dibBf40.data(), &bihBitfields, sizeof(bihBitfields));
        memcpy(dibBf40.data() + sizeof(bihBitfields), bfMasks, sizeof(bfMasks));
        dibBf40[sizeof(bihBitfields) + sizeof(bfMasks) + 1] = 210; // G=210
        assert(decodeDibToWic(dibBf40, bmp, w, h, hasAlpha));
        assert(bmp && !hasAlpha);
        p0 = readTopLeftPixel(bmp.Get());
        assert(p0[1] == 210 && p0[3] == 255);

        // 5d. 12-byte BITMAPCOREHEADER 24-bpp bottom-up DIB.
        BITMAPCOREHEADER core24{};
        core24.bcSize = sizeof(core24);
        core24.bcWidth = 2;
        core24.bcHeight = 2;
        core24.bcPlanes = 1;
        core24.bcBitCount = 24;
        std::vector<BYTE> dibCore(sizeof(core24) + 16, 0);
        memcpy(dibCore.data(), &core24, sizeof(core24));
        // Bottom-up row 1 (top of image): B=55, G=66, R=77.
        dibCore[sizeof(core24) + 8 + 0] = 55;
        dibCore[sizeof(core24) + 8 + 1] = 66;
        dibCore[sizeof(core24) + 8 + 2] = 77;
        assert(decodeDibToWic(dibCore, bmp, w, h, hasAlpha));
        assert(bmp && w == 2 && h == 2 && !hasAlpha);
        p0 = readTopLeftPixel(bmp.Get());
        assert(p0[0] == 55 && p0[1] == 66 && p0[2] == 77 && p0[3] == 255);

        // 5e. 16-bpp BITMAPV5HEADER BI_BITFIELDS ARGB4444 with odd width (3x2, stride = 8).
        BITMAPV5HEADER v5_16{};
        v5_16.bV5Size = sizeof(v5_16);
        v5_16.bV5Width = 3;
        v5_16.bV5Height = -2;
        v5_16.bV5Planes = 1;
        v5_16.bV5BitCount = 16;
        v5_16.bV5Compression = BI_BITFIELDS;
        v5_16.bV5RedMask = 0x0F00;
        v5_16.bV5GreenMask = 0x00F0;
        v5_16.bV5BlueMask = 0x000F;
        v5_16.bV5AlphaMask = 0xF000;
        std::vector<BYTE> dib16(sizeof(v5_16) + 16, 0);
        memcpy(dib16.data(), &v5_16, sizeof(v5_16));
        const WORD px16 = 0x8F00; // A=8 (136/255), R=15 (255), G=0, B=0
        memcpy(dib16.data() + sizeof(v5_16), &px16, sizeof(px16));
        assert(decodeDibToWic(dib16, bmp, w, h, hasAlpha));
        assert(bmp && w == 3 && h == 2 && hasAlpha);
        p0 = readTopLeftPixel(bmp.Get());
        assert(p0[3] == 136 && p0[2] == 136 && p0[0] == 0 && p0[1] == 0);

        // 5f. Reject non-contiguous alphaMask and verify extractChannel8 clamps safely.
        assert(extractChannel8(0xFFFFFFFFu, 0x81000000u) <= 255);
        BITMAPV5HEADER v5BadMask = v5Alpha;
        v5BadMask.bV5AlphaMask = 0x81000000u;
        std::vector<BYTE> dibBadMask(sizeof(v5BadMask) + 16, 0);
        memcpy(dibBadMask.data(), &v5BadMask, sizeof(v5BadMask));
        assert(!decodeDibToWic(dibBadMask, bmp, w, h, hasAlpha));

        // 6. Optimal palette on 24-bpp DIB (biClrUsed = 2).
        BITMAPINFOHEADER bihOpt = bih24;
        bihOpt.biClrUsed = 2;
        std::vector<BYTE> dibOpt(sizeof(bihOpt) + 2 * sizeof(RGBQUAD) + 16, 0);
        memcpy(dibOpt.data(), &bihOpt, sizeof(bihOpt));
        dibOpt[sizeof(bihOpt) + 2 * sizeof(RGBQUAD) + 0] = 77;
        assert(decodeDibToWic(dibOpt, bmp, w, h, hasAlpha));
        assert(bmp && !hasAlpha);
        p0 = readTopLeftPixel(bmp.Get());
        assert(p0[0] == 77 && p0[3] == 255);

        // 7. Valid BI_RLE8 DIB (biSizeImage < stride * height) & rejections.
        BITMAPINFOHEADER rle{};
        rle.biSize = sizeof(rle);
        rle.biWidth = 4;
        rle.biHeight = 2;
        rle.biPlanes = 1;
        rle.biBitCount = 8;
        rle.biCompression = BI_RLE8;
        // Encoded: 4 px of index 1, EOL, 4 px of index 1, EOB (6 bytes < 8 bytes uncompressed).
        const BYTE rleData[] = {4, 1, 0, 0, 4, 1, 0, 1};
        rle.biSizeImage = sizeof(rleData);
        std::vector<BYTE> dibRle(sizeof(rle) + 256 * sizeof(RGBQUAD) + sizeof(rleData), 0);
        memcpy(dibRle.data(), &rle, sizeof(rle));
        dibRle[sizeof(rle) + sizeof(RGBQUAD) + 2] = 123; // Palette index 1: R=123
        memcpy(dibRle.data() + sizeof(rle) + 256 * sizeof(RGBQUAD), rleData, sizeof(rleData));
        assert(decodeDibToWic(dibRle, bmp, w, h, hasAlpha));
        assert(bmp && w == 4 && h == 2 && !hasAlpha);
        p0 = readTopLeftPixel(bmp.Get());
        assert(p0[2] == 123 && p0[3] == 255);

        // Reject negative height on BI_RLE8, LONG_MIN height, and truncated buffer.
        rle.biHeight = -2;
        memcpy(dibRle.data(), &rle, sizeof(rle));
        assert(!decodeDibToWic(dibRle, bmp, w, h, hasAlpha));
        bih24.biHeight = LONG_MIN;
        memcpy(dib24.data(), &bih24, sizeof(bih24));
        assert(!decodeDibToWic(dib24, bmp, w, h, hasAlpha));
        dib24.pop_back();
        bih24.biHeight = 2;
        memcpy(dib24.data(), &bih24, sizeof(bih24));
        assert(!decodeDibToWic(dib24, bmp, w, h, hasAlpha));
    }

    // UI preview toggle, distinct-entry re-decode, and WM_PAINT execution.
    {
        ShowWindow(window, SW_SHOWNOACTIVATE);
        assert(imagePreview);
        assert(IsWindowVisible(previewBox));
        assert(!IsWindowVisible(imagePreview));

        auto img1 = std::make_shared<Entry>();
        img1->format = pngFormat;
        img1->data = validPng;
        img1->label = L"[Image] test | 2 x 2 px | 1 KiB";

        auto img2 = std::make_shared<Entry>();
        img2->format = pngFormat;
        img2->data = {137, 80, 78, 71, 13, 10, 26, 10}; // Corrupt PNG with identical label.
        img2->label = img1->label;

        auto textItem = history.front();
        history.clear();
        history.push_back(img2);
        history.push_back(img1);
        history.push_back(textItem);
        refresh();

        // Select valid PNG (index 1).
        SendMessageW(listBox, LB_SETCURSEL, 1, 0);
        updatePreview();
        assert(!IsWindowVisible(previewBox));
        assert(IsWindowVisible(imagePreview));
        assert(previewItem == img1 && !previewFailed && previewBitmap);
        InvalidateRect(imagePreview, nullptr, FALSE);
        UpdateWindow(imagePreview);
        assert(scaledBitmap != nullptr && scaledW == 2 && scaledH == 2);

        // Shrink imagePreview smaller than 2 * pad -> WM_PAINT handles tiny pane safely.
        MoveWindow(imagePreview, 0, 0, 6, 6, FALSE);
        InvalidateRect(imagePreview, nullptr, FALSE);
        UpdateWindow(imagePreview);
        RECT clientRc{};
        GetClientRect(window, &clientRc);
        layoutControls(clientRc.right - clientRc.left, clientRc.bottom - clientRc.top);

        // Switch to distinct Entry with identical label -> must re-decode (fails cleanly).
        SendMessageW(listBox, LB_SETCURSEL, 0, 0);
        updatePreview();
        assert(previewItem == img2 && previewFailed && !previewBitmap);
        InvalidateRect(imagePreview, nullptr, FALSE);
        UpdateWindow(imagePreview);

        // Switch back to text entry -> shows previewBox, hides imagePreview.
        SendMessageW(listBox, LB_SETCURSEL, 2, 0);
        updatePreview();
        assert(IsWindowVisible(previewBox));
        assert(!IsWindowVisible(imagePreview));
        assert(!previewItem && !previewBitmap && !scaledBitmap);
        ShowWindow(window, SW_HIDE);
    }

    DestroyWindow(window);
    shutdownCom();
    clearPayloads();

    std::cout << "Capture, image round-trip payload, deduplication, snapshots, retries, limits, "
                 "format fallbacks, Unicode preview, and image preview passed\n";
}
