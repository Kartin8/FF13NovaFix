#include "overlay/msdf_font_loader.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <msdfgen.h>

#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4244 4456 4457 4505)
#elif defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#endif
#include "imstb_rectpack.h"
#include "imstb_truetype.h"
#if defined(_MSC_VER)
#pragma warning(pop)
#elif defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace novafix::overlay::msdf {
namespace {

constexpr float kMsdfGlyphPixelHeight = 32.0f;
constexpr int kMsdfPad = 4;

struct FontSrcData {
    stbtt_fontinfo fontInfo{};
    float scaleFactor = 0.0f;
};

uint8_t FloatToByte(float v) {
    const float clamped = std::clamp(v, 0.0f, 1.0f);
    return static_cast<uint8_t>(std::lround(clamped * 255.0f));
}

bool BuildGlyphShape(const stbtt_fontinfo& info, int glyphIndex,
                     msdfgen::Shape& shape) {
    stbtt_vertex* verts = nullptr;
    const int numVerts = stbtt_GetGlyphShape(&info, glyphIndex, &verts);
    if (numVerts <= 0 || !verts) {
        if (verts) stbtt_FreeShape(&info, verts);
        return false;
    }

    msdfgen::Contour* contour = nullptr;
    msdfgen::Point2 cur(0.0, 0.0);

    for (int i = 0; i < numVerts; ++i) {
        const stbtt_vertex& v = verts[i];
        const msdfgen::Point2 dst(static_cast<double>(v.x),
                                  static_cast<double>(v.y));
        switch (v.type) {
        case STBTT_vmove:
            contour = &shape.addContour();
            cur = dst;
            break;
        case STBTT_vline:
            if (contour && cur != dst) {
                contour->addEdge(msdfgen::EdgeHolder(cur, dst));
                cur = dst;
            }
            break;
        case STBTT_vcurve:
            if (contour) {
                const msdfgen::Point2 ctrl(static_cast<double>(v.cx),
                                           static_cast<double>(v.cy));
                if (cur != ctrl || ctrl != dst) {
                    contour->addEdge(msdfgen::EdgeHolder(cur, ctrl, dst));
                }
                cur = dst;
            }
            break;
        case STBTT_vcubic:
            if (contour) {
                const msdfgen::Point2 c1(static_cast<double>(v.cx),
                                         static_cast<double>(v.cy));
                const msdfgen::Point2 c2(static_cast<double>(v.cx1),
                                         static_cast<double>(v.cy1));
                contour->addEdge(msdfgen::EdgeHolder(cur, c1, c2, dst));
                cur = dst;
            }
            break;
        default:
            break;
        }
    }

    stbtt_FreeShape(&info, verts);
    shape.normalize();
    return !shape.contours.empty();
}

bool FontSrcInit(ImFontAtlas* atlas, ImFontConfig* src) {
    IM_UNUSED(atlas);
    auto* data = IM_NEW(FontSrcData)();
    const int offset = stbtt_GetFontOffsetForIndex(
        static_cast<const unsigned char*>(src->FontData), src->FontNo);
    if (offset < 0 ||
        !stbtt_InitFont(&data->fontInfo,
                        static_cast<const unsigned char*>(src->FontData),
                        offset)) {
        IM_DELETE(data);
        return false;
    }
    data->scaleFactor = stbtt_ScaleForPixelHeight(&data->fontInfo, 1.0f);
    src->FontLoaderData = data;
    return true;
}

void FontSrcDestroy(ImFontAtlas* atlas, ImFontConfig* src) {
    IM_UNUSED(atlas);
    auto* data = static_cast<FontSrcData*>(src->FontLoaderData);
    IM_DELETE(data);
    src->FontLoaderData = nullptr;
}

bool FontSrcContainsGlyph(ImFontAtlas* atlas, ImFontConfig* src,
                          ImWchar codepoint) {
    IM_UNUSED(atlas);
    auto* data = static_cast<FontSrcData*>(src->FontLoaderData);
    return data && stbtt_FindGlyphIndex(&data->fontInfo,
                                        static_cast<int>(codepoint)) != 0;
}

bool FontBakedInit(ImFontAtlas* atlas, ImFontConfig* src, ImFontBaked* baked,
                   void*) {
    IM_UNUSED(atlas);
    auto* data = static_cast<FontSrcData*>(src->FontLoaderData);
    if (!data) return false;
    if (!src->MergeMode) {
        const float scale = data->scaleFactor * baked->Size / src->ExtraSizeScale;
        int ascent = 0, descent = 0, lineGap = 0;
        stbtt_GetFontVMetrics(&data->fontInfo, &ascent, &descent, &lineGap);
        baked->Ascent = ImCeil(static_cast<float>(ascent) * scale);
        baked->Descent = ImFloor(static_cast<float>(descent) * scale);
    }
    return true;
}

bool FontBakedLoadGlyph(ImFontAtlas* atlas, ImFontConfig* src,
                        ImFontBaked* baked, void*, ImWchar codepoint,
                        ImFontGlyph* outGlyph, float* outAdvanceX) {
    auto* data = static_cast<FontSrcData*>(src->FontLoaderData);
    if (!data) return false;

    const int glyphIndex =
        stbtt_FindGlyphIndex(&data->fontInfo, static_cast<int>(codepoint));
    if (glyphIndex == 0) return false;

    const float scaleForLayout = data->scaleFactor * baked->Size;
    int advance = 0, lsb = 0;
    stbtt_GetGlyphHMetrics(&data->fontInfo, glyphIndex, &advance, &lsb);

    const float advancePx = static_cast<float>(advance) * scaleForLayout;

    if (outAdvanceX != nullptr) {
        *outAdvanceX = advancePx;
        return true;
    }

    outGlyph->Codepoint = codepoint;
    outGlyph->AdvanceX = advancePx;

    int ix0 = 0, iy0 = 0, ix1 = 0, iy1 = 0;
    if (!stbtt_GetGlyphBox(&data->fontInfo, glyphIndex, &ix0, &iy0, &ix1, &iy1) ||
        ix0 == ix1 || iy0 == iy1) {
        return true;
    }

    msdfgen::Shape shape;
    if (!BuildGlyphShape(data->fontInfo, glyphIndex, shape)) {
        return true;
    }

    msdfgen::edgeColoringSimple(shape, 3.0);

    const float msdfScale = data->scaleFactor * kMsdfGlyphPixelHeight;
    const float bx0 = std::floor(static_cast<float>(ix0) * msdfScale) - kMsdfPad;
    const float by0 = std::floor(static_cast<float>(iy0) * msdfScale) - kMsdfPad;
    const float bx1 = std::ceil(static_cast<float>(ix1) * msdfScale) + kMsdfPad;
    const float by1 = std::ceil(static_cast<float>(iy1) * msdfScale) + kMsdfPad;
    const int w = static_cast<int>(bx1 - bx0);
    const int h = static_cast<int>(by1 - by0);
    if (w <= 0 || h <= 0) return true;

    const ImFontAtlasRectId packId = ImFontAtlasPackAddRect(atlas, w, h);
    if (packId == ImFontAtlasRectId_Invalid) return false;
    ImTextureRect* rect = ImFontAtlasPackGetRect(atlas, packId);

    msdfgen::Bitmap<float, 3> msdfBitmap(w, h);
    const msdfgen::Projection projection(
        msdfgen::Vector2(static_cast<double>(msdfScale),
                         static_cast<double>(msdfScale)),
        msdfgen::Vector2(static_cast<double>(-bx0 / msdfScale),
                         static_cast<double>(-by0 / msdfScale)));
    const msdfgen::Range range(static_cast<double>(kPxRange / msdfScale));
    msdfgen::generateMSDF(msdfBitmap, shape,
                          msdfgen::SDFTransformation(projection, range));

    ImFontAtlasBuilder* builder = atlas->Builder;
    builder->TempBuffer.resize(w * h * 4);
    uint8_t* dst = builder->TempBuffer.Data;
    for (int y = 0; y < h; ++y) {
        const int srcY = h - 1 - y;
        for (int x = 0; x < w; ++x) {
            const float* px = msdfBitmap(x, srcY);
            uint8_t* out = dst + (y * w + x) * 4;
            out[0] = FloatToByte(px[0]);
            out[1] = FloatToByte(px[1]);
            out[2] = FloatToByte(px[2]);
            out[3] = 255u;
        }
    }

    const float refSize = baked->OwnerFont->Sources[0]->SizePixels;
    const float offsetScale = (refSize != 0.0f) ? (baked->Size / refSize) : 1.0f;
    const float fontOffX = ImFloor(src->GlyphOffset.x * offsetScale + 0.5f);
    const float fontOffY =
        ImFloor(src->GlyphOffset.y * offsetScale + 0.5f) + IM_ROUND(baked->Ascent);
    const float toScreen = scaleForLayout / msdfScale;

    outGlyph->X0 = bx0 * toScreen + fontOffX;
    outGlyph->Y0 = -by1 * toScreen + fontOffY;
    outGlyph->X1 = bx1 * toScreen + fontOffX;
    outGlyph->Y1 = -by0 * toScreen + fontOffY;
    outGlyph->Visible = true;
    outGlyph->PackId = packId;
    ImFontAtlasBakedSetFontGlyphBitmap(
        atlas, baked, src, outGlyph, rect, dst, ImTextureFormat_RGBA32, w * 4);
    return true;
}

} // namespace

const ImFontLoader* FontLoader() {
    static ImFontLoader loader{};
    if (!loader.Name) {
        loader.Name = "novafix-msdf";
        loader.FontSrcInit = &FontSrcInit;
        loader.FontSrcDestroy = &FontSrcDestroy;
        loader.FontSrcContainsGlyph = &FontSrcContainsGlyph;
        loader.FontBakedInit = &FontBakedInit;
        loader.FontBakedDestroy = nullptr;
        loader.FontBakedLoadGlyph = &FontBakedLoadGlyph;
    }
    return &loader;
}

} // namespace novafix::overlay::msdf
