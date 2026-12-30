#include "render/ui_text.h"
#include "app/graphics_settings.h"
#include "render/ui_layout.h"
#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <tuple>
#include <stdexcept>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dwrite.h>
#include <wrl/client.h>
#else
#include <ft2build.h>
#include FT_FREETYPE_H
#include <cstdio>
#include <filesystem>
#include <string>
#endif

namespace sgt::host
{
namespace
{
void check(bool result)
{
    if (!result)
        throw std::runtime_error(SDL_GetError());
}
enum class Kind
{
    text,
    panel,
    selected,
    shadow,
    line,
    arrow,
    circle,
    star
};

struct Asset
{
    unsigned id;
    Kind kind;
    const char16_t* text;
};

constexpr Asset assets[]{
#include "render/ui_text_assets.inc"
};

struct Raster
{
    SDL_Texture* texture;
    float w, h;
    unsigned age;
};

struct Cache
{
    // The renderer owns these textures and destroys them before its properties.
    // Only explicit eviction destroys a texture while the renderer is alive.
    std::map<std::tuple<std::u16string, int, int, int>, Raster> text;
    std::map<std::tuple<int, int, Kind, int>, Raster> shapes;
    unsigned age = 0;
    std::map<std::pair<std::u16string, int>, float> widths;
#ifdef _WIN32
    Microsoft::WRL::ComPtr<IDWriteFactory> factory;
    Microsoft::WRL::ComPtr<IDWriteGdiInterop> interop;
    Microsoft::WRL::ComPtr<IDWriteRenderingParams> params;

    Cache()
    {
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(factory.GetAddressOf()))) ||
            FAILED(factory->GetGdiInterop(&interop)) ||
            FAILED(factory->CreateCustomRenderingParams(1.f, 0.f, 0.f, DWRITE_PIXEL_GEOMETRY_FLAT,
                                                        DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC,
                                                        &params)))
            throw std::runtime_error("Cannot initialize native UI typography");
    }
#else
    FT_Library ft_lib = nullptr;
    FT_Face ft_face = nullptr;

    Cache()
    {
        if (FT_Init_FreeType(&ft_lib) != 0)
            throw std::runtime_error("Cannot initialize FreeType UI typography");
        static const char* candidates[] = {
            "/usr/share/fonts/truetype/noto/NotoSans-SemiBold.ttf",
            "/usr/share/fonts/truetype/noto/NotoSans-Bold.ttf",
            "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
            "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
            "/usr/share/fonts/truetype/ubuntu/Ubuntu-B.ttf",
            "/usr/share/fonts/truetype/freefont/FreeSansBold.ttf",
            "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
            "/usr/share/fonts/noto/NotoSans-SemiBold.ttf",
            "/usr/share/fonts/liberation-sans/LiberationSans-Bold.ttf",
            "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        };
        for (const char* path : candidates)
        {
            if (std::filesystem::exists(path) && FT_New_Face(ft_lib, path, 0, &ft_face) == 0)
                return;
        }
        if (FILE* pipe = popen("fc-match -f '%{file}' 'sans-serif:weight=semibold' 2>/dev/null", "r"))
        {
            char buf[512]{};
            if (fgets(buf, sizeof(buf), pipe))
            {
                std::string path(buf);
                while (!path.empty() && (path.back() == '\n' || path.back() == '\r'))
                    path.pop_back();
                if (!path.empty() && FT_New_Face(ft_lib, path.c_str(), 0, &ft_face) == 0)
                {
                    pclose(pipe);
                    return;
                }
            }
            pclose(pipe);
        }
        FT_Done_FreeType(ft_lib);
        ft_lib = nullptr;
        throw std::runtime_error("Cannot find a system sans-serif font for native UI typography");
    }

    ~Cache()
    {
        if (ft_face) FT_Done_Face(ft_face);
        if (ft_lib) FT_Done_FreeType(ft_lib);
    }
#endif
};

