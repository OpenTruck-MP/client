// The OpenTruck logo in the F2 panel. Like the fonts (ui.cpp) it lives in the host's atlas, which ImGui uploads by itself. It's
// scaled to the exact size on screen, because the host's textures have no mipmaps and a shrunk picture would look jagged.
#include "logo.h"
#include <windows.h>
#include <math.h>
#include <string.h>
#include <vector>

#include "imgui_internal.h"  // ImFontAtlasBuilder (the atlas' list of rectangles)

extern "C" IMAGE_DOS_HEADER __ImageBase;  // this dll

static const int SOURCE = 128;

// The pixels of logo.bmp: 24-bit BGR, bottom row first. Rows of 128 pixels need no padding.
static const uint8_t *source_pixels() {
    HMODULE module = (HMODULE)&__ImageBase;
    HRSRC found = FindResourceA(module, "OT_LOGO", (LPCSTR)RT_RCDATA);
    HGLOBAL loaded = found ? LoadResource(module, found) : nullptr;
    const uint8_t *file = loaded ? (const uint8_t *)LockResource(loaded) : nullptr;
    DWORD size = found ? SizeofResource(module, found) : 0;
    BITMAPFILEHEADER header;
    BITMAPINFOHEADER info;
    if (!file || size < sizeof header + sizeof info) return nullptr;
    memcpy(&header, file, sizeof header);
    memcpy(&info, file + sizeof header, sizeof info);
    bool expected = info.biWidth == SOURCE && info.biHeight == SOURCE && info.biBitCount == 24 && info.biCompression == BI_RGB;
    if (!expected || header.bfOffBits > size || size - header.bfOffBits < SOURCE * SOURCE * 3) return nullptr;
    return file + header.bfOffBits;
}

// Each pixel is the average of the part of the source it covers. Only ever shrinks.
static std::vector<ImU32> scaled_to(const uint8_t *source, int size) {
    std::vector<ImU32> out(size * size);
    float step = (float)SOURCE / size;
    for (int y = 0; y < size; y++)
        for (int x = 0; x < size; x++) {
            float left = x * step, right = left + step, top = y * step, bottom = top + step, sum[3] = {}, total = 0;
            for (int sy = (int)top; sy < SOURCE && sy < bottom; sy++)
                for (int sx = (int)left; sx < SOURCE && sx < right; sx++) {
                    float weight = (ImMin(right, sx + 1.0f) - ImMax(left, (float)sx)) * (ImMin(bottom, sy + 1.0f) - ImMax(top, (float)sy));
                    const uint8_t *bgr = source + ((SOURCE - 1 - sy) * SOURCE + sx) * 3;
                    for (int i = 0; i < 3; i++) sum[i] += bgr[i] * weight;
                    total += weight;
                }
            out[y * size + x] = IM_COL32((int)(sum[2] / total + 0.5f), (int)(sum[1] / total + 0.5f), (int)(sum[0] / total + 0.5f), 255);
        }
    return out;
}

static bool same_pixels(ImTextureData *texture, const ImFontAtlasRect &rect, const std::vector<ImU32> &pixels) {
    for (int y = 0; y < rect.h; y++)
        if (memcmp(texture->GetPixelsAt(rect.x, rect.y + y), &pixels[y * rect.w], rect.w * 4)) return false;
    return true;
}

// The rectangle with these pixels: the one a core before a hot reload left there, else a new one.
static ImFontAtlasRectId place(ImFontAtlas *atlas, const std::vector<ImU32> &pixels, int size) {
    ImFontAtlasRect rect;
    if (atlas->Builder)
        for (int i = 0; i < atlas->Builder->RectsIndex.Size; i++) {
            const ImFontAtlasRectEntry &entry = atlas->Builder->RectsIndex[i];
            if (!entry.IsUsed) continue;
            ImFontAtlasRectId id = ImFontAtlasRectId_Make(i, entry.Generation);
            if (atlas->GetCustomRect(id, &rect) && rect.w == size && rect.h == size && same_pixels(atlas->TexData, rect, pixels)) return id;
        }
    ImFontAtlasRectId id = atlas->AddCustomRect(size, size, &rect);
    if (id == ImFontAtlasRectId_Invalid) return id;
    for (int y = 0; y < size; y++) memcpy(atlas->TexData->GetPixelsAt(rect.x, rect.y + y), &pixels[y * size], size * 4);
    atlas->TexPixelsUseColors = atlas->TexData->UseColors = true;
    return id;
}

bool logo_draw(ImDrawList *draw, ImVec2 pos, float size, float rounding) {
    static ImFontAtlas *placed_in;
    static ImFontAtlasRectId id = ImFontAtlasRectId_Invalid;
    static int placed_size;
    ImFontAtlas *atlas = ImGui::GetIO().Fonts;
    int pixels = ImClamp((int)(size + 0.5f), 8, SOURCE);
    if (placed_in != atlas || placed_size != pixels) {
        if (placed_in == atlas && id != ImFontAtlasRectId_Invalid) atlas->RemoveCustomRect(id);
        placed_in = atlas;
        placed_size = pixels;
        id = ImFontAtlasRectId_Invalid;
        const uint8_t *source = source_pixels();
        if (source && atlas->RendererHasTextures && atlas->TexDesiredFormat == ImTextureFormat_RGBA32) id = place(atlas, scaled_to(source, pixels), pixels);
    }
    ImFontAtlasRect rect;  // asked for every time: it moves when the atlas grows
    if (id == ImFontAtlasRectId_Invalid || !atlas->GetCustomRect(id, &rect)) return false;
    pos = ImVec2(floorf(pos.x + 0.5f), floorf(pos.y + 0.5f));
    float side = floorf(size + 0.5f);
    draw->AddImageRounded(atlas->TexRef, pos, ImVec2(pos.x + side, pos.y + side), rect.uv0, rect.uv1, IM_COL32_WHITE, rounding);
    return true;
}