Cache& cache(SDL_Renderer* r)
{
    auto props = SDL_GetRendererProperties(r);
    auto* c = static_cast<Cache*>(SDL_GetPointerProperty(props, "sgt.modern_ui_cache", nullptr));
    if (!c)
    {
        auto owner = std::make_unique<Cache>();
        c = owner.get();
        check(SDL_SetPointerPropertyWithCleanup(
            props, "sgt.modern_ui_cache", c,
            [](void*, void* p)
            {
                delete static_cast<Cache*>(p);
            },
            nullptr));
        owner.release();
    }
    return *c;
}

int raster_scale(SDL_Renderer* r)
{
    int w = 0, h = 0;
    check(SDL_GetCurrentRenderOutputSize(r, &w, &h));
    return std::clamp(int(std::ceil(h / 480.f)), 2, 8);
}

SDL_Texture* upload(SDL_Renderer* r, const std::vector<unsigned char>& pixels, int w, int h)
{
    auto* t = SDL_CreateTexture(r, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, w, h);
    if (!t)
        throw std::runtime_error(SDL_GetError());
    if (!SDL_UpdateTexture(t, nullptr, pixels.data(), w * 4) ||
        !SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND) ||
        !SDL_SetTextureScaleMode(t, SDL_SCALEMODE_LINEAR))
    {
        SDL_DestroyTexture(t);
        throw std::runtime_error(SDL_GetError());
    }
    return t;
}
#ifdef _WIN32
// DirectWrite shapes real Unicode text with outline fonts and font fallback.
// Grayscale coverage remains correct over translucent panels and HDR scenes.
class TextRenderer final : public IDWriteTextRenderer
{
    IDWriteBitmapRenderTarget* target;
    IDWriteRenderingParams* params;

public:
    TextRenderer(IDWriteBitmapRenderTarget* t, IDWriteRenderingParams* p) : target(t), params(p)
    {
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override
    {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        if (id == __uuidof(IUnknown) || id == __uuidof(IDWritePixelSnapping) ||
            id == __uuidof(IDWriteTextRenderer))
        {
            *out = this;
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return 1;
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        return 1;
    }

    HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* out) override
    {
        *out = FALSE;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* out) override
    {
        *out = {1, 0, 0, 1, 0, 0};
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* out) override
    {
        *out = 1;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DrawGlyphRun(void*, FLOAT x, FLOAT y, DWRITE_MEASURING_MODE mode,
                                           const DWRITE_GLYPH_RUN* run,
                                           const DWRITE_GLYPH_RUN_DESCRIPTION*, IUnknown*) override
    {
        return target->DrawGlyphRun(x, y, mode, run, params, RGB(255, 255, 255), nullptr);
    }

    HRESULT STDMETHODCALLTYPE DrawUnderline(void*, FLOAT, FLOAT, const DWRITE_UNDERLINE*,
                                            IUnknown*) override
    {
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE DrawStrikethrough(void*, FLOAT, FLOAT, const DWRITE_STRIKETHROUGH*,
                                                IUnknown*) override
    {
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE DrawInlineObject(void*, FLOAT, FLOAT, IDWriteInlineObject*, BOOL,
                                               BOOL, IUnknown*) override
    {
        return E_NOTIMPL;
    }
};

Microsoft::WRL::ComPtr<IDWriteTextLayout> layout(Cache& c, const std::u16string& text, float size,
                                                 float wrap = 0)
{
    Microsoft::WRL::ComPtr<IDWriteTextFormat> format;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> result;
    if (FAILED(c.factory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                           DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                           size, L"en-US", &format)) ||
        FAILED(c.factory->CreateTextLayout(reinterpret_cast<const wchar_t*>(text.data()),
                                           UINT32(text.size()), format.Get(),
                                           wrap > 0 ? wrap : 16384, 16384, &result)))
        throw std::runtime_error("Cannot shape native UI text");
    result->SetWordWrapping(wrap > 0 ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    return result;
}
#else
std::vector<uint32_t> decode_utf16(const std::u16string& text)
{
    std::vector<uint32_t> out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i)
    {
        uint32_t cp = text[i];
        if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1 < text.size())
        {
            uint32_t lo = text[i + 1];
            if (lo >= 0xDC00u && lo <= 0xDFFFu)
            {
                cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                ++i;
            }
        }
        out.push_back(cp);
    }
    return out;
}

float ft_line_width(FT_Face face, const std::vector<uint32_t>& line)
{
    float pen_x = 0.0f;
    FT_UInt prev = 0;
    const bool has_kern = FT_HAS_KERNING(face) != 0;
    for (uint32_t cp : line)
    {
        const FT_UInt glyph = FT_Get_Char_Index(face, cp);
        if (has_kern && prev && glyph)
        {
            FT_Vector delta{};
            if (FT_Get_Kerning(face, prev, glyph, FT_KERNING_DEFAULT, &delta) == 0)
                pen_x += float(delta.x) / 64.0f;
        }
        if (FT_Load_Glyph(face, glyph, FT_LOAD_DEFAULT) == 0)
            pen_x += float(face->glyph->advance.x) / 64.0f;
        prev = glyph;
    }
    return pen_x;
}

std::vector<std::vector<uint32_t>> ft_layout_lines(FT_Face face, const std::u16string& text, float wrap_px)
{
    const auto cps = decode_utf16(text);
    std::vector<std::vector<uint32_t>> lines;
    std::vector<uint32_t> current;
    auto push_line = [&]()
    {
        lines.push_back(std::move(current));
        current.clear();
    };
    if (wrap_px <= 0.0f)
    {
        for (uint32_t cp : cps)
        {
            if (cp == '\r') continue;
            if (cp == '\n') push_line();
            else current.push_back(cp);
        }
        push_line();
        return lines;
    }
    size_t i = 0;
    while (i < cps.size())
    {
        if (cps[i] == '\r') { ++i; continue; }
        if (cps[i] == '\n') { push_line(); ++i; continue; }
        if (cps[i] == ' ' || cps[i] == '\t')
        {
            if (!current.empty())
            {
                auto trial = current;
                trial.push_back(' ');
                if (ft_line_width(face, trial) <= wrap_px)
                    current.push_back(' ');
                else
                    push_line();
            }
            ++i;
            continue;
        }
        size_t j = i;
        while (j < cps.size() && cps[j] != ' ' && cps[j] != '\t' && cps[j] != '\n' && cps[j] != '\r')
            ++j;
        std::vector<uint32_t> word(cps.begin() + ptrdiff_t(i), cps.begin() + ptrdiff_t(j));
        auto trial = current;
        trial.insert(trial.end(), word.begin(), word.end());
        if (!current.empty() && ft_line_width(face, trial) > wrap_px)
            push_line();
        current.insert(current.end(), word.begin(), word.end());
        i = j;
    }
    push_line();
    return lines;
}
#endif
Raster& text_raster(SDL_Renderer* r, const std::u16string& text, float size, float wrap = 0)
{
    auto& c = cache(r);
    const int scale = raster_scale(r), units = std::max(1, int(std::round(size * scale * 16)));
    const int wrap_units = wrap > 0 ? int(std::round(wrap * scale * 16)) : 0;
    const auto key = std::make_tuple(text, units, scale, wrap_units);
    if (auto found = c.text.find(key); found != c.text.end())
    {
        found->second.age = ++c.age;
        return found->second;
    }
    if (c.text.size() >= 512)
    {
        auto oldest = std::min_element(c.text.begin(), c.text.end(),
                                       [](auto& a, auto& b)
                                       {
                                           return a.second.age < b.second.age;
                                       });
        SDL_DestroyTexture(oldest->second.texture);
        c.text.erase(oldest);
    }
#ifdef _WIN32
    auto shaped = layout(c, text, units / 16.f, wrap_units / 16.f);
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(shaped->GetMetrics(&metrics)))
        throw std::runtime_error("UI text metrics failed");
    const int w = std::max(1, int(std::ceil(metrics.widthIncludingTrailingWhitespace)) + 4);
    const int h = std::max(1, int(std::ceil(metrics.height)) + 4);
    Microsoft::WRL::ComPtr<IDWriteBitmapRenderTarget> target;
    if (FAILED(c.interop->CreateBitmapRenderTarget(nullptr, w, h, &target)))
        throw std::runtime_error("UI text raster target failed");
    target->SetPixelsPerDip(1);
    const HDC dc = target->GetMemoryDC();
    PatBlt(dc, 0, 0, w, h, BLACKNESS);
    TextRenderer painter(target.Get(), c.params.Get());
    if (FAILED(shaped->Draw(nullptr, &painter, 2, 0)))
        throw std::runtime_error("UI text rasterization failed");
    DIBSECTION dib{};
    GetObjectW(GetCurrentObject(dc, OBJ_BITMAP), sizeof(dib), &dib);
    if (!dib.dsBm.bmBits || dib.dsBm.bmBitsPixel != 32)
        throw std::runtime_error("Unexpected UI text bitmap format");
    const auto* bits = static_cast<const unsigned char*>(dib.dsBm.bmBits);
    std::vector<unsigned char> pixels(std::size_t(w) * h * 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
        {
            const auto* p = bits + y * dib.dsBm.bmWidthBytes + x * 4;
            auto* out = pixels.data() + (std::size_t(y) * w + x) * 4;
            out[0] = out[1] = out[2] = 255;
            out[3] = std::max({p[0], p[1], p[2]});
        }
    return c.text
        .emplace(key, Raster{upload(r, pixels, w, h), w / float(scale), h / float(scale), ++c.age})
        .first->second;
#else
    const float px_size = units / 16.f;
    const FT_F26Dot6 char_size = std::max<FT_F26Dot6>(64, static_cast<FT_F26Dot6>(std::round(px_size * 64.0f)));
    FT_Set_Char_Size(c.ft_face, 0, char_size, 72, 72);
    const auto lines = ft_layout_lines(c.ft_face, text, wrap_units / 16.f);
    const float ascender = float(c.ft_face->size->metrics.ascender) / 64.0f;
    const float line_height = std::max(px_size * 1.2f, float(c.ft_face->size->metrics.height) / 64.0f);
    float max_w = 0.0f;
    for (const auto& line : lines)
        max_w = std::max(max_w, ft_line_width(c.ft_face, line));
    const int w = std::max(1, int(std::ceil(max_w)) + 4);
    const int h = std::max(1, int(std::ceil(line_height * float(std::max<size_t>(1, lines.size())))) + 4);
    std::vector<unsigned char> pixels(std::size_t(w) * h * 4, 0);
    const bool has_kern = FT_HAS_KERNING(c.ft_face) != 0;
    for (size_t li = 0; li < lines.size(); ++li)
    {
        float pen_x = 2.0f;
        const float baseline_y = 2.0f + ascender + float(li) * line_height;
        FT_UInt prev = 0;
        for (uint32_t cp : lines[li])
        {
            const FT_UInt glyph = FT_Get_Char_Index(c.ft_face, cp);
            if (has_kern && prev && glyph)
            {
                FT_Vector delta{};
                if (FT_Get_Kerning(c.ft_face, prev, glyph, FT_KERNING_DEFAULT, &delta) == 0)
                    pen_x += float(delta.x) / 64.0f;
            }
            if (FT_Load_Glyph(c.ft_face, glyph, FT_LOAD_RENDER) == 0)
            {
                const FT_GlyphSlot slot = c.ft_face->glyph;
                const FT_Bitmap& bm = slot->bitmap;
                const int gx = int(std::round(pen_x)) + slot->bitmap_left;
                const int gy = int(std::round(baseline_y)) - slot->bitmap_top;
                for (unsigned row = 0; row < bm.rows; ++row)
                {
                    const int dy = gy + int(row);
                    if (dy < 0 || dy >= h) continue;
                    const unsigned char* src_row = bm.buffer + int(row) * bm.pitch;
                    for (unsigned col = 0; col < bm.width; ++col)
                    {
                        const int dx = gx + int(col);
                        if (dx < 0 || dx >= w) continue;
                        const unsigned char cov = src_row[col];
                        if (!cov) continue;
                        auto* out = pixels.data() + (std::size_t(dy) * w + dx) * 4;
                        out[0] = out[1] = out[2] = 255;
                        out[3] = std::max(out[3], cov);
                    }
                }
                pen_x += float(slot->advance.x) / 64.0f;
            }
            prev = glyph;
        }
    }
    return c.text
        .emplace(key, Raster{upload(r, pixels, w, h), w / float(scale), h / float(scale), ++c.age})
        .first->second;
#endif
}

Raster& shape(SDL_Renderer* r, int w, int h, Kind kind)
{
    w = std::clamp(w, 1, 640);
    h = std::clamp(h, 1, 480);
    auto& c = cache(r);
    const int scale = raster_scale(r);
    const auto key = std::make_tuple(w, h, kind, scale);
    if (auto found = c.shapes.find(key); found != c.shapes.end())
    {
        found->second.age = ++c.age;
        return found->second;
    }
    if (c.shapes.size() >= 128)
    {
        auto oldest = std::min_element(c.shapes.begin(), c.shapes.end(),
                                       [](auto& a, auto& b)
                                       {
                                           return a.second.age < b.second.age;
                                       });
        SDL_DestroyTexture(oldest->second.texture);
        c.shapes.erase(oldest);
    }
    const int pw = std::max(1, w * scale), ph = std::max(1, h * scale);
    std::vector<unsigned char> pixels(std::size_t(pw) * ph * 4);
    const float radius = std::min({8.f, w * .2f, h * .2f});
    for (int y = 0; y < ph; ++y)
        for (int x = 0; x < pw; ++x)
        {
            const float fx = (x + .5f) / scale, fy = (y + .5f) / scale;
            const float qx = std::abs(fx - w * .5f) - (w * .5f - radius),
                        qy = std::abs(fy - h * .5f) - (h * .5f - radius);
            float distance = std::sqrt(std::max(qx, 0.f) * std::max(qx, 0.f) +
                                       std::max(qy, 0.f) * std::max(qy, 0.f)) +
                             std::min(std::max(qx, qy), 0.f) - radius;
            unsigned color = 0x152235;
            float alpha = std::clamp(.5f - distance * scale, 0.f, 1.f) * .95f;
            if (kind == Kind::selected)
                color = distance > -1 ? 0x47d9e6 : 0x20495a;
            else
                color = distance > -1 ? 0x43556d : 0x152235;
            auto* out = pixels.data() + (std::size_t(y) * pw + x) * 4;
            out[0] = Uint8(color >> 16);
            out[1] = Uint8(color >> 8);
            out[2] = Uint8(color);
            out[3] = Uint8(alpha * 255);
        }
    return c.shapes.emplace(key, Raster{upload(r, pixels, pw, ph), float(w), float(h), ++c.age})
        .first->second;
}

bool draw(SDL_Renderer* r, Raster& raster, SDL_FRect dst, unsigned color, float alpha, float anchor)
{
    check(SDL_SetTextureColorMod(raster.texture, Uint8(color >> 16), Uint8(color >> 8),
                                 Uint8(color)));
    check(SDL_SetTextureAlphaModFloat(raster.texture, std::clamp(alpha, 0.f, 1.f)));
    return render_ui_texture(r, raster.texture, nullptr, &dst, 0, SDL_FLIP_NONE, anchor);
}
} // namespace

bool original_font_asset(unsigned id)
{
    // Verified bitmap alphabets, money digits and racing instruments.
    if ((id >= 14747 && id <= 14828) || (id >= 14830 && id <= 14842) ||
        (id >= 14950 && id <= 15004))
        return true;
    const auto* asset = std::lower_bound(std::begin(assets), std::end(assets), id,
                                       [](const Asset& asset, unsigned value)
                                       { return asset.id < value; });
    return asset != std::end(assets) && asset->id == id && asset->kind == Kind::text;
}

float modern_text_width(SDL_Renderer* r, const std::u16string& value, float size)
{
    for (size_t i = 0; i < value.size(); ++i)
        if (controller_icon_bit(value[i]))
            return modern_text_width(r, value.substr(0, i), size) + size * 1.2f +
                   modern_text_width(r, value.substr(i + 1), size);
    if (value.empty())
        return 0;
#ifdef _WIN32
    auto& c = cache(r);
    const auto key = std::make_pair(value, int(std::round(size * 64)));
    if (auto found = c.widths.find(key); found != c.widths.end())
        return found->second;
    if (c.widths.size() >= 1024)
        c.widths.clear();
    auto shaped = layout(c, value, size);
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(shaped->GetMetrics(&metrics)))
        throw std::runtime_error("UI text measure failed");
    return c.widths.emplace(key, metrics.widthIncludingTrailingWhitespace).first->second;
#else
    auto& c = cache(r);
    const auto key = std::make_pair(value, int(std::round(size * 64)));
    if (auto found = c.widths.find(key); found != c.widths.end())
        return found->second;
    if (c.widths.size() >= 1024)
        c.widths.clear();
    const FT_F26Dot6 char_size = std::max<FT_F26Dot6>(64, static_cast<FT_F26Dot6>(std::round(size * 64.0f)));
    FT_Set_Char_Size(c.ft_face, 0, char_size, 72, 72);
    const float w = ft_line_width(c.ft_face, decode_utf16(value));
    return c.widths.emplace(key, w).first->second;
#endif
}

void modern_text(SDL_Renderer* r, const std::u16string& value, float x, float y, float size,
                 unsigned color, float alpha, float anchor)
{
    if (value.empty())
        return;
    for (size_t i = 0; i < value.size(); ++i)
        if (const auto bit = controller_icon_bit(value[i]))
        {
            const auto prefix = value.substr(0, i);
            modern_text(r, prefix, x, y, size, color, alpha, anchor);
            x += modern_text_width(r, prefix, size);
            draw_controller_icon(r, {x, y, size, size}, bit, alpha, anchor, controller_prompt_style(r));
            modern_text(r, value.substr(i + 1), x + size * 1.2f, y, size, color, alpha, anchor);
            return;
        }
    auto& raster = text_raster(r, value, size);
    check(draw(r, raster, {x - 1, y, raster.w, raster.h}, color, alpha, anchor));
}

SDL_FPoint modern_paragraph_size(SDL_Renderer* r, const std::u16string& text, float width,
                                 float size)
{
    if (text.empty())
        return {0, 0};
    const auto& raster = text_raster(r, text, size, width);
    return {raster.w, raster.h};
}

void modern_paragraph(SDL_Renderer* r, const std::u16string& text, float x, float y, float width,
                      float size, unsigned color, float alpha, float anchor)
{
    if (text.empty())
        return;
    auto& raster = text_raster(r, text, size, width);
    check(draw(r, raster, {x - 1, y, raster.w, raster.h}, color, alpha, anchor));
}

void modern_panel(SDL_Renderer* r, SDL_FRect rectangle, bool selected, float alpha, float anchor)
{
    auto& raster = shape(r, int(std::ceil(rectangle.w)), int(std::ceil(rectangle.h)),
                         selected ? Kind::selected : Kind::panel);
    check(draw(r, raster, rectangle, 0xffffff, alpha, anchor));
}

} // namespace sgt::host
