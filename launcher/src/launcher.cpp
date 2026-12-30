#include "recompilation_launcher.h"
#include <windows.h>
#include <windowsx.h>
#include <objbase.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <commctrl.h>
#include <d2d1.h>
#include <dwrite_1.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <set>
#include <shellapi.h>
#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>
#include <map>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <cstdio>
#include <cctype>
#include <cwctype>
#include <iomanip>
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(                                                                                   \
    linker,                                                                                        \
    "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace recompilation_launcher
{
std::wstring wide(const std::string& s)
{
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), nullptr, 0);
    if (!s.empty() && !n)
        throw std::runtime_error("Invalid UTF-8 text");
    std::wstring out(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), out.data(), n);
    return out;
}

std::string utf8(const std::wstring& s)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0, nullptr, nullptr);
    std::string out(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::string trim(const std::string& s)
{
    auto a = s.find_first_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

std::wstring lower(std::wstring s)
{
    std::transform(s.begin(), s.end(), s.begin(),
                   [](wchar_t c)
                   {
                       return wchar_t(towlower(c));
                   });
    return s;
}

std::string strip_timing(std::string text)
{
    for (const std::string tag : {"; restart required", "; live", " Updates during play.", " Restart after changing.", " Restart required."})
        for (size_t at; (at = text.find(tag)) != std::string::npos;)
            text.erase(at, tag.size());
    return trim(text);
}

bool has_word(const std::string& text, const std::string& word)
{
    for (size_t at = text.find(word); at != std::string::npos; at = text.find(word, at + 1))
    {
        bool start = at == 0 || !std::isalpha(static_cast<unsigned char>(text[at - 1]));
        bool end = at + word.size() >= text.size() ||
                   !std::isalpha(static_cast<unsigned char>(text[at + word.size()]));
        if (start && end)
            return true;
    }
    return false;
}

std::filesystem::path executable()
{
    std::wstring buffer(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), DWORD(buffer.size()));
    if (!length || length >= buffer.size())
        throw std::runtime_error("Cannot locate the game executable");
    buffer.resize(length);
    return std::filesystem::path(buffer);
}

std::filesystem::path package()
{
    return executable().parent_path();
}

Values read_values(std::istream& stream)
{
    Values values;
    std::string line, section;
    while (std::getline(stream, line))
    {
        if (line.compare(0, 3, "\xef\xbb\xbf") == 0)
            line.erase(0, 3);
        line = trim(line.substr(0, line.find_first_of(";#")));
        if (line.empty())
            continue;
        if (line.front() == '[' && line.back() == ']')
            section = line.substr(1, line.size() - 2);
        else if (auto eq = line.find('='); eq != std::string::npos)
            values[section + "." + trim(line.substr(0, eq))] = trim(line.substr(eq + 1));
    }
    return values;
}

std::string serialize(const std::vector<Field>& fields)
{
    std::string out, section;
    for (const auto& f : fields)
    {
        if (f.kind == Kind::action || f.transient) continue;
        if (f.section != section)
        {
            section = f.section;
            out += "\n[" + section + "]\n";
        }
        if (f.value.find_first_of("\r\n;#") != std::string::npos)
            throw std::runtime_error(utf8(f.label) + " cannot contain a newline, ; or #");
        out += f.key + " = " + f.value + "\n";
    }
    return out;
}

std::wstring quote(const std::wstring& value)
{
    std::wstring result = L"\"";
    unsigned slashes = 0;
    for (wchar_t c : value)
    {
        if (c == L'\\')
        {
            ++slashes;
            continue;
        }
        result.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        result += c;
    }
    result.append(slashes * 2, L'\\');
    return result + L"\"";
}

namespace
{
using Microsoft::WRL::ComPtr;
constexpr UINT32 background = 0x050506;
constexpr UINT32 surface = 0x0E0F11;
constexpr UINT32 surface_hover = 0x191B1E;
constexpr UINT32 field_fill = 0x121315;
constexpr UINT32 border = 0x24272B;
constexpr UINT32 border_hover = 0x3A3F45;
constexpr UINT32 ink = 0xF4F6F8;
constexpr UINT32 soft_ink = 0xCBD0D6;
constexpr UINT32 muted = 0x9BA2AA;
constexpr UINT32 faint = 0x6A7179;
constexpr UINT32 accent = 0x7FDBFF;
constexpr UINT32 accent_deep = 0x4CC4FF;
constexpr UINT32 on_accent = 0x03131B;
constexpr UINT32 good = 0x3DDC84;
constexpr UINT32 warn = 0xF5B547;
constexpr UINT32 danger = 0xFF5A5F;
constexpr UINT32 track_off = 0x26292D;
constexpr UINT32 selected_fill = 0x2A2E33;
constexpr COLORREF edit_ink = RGB(244, 246, 248), edit_fill = RGB(18, 19, 21);

constexpr float minimum_width = 1200, minimum_height = 760;
float window_width = minimum_width, window_height = minimum_height;
constexpr float header_height = 128, footer_height = 104, pad = 48;
// Rows start left of the text so their highlight can surround it.
constexpr float list_left = pad - 18;
float panel_width = window_width;
float panel_height = window_height - header_height - footer_height;

enum class Tone
{
    idle,
    saving,
    saved,
    busy,
    error
};

float scale = 1;

int px(float n)
{
    return int(std::lround(n * scale));
}

std::wstring clock_text(ULONGLONG ms)
{
    auto s = ms / 1000;
    wchar_t buffer[32];
    swprintf(buffer, 32, L"%llu:%02llu", s / 60, s % 60);
    return buffer;
}

D2D1_RECT_F inset(D2D1_RECT_F r, float x, float y)
{
    return {r.left + x, r.top + y, r.right - x, r.bottom - y};
}

bool inside(const D2D1_RECT_F& r, float x, float y)
{
    return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

struct Header
{
    int section;
    float y;
};

struct Canvas
{
    ComPtr<ID2D1HwndRenderTarget> target;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<ID2D1Bitmap> cover, hero;
};

constexpr int max_sections = 16;
enum
{
    hit_browse = max_sections, hit_launch, hit_credit, hit_search, hit_comparisons, hit_log_toggle
};
D2D1_RECT_F disc_card{}, browse_rect{},
    log_toggle_rect{}, comparisons_rect{}, launch_rect{}, credit_rect{}, search_rect{};

struct Launcher
{
    const Config& cfg;
    const int section_count, nav_count, maintenance_section;

    explicit Launcher(const Config& config)
        : cfg(config), section_count(int(config.sections.size())), nav_count(section_count),
          maintenance_section(section_count - 1), section_top(section_count), nav_text_x(nav_count),
          nav_text_w(nav_count)
    {
    }

    HWND window = nullptr, panel = nullptr, search = nullptr;
    HANDLE process = nullptr, output = nullptr;
    DWORD process_id = 0;
    ULONGLONG started = 0, last_activity = 0;
    std::string pending_output;
    bool game_visible = false, preparing = false;
    bool clearing = false, cleaned = false;
    std::wstring settings_window;
    std::string active_action;
    uint64_t progress_done = 0, progress_total = 0;
    std::wstring progress_label;
    struct Comparison { std::filesystem::path before, after; };
    std::vector<Comparison> comparisons;
    size_t comparison_index = 0, loaded_comparison = SIZE_MAX;
    bool comparison_open = false, follow_comparisons = true, activity_open = false;
    ComPtr<ID2D1Bitmap> comparison_before, comparison_after;
    ID2D1RenderTarget* comparison_target = nullptr;
    HANDLE preparation_cancel = nullptr;
    bool initializing = true;
    std::set<std::string> pending_fields;
    std::vector<Field> fields;
    std::vector<std::wstring> log_lines;
    std::wstring log_partial;
    bool log_return = false;
    std::wstring status = L"Your choices are remembered automatically.";
    Tone tone = Tone::idle;

    ComPtr<ID2D1Factory> factory;
    ComPtr<IDWriteFactory> dwrite;
    ComPtr<IWICImagingFactory> imaging;
    ComPtr<IWICFormatConverter> cover_pixels, hero_pixels;
    Canvas main_canvas, panel_canvas;
    ID2D1RenderTarget* rt = nullptr;
    ID2D1SolidColorBrush* brush = nullptr;
    ID2D1Bitmap* cover = nullptr;
    ComPtr<IDWriteTextFormat> wordmark, caption, nav, title, heading, label, body, body_wrap,
        button_text, launch_text, mono, segment_text;
    std::wstring icon_family;
    std::map<int, ComPtr<IDWriteTextFormat>> icon_formats;
    HFONT edit_font = nullptr;
    HBRUSH edit_brush = CreateSolidBrush(edit_fill);
    int edit_height = 0, edit_offset = INT_MIN;

    std::vector<Header> headers;
    std::vector<int> order, chips;
    std::vector<float> section_top;
    float bindings_top = -1, content_height = 0;
    D2D1_RECT_F clear_row{};
    bool clear_shown = false;
    float scroll = 0, scroll_target = 0;
    bool animating = false;

    int hover = -1, hover_part = -1, focus = -1, edit_focus = -1, dragging_slider = -1;
    bool clear_hover = false, scrollbar_hover = false, dragging_scrollbar = false;
    bool focus_visible = false, search_focus = false;
    wchar_t pad_confirm = 0;
    float drag_offset = 0;
    int main_hover = -1;
    std::vector<float> nav_text_x, nav_text_w;
    float nav_gap = 28;
    float nav_x = 0, nav_w = 0;
    int current_section = 0;
    bool searching = false;
    float section_fade = 1;
    bool disc_ok = false;
    std::wstring disc_name, disc_folder;

    ~Launcher()
    {
        if (preparation_cancel) CloseHandle(preparation_cancel);
        if (output)
            CloseHandle(output);
        if (process)
            CloseHandle(process);
        DeleteObject(edit_font);
        DeleteObject(edit_brush);
    }

    // Resources

    std::wstring family(std::initializer_list<const wchar_t*> names)
    {
        ComPtr<IDWriteFontCollection> fonts;
        dwrite->GetSystemFontCollection(&fonts);
        for (auto name : names)
        {
            UINT32 index = 0;
            BOOL exists = FALSE;
            if (SUCCEEDED(fonts->FindFamilyName(name, &index, &exists)) && exists)
                return name;
        }
        return names.end()[-1];
    }

    ComPtr<IDWriteTextFormat> format(const std::wstring& name, float size,
                                     DWRITE_FONT_WEIGHT weight, bool wrap = false,
                                     DWRITE_FONT_STYLE style = DWRITE_FONT_STYLE_NORMAL)
    {
        ComPtr<IDWriteTextFormat> result;
        if (FAILED(dwrite->CreateTextFormat(name.c_str(), nullptr, weight, style,
                                            DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", &result)))
            throw std::runtime_error("Cannot create launcher fonts");
        if (wrap)
        {
            result->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            result->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            return result;
        }
        result->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        result->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        ComPtr<IDWriteInlineObject> ellipsis;
        dwrite->CreateEllipsisTrimmingSign(result.Get(), &ellipsis);
        result->SetTrimming(&trimming, ellipsis.Get());
        return result;
    }

    void create_resources()
    {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf())) ||
            FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(dwrite.GetAddressOf()))))
            throw std::runtime_error("Direct2D is unavailable");
        const auto display = family({L"Segoe UI Variable Display", L"Segoe UI"});
        const auto text = family({L"Segoe UI Variable Text", L"Segoe UI"});
        icon_family = family({L"Segoe Fluent Icons", L"Segoe MDL2 Assets"});
        wordmark =
            format(display, 26, DWRITE_FONT_WEIGHT_EXTRA_BOLD, false, DWRITE_FONT_STYLE_ITALIC);
        title = format(display, 44, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        caption = format(text, 11, DWRITE_FONT_WEIGHT_BOLD);
        nav = format(display, 14, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        heading = format(display, 18, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        label = format(text, 15, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        body = format(text, 12.5f, DWRITE_FONT_WEIGHT_NORMAL);
        body_wrap = format(text, 12.5f, DWRITE_FONT_WEIGHT_NORMAL, true);
        button_text = format(text, 13, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        launch_text = format(display, 17, DWRITE_FONT_WEIGHT_BOLD);
        mono = format(family({L"Cascadia Mono", L"Consolas"}), 11.5f, DWRITE_FONT_WEIGHT_NORMAL);
        segment_text = format(text, 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        // Keep the original layout when possible. Fit longer navigation bars in
        // logical pixels so the same labels remain reachable at every DPI.
        const float available = minimum_width - 2 * pad;
        const auto measure_tabs = [&]()
        {
            for (int s = 0; s < nav_count; ++s)
                nav_text_w[s] = measure(nav.Get(), cfg.sections[s].name);
            return std::accumulate(nav_text_w.begin(), nav_text_w.end(), 0.f);
        };
        float width = measure_tabs();
        const float budget = available - 12 * (nav_count - 1);
        if (width > budget)
        {
            nav = format(display, 14 * budget / width, DWRITE_FONT_WEIGHT_SEMI_BOLD);
            width = measure_tabs();
        }
        nav_gap = std::min(28.f, (available - width) / (nav_count - 1));
        for (int s = 0; s < nav_count; ++s)
            nav_text_x[s] = s ? nav_text_x[s - 1] + nav_text_w[s - 1] + nav_gap : pad;
        update_chrome_rects();

        edit_font = CreateFontW(-px(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                DEFAULT_PITCH, L"Segoe UI");
        HDC dc = GetDC(nullptr);
        auto previous = SelectObject(dc, edit_font);
        TEXTMETRICW metrics{};
        GetTextMetricsW(dc, &metrics);
        SelectObject(dc, previous);
        ReleaseDC(nullptr, dc);
        edit_height = metrics.tmHeight;

        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(&imaging))))
        {
            auto icon =
                HICON(LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(cfg.icon_resource),
                                 IMAGE_ICON, 256, 256, LR_DEFAULTCOLOR));
            ComPtr<IWICBitmap> pixels;
            if (icon && SUCCEEDED(imaging->CreateBitmapFromHICON(icon, &pixels)) &&
                SUCCEEDED(imaging->CreateFormatConverter(&cover_pixels)) &&
                FAILED(cover_pixels->Initialize(pixels.Get(), GUID_WICPixelFormat32bppPBGRA,
                                                WICBitmapDitherTypeNone, nullptr, 0,
                                                WICBitmapPaletteTypeCustom)))
                cover_pixels.Reset();
            if (icon)
                DestroyIcon(icon);
            load_hero();
        }
    }

    void load_hero()
    {
        const auto module = GetModuleHandleW(nullptr);
        const auto found = cfg.hero_resource ? FindResourceW(module, MAKEINTRESOURCEW(cfg.hero_resource), MAKEINTRESOURCEW(10)) : nullptr;
        const auto data = found ? LoadResource(module, found) : nullptr;
        if (!data)
            return;
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapDecoder> decoder;
        ComPtr<IWICBitmapFrameDecode> frame;
        if (FAILED(imaging->CreateStream(&stream)) ||
            FAILED(stream->InitializeFromMemory(static_cast<BYTE*>(LockResource(data)), SizeofResource(module, found))) ||
            FAILED(imaging->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder)) ||
            FAILED(decoder->GetFrame(0, &frame)) || FAILED(imaging->CreateFormatConverter(&hero_pixels)) ||
            FAILED(hero_pixels->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                           WICBitmapPaletteTypeCustom)))
            hero_pixels.Reset();
    }

    bool begin(Canvas& canvas, HWND target)
    {
        if (!canvas.target)
        {
            RECT r;
            GetClientRect(target, &r);
            auto properties = D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96 * scale,
                96 * scale);
            if (FAILED(factory->CreateHwndRenderTarget(
                    properties,
                    D2D1::HwndRenderTargetProperties(target, D2D1::SizeU(r.right, r.bottom),
                                                     D2D1_PRESENT_OPTIONS_IMMEDIATELY),
                    &canvas.target)))
                return false;
            canvas.target->CreateSolidColorBrush(D2D1::ColorF(ink), &canvas.brush);
            if (cover_pixels)
                canvas.target->CreateBitmapFromWicBitmap(cover_pixels.Get(), nullptr,
                                                         &canvas.cover);
            if (hero_pixels)
                canvas.target->CreateBitmapFromWicBitmap(hero_pixels.Get(), nullptr, &canvas.hero);
        }
        rt = canvas.target.Get();
        brush = canvas.brush.Get();
        cover = canvas.cover.Get();
        rt->BeginDraw();
        rt->SetTransform(D2D1::Matrix3x2F::Identity());
        return true;
    }

    void end(Canvas& canvas)
    {
        if (canvas.target->EndDraw() == D2DERR_RECREATE_TARGET)
        {
            comparison_before.Reset(); comparison_after.Reset();
            loaded_comparison = SIZE_MAX;
            canvas = {};
        }
    }

    // Drawing primitives

    ID2D1SolidColorBrush* solid(UINT32 color, float alpha = 1)
    {
        brush->SetColor(D2D1::ColorF(color, alpha));
        return brush;
    }

    void fill(D2D1_RECT_F r, UINT32 color, float alpha = 1)
    {
        rt->FillRectangle(r, solid(color, alpha));
    }

    void fill_round(D2D1_RECT_F r, float radius, UINT32 color, float alpha = 1)
    {
        rt->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), solid(color, alpha));
    }

    void fill_round(D2D1_RECT_F r, float radius, ID2D1Brush* paint)
    {
        rt->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), paint);
    }

    void stroke_round(D2D1_RECT_F r, float radius, UINT32 color, float alpha = 1, float width = 1)
    {
        rt->DrawRoundedRectangle(D2D1::RoundedRect(inset(r, width / 2, width / 2), radius, radius),
                                 solid(color, alpha), width);
    }

    void circle(float x, float y, float radius, UINT32 color, float alpha = 1)
    {
        rt->FillEllipse(D2D1::Ellipse({x, y}, radius, radius), solid(color, alpha));
    }

    ComPtr<ID2D1LinearGradientBrush> linear(D2D1_POINT_2F from, D2D1_POINT_2F to,
                                            std::initializer_list<D2D1_GRADIENT_STOP> stops)
    {
        ComPtr<ID2D1GradientStopCollection> collection;
        rt->CreateGradientStopCollection(stops.begin(), UINT32(stops.size()), &collection);
        ComPtr<ID2D1LinearGradientBrush> result;
        rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(from, to),
                                      collection.Get(), &result);
        return result;
    }

    ComPtr<ID2D1LinearGradientBrush> accent_gradient(D2D1_RECT_F r, float alpha = 1)
    {
        return linear({r.left, r.top}, {r.right, r.bottom},
                      {{0, D2D1::ColorF(accent, alpha)}, {1, D2D1::ColorF(accent_deep, alpha)}});
    }

    void glow(D2D1_POINT_2F center, float rx, float ry, UINT32 color, float alpha)
    {
        D2D1_GRADIENT_STOP stops[]{{0, D2D1::ColorF(color, alpha)}, {1, D2D1::ColorF(color, 0)}};
        ComPtr<ID2D1GradientStopCollection> collection;
        rt->CreateGradientStopCollection(stops, 2, &collection);
        ComPtr<ID2D1RadialGradientBrush> paint;
        rt->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties(center, {0, 0}, rx, ry),
                                      collection.Get(), &paint);
        rt->FillEllipse(D2D1::Ellipse(center, rx, ry), paint.Get());
    }

    void polygon(std::initializer_list<D2D1_POINT_2F> points, ID2D1Brush* paint)
    {
        ComPtr<ID2D1PathGeometry> path;
        ComPtr<ID2D1GeometrySink> sink;
        factory->CreatePathGeometry(&path);
        path->Open(&sink);
        sink->BeginFigure(*points.begin(), D2D1_FIGURE_BEGIN_FILLED);
        sink->AddLines(points.begin() + 1, UINT32(points.size() - 1));
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        sink->Close();
        rt->FillGeometry(path.Get(), paint);
    }

    void text(IDWriteTextFormat* font, const std::wstring& value, D2D1_RECT_F r, UINT32 color,
              float alpha = 1, DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING)
    {
        font->SetTextAlignment(align);
        rt->DrawText(value.c_str(), UINT32(value.size()), font, r, solid(color, alpha),
                     D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    float measure(IDWriteTextFormat* font, const std::wstring& value, float spacing = 0)
    {
        ComPtr<IDWriteTextLayout> layout;
        dwrite->CreateTextLayout(value.c_str(), UINT32(value.size()), font, 4000, 200, &layout);
        ComPtr<IDWriteTextLayout1> spaced;
        if (spacing && SUCCEEDED(layout.As(&spaced)))
            spaced->SetCharacterSpacing(0, spacing, 0, {0, UINT32(value.size())});
        DWRITE_TEXT_METRICS metrics{};
        layout->GetMetrics(&metrics);
        return metrics.widthIncludingTrailingWhitespace - spacing;
    }

    void spaced(IDWriteTextFormat* font, const std::wstring& value, float x, float cy,
                float spacing, UINT32 color, float alpha = 1)
    {
        ComPtr<IDWriteTextLayout> layout;
        dwrite->CreateTextLayout(value.c_str(), UINT32(value.size()), font, 4000, 0, &layout);
        layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        ComPtr<IDWriteTextLayout1> spacing_layout;
        if (SUCCEEDED(layout.As(&spacing_layout)))
            spacing_layout->SetCharacterSpacing(0, spacing, 0, {0, UINT32(value.size())});
        rt->DrawTextLayout({x, cy}, layout.Get(), solid(color, alpha));
    }

    void icon(const wchar_t* glyph, D2D1_RECT_F r, int size, UINT32 color, float alpha = 1)
    {
        auto& font = icon_formats[size];
        if (!font)
            font = format(icon_family, float(size), DWRITE_FONT_WEIGHT_NORMAL);
        text(font.Get(), glyph, r, color, alpha, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    void draw_cover(D2D1_RECT_F source, D2D1_RECT_F destination, float radius, float opacity)
    {
        if (!cover)
            return;
        ComPtr<ID2D1BitmapBrush> paint;
        rt->CreateBitmapBrush(cover,
                              D2D1::BitmapBrushProperties(D2D1_EXTEND_MODE_CLAMP,
                                                          D2D1_EXTEND_MODE_CLAMP,
                                                          D2D1_BITMAP_INTERPOLATION_MODE_LINEAR),
                              D2D1::BrushProperties(opacity), &paint);
        const float sx = (destination.right - destination.left) / (source.right - source.left);
        const float sy = (destination.bottom - destination.top) / (source.bottom - source.top);
        paint->SetTransform(D2D1::Matrix3x2F::Translation(-source.left, -source.top) *
                            D2D1::Matrix3x2F::Scale(sx, sy) *
                            D2D1::Matrix3x2F::Translation(destination.left, destination.top));
        fill_round(destination, radius, paint.Get());
    }

    // State

    Field& disc_field()
    {
        auto it = std::find_if(fields.begin(), fields.end(),
                               [](const Field& f)
                               {
                                   return f.kind == Kind::disc;
                               });
        if (it == fields.end())
            throw std::runtime_error("Launcher schema has no disc field");
        return *it;
    }

    int choice_index(const Field& f) const
    {
        auto it = std::find(f.choices.begin(), f.choices.end(), f.value);
        return it == f.choices.end() ? -1 : int(it - f.choices.begin());
    }

    float target_on(const Field& f) const
    {
        if (f.kind == Kind::toggle)
            return f.value == "true" ? 1.f : 0.f;
        if (f.kind == Kind::choice)
        {
            int index = choice_index(f);
            return index < 0 ? f.on : float(index);
        }
        return 0;
    }

    float max_scroll() const
    {
        return std::max(0.f, content_height - panel_height);
    }

    bool dimmed(const Field& f, int depth = 0)
    {
        if (f.transient || f.disclosure) return false;
        if (f.unavailable)
            return true;
        if (depth > 4)
            return false;
        auto master = std::find_if(fields.begin(), fields.end(),
                                   [&](const Field& item)
                                   {
                                       return item.key == cfg.graphics_master;
                                   });
        if (master != fields.end() && &f != &*master && !f.ignores_master && f.category == master->category &&
            master->value == "false")
            return true;
        if (!f.depends_on.empty())
        {
            auto parent = std::find_if(fields.begin(), fields.end(),
                                       [&](const Field& item)
                                       {
                                           return item.key == f.depends_on;
                                       });
            if (parent != fields.end() && &*parent != &f)
            {
                const char* off = f.depends_off.empty() ? "false" : f.depends_off.c_str();
                if (parent->value == off || dimmed(*parent, depth + 1))
                    return true;
            }
        }
        return false;
    }

    void refresh_disc()
    {
        const auto& f = disc_field();
        auto path = std::filesystem::path(wide(f.value));
        if (path.is_relative())
            path = package() / path;
        std::error_code error;
        disc_ok = !f.value.empty() && std::filesystem::is_regular_file(path, error);
        disc_name = f.value.empty() ? L"No disc image selected" : path.filename().wstring();
        disc_folder =
            f.value.empty() ? cfg.disc_prompt : path.parent_path().lexically_normal().wstring();
    }

    void repaint()
    {
        InvalidateRect(window, nullptr, FALSE);
        InvalidateRect(panel, nullptr, FALSE);
    }

    void animate()
    {
        if (!animating)
        {
            animating = true;
            SetTimer(window, 3, 15, nullptr);
        }
        repaint();
    }

    float list_right() const
    {
        return list_left + std::clamp(panel_width * .5f, 580.f, 820.f);
    }

    void open_section(int section)
    {
        if (GetWindowTextLengthW(search)) SetWindowTextW(search, L"");
        if (section != current_section) section_fade = 0;
        current_section = section;
        scroll = scroll_target = 0;
        hover = focus = -1;
        layout();
    }

    int active_section() const
    {
        if (!searching)
            return current_section;
        int active = -1, last = -1;
        for (int s = 0; s < nav_count; ++s)
        {
            if (section_top[s] < 0)
                continue;
            if (active < 0 || section_top[s] <= scroll + 80)
                active = s;
            last = s;
        }
        if (last >= 0 && max_scroll() > 0 && scroll >= max_scroll() - 2)
            active = last;
        return active;
    }

    void tick()
    {
        bool moving = false;
        auto approach = [&](float& value, float target, float rate, float epsilon)
        {
            if (std::fabs(target - value) <= epsilon)
                value = target;
            else
            {
                value += (target - value) * rate;
                moving = true;
            }
        };
        approach(scroll, scroll_target, .24f, .3f);
        approach(section_fade, 1, .16f, .01f);
        for (int i = 0; i < int(fields.size()); ++i)
        {
            auto& f = fields[i];
            approach(f.on, target_on(f), .28f, .004f);
            approach(f.hover, i == hover || (focus_visible && i == focus) ? 1.f : 0.f, .22f, .01f);
        }
        if (int active = active_section(); active >= 0)
        {
            approach(nav_x, nav_text_x[active], .25f, .2f);
            approach(nav_w, nav_text_w[active], .25f, .2f);
        }
        position_edits();
        if (process && !IsIconic(window))
            moving = true;
        repaint();
        if (!moving)
        {
            KillTimer(window, 3);
            animating = false;
        }
    }

    // Layout

    void measure_choice(Field& f)
    {
        f.edges = {0};
        for (const auto& choice : f.choices)
        {
            const float width = measure(segment_text.Get(), cfg.segment_label(f, choice));
            if (f.dropdown)
                f.edges[0] = std::max(f.edges[0], std::max(90.f, width + 38));
            else
                f.edges.push_back(f.edges.back() + width + 26);
        }
    }

    bool inline_text(const Field& f) const
    {
        return f.kind == Kind::text && f.text_limit > 0 && f.text_limit <= 6;
    }

    D2D1_RECT_F control_rect(const Field& f) const
    {
        const auto& r = f.rect;
        const float cy = (r.top + r.bottom) / 2, right = r.right - 18;
        switch (f.kind)
        {
        case Kind::action:
            return {right - 110, cy - 17, right, cy + 17};
        case Kind::toggle:
            return {right - 44, cy - 12, right, cy + 12};
        case Kind::choice:
            if (f.stacked)
                return {r.left + 18, r.bottom - 48, r.left + 24 + f.edges.back(), r.bottom - 14};
            return {right - 6 - f.edges.back(), cy - 17, right, cy + 17};
        case Kind::slider:
            return {right - 142, cy - 12, right, cy + 12};
        case Kind::text:
            if (inline_text(f))
                return {right - 108, cy - 17, right, cy + 17};
            return {r.left + 18, r.bottom - 44, r.right - 18, r.bottom - 12};
        default:
            return {right, cy, right, cy};
        }
    }

    float text_right(const Field& f) const
    {
        return (f.kind == Kind::text && !inline_text(f)) || f.stacked ? f.rect.right - 18 : control_rect(f).left - 18;
    }

    float text_left(const Field& f) const
    {
        return f.rect.left + (f.caution ? 62 : f.group.empty() || searching ? 18 : 36);
    }

    bool always_described(const Field& f) const
    {
        return f.kind == Kind::notice || f.unavailable || f.opens_window || f.stacked || (f.kind == Kind::text && !inline_text(f));
    }

    float wrapped_height(IDWriteTextFormat* font, const std::wstring& value, float width)
    {
        ComPtr<IDWriteTextLayout> layout;
        dwrite->CreateTextLayout(value.c_str(), UINT32(value.size()), font, std::max(width, 1.f), 4000, &layout);
        DWRITE_TEXT_METRICS metrics{};
        layout->GetMetrics(&metrics);
        return std::ceil(metrics.height);
    }

    // The summary wraps under the label, so the row grows to fit it at the row's current width.
    float fitted_height(Field& f)
    {
        if (f.disclosure) return 58.f;
        f.summary_height = wrapped_height(body_wrap.Get(), cfg.summary(f), text_right(f) - text_left(f));
        const float content = 22 + f.summary_height;
        if (f.kind == Kind::text && !inline_text(f))
            return content + 58;
        if (f.stacked)
            return content + 70;
        return std::max(58.f, content + 18);
    }

    D2D1_RECT_F clear_button() const
    {
        const float cy = (clear_row.top + clear_row.bottom) / 2;
        return {clear_row.right - 18 - 150, cy - 18, clear_row.right - 18, cy + 18};
    }

    bool matches(const Field& f, const std::wstring& query)
    {
        if (query.empty())
            return true;
        auto hay = lower(f.label + L" " + f.summary + L" " + wide(f.help + " " + f.key + " " + f.group) + L" " +
                         cfg.sections[f.category].name);
        for (const auto& parent : fields)
            if (parent.disclosure && parent.key == f.group)
                hay += L" " + lower(parent.label);
        return hay.find(query) != std::wstring::npos;
    }

    std::wstring query() const
    {
        int count = GetWindowTextLengthW(search);
        std::wstring value(count + 1, 0);
        GetWindowTextW(search, value.data(), count + 1);
        value.resize(count);
        return lower(value);
    }

    void update_chrome_rects()
    {
        panel_width = window_width;
        panel_height = std::max(160.f, window_height - header_height - footer_height);
        search_rect = {window_width - pad - 232, 28, window_width - pad, 60};
        const float credit_w = measure(body.Get(), L"Recompilation by ") + measure(body.Get(), L"Panos Karabelas") + 16;
        credit_rect = {search_rect.left - 24 - credit_w, 32, search_rect.left - 24, 56};

        const float top = window_height - 86, bottom = window_height - 30;
        // The footer keeps the two columns above it: settings on the left, picture on the right.
        const float cy = (top + bottom) / 2;
        disc_card = {pad, top, list_right() - 18, bottom};
        launch_rect = {list_right() + 44, top, window_width - pad, bottom};
        browse_rect = {disc_card.right - 92, cy - 17, disc_card.right, cy + 17};
        log_toggle_rect = {browse_rect.left - 8 - 92, cy - 17, browse_rect.left - 8, cy + 17};
        comparisons_rect = {log_toggle_rect.left - 8 - 112, cy - 17, log_toggle_rect.left - 8, cy + 17};
    }

    void layout()
    {
        headers.clear();
        order.clear();
        chips.clear();
        const auto filter = query();
        std::vector<int> sorted(fields.size());
        std::iota(sorted.begin(), sorted.end(), 0);
        std::stable_sort(sorted.begin(), sorted.end(),
                         [&](int a, int b)
                         {
                             return fields[a].rank < fields[b].rank;
                         });
        for (auto& f : fields)
            f.shown = false;
        searching = !filter.empty();
        const float left = list_left, full = list_right() - list_left;
        const int cols = 1;
        const float col_w = full / float(cols);
        const float heading_height = searching ? 44.f : 78.f;
        float y = 6;
        for (int s = 0; s < maintenance_section; ++s)
        {
            std::vector<int> rows, grid;
            for (int i : sorted)
            {
                const auto& f = fields[i];
                if (f.preparation || f.category != s || f.kind == Kind::disc ||
                    !visible_setting(fields, f, !filter.empty()) || !matches(f, filter))
                    continue;
                (f.kind == Kind::binding ? grid : rows).push_back(i);
            }
            section_top[s] = -1;
            if (rows.empty() && grid.empty())
                continue;
            section_top[s] = searching ? y : 0;
            if (!searching && s != current_section)
                continue;
            headers.push_back({s, y});
            y += heading_height;
            if (!rows.empty())
            {
                float row_y = y, row_height = 0;
                int column = 0, last_span = 0;
                std::vector<int> row_items;
                auto finish = [&]()
                {
                    if (row_items.empty())
                        return;
                    if (column < cols && last_span >= 2)
                    {
                        auto& last = fields[row_items.back()];
                        last.rect.right = left + full;
                        row_height = 0;
                        for (int idx : row_items)
                        {
                            const float h = fitted_height(fields[idx]);
                            fields[idx].rect.bottom = row_y + h;
                            row_height = std::max(row_height, h);
                        }
                    }
                    for (int idx : row_items)
                        fields[idx].rect.bottom = row_y + row_height;
                    row_y += row_height;
                    row_height = 0;
                    column = 0;
                    last_span = 0;
                    row_items.clear();
                };
                for (int i : rows)
                {
                    auto& f = fields[i];
                    f.shown = true;
                    order.push_back(i);
                    if (f.kind == Kind::choice)
                        measure_choice(f);
                    const float base_min = f.dropdown ? 140.f : f.kind == Kind::choice ? 180.f : 160.f;
                    const float min_text = std::max(measure(label.Get(), f.label) + (f.restart || f.next_start ? 20.f : 0.f), base_min);
                    auto room = [&](float width)
                    {
                        f.rect = {0, 0, width, 64};
                        return text_right(f) - 18;
                    };
                    f.stacked = false;
                    int span = cols;
                    if (!f.wide)
                    {
                        for (int sp = 1; sp <= cols; ++sp)
                        {
                            if (room(col_w * float(sp)) >= min_text)
                            {
                                span = sp;
                                break;
                            }
                        }
                    }
                    f.stacked = (span == cols) && f.kind == Kind::choice && room(full) < min_text;
                    if (column > 0 && column + span > cols)
                        finish();
                    const float x = left + float(column) * col_w;
                    const float right = (column + span >= cols) ? (left + full) : (x + float(span) * col_w);
                    f.rect = {x, row_y, right, row_y + 64};
                    const float height = fitted_height(f);
                    f.rect.bottom = row_y + height;
                    row_height = std::max(row_height, height);
                    row_items.push_back(i);
                    last_span = span;
                    column += span;
                    if (column >= cols)
                        finish();
                }
                finish();
                y = row_y + 14;
            }
            if (!grid.empty())
            {
                bindings_top = y;
                y += 38;
                const int chip_cols = std::clamp(int((full - 28 + 8) / 185.f), 2, 8);
                const float top = y, chip_width = (full - 28 - float(chip_cols - 1) * 8) / float(chip_cols);
                for (size_t n = 0; n < grid.size(); ++n)
                {
                    auto& f = fields[grid[n]];
                    f.shown = true;
                    chips.push_back(grid[n]);
                    const float x = left + 14 + float(n % size_t(chip_cols)) * (chip_width + 8);
                    const float cy = top + 14 + float(n / size_t(chip_cols)) * 44;
                    f.rect = {x, cy, x + chip_width, cy + 36};
                }
                y = top + 14 + float((grid.size() + size_t(chip_cols) - 1) / size_t(chip_cols)) * 44 - 8 + 14;
                y += 14;
            }
            y += 18;
        }
        clear_shown = filter.empty() ||
                      lower(L"maintenance clear assets clean publishing package player data delete")
                              .find(filter) != std::wstring::npos;
        section_top[maintenance_section] = -1;
        if (clear_shown)
        {
            section_top[maintenance_section] = searching ? y : 0;
            clear_shown = searching || current_section == maintenance_section;
        }
        if (clear_shown)
        {
            headers.push_back({maintenance_section, y});
            y += heading_height;
            clear_row = {left, y, left + full, y + 76};
            y += 76 + 14;
        }
        content_height = y + 12;
        scroll_target = std::clamp(scroll_target, 0.f, max_scroll());
        scroll = std::clamp(scroll, 0.f, max_scroll());
        if (hover >= 0 && !fields[hover].shown)
            hover = -1;
        if (focus >= 0 && !fields[focus].shown)
            focus = -1;
        edit_offset = INT_MIN;
        position_edits();
        animate();
    }

    void position_edits()
    {
        const int offset = px(scroll);
        if (offset == edit_offset)
            return;
        edit_offset = offset;
        for (auto& f : fields)
        {
            if (!f.control)
                continue;
            if (!f.shown || comparison_open || activity_open)
            {
                ShowWindow(f.control, SW_HIDE);
                continue;
            }
            auto box = control_rect(f);
            int top = px((box.top + box.bottom) / 2) - offset - edit_height / 2;
            SetWindowPos(f.control, nullptr, px(box.left + 12), top, px(box.right - box.left - 24),
                         edit_height, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
    }

    void scroll_to(float y)
    {
        scroll_target = std::clamp(y, 0.f, max_scroll());
        animate();
    }

    void ensure_visible(const Field& f)
    {
        if (f.rect.top - 56 < scroll_target)
            scroll_to(f.rect.top - 56);
        else if (f.rect.bottom + 16 > scroll_target + panel_height)
            scroll_to(f.rect.bottom + 16 - panel_height);
    }

    // Painting: main window

    void paint_main()
    {
        if (!begin(main_canvas, window))
            return;
        rt->Clear(D2D1::ColorF(background));

        draw_hero(main_canvas, 0);
        draw_brand();
        draw_credit();
        draw_header();
        draw_disc();
        draw_launch();
        end(main_canvas);
    }

    void draw_brand()
    {
        const std::wstring name = std::wstring(cfg.wordmark) + L" " + cfg.subtitle;
        text(wordmark.Get(), name, {pad, 24, credit_rect.left - 60, 64}, ink);
        const float w = measure(wordmark.Get(), name);
        for (int i = 0; i < 3; ++i)
        {
            const float x = pad + w + 12 + i * 9.f;
            polygon({{x + 7.f, 34}, {x + 11.f, 34}, {x + 4.f, 55}, {x, 55}}, solid(accent, 1 - i * .28f));
        }
    }

    bool has_comparisons() const
    {
        return !comparisons.empty() || !active_action.empty();
    }

    void draw_footer_button(D2D1_RECT_F r, const wchar_t* caption_text, bool hot, bool on, bool enabled = true)
    {
        fill_round(r, 17, hot && enabled ? selected_fill : field_fill, enabled ? 1 : .5f);
        text(button_text.Get(), caption_text, r, !enabled ? faint : hot || on ? accent : soft_ink, 1, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    void draw_disc()
    {
        const float cy = (disc_card.top + disc_card.bottom) / 2, x = disc_card.left + 18;
        const float end = (has_comparisons() ? comparisons_rect.left : log_toggle_rect.left) - 16;
        UINT32 dot = disc_ok ? accent : warn, detail_color = disc_ok ? muted : warn;
        std::wstring detail = disc_ok ? L"Ready to play" : L"Choose your game disc";
        if (tone != Tone::idle)
        {
            detail = status;
            dot = tone == Tone::saved ? good : tone == Tone::error ? danger : accent;
            detail_color = tone == Tone::error ? danger : soft_ink;
        }
        // While something runs, its newest line of output is the most useful status.
        if (process && tone != Tone::error && (!log_partial.empty() || !log_lines.empty()))
            detail = log_partial.empty() ? log_lines.back() : log_partial;
        const float pulse = process ? .4f + .6f * (.5f + .5f * std::sin(float(GetTickCount64() % 1600) / 1600 * 6.2832f)) : 1;
        circle(disc_card.left + 4, cy - 10, 3.5f, dot, pulse);
        text(label.Get(), disc_name, {x, cy - 21, end, cy + 1}, ink);
        text(body.Get(), detail, {x, cy + 1, end, cy + 21}, detail_color);
        if (has_comparisons())
            draw_footer_button(comparisons_rect, L"Comparisons", main_hover == hit_comparisons, comparison_open);
        draw_footer_button(log_toggle_rect, activity_open ? L"Close log" : L"Log", main_hover == hit_log_toggle, activity_open);
        draw_footer_button(browse_rect, disc_ok ? L"Change" : L"Choose", main_hover == hit_browse, !disc_ok, !process);
    }

    void draw_credit()
    {
        const bool hot = main_hover == hit_credit;
        const std::wstring lead = L"Recompilation by ", name = L"Panos Karabelas";
        const float lw = measure(body.Get(), lead), nw = measure(body.Get(), name);
        const float x = credit_rect.left;
        text(body.Get(), lead, {x, credit_rect.top, x + lw + 1, credit_rect.bottom}, soft_ink, .8f);
        text(body.Get(), name, {x + lw, credit_rect.top, x + lw + nw + 1, credit_rect.bottom},
             hot ? accent : soft_ink);
        icon(L"\xE8A7", {x + lw + nw + 3, credit_rect.top, x + lw + nw + 16, credit_rect.bottom},
             10, hot ? accent : soft_ink);
    }

    void draw_launch()
    {
        const auto& r = launch_rect;
        if (!process)
        {
            const bool hot = main_hover == hit_launch;
            glow({(r.left + r.right) / 2, (r.top + r.bottom) / 2}, (r.right - r.left) * .62f, 58, accent, hot ? .34f : .2f);
            fill_round(r, 28, accent_gradient(r).Get());
            if (hot)
                fill_round(r, 28, 0xFFFFFF, .18f);
            auto caption_rect = r;
            if (pad_confirm && !activity_open && !comparison_open && !(focus_visible && focus >= 0 && GetFocus() == panel))
            {
                const float cx = (r.left + r.right - measure(launch_text.Get(), L"Play")) / 2 - 5;
                circle(cx, (r.top + r.bottom) / 2, 11, on_accent);
                text(launch_text.Get(), std::wstring(1, pad_confirm), {cx - 11, r.top, cx + 11, r.bottom},
                     accent, 1, DWRITE_TEXT_ALIGNMENT_CENTER);
                caption_rect.left += 32;
            }
            text(launch_text.Get(), L"Play", caption_rect, on_accent, 1, DWRITE_TEXT_ALIGNMENT_CENTER);
            return;
        }
        fill_round(r, 28, surface_hover);
        const float t = float(GetTickCount64() % 1800) / 1800;
        const float band = r.left + (r.right - r.left + 240) * t - 120;
        auto sweep = linear({band - 120, 0}, {band + 120, 0},
                            {{0, D2D1::ColorF(accent, 0)},
                             {.5f, D2D1::ColorF(accent, .16f)},
                             {1, D2D1::ColorF(accent_deep, 0)}});
        fill_round(r, 28, sweep.Get());
        if (!active_action.empty())
        {
            const D2D1_RECT_F track{r.left + 26, r.bottom - 17, r.right - 26, r.bottom - 13};
            fill_round(track, 3, border);
            if (progress_total)
            {
                auto filled = track;
                filled.right = filled.left + (track.right - track.left) * std::min(1.f, float(progress_done) / float(progress_total));
                fill_round(filled, 3, accent);
            }
            const auto message = progress_total ? std::to_wstring(progress_done) + L" / " + std::to_wstring(progress_total) + L" images" : L"Reading game textures";
            text(button_text.Get(), message, {r.left + 26, r.top + 8, r.right - 20, r.bottom - 20}, soft_ink);
            return;
        }
        const std::wstring state = clearing       ? L"Clearing"
                                   : preparing    ? L"Preparing"
                                   : game_visible ? L"Playing"
                                                  : L"Starting";
        const auto line = state + L"   " + clock_text(GetTickCount64() - started);
        text(launch_text.Get(), line, r, soft_ink, 1, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    void draw_header()
    {
        const int active = (activity_open || comparison_open) ? -1 : active_section();
        for (int s = 0; s < nav_count; ++s)
        {
            const bool hidden = section_top[s] < 0;
            UINT32 color = s == active ? ink : main_hover == s ? soft_ink : muted;
            text(nav.Get(), cfg.sections[s].name,
                 {nav_text_x[s], 88, nav_text_x[s] + nav_text_w[s] + 4, 114}, color,
                 hidden ? .35f : 1);
        }
        if (active >= 0 && nav_w > 0)
        {
            D2D1_RECT_F bar{nav_x, 118, nav_x + nav_w, 120};
            glow({nav_x + nav_w / 2, 119}, nav_w * .75f, 9, accent, .35f);
            fill_round(bar, 1, accent);
        }
        const bool hot = search_focus || main_hover == hit_search;
        fill_round(search_rect, 16, field_fill);
        if (hot)
            stroke_round(search_rect, 16, search_focus ? accent : border_hover, search_focus ? .7f : 1);
        icon(L"\xE721",
             {search_rect.left + 8, search_rect.top, search_rect.left + 32, search_rect.bottom}, 13,
             search_focus ? accent : muted);
        if (!search_focus && GetWindowTextLengthW(search) == 0)
            text(caption.Get(), L"Ctrl+F",
                 {search_rect.right - 52, search_rect.top, search_rect.right - 10,
                  search_rect.bottom},
                 faint, 1, DWRITE_TEXT_ALIGNMENT_TRAILING);
    }

    // The full description of the setting in use, over the lower part of the picture.
    void draw_info()
    {
        const float left = list_right() + 44, right = panel_width - pad;
        const int info = hover >= 0 ? hover : edit_focus >= 0 ? edit_focus : focus_visible ? focus : -1;
        std::wstring name, help, note;
        UINT32 note_color = accent;
        if (info >= 0)
        {
            const auto& f = fields[info];
            name = f.label;
            help = wide(strip_timing(f.help));
            if (!f.disclosure && (f.restart || f.live || f.next_start))
            {
                note = f.restart ? L"Restart required" : f.live ? L"Applies live" : L"Applies on next start";
                note_color = f.live && !f.restart ? accent : warn;
            }
            if (f.kind == Kind::binding)
            {
                const std::wstring bound = cfg.binding_text ? cfg.binding_text(f) : wide(f.value);
                const std::wstring hint = cfg.binding_hint;
                if (cfg.binding_command)
                    help = f.value == "none" ? L"Not bound. Click to assign in " + hint + L"." : L"Bound to " + bound + L". Click to reassign or right-click to clear.";
                else
                    help = (f.value == "none" ? L"Not bound. Configure in " : L"Bound to " + bound + L". Reassign or clear in ") + hint + L".";
            }
        }
        else if (clear_hover)
        {
            name = L"Clear assets and player data";
            help = cfg.cleanup_detail;
        }
        else if (!searching)
            help = cfg.sections[current_section].note;
        const float height = wrapped_height(body_wrap.Get(), help, right - left);
        float y = panel_height - 14 - height;
        text(body_wrap.Get(), help, {left, y, right, panel_height}, soft_ink);
        if (name.empty())
            return;
        y -= 27;
        text(label.Get(), name, {left, y, right, y + 22}, ink);
        if (!note.empty())
            text(caption.Get(), note, {left, y - 20, right, y - 2}, note_color);
    }

    // The picture spans the whole window. The header and footer belong to the main window and the settings to its child,
    // so both draw it in window coordinates and it meets without a seam.
    void draw_hero(Canvas& canvas, float offset)
    {
        rt->SetTransform(D2D1::Matrix3x2F::Translation(0, -offset));
        const D2D1_RECT_F area{0, 0, window_width, window_height};
        auto shade = [&](D2D1_POINT_2F from, D2D1_POINT_2F to, std::initializer_list<D2D1_GRADIENT_STOP> stops)
        {
            rt->FillRectangle(area, linear(from, to, stops).Get());
        };
        if (auto* hero = canvas.hero.Get())
        {
            const auto size = hero->GetSize();
            const float factor = std::max(window_width / size.width, window_height / size.height);
            const float w = window_width / factor, h = window_height / factor;
            const float sx = (size.width - w) * .7f, sy = (size.height - h) * .6f;
            rt->DrawBitmap(hero, area, .85f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, D2D1::RectF(sx, sy, sx + w, sy + h));
        }
        else if (cover)
        {
            const auto& source = cfg.cover_source;
            const float h = panel_height * .82f, w = h * (source.right - source.left) / (source.bottom - source.top);
            draw_cover(source, {window_width - pad - w, header_height + 10, window_width - pad, header_height + 10 + h}, 14, .55f);
        }
        shade({0, 0}, {window_width, 0}, {{0, D2D1::ColorF(background, .86f)}, {.36f, D2D1::ColorF(background, .83f)}, {.52f, D2D1::ColorF(background, .62f)}, {.72f, D2D1::ColorF(background, .18f)}, {1, D2D1::ColorF(background, .05f)}});
        shade({0, 0}, {0, header_height + 60}, {{0, D2D1::ColorF(background, .72f)}, {1, D2D1::ColorF(background, 0)}});
        shade({0, window_height * .5f}, {0, window_height}, {{0, D2D1::ColorF(background, 0)}, {.6f, D2D1::ColorF(background, .72f)}, {1, D2D1::ColorF(background, .9f)}});
        if (activity_open || comparison_open)
            fill(area, background, .7f);
        rt->SetTransform(D2D1::Matrix3x2F::Identity());
    }

    D2D1_RECT_F activity_overlay_button(int i) const
    {
        const float w = 136, h = 32;
        const float right = panel_width - pad - float(i) * (w + 10);
        return {right - w, 18, right, 18 + h};
    }

    void draw_activity_overlay()
    {
        rt->SetTransform(D2D1::Matrix3x2F::Identity());
        icon(L"\xE9D9", {pad - 2, 18, pad + 22, 50}, 16, accent);
        text(heading.Get(), L"Activity log", {pad + 30, 18, 420, 50}, ink);
        const auto close_btn = activity_overlay_button(0);
        fill_round(close_btn, 8, surface_hover);
        stroke_round(close_btn, 8, border);
        text(button_text.Get(), L"Back to settings", close_btn, ink, 1, DWRITE_TEXT_ALIGNMENT_CENTER);
        const bool empty = log_lines.empty() && log_partial.empty();
        if (!empty)
        {
            const auto copy_btn = activity_overlay_button(1);
            fill_round(copy_btn, 8, surface_hover);
            stroke_round(copy_btn, 8, border);
            text(button_text.Get(), L"Copy log", copy_btn, accent, 1, DWRITE_TEXT_ALIGNMENT_CENTER);
        }
        D2D1_RECT_F box{pad, 62, panel_width - pad, panel_height - 16};
        fill_round(box, 12, surface);
        stroke_round(box, 12, border);
        D2D1_RECT_F area = inset(box, 18, 14);
        if (empty)
        {
            icon(L"\xE9D9", {area.left, area.top + 80, area.right, area.top + 112}, 26, faint);
            text(body_wrap.Get(),
                 L"Launch output and the one-time asset preparation progress will appear here.",
                 {area.left + 40, area.top + 124, area.right - 40, area.bottom}, faint, 1,
                 DWRITE_TEXT_ALIGNMENT_CENTER);
            return;
        }
        constexpr float line_height = 18;
        const size_t capacity = std::max<size_t>(1, size_t((area.bottom - area.top) / line_height));
        std::vector<const std::wstring*> visible;
        if (!log_partial.empty())
            visible.push_back(&log_partial);
        for (auto it = log_lines.rbegin(); it != log_lines.rend() && visible.size() < capacity;
             ++it)
            visible.push_back(&*it);
        std::reverse(visible.begin(), visible.end());
        float y = area.top;
        for (size_t i = 0; i < visible.size(); ++i, y += line_height)
        {
            const auto& line = *visible[i];
            const auto low = lower(line);
            UINT32 color = i + 1 == visible.size() ? ink : 0x9AA4B6;
            if (low.find(L"one-time") != std::wstring::npos)
                color = accent;
            else if (low.find(L"error") != std::wstring::npos ||
                     low.find(L"fail") != std::wstring::npos)
                color = danger;
            text(mono.Get(), line, {area.left, y, area.right, y + line_height}, color);
        }
    }

    // Painting: settings panel

    void paint_panel()
    {
        if (!begin(panel_canvas, panel))
            return;
        rt->Clear(D2D1::ColorF(background));
        draw_hero(panel_canvas, px(header_height) / scale);
        if (comparison_open)
        {
            draw_comparison();
            end(panel_canvas);
            return;
        }
        if (activity_open)
        {
            draw_activity_overlay();
            end(panel_canvas);
            return;
        }
        draw_info();
        // Rows fade out at the edges they scroll under, and a new page fades in, without covering the picture.
        const float edge = 18 / panel_height;
        auto mask = linear({0, 0}, {0, panel_height},
                           {{0, D2D1::ColorF(0, scroll > 1 ? 0.f : 1.f)}, {edge, D2D1::ColorF(0, 1.f)}, {1 - edge, D2D1::ColorF(0, 1.f)},
                            {1, D2D1::ColorF(0, scroll < max_scroll() - 1 ? 0.f : 1.f)}});
        ComPtr<ID2D1Layer> layer;
        rt->CreateLayer(&layer);
        rt->PushLayer(D2D1::LayerParameters(D2D1::RectF(0, 0, panel_width, panel_height), nullptr, D2D1_ANTIALIAS_MODE_ALIASED,
                                            D2D1::Matrix3x2F::Identity(), section_fade, mask.Get()), layer.Get());
        const float offset = float(px(scroll)) / scale;
        rt->SetTransform(D2D1::Matrix3x2F::Translation(0, -offset));
        auto visible = [&](const D2D1_RECT_F& r)
        {
            return r.bottom >= offset && r.top <= offset + panel_height;
        };
        for (const auto& h : headers)
        {
            text(searching ? heading.Get() : title.Get(), cfg.sections[h.section].name,
                 {pad - (searching ? 0 : 2), h.y, list_right(), h.y + (searching ? 36 : 60)}, searching ? accent : ink);
        }
        for (int i : order)
            if (visible(fields[i].rect))
                draw_row(i);
        if (bindings_top >= 0 && !chips.empty())
        {
            int bound = 0;
            for (int i : chips)
                bound += fields[i].value != "none";
            text(label.Get(), L"Learned controls",
                 {pad, bindings_top + 6, list_right(), bindings_top + 30}, soft_ink);
            text(body.Get(),
                 std::to_wstring(bound) + L" of " + std::to_wstring(chips.size()) +
                     (cfg.binding_command
                          ? L" bound  \u00B7  click to bind, right-click to clear"
                          : std::wstring(L" bound  \u00B7  configure in ") + cfg.binding_hint),
                 {pad + 140, bindings_top + 6, list_right() - 18, bindings_top + 30}, faint, 1,
                 DWRITE_TEXT_ALIGNMENT_TRAILING);
            for (int i : chips)
                if (visible(fields[i].rect))
                    draw_chip(i);
        }
        if (clear_shown && visible(clear_row))
            draw_clear();
        if (headers.empty())
        {
            text(label.Get(), L"No settings match your search", {pad, 20, list_right(), 44}, muted);
        }
        rt->SetTransform(D2D1::Matrix3x2F::Identity());
        rt->PopLayer();
        if (max_scroll() > 0)
        {
            const auto thumb = scrollbar_thumb();
            fill_round(thumb, 3, soft_ink,
                       dragging_scrollbar ? .45f
                       : scrollbar_hover  ? .3f
                                          : .14f);
        }
        if (!IsWindowEnabled(panel))
            fill({0, 0, panel_width, panel_height}, background, .55f);
        end(panel_canvas);
    }

    D2D1_RECT_F comparison_button(int i) const
    {
        const float step = (panel_width - 64 + 12) / 5;
        return {32 + i * step, panel_height - 70, 32 + (i + 1) * step - 12, panel_height - 26};
    }

    D2D1_RECT_F preparation_choice(int row, size_t choice, size_t count) const
    {
        float width = (panel_width - 260) / float(count);
        return {228 + width * choice, 86.f + row * 48, 228 + width * (choice + 1) - 8, 110.f + row * 48};
    }

    D2D1_RECT_F preparation_process(int i) const
    {
        return {32.f + i * 210, 184, 230.f + i * 210, 214};
    }

    void refresh_comparisons()
    {
        if (!cfg.preparation_catalog) return;
        auto selected = comparisons.empty() ? std::filesystem::path{} : comparisons[comparison_index].before;
        comparisons.clear();
        comparison_index = 0;
        for (const auto& pair : cfg.preparation_catalog(fields))
        {
            if (pair.first == selected) comparison_index = comparisons.size();
            comparisons.push_back({pair.first, pair.second});
        }
        loaded_comparison = SIZE_MAX;
        repaint();
    }

    void draw_comparison()
    {
        rt->SetTransform(D2D1::Matrix3x2F::Identity());
        const float half = (panel_width - 88) / 2, right = 56 + half;
        const float image_bottom = panel_height - 150;
        text(heading.Get(), L"AI texture workshop", {32, 16, 600, 52}, ink);
        text(body.Get(), L"Choose settings, then process the selected image or the full collection.", {32, 54, panel_width - 32, 82}, muted);
        int option_row = 0;
        for (const auto& f : fields)
        {
            if (!f.preparation) continue;
            const float y = 86.f + option_row * 48;
            text(label.Get(), f.label, {32, y, 215, y + 22}, soft_ink);
            text(body.Get(), wide(strip_timing(f.help)), {32, y + 24, panel_width - 32, y + 46}, muted);
            for (size_t c = 0; c < f.choices.size(); ++c)
            {
                const auto box = preparation_choice(option_row, c, f.choices.size());
                fill_round(box, 6, f.value == f.choices[c] ? selected_fill : surface);
                text(button_text.Get(), cfg.segment_label(f, f.choices[c]), inset(box, 8, 2), process ? faint : f.value == f.choices[c] ? accent : ink);
            }
            ++option_row;
        }
        for (int i = 0; i < 2; ++i)
        {
            auto box = preparation_process(i);
            fill_round(box, 6, surface_hover);
            text(button_text.Get(), i ? L"Process this image" : L"Process all", inset(box, 12, 4), process || (i && comparisons.empty()) ? faint : accent);
        }
        text(label.Get(), L"Original", {32, 218, 32 + half, 246}, soft_ink);
        text(label.Get(), L"AI upscaled", {right, 218, panel_width - 32, 246}, accent);
        if (!comparisons.empty())
        {
            if (loaded_comparison != comparison_index || comparison_target != rt)
            {
                comparison_before.Reset(); comparison_after.Reset();
                auto load = [&](const std::filesystem::path& path, ComPtr<ID2D1Bitmap>& bitmap)
                {
                    ComPtr<IWICBitmapDecoder> decoder;
                    ComPtr<IWICBitmapFrameDecode> frame;
                    ComPtr<IWICFormatConverter> pixels;
                    if (SUCCEEDED(imaging->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder)) &&
                        SUCCEEDED(decoder->GetFrame(0, &frame)) && SUCCEEDED(imaging->CreateFormatConverter(&pixels)) &&
                        SUCCEEDED(pixels->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
                        rt->CreateBitmapFromWicBitmap(pixels.Get(), nullptr, &bitmap);
                };
                load(comparisons[comparison_index].before, comparison_before);
                load(comparisons[comparison_index].after, comparison_after);
                loaded_comparison = comparison_index;
                comparison_target = rt;
            }
            auto picture = [&](ID2D1Bitmap* bitmap, float x)
            {
                D2D1_RECT_F box{x, 250, x + half, image_bottom};
                fill_round(box, 8, surface);
                if (!bitmap) { text(body.Get(), L"Not processed with these settings", inset(box, 20, 100), muted); return; }
                auto size = bitmap->GetSize();
                float height = image_bottom - 250;
                float factor = std::min(half / size.width, height / size.height);
                float w = size.width * factor, h = size.height * factor;
                rt->DrawBitmap(bitmap, {x + (half - w) / 2, 250 + (height - h) / 2, x + (half + w) / 2, 250 + (height + h) / 2}, 1, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
                text(body.Get(), std::to_wstring(int(size.width)) + L" x " + std::to_wstring(int(size.height)), {x, image_bottom + 8, x + half, image_bottom + 34}, muted);
            };
            picture(comparison_before.Get(), 32); picture(comparison_after.Get(), right);
            text(body.Get(), L"Image " + std::to_wstring(comparison_index + 1) + L" of " + std::to_wstring(comparisons.size()) + (follow_comparisons ? L"  /  Following latest" : L"  /  Browsing history"), {32, image_bottom + 38, panel_width - 32, image_bottom + 68}, soft_ink);
        }
        else
            text(body_wrap.Get(), L"Reading the source textures. Choose an image when the catalog is ready; AI processing starts only when you ask.", {70, 270, panel_width - 70, 350}, muted);
        const wchar_t* buttons[] = {L"Previous", L"Next", L"Latest", L"Settings", process ? L"Cancel" : L"Done"};
        for (int i = 0; i < 5; ++i)
        {
            const auto r = comparison_button(i);
            fill_round(r, 8, surface_hover);
            text(button_text.Get(), buttons[i], inset(r, 12, 10), i == 2 ? accent : ink);
        }
    }

    void comparison_command(int command)
    {
        if (command == 0 && comparison_index) { --comparison_index; follow_comparisons = false; }
        if (command == 1 && comparison_index + 1 < comparisons.size()) { ++comparison_index; follow_comparisons = false; }
        if (command == 2) { follow_comparisons = true; if (!comparisons.empty()) comparison_index = comparisons.size() - 1; }
        if (command == 3 || (command == 4 && !process)) comparison_open = false;
        else if (command == 4)
        {
            Field action;
            action.key = active_action;
            run_action(action);
        }
        update_edit_controls();
        repaint();
    }

    D2D1_RECT_F scrollbar_thumb() const
    {
        const float top = 8, height = panel_height - 16;
        const float length = std::max(40.f, height * panel_height / content_height);
        const float y = top + (height - length) * (max_scroll() > 0 ? scroll / max_scroll() : 0);
        return {panel_width - 10, y, panel_width - 4, y + length};
    }

    void draw_row(int index)
    {
        auto& f = fields[index];
        const auto& r = f.rect;
        const float alpha = dimmed(f) || !editable(f) ? .42f : 1;
        const float d = always_described(f) ? 1.f : f.hover;
        if (f.hover > .01f)
        {
            auto shade = linear({r.left, 0}, {r.right, 0}, {{0, D2D1::ColorF(0xFFFFFF, .10f * f.hover)}, {1, D2D1::ColorF(0xFFFFFF, .035f * f.hover)}});
            fill_round(inset(r, 0, 2), 13, shade.Get());
        }
        if (f.caution)
        {
            fill_round(inset(r, 0, 2), 13, warn, .09f);
            icon(L"\xE7BA", {r.left + 16, r.top, r.left + 50, r.bottom}, 22, warn);
        }
        if (focus_visible && focus == index && GetFocus() == panel)
            stroke_round(inset(r, 0, 2), 13, accent, .6f, 1.5f);
        const auto control = control_rect(f);
        const float cy = (r.top + r.bottom) / 2;
        if (f.disclosure)
        {
            const float top = cy - 11 - 10 * d;
            text(label.Get(), f.label, {text_left(f), top, r.right - 50, top + 22}, f.expanded ? accent : ink, alpha);
            if (d > .01f)
                text(body.Get(), f.summary, {text_left(f), top + 22, r.right - 50, top + 42}, muted, alpha * d);
            icon(f.expanded ? L"\xE70D" : L"\xE76C", {r.right - 38, cy - 12, r.right - 18, cy + 12}, 11, f.expanded || f.hover > .5f ? accent : faint, alpha);
            return;
        }
        const float tx = text_left(f);
        const float right = text_right(f);
        const float content = 22 + f.summary_height;
        const float open_top = (f.kind == Kind::text && !inline_text(f)) || f.stacked ? r.top + 12 : cy - content / 2;
        const float top = open_top + (cy - 11 - open_top) * (1 - d);
        const float lw =
            std::min(measure(label.Get(), f.label), right - tx - (f.restart || f.next_start ? 18 : 0));
        text(label.Get(), f.label, {tx, top, tx + lw + 2, top + 21}, f.caution ? warn : ink, alpha);
        if ((f.restart || f.next_start) && f.hover > .01f)
            icon(L"\xE72C", {tx + lw + 6, top + 1, tx + lw + 20, top + 21}, 10, warn, alpha * f.hover);
        if (d > .01f)
            text(body_wrap.Get(), cfg.summary(f), {tx, top + 22, right, top + content + 2}, f.caution ? soft_ink : muted, alpha * d);
        switch (f.kind)
        {
        case Kind::action:
            fill_round(control, 17, f.hover > .5f ? accent : selected_fill);
            text(button_text.Get(), f.opens_window ? f.action_label : process && active_action == f.key ? L"Cancel" : L"Prepare", inset(control, 12, 5), f.hover > .5f ? on_accent : accent, alpha, DWRITE_TEXT_ALIGNMENT_CENTER);
            break;
        case Kind::toggle:
            draw_toggle(f, control, alpha);
            break;
        case Kind::choice:
            if (f.dropdown)
            {
                text(segment_text.Get(), cfg.segment_label(f, f.value),
                     {control.left, control.top, control.right - 22, control.bottom}, f.hover > .5f ? ink : soft_ink, alpha,
                     DWRITE_TEXT_ALIGNMENT_TRAILING);
                icon(L"\xE70D", {control.right - 14, control.top, control.right, control.bottom}, 10, f.hover > .5f ? accent : faint, alpha);
            }
            else
                draw_segments(f, index, control, alpha);
            break;
        case Kind::slider:
            draw_slider(f, index, control, alpha);
            break;
        case Kind::text:
        {
            const bool focused = edit_focus == index;
            fill_round(control, 8, field_fill);
            stroke_round(control, 8,
                         focused         ? accent
                         : f.hover > .5f ? border_hover
                                         : border,
                         focused ? .7f : 1);
            break;
        }
        default:
            break;
        }
    }

    void draw_toggle(const Field& f, D2D1_RECT_F r, float alpha)
    {
        const float t = std::clamp(f.on, 0.f, 1.f);
        fill_round(r, 12, track_off, alpha);
        if (t > 0)
        {
            auto paint = accent_gradient(r, t * alpha);
            fill_round(r, 12, paint.Get());
        }
        const float x = r.left + 12 + t * 20, cy = (r.top + r.bottom) / 2;
        circle(x, cy + .5f, 9.5f, 0x000000, .25f * alpha);
        circle(x, cy, 9, t > .5f ? 0xFFFFFF : 0x9098A0, alpha);
    }

    void draw_segments(const Field& f, int index, D2D1_RECT_F r, float alpha)
    {
        fill_round(r, 10, field_fill, alpha);
        stroke_round(r, 10, border, alpha);
        const float x0 = r.left + 3;
        const int selected = choice_index(f);
        if (selected >= 0 && f.edges.size() > 1)
        {
            const float pos = std::clamp(f.on, 0.f, float(f.choices.size() - 1));
            const int a = int(std::floor(pos)), b = std::min(a + 1, int(f.choices.size()) - 1);
            const float k = pos - a;
            const float left = f.edges[a] + (f.edges[b] - f.edges[a]) * k;
            const float right = f.edges[a + 1] + (f.edges[b + 1] - f.edges[a + 1]) * k;
            D2D1_RECT_F pill{x0 + left, r.top + 3, x0 + right, r.bottom - 3};
            fill_round(pill, 7, selected_fill, alpha);
            D2D1_RECT_F mark{pill.left + 10, pill.bottom - 3, pill.right - 10, pill.bottom - 1.5f};
            fill_round(mark, .75f, accent_gradient(mark, alpha).Get());
        }
        for (size_t i = 0; i < f.choices.size(); ++i)
        {
            const bool on = int(i) == selected;
            const bool hot = hover == index && hover_part == int(i);
            text(segment_text.Get(), cfg.segment_label(f, f.choices[i]),
                 {x0 + f.edges[i], r.top, x0 + f.edges[i + 1], r.bottom},
                 on    ? ink
                 : hot ? soft_ink
                       : muted,
                 alpha, DWRITE_TEXT_ALIGNMENT_CENTER);
        }
    }

    D2D1_RECT_F slider_track(const Field& f) const
    {
        const auto c = control_rect(f);
        return {c.left + 72, c.top, c.right, c.bottom};
    }

    void draw_slider(const Field& f, int index, D2D1_RECT_F r, float alpha)
    {
        const auto track = slider_track(f);
        const float cy = (track.top + track.bottom) / 2;
        const float v = std::clamp(float(std::atof(f.value.c_str())), f.minimum, f.maximum);
        const float t = (v - f.minimum) / (f.maximum - f.minimum);
        const float x = track.left + 8 + t * (track.right - track.left - 16);
        fill_round({track.left + 8, cy - 2, track.right - 8, cy + 2}, 2, track_off, alpha);
        D2D1_RECT_F filled{track.left + 8, cy - 2, x, cy + 2};
        if (x > filled.left + 1)
            fill_round(filled, 2, accent_gradient(filled, alpha).Get());
        const bool hot = hover == index || dragging_slider == index;
        if (hot)
            circle(x, cy, 12, accent, .14f * alpha);
        circle(x, cy, 8, 0xFFFFFF, alpha);
        circle(x, cy, 3.5f, accent, alpha);
        text(segment_text.Get(), cfg.slider_text(f), {r.left, r.top, track.left - 4, r.bottom},
             soft_ink, alpha, DWRITE_TEXT_ALIGNMENT_TRAILING);
    }

    void draw_chip(int index)
    {
        const auto& f = fields[index];
        const bool bound = f.value != "none";
        const bool interactive = cfg.binding_command && !process;
        const float alpha = interactive || !process ? 1.f : .55f;
        fill_round(f.rect, 8, f.hover > .01f && interactive ? surface_hover : field_fill, alpha);
        stroke_round(f.rect, 8, f.hover > .5f && interactive ? accent : bound ? accent : border,
                     f.hover > .5f && interactive ? .75f : bound ? .45f : 1.f);
        if (bound)
        {
            const std::wstring label_tag = cfg.binding_text ? cfg.binding_text(f) : L"Bound";
            const float tag_w = std::min(measure(caption.Get(), label_tag) + 6, 78.f);
            text(body.Get(), f.label, {f.rect.left + 12, f.rect.top, f.rect.right - tag_w - 22, f.rect.bottom},
                 ink, alpha);
            text(caption.Get(), label_tag, {f.rect.right - tag_w - 22, f.rect.top, f.rect.right - 22, f.rect.bottom},
                 accent, alpha, DWRITE_TEXT_ALIGNMENT_TRAILING);
            circle(f.rect.right - 13, (f.rect.top + f.rect.bottom) / 2, 3.5f, good, alpha);
        }
        else
        {
            text(body.Get(), f.label, {f.rect.left + 12, f.rect.top, f.rect.right - 32, f.rect.bottom},
                 f.hover > .5f && interactive ? soft_ink : muted, alpha);
            text(body.Get(), L"\u2014",
                 {f.rect.right - 30, f.rect.top, f.rect.right - 10, f.rect.bottom}, faint, alpha,
                 DWRITE_TEXT_ALIGNMENT_TRAILING);
        }
    }

    void draw_clear()
    {
        const auto& r = clear_row;
        const float cy = (r.top + r.bottom) / 2;
        text(label.Get(), L"Prepare a clean package", {r.left + 18, cy - 22, r.right - 190, cy}, ink);
        text(body.Get(), cfg.cleanup_summary, {r.left + 18, cy + 2, r.right - 190, cy + 22}, muted);
        const auto button = clear_button();
        const bool busy = process != nullptr;
        fill_round(button, 9, danger, clear_hover && !busy ? .16f : .06f);
        stroke_round(button, 9, danger, busy ? .2f : .55f);
        const float w = measure(button_text.Get(), L"Clear assets") + 22;
        const float x = (button.left + button.right - w) / 2;
        icon(L"\xE74D", {x, button.top, x + 14, button.bottom}, 12, danger, busy ? .4f : 1);
        text(button_text.Get(), L"Clear assets", {x + 22, button.top, button.right, button.bottom},
             danger, busy ? .4f : 1);
    }

    // Interaction

    void changed(Field& f)
    {
        if (initializing)
            return;
        pending_fields.insert(f.section + "." + f.key);
        cleaned = false;
        status = L"Saving your changes\u2026";
        tone = Tone::saving;
        if (f.kind == Kind::disc)
            refresh_disc();
        SetTimer(window, 1, 500, nullptr);
        animate();
    }

    static bool matches_exclusive_key(const std::string& list, const std::string& key)
    {
        size_t pos = 0;
        while (pos < list.size())
        {
            const size_t comma = list.find(',', pos);
            const size_t len = (comma == std::string::npos) ? (list.size() - pos) : (comma - pos);
            if (len == key.size() && list.compare(pos, len, key) == 0)
                return true;
            if (comma == std::string::npos)
                break;
            pos = comma + 1;
        }
        return false;
    }

    void set_value(Field& f, const std::string& value)
    {
        if (!editable(f) || f.value == value)
            return;
        if (f.kind == Kind::slider)
        {
            f.value = value;
            changed(f);
            return;
        }
        std::vector<std::string> previous;
        if (cfg.refresh)
            for (const auto& item : fields)
                previous.push_back(item.value);
        const bool had_choice = f.kind == Kind::choice && choice_index(f) >= 0;
        f.value = value;
        if (f.kind == Kind::toggle && value == "true" && !f.exclusive_with.empty())
        {
            for (auto& other : fields)
            {
                if (&other != &f && other.section == f.section &&
                    matches_exclusive_key(f.exclusive_with, other.key) &&
                    other.kind == Kind::toggle && other.value == "true")
                {
                    other.value = "false";
                }
            }
        }
        if (f.kind == Kind::choice && !had_choice)
            f.on = target_on(f);
        if (cfg.refresh)
        {
            cfg.refresh(fields, &f);
            for (size_t i = 0; i < fields.size(); ++i)
                if (!fields[i].transient && fields[i].value != previous[i])
                    changed(fields[i]);
            layout();
        }
        else
            changed(f);
    }

    void open_dropdown(Field& f)
    {
        // Keep the menu anchored to the control even when the panel is scrolled.
        scroll_target = scroll;
        const auto box = control_rect(f);
        POINT origin{};
        ClientToScreen(panel, &origin);
        TPMPARAMS params{sizeof(TPMPARAMS), {origin.x + px(box.left), origin.y + px(box.top - scroll),
                                            origin.x + px(box.right), origin.y + px(box.bottom - scroll)}};
        HMENU menu = CreatePopupMenu();
        if (!menu)
            return;
        for (size_t i = 0; i < f.choices.size(); ++i)
        {
            auto label_text = cfg.segment_label(f, f.choices[i]);
            // Win32 interprets single ampersands as menu accelerators.
            for (size_t p = 0; (p = label_text.find(L'&', p)) != std::wstring::npos; p += 2)
                label_text.insert(p, 1, L'&');
            const UINT flags = f.value == f.choices[i] ? MF_CHECKED : MF_UNCHECKED;
            AppendMenuW(menu, MF_STRING | flags, i + 1, label_text.c_str());
        }
        const int selected = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_VERTICAL,
                                              params.rcExclude.left, params.rcExclude.bottom, window, &params);
        DestroyMenu(menu);
        if (selected > 0 && size_t(selected) <= f.choices.size())
            set_value(f, f.choices[size_t(selected - 1)]);
    }

    void step_choice(Field& f, int direction, bool wrap)
    {
        const int count = int(f.choices.size());
        int index = choice_index(f);
        if (index < 0)
            index = direction > 0 ? -1 : count;
        index += direction;
        index = wrap ? (index + count) % count : std::clamp(index, 0, count - 1);
        set_value(f, f.choices[size_t(index)]);
    }

    void set_slider(Field& f, float value)
    {
        value = std::clamp(std::round(value / f.step) * f.step, f.minimum, f.maximum);
        char buffer[32];
        if (f.whole)
            std::snprintf(buffer, sizeof(buffer), "%d", int(std::lround(value)));
        else
            std::snprintf(buffer, sizeof(buffer), "%.2f", value);
        set_value(f, buffer);
    }

    void slider_from_mouse(Field& f, float x)
    {
        const auto track = slider_track(f);
        const float t =
            std::clamp((x - track.left - 8) / (track.right - track.left - 16), 0.f, 1.f);
        set_slider(f, f.minimum + t * (f.maximum - f.minimum));
    }

    int hit_field(float x, float y, int& part)
    {
        part = -1;
        for (int i : order)
        {
            auto& f = fields[i];
            if (f.kind == Kind::notice || !inside(f.rect, x, y))
                continue;
            const auto c = control_rect(f);
            if (f.kind == Kind::choice && f.dropdown)
                part = inside(c, x, y) ? 0 : -1;
            else if (f.kind == Kind::choice)
            {
                for (size_t s = 0; s < f.choices.size(); ++s)
                    if (inside(
                            {c.left + 3 + f.edges[s], c.top, c.left + 3 + f.edges[s + 1], c.bottom},
                            x, y))
                        part = int(s);
            }
            else if (f.kind == Kind::slider && inside(inset(slider_track(f), 0, -8), x, y))
                part = 0;
            return i;
        }
        for (int i : chips)
            if (inside(fields[i].rect, x, y))
                return i;
        return -1;
    }

    void panel_mouse_move(int mx, int my)
    {
        if (comparison_open || activity_open)
            return;
        const float x = mx / scale, y = my / scale;
        if (dragging_scrollbar)
        {
            const float height = panel_height - 16;
            const auto thumb = scrollbar_thumb();
            const float range = height - (thumb.bottom - thumb.top);
            const float t = range > 0 ? std::clamp((y - drag_offset - 8) / range, 0.f, 1.f) : 0;
            scroll = scroll_target = t * max_scroll();
            animate();
            return;
        }
        if (dragging_slider >= 0)
        {
            slider_from_mouse(fields[dragging_slider], x);
            return;
        }
        const bool bar = max_scroll() > 0 && x >= panel_width - 16;
        int part = -1;
        const int hit = bar ? -1 : hit_field(x, y + scroll, part);
        const bool clear = !bar && clear_shown && inside(clear_button(), x, y + scroll);
        if (hit != hover || part != hover_part || clear != clear_hover || bar != scrollbar_hover)
        {
            hover = hit;
            hover_part = part;
            if (hit >= 0)
                focus_visible = false;
            clear_hover = clear;
            scrollbar_hover = bar;
            animate();
        }
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, panel, 0};
        TrackMouseEvent(&track);
    }

    void panel_mouse_down(int mx, int my)
    {
        if (comparison_open)
        {
            SetFocus(panel);
            float x = mx / scale, y = my / scale;
            if (!process)
            {
                int row = 0;
                for (auto& f : fields)
                {
                    if (!f.preparation) continue;
                    for (size_t c = 0; c < f.choices.size(); ++c)
                        if (inside(preparation_choice(row, c, f.choices.size()), x, y))
                        {
                            set_value(f, f.choices[c]);
                            refresh_comparisons();
                            return;
                        }
                    ++row;
                }
                if (inside(preparation_process(0), x, y)) { start_preparation("prepare_textures"); return; }
                if (!comparisons.empty() && inside(preparation_process(1), x, y))
                {
                    follow_comparisons = false;
                    start_preparation("prepare_one:" + comparisons[comparison_index].before.filename().string());
                    return;
                }
            }
            for (int i = 0; i < 5; ++i)
                if (inside(comparison_button(i), x, y)) comparison_command(i);
            return;
        }
        if (activity_open)
        {
            SetFocus(panel);
            const float x = mx / scale, y = my / scale;
            if (inside(activity_overlay_button(0), x, y))
            {
                activity_open = false;
                update_edit_controls();
                repaint();
                return;
            }
            if (!(log_lines.empty() && log_partial.empty()) && inside(activity_overlay_button(1), x, y))
            {
                copy_log();
                return;
            }
            return;
        }
        const float x = mx / scale, y = my / scale;
        focus_visible = false;
        if (max_scroll() > 0 && x >= panel_width - 16)
        {
            const auto thumb = scrollbar_thumb();
            if (y < thumb.top || y > thumb.bottom)
            {
                const float height = panel_height - 16, length = thumb.bottom - thumb.top;
                const float t = std::clamp((y - length / 2 - 8) / (height - length), 0.f, 1.f);
                scroll = scroll_target = t * max_scroll();
            }
            drag_offset = y - scrollbar_thumb().top;
            dragging_scrollbar = true;
            SetCapture(panel);
            animate();
            return;
        }
        if (clear_hover)
        {
            clear_assets();
            return;
        }
        int part = -1;
        const int hit = hit_field(x, y + scroll, part);
        if (hit < 0)
        {
            SetFocus(panel);
            return;
        }
        auto& f = fields[hit];
        if (!editable(f))
            return;
        focus = hit;
        if (f.kind == Kind::text)
        {
            SetFocus(f.control);
            SendMessageW(f.control, EM_SETSEL, WPARAM(-1), LPARAM(-1));
            return;
        }
        SetFocus(panel);
        if (f.kind == Kind::action)
            run_action(f);
        else if (f.kind == Kind::binding && cfg.binding_command && !process)
            run_binding(f);
        else if (f.kind == Kind::toggle)
            set_value(f, f.value == "true" ? "false" : "true");
        else if (f.kind == Kind::choice && part >= 0)
        {
            if (f.dropdown)
                open_dropdown(f);
            else
                set_value(f, f.choices[size_t(part)]);
        }
        else if (f.kind == Kind::slider && part == 0)
        {
            dragging_slider = hit;
            SetCapture(panel);
            slider_from_mouse(f, x);
        }
        animate();
    }

    void poll_gamepad()
    {
        if (process || cleaned || !cfg.gamepad)
            return;
        GUITHREADINFO info{sizeof(info)};
        const bool active = GetForegroundWindow() == window && IsWindowEnabled(window) && !IsIconic(window);
        const auto input = cfg.gamepad(active);
        if (input.confirm != pad_confirm)
        {
            pad_confirm = input.confirm;
            InvalidateRect(window, nullptr, FALSE);
        }
        const auto key = input.pressed;
        if (key == PadButton::none || !active || process || GetCapture() ||
            !GetGUIThreadInfo(0, &info) || (info.flags & GUI_INMENUMODE))
            return;
        if (activity_open || comparison_open)
        {
            if (key == PadButton::back) panel_key(VK_ESCAPE);
            return;
        }
        if (!focus_visible || GetFocus() != panel)
            focus = -1;
        hover = hover_part = -1;
        SetFocus(panel);
        if (key == PadButton::play || (key == PadButton::confirm && focus < 0))
        {
            if (disc_ok) launch();
            else browse();
        }
        else if (key == PadButton::back)
        {
            focus = -1;
            focus_visible = false;
            animate();
        }
        else if (key == PadButton::previous || key == PadButton::next)
        {
            const int step = key == PadButton::next ? 1 : -1;
            // The Maintenance page is reachable, but clearing player data still requires an explicit click.
            open_section((current_section + step + nav_count) % nav_count);
            panel_key(VK_DOWN, true);
        }
        else if (key == PadButton::up || key == PadButton::down)
            panel_key(key == PadButton::up ? VK_UP : VK_DOWN, true);
        else if (focus >= 0)
            panel_key(key == PadButton::left ? VK_LEFT : key == PadButton::right ? VK_RIGHT : VK_RETURN, true);
    }

    void panel_key(WPARAM key, bool gamepad = false)
    {
        if (comparison_open)
        {
            if (key == VK_LEFT) comparison_command(0);
            if (key == VK_RIGHT) comparison_command(1);
            if (key == VK_END) comparison_command(2);
            if (key == VK_ESCAPE) comparison_command(3);
            return;
        }
        if (activity_open)
        {
            if (key == VK_ESCAPE)
            {
                activity_open = false;
                update_edit_controls();
                repaint();
            }
            return;
        }
        if (key == VK_PRIOR || key == VK_NEXT)
        {
            scroll_to(scroll_target + (key == VK_NEXT ? 1 : -1) * (panel_height - 60));
            return;
        }
        if (key == VK_HOME || key == VK_END)
        {
            scroll_to(key == VK_END ? max_scroll() : 0);
            return;
        }
        std::vector<int> stops;
        for (int i : order)
            if (fields[i].kind != Kind::notice && (!gamepad ||
                (fields[i].kind != Kind::text && editable(fields[i]) && !dimmed(fields[i]))))
                stops.push_back(i);
        if (stops.empty())
            return;
        int position = int(std::find(stops.begin(), stops.end(), focus) - stops.begin());
        if (key == VK_DOWN || key == VK_UP)
        {
            if (position >= int(stops.size()))
                position = key == VK_DOWN ? 0 : int(stops.size()) - 1;
            else
                position =
                    std::clamp(position + (key == VK_DOWN ? 1 : -1), 0, int(stops.size()) - 1);
            focus = stops[size_t(position)];
            focus_visible = true;
            ensure_visible(fields[focus]);
            animate();
            return;
        }
        if (position >= int(stops.size()))
            return;
        auto& f = fields[focus];
        if (!editable(f))
            return;
        focus_visible = true;
        const int direction = key == VK_RIGHT ? 1 : key == VK_LEFT ? -1 : 0;
        if (direction)
        {
            if (f.disclosure && f.expanded != (direction > 0))
                run_action(f);
            else if (f.kind == Kind::toggle)
                set_value(f, direction > 0 ? "true" : "false");
            else if (f.kind == Kind::choice)
                step_choice(f, direction, false);
            else if (f.kind == Kind::slider)
                set_slider(f, float(std::atof(f.value.c_str())) + direction * f.step);
        }
        else if (key == VK_SPACE || key == VK_RETURN)
        {
            if (f.kind == Kind::action)
                run_action(f);
            else if (f.kind == Kind::toggle)
                set_value(f, f.value == "true" ? "false" : "true");
            else if (f.kind == Kind::choice && f.dropdown && !gamepad)
                open_dropdown(f);
            else if (f.kind == Kind::choice)
                step_choice(f, 1, true);
            else if (f.kind == Kind::text)
                SetFocus(f.control);
        }
        animate();
    }

    void main_mouse_move(int mx, int my)
    {
        const float x = mx / scale, y = my / scale;
        int hit = -1;
        for (int s = 0; s < nav_count; ++s)
            if (inside({nav_text_x[s] - nav_gap / 2, 82, nav_text_x[s] + nav_text_w[s] + nav_gap / 2, header_height}, x, y))
                hit = s;
        if (inside(browse_rect, x, y))
            hit = hit_browse;
        else if (has_comparisons() && inside(comparisons_rect, x, y))
            hit = hit_comparisons;
        else if (inside(log_toggle_rect, x, y))
            hit = hit_log_toggle;
        else if (inside(launch_rect, x, y))
            hit = hit_launch;
        else if (inside(credit_rect, x, y))
            hit = hit_credit;
        else if (inside(search_rect, x, y))
            hit = hit_search;
        if (hit != main_hover)
        {
            main_hover = hit;
            InvalidateRect(window, nullptr, FALSE);
        }
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, window, 0};
        TrackMouseEvent(&track);
    }

    void main_mouse_down()
    {
        if (main_hover == hit_comparisons)
        {
            activity_open = false;
            comparison_open = true;
            update_edit_controls();
            SetFocus(panel);
            repaint();
            return;
        }
        if (main_hover == hit_log_toggle)
        {
            comparison_open = false;
            activity_open = !activity_open;
            update_edit_controls();
            SetFocus(panel);
            repaint();
            return;
        }
        if (main_hover >= 0 && main_hover < nav_count)
        {
            if (activity_open || comparison_open)
            {
                activity_open = false;
                comparison_open = false;
                update_edit_controls();
            }
            open_section(main_hover);
        }
        else if (main_hover == hit_browse && !process)
            browse();
        else if (main_hover == hit_launch && !process)
            launch();
        else if (main_hover == hit_credit)
            ShellExecuteW(window, L"open", L"https://panoskarabelas.com/ports/", nullptr, nullptr,
                          SW_SHOWNORMAL);
        else if (main_hover == hit_search)
            SetFocus(search);
    }

    bool clickable_main() const
    {
        return (main_hover >= 0 && main_hover < nav_count) ||
               main_hover == hit_credit || main_hover == hit_comparisons ||
               main_hover == hit_log_toggle ||
               (!process && (main_hover == hit_browse || main_hover == hit_launch));
    }

    bool clickable_panel() const
    {
        if ((!process && clear_hover) || scrollbar_hover)
            return true;
        if (hover < 0)
            return false;
        const auto& f = fields[hover];
        if (f.kind == Kind::binding)
            return !process && bool(cfg.binding_command);
        return editable(f) && (f.kind == Kind::action || f.kind == Kind::toggle ||
               (f.kind == Kind::choice && hover_part >= 0) ||
               (f.kind == Kind::slider && hover_part == 0));
    }

    bool editable(const Field& f, bool include_hidden = false) const
    {
        if (f.unavailable || (!include_hidden && f.hidden)) return false;
        if (process && !settings_window.empty()) return false;
        if (process && !active_action.empty()) return f.kind == Kind::action && f.key == active_action;
        return !process || (!clearing && (f.live || f.next_start) && !f.restart);
    }

    void update_edit_controls()
    {
        edit_offset = INT_MIN;
        position_edits();
        for (const auto& f : fields)
            if (f.control)
                EnableWindow(f.control, editable(f));
    }

    void browse()
    {
        std::vector<wchar_t> path(32768, 0);
        OPENFILENAMEW dialog{sizeof(dialog)};
        dialog.hwndOwner = window;
        dialog.lpstrFilter = cfg.disc_filter;
        dialog.lpstrFile = path.data();
        dialog.nMaxFile = DWORD(path.size());
        dialog.lpstrTitle = cfg.disc_prompt;
        dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (!GetOpenFileNameW(&dialog))
            return;
        std::filesystem::path chosen(path.data());
        std::error_code error;
        if (std::filesystem::equivalent(chosen.parent_path(), package(), error))
            chosen = chosen.filename();
        set_value(disc_field(), utf8(chosen.wstring()));
    }

    void copy_log()
    {
        std::wstring all;
        for (const auto& line : log_lines)
            all += line + L"\r\n";
        all += log_partial;
        if (!OpenClipboard(window))
            return;
        EmptyClipboard();
        if (HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, (all.size() + 1) * sizeof(wchar_t)))
        {
            memcpy(GlobalLock(memory), all.c_str(), (all.size() + 1) * sizeof(wchar_t));
            GlobalUnlock(memory);
            if (!SetClipboardData(CF_UNICODETEXT, memory))
                GlobalFree(memory);
        }
        CloseClipboard();
        status = L"Activity copied to the clipboard.";
        tone = Tone::idle;
        InvalidateRect(window, nullptr, FALSE);
    }

    // Persistence and processes

    bool persist(bool alert)
    {
        if ((process && clearing) || cleaned || (process && pending_fields.empty()))
            return true;
        try
        {
            if (process)
            {
                // Preserve settings saved by the game, including learned wheel bindings.
                auto current = cfg.restore();
                for (auto& saved : current)
                    for (const auto& f : fields)
                        if (saved.section == f.section && saved.key == f.key &&
                            pending_fields.count(f.section + "." + f.key) && editable(f, true))
                            saved.value = f.value;
                cfg.save(current);
                reload_controls();
            }
            else
                cfg.save(fields);
            pending_fields.clear();
            status = process ? L"Live settings saved. Game session active."
                             : L"All changes saved. Ready when you are.";
            tone = Tone::saved;
        }
        catch (const std::exception& e)
        {
            status = wide(e.what());
            tone = Tone::error;
            if (alert)
                MessageBoxW(window, status.c_str(), L"Check your settings", MB_OK | MB_ICONWARNING);
            InvalidateRect(window, nullptr, FALSE);
            return false;
        }
        InvalidateRect(window, nullptr, FALSE);
        return true;
    }

    void append_log(const std::wstring& value)
    {
        for (wchar_t c : value)
        {
            if (log_return && c != L'\n')
                log_partial.clear();
            log_return = false;
            if (c == L'\r')
                log_return = true;
            else if (c == L'\n')
            {
                log_lines.push_back(std::move(log_partial));
                log_partial.clear();
            }
            else
                log_partial += c;
        }
        if (log_lines.size() > 4000)
            log_lines.erase(log_lines.begin(), log_lines.begin() + 1000);
        if (activity_open)
            repaint();
        else
            InvalidateRect(window, nullptr, FALSE);
    }

    void reload_controls()
    {
        auto loaded = cfg.restore();
        initializing = true;
        for (size_t i = 0; i < loaded.size(); ++i)
        {
            auto& f = fields[i];
            f.value = loaded[i].value;
            f.on = target_on(f);
            if (f.control)
                SetWindowTextW(f.control, wide(f.value).c_str());
        }
        initializing = false;
        if (cfg.refresh)
        {
            cfg.refresh(fields, nullptr);
            layout();
        }
        refresh_disc();
        repaint();
    }

    void update_output()
    {
        if (!process)
            return;
        DWORD available = 0;
        int budget = 65536;
        while (budget > 0 && PeekNamedPipe(output, nullptr, 0, nullptr, &available, nullptr) &&
               available)
        {
            char bytes[4096];
            DWORD count = 0;
            if (!ReadFile(output, bytes, std::min<DWORD>(available, sizeof(bytes)), &count,
                          nullptr) ||
                !count)
                break;
            pending_output.append(bytes, count);
            budget -= int(count);
            last_activity = GetTickCount64();
            auto end = pending_output.find_last_of("\r\n");
            if (end != std::string::npos)
            {
                auto chunk = pending_output.substr(0, end + 1);
                if (chunk.find("FIRST LAUNCH:") != std::string::npos ||
                    chunk.find("FIRST RUN") != std::string::npos ||
                    chunk.find("PREPARING AI") != std::string::npos)
                {
                    preparing = true;
                    append_log(L"ONE-TIME SETUP: preparing game assets. "
                               L"This can take a while. Future launches reuse the cache.\n");
                }
                if (!active_action.empty())
                {
                    std::istringstream progress_lines(chunk);
                    std::string line;
                    while (std::getline(progress_lines, line))
                    {
                        std::istringstream record(line);
                        std::string progress_tag;
                        uint64_t done = 0, total = 0;
                        record >> progress_tag;
                        if (progress_tag == "PREPARATION_PREVIEW")
                        {
                            std::string before, after;
                            if (record >> std::quoted(before) >> std::quoted(after))
                            {
                                auto safe_path = [](const std::string& name)
                                {
                                    auto p = std::filesystem::path(wide(name));
                                    if (p.is_absolute() || p.has_root_name() || p.extension() != L".png") return std::filesystem::path{};
                                    for (const auto& component : p) if (component == L"..") return std::filesystem::path{};
                                    return package() / p;
                                };
                                auto a = safe_path(before), b = safe_path(after);
                                if (!a.empty() && !b.empty())
                                {
                                    auto found = std::find_if(comparisons.begin(), comparisons.end(), [&](const Comparison& p) { return p.before == a; });
                                    size_t index = found == comparisons.end() ? comparisons.size() : size_t(found - comparisons.begin());
                                    if (found == comparisons.end()) comparisons.push_back({a, b});
                                    else found->after = b;
                                    if (follow_comparisons) comparison_index = index;
                                    if (comparison_index == index) loaded_comparison = SIZE_MAX;
                                    InvalidateRect(panel, nullptr, FALSE);
                                }
                            }
                        }
                        else if (progress_tag == "PREPARATION_PROGRESS" && record >> done >> total && done <= total)
                        {
                            progress_done = done;
                            progress_total = total;
                            std::getline(record, line);
                            progress_label = wide(trim(line));
                            preparing = true;
                        }
                    }
                }
                pending_output.erase(0, end + 1);
                std::istringstream display_lines(chunk);
                std::string display_line;
                while (std::getline(display_lines, display_line))
                    if (display_line.rfind("PREPARATION_", 0) != 0)
                        append_log(wide(display_line) + L"\n");
            }
            if (pending_output.size() > 8192)
            {
                append_log(wide(pending_output));
                pending_output.clear();
            }
        }
        if (!game_visible && !clearing && active_action.empty() && settings_window.empty())
        {
            struct Find
            {
                DWORD id;
                bool visible;
            } find{process_id, false};

            EnumWindows(
                [](HWND child, LPARAM data) -> BOOL
                {
                    auto& item = *reinterpret_cast<Find*>(data);
                    DWORD id = 0;
                    GetWindowThreadProcessId(child, &id);
                    if (id == item.id && IsWindowVisible(child))
                    {
                        item.visible = true;
                        return FALSE;
                    }
                    return TRUE;
                },
                LPARAM(&find));
            if (find.visible)
            {
                preparing = false;
                game_visible = true;
                ShowWindow(window, SW_MINIMIZE);
            }
        }
        if (WaitForSingleObject(process, 0) == WAIT_OBJECT_0 && !available)
        {
            // Flush the debounce before restoring the game's final saved settings.
            if (!pending_fields.empty() && !persist(false))
                return;
            DWORD code = 0;
            GetExitCodeProcess(process, &code);
            if (!pending_output.empty())
            {
                append_log(wide(pending_output));
                pending_output.clear();
            }
            CloseHandle(process);
            process = nullptr;
            CloseHandle(output);
            output = nullptr;
            KillTimer(window, 2);
            if (code && code == cfg.close_launcher_code && !clearing && active_action.empty() && settings_window.empty())
            {
                DestroyWindow(window);
                return;
            }
            const bool was_action = !active_action.empty();
            const bool was_scan = active_action == "scan_textures";
            active_action.clear();
            status = was_action ? (code == ERROR_CANCELLED ? L"Preparation cancelled. Saved images will be reused." : code ? L"Preparation failed. See the activity log; saved work is kept." : L"AI textures ready. Your cache is saved.")
                     : code       ? L"Process stopped with an error. See the activity log."
                     : clearing ? L"Clean package ready to zip. Next launch rebuilds the assets."
                                : L"Game closed. Ready when you are.";
            if (!settings_window.empty() && !code) status = L"Ready when you are.";
            settings_window.clear();
            if (was_scan && !code) status = L"Catalog ready. Choose Process all or Process this image.";
            tone = code && code != ERROR_CANCELLED ? Tone::error : Tone::saved;
            cleaned = clearing && code == 0;
            append_log(L"\nProcess finished. Exit code: " + std::to_wstring(code) + L"\n");
            update_edit_controls();
            reload_controls();
            if (was_action) refresh_comparisons();
            if (IsIconic(window)) ShowWindow(window, SW_RESTORE);
        }
        else
        {
            status = !settings_window.empty() ? settings_window + L" is open."
                     : !active_action.empty() ? (progress_label.empty() ? L"Preparing textures..." : progress_label)
                     : clearing    ? L"Clearing generated files\u2026"
                     : preparing ? L"One-time asset setup in progress\u2026"
                                 : L"Game session active.";
            tone = Tone::busy;
        }
        if (process && !game_visible && GetTickCount64() - last_activity > 5000)
        {
            append_log(L"Working\u2026 " + clock_text(GetTickCount64() - started) + L" elapsed.\n");
            last_activity = GetTickCount64();
        }
        InvalidateRect(window, nullptr, FALSE);
    }

    void start_process(std::wstring command)
    {
        if (cfg.gamepad)
        {
            cfg.gamepad(false);
            pad_confirm = 0;
        }
        const auto exe = executable();
        SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
        HANDLE writer = nullptr;
        if (!CreatePipe(&output, &writer, &security, 0))
            throw std::runtime_error("Cannot open game output channel");
        SetHandleInformation(output, HANDLE_FLAG_INHERIT, 0);
        HANDLE input_handle = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                          &security, OPEN_EXISTING, 0, nullptr);
        STARTUPINFOW start{sizeof(start)};
        PROCESS_INFORMATION child{};
        start.dwFlags = STARTF_USESTDHANDLES;
        start.hStdOutput = start.hStdError = writer;
        start.hStdInput = input_handle;
        bool launched =
            CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                           nullptr, package().c_str(), &start, &child) != FALSE;
        CloseHandle(writer);
        if (input_handle != INVALID_HANDLE_VALUE)
            CloseHandle(input_handle);
        if (!launched)
        {
            CloseHandle(output);
            output = nullptr;
            throw std::runtime_error("Windows could not start the game");
        }
        process = child.hProcess;
        process_id = child.dwProcessId;
        CloseHandle(child.hThread);
        started = last_activity = GetTickCount64();
        game_visible = false;
        preparing = !active_action.empty();
        progress_done = progress_total = 0;
        progress_label.clear();
        log_lines.clear();
        log_partial.clear();
        log_return = false;
        append_log(clearing ? L"Preparing a clean publishing package\u2026\n"
                            : std::wstring(L"Starting ") + cfg.title + L"\u2026\n");
        tone = Tone::busy;
        hover = -1;
        clear_hover = false;
        update_edit_controls();
        SetTimer(window, 2, 100, nullptr);
        animate();
    }

    void run_binding(const Field& field)
    {
        if (process || !cfg.binding_command || !persist(true))
            return;
        try
        {
            const auto command = cfg.binding_command(field, fields);
            if (command.empty() || command.size() >= 32767)
                throw std::runtime_error("Invalid control binding command");
            settings_window = field.label;
            start_process(command);
        }
        catch (const std::exception& error)
        {
            settings_window.clear();
            MessageBoxW(window, wide(error.what()).c_str(), field.label.c_str(), MB_OK | MB_ICONWARNING);
        }
    }

    void panel_right_click(int mx, int my)
    {
        if (comparison_open || activity_open || process || !cfg.binding_command)
            return;
        int part = -1;
        const int hit = hit_field(mx / scale, my / scale + scroll, part);
        if (hit < 0)
            return;
        auto& f = fields[hit];
        if (f.kind != Kind::binding || f.hidden || f.value == "none")
            return;
        f.value = "none";
        changed(f);
        repaint();
    }

    void run_action(Field& field)
    {
        if (field.disclosure)
        {
            field.expanded = !field.expanded;
            layout();
            if (field.expanded)
            {
                float bottom = field.rect.bottom;
                for (const auto& item : fields)
                    if (item.shown && item.group == field.key)
                        bottom = std::max(bottom, item.rect.bottom);
                if (bottom + 12 > scroll_target + panel_height)
                    scroll_to(std::min(field.rect.top - 8, bottom + 12 - panel_height));
            }
            return;
        }
        if (process)
        {
            if (active_action != field.key) return;
            if (!preparation_cancel) preparation_cancel = CreateEventW(nullptr, TRUE, FALSE,
                (L"Local\\RecompilationPreparation-" + std::to_wstring(process_id)).c_str());
            if (preparation_cancel) { SetEvent(preparation_cancel); status = L"Cancelling; keeping completed images..."; }
            return;
        }
        if (field.opens_window)
        {
            if (!persist(true)) return;
            try
            {
                settings_window = field.label;
                start_process(cfg.action_command(field.key, fields));
            }
            catch (const std::exception& error)
            {
                settings_window.clear();
                MessageBoxW(window, wide(error.what()).c_str(), field.label.c_str(), MB_OK | MB_ICONWARNING);
            }
            return;
        }
        activity_open = false;
        comparison_open = true;
        follow_comparisons = false;
        refresh_comparisons();
        update_edit_controls();
        SetFocus(panel);
        start_preparation("scan_textures");
    }

    void start_preparation(const std::string& action)
    {
        if (process || !cfg.action_command || !persist(true)) return;
        try
        {
            const auto command = cfg.action_command(action, fields);
            if (command.empty() || command.size() >= 32767) throw std::runtime_error("Invalid preparation command");
            clearing = false;
            active_action = action;
            if (preparation_cancel) { CloseHandle(preparation_cancel); preparation_cancel = nullptr; }
            if (action == "prepare_textures") follow_comparisons = true;
            start_process(command);
        }
        catch (const std::exception& error)
        {
            active_action.clear();
            MessageBoxW(window, wide(error.what()).c_str(), L"Unable to prepare assets", MB_OK | MB_ICONWARNING);
        }
    }

    void clear_assets()
    {
        if (process)
            return;
        const wchar_t* warning = cfg.cleanup_warning;
        if (MessageBoxW(window, warning, L"Clear assets and player data",
                        MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING) != IDYES)
            return;
        clearing = true;
        start_process(quote((executable()).wstring()) + L" --clear-assets-confirmed");
    }

    void launch()
    {
        cleaned = false;
        if (!persist(true))
            return;
        try
        {
            std::wstring command = cfg.launch_command(fields);
            if (command.size() >= 32767)
                throw std::runtime_error("The launch arguments are too long");
            clearing = false;
            start_process(std::move(command));
        }
        catch (const std::exception& e)
        {
            MessageBoxW(window, wide(e.what()).c_str(), L"Unable to launch",
                        MB_OK | MB_ICONWARNING);
        }
    }

    void resize_client(int width, int height)
    {
        if (!panel || !search || initializing || width <= 0 || height <= 0)
            return;
        window_width = width / scale;
        window_height = height / scale;
        update_chrome_rects();
        MoveWindow(search, px(search_rect.left + 36),
                   px((search_rect.top + search_rect.bottom) / 2) - edit_height / 2,
                   px(search_rect.right - search_rect.left - 36 - 60), edit_height, TRUE);
        MoveWindow(panel, 0, px(header_height), px(panel_width), px(panel_height), TRUE);
        if (main_canvas.target) main_canvas.target->Resize(D2D1::SizeU(width, height));
        if (panel_canvas.target) panel_canvas.target->Resize(D2D1::SizeU(px(panel_width), px(panel_height)));
        layout();
        repaint();
    }

    // Window procedures

    std::optional<LRESULT> main_message(UINT message, WPARAM w, LPARAM l)
    {
        switch (message)
        {
        case WM_GETMINMAXINFO:
        {
            auto info = reinterpret_cast<MINMAXINFO*>(l);
            RECT minimum{0, 0, px(minimum_width), px(minimum_height)};
            AdjustWindowRectEx(&minimum, DWORD(GetWindowLongPtrW(window, GWL_STYLE)), FALSE, 0);
            info->ptMinTrackSize = {minimum.right - minimum.left, minimum.bottom - minimum.top};
            return 0;
        }
        case WM_SIZE:
            if (w != SIZE_MINIMIZED) resize_client(LOWORD(l), HIWORD(l));
            return 0;
        case WM_PAINT:
        {
            PAINTSTRUCT ps;
            BeginPaint(window, &ps);
            paint_main();
            EndPaint(window, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_COMMAND:
            if (LOWORD(w) == 21)
            {
                if (HIWORD(w) == EN_CHANGE)
                {
                    if (activity_open || comparison_open)
                    {
                        activity_open = false;
                        comparison_open = false;
                    }
                    scroll = scroll_target = 0;
                    layout();
                }
                else if (HIWORD(w) == EN_SETFOCUS || HIWORD(w) == EN_KILLFOCUS)
                {
                    search_focus = HIWORD(w) == EN_SETFOCUS;
                    InvalidateRect(window, nullptr, FALSE);
                }
            }
            return 0;
        case WM_CTLCOLOREDIT:
            SetTextColor(HDC(w), edit_ink);
            SetBkColor(HDC(w), edit_fill);
            return LRESULT(edit_brush);
        case WM_TIMER:
            if (w == 1)
            {
                KillTimer(window, 1);
                persist(false);
            }
            else if (w == 2)
                update_output();
            else if (w == 3)
                tick();
            else if (w == 4)
                poll_gamepad();
            return 0;
        case WM_MOUSEMOVE:
            main_mouse_move(GET_X_LPARAM(l), GET_Y_LPARAM(l));
            return 0;
        case WM_MOUSELEAVE:
            main_hover = -1;
            InvalidateRect(window, nullptr, FALSE);
            return 0;
        case WM_LBUTTONDOWN:
            main_mouse_down();
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(l) == HTCLIENT && HWND(w) == window)
            {
                SetCursor(
                    LoadCursorW(nullptr, MAKEINTRESOURCEW(clickable_main()           ? 32649
                                                          : main_hover == hit_search ? 32513
                                                                                     : 32512)));
                return TRUE;
            }
            break;
        case WM_MOUSEWHEEL:
            if (IsWindowEnabled(panel) && !activity_open && !comparison_open)
                scroll_to(scroll_target - GET_WHEEL_DELTA_WPARAM(w) / float(WHEEL_DELTA) * 110);
            return 0;
        case WM_CLOSE:
            if (process)
                ShowWindow(window, SW_MINIMIZE);
            else if (persist(true))
                DestroyWindow(window);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        }
        return std::nullopt;
    }

    std::optional<LRESULT> panel_message(UINT message, WPARAM w, LPARAM l)
    {
        switch (message)
        {
        case WM_PAINT:
        {
            PAINTSTRUCT ps;
            BeginPaint(panel, &ps);
            paint_panel();
            EndPaint(panel, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_COMMAND:
        {
            const int id = LOWORD(w) - 100;
            if (id < 0 || id >= int(fields.size()))
                return 0;
            auto& f = fields[size_t(id)];
            if (HIWORD(w) == EN_CHANGE && !initializing && editable(f))
            {
                int count = GetWindowTextLengthW(f.control);
                std::wstring value(count + 1, 0);
                GetWindowTextW(f.control, value.data(), count + 1);
                value.resize(count);
                f.value = utf8(value);
                changed(f);
            }
            else if (HIWORD(w) == EN_SETFOCUS)
            {
                edit_focus = focus = id;
                ensure_visible(f);
                repaint();
            }
            else if (HIWORD(w) == EN_KILLFOCUS)
            {
                edit_focus = -1;
                repaint();
            }
            return 0;
        }
        case WM_CTLCOLOREDIT:
            SetTextColor(HDC(w), edit_ink);
            SetBkColor(HDC(w), edit_fill);
            return LRESULT(edit_brush);
        case WM_MOUSEMOVE:
            panel_mouse_move(GET_X_LPARAM(l), GET_Y_LPARAM(l));
            return 0;
        case WM_MOUSELEAVE:
            if (dragging_slider < 0 && !dragging_scrollbar)
            {
                hover = hover_part = -1;
                clear_hover = scrollbar_hover = false;
                animate();
            }
            return 0;
        case WM_LBUTTONDOWN:
            panel_mouse_down(GET_X_LPARAM(l), GET_Y_LPARAM(l));
            return 0;
        case WM_RBUTTONUP:
            panel_right_click(GET_X_LPARAM(l), GET_Y_LPARAM(l));
            return 0;
        case WM_LBUTTONUP:
            if (dragging_slider >= 0 || dragging_scrollbar)
            {
                dragging_slider = -1;
                dragging_scrollbar = false;
                ReleaseCapture();
                animate();
            }
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(l) == HTCLIENT && HWND(w) == panel)
            {
                const bool text_row = hover >= 0 && fields[hover].kind == Kind::text;
                SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(clickable_panel() ? 32649
                                                                : text_row        ? 32513
                                                                                  : 32512)));
                return TRUE;
            }
            break;
        case WM_MOUSEWHEEL:
            if (!activity_open && !comparison_open)
                scroll_to(scroll_target - GET_WHEEL_DELTA_WPARAM(w) / float(WHEEL_DELTA) * 110);
            return 0;
        case WM_GETDLGCODE:
            return DLGC_WANTARROWS | DLGC_WANTCHARS;
        case WM_KEYDOWN:
            panel_key(w);
            return 0;
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
            InvalidateRect(panel, nullptr, FALSE);
            InvalidateRect(window, nullptr, FALSE);
            return 0;
        }
        return std::nullopt;
    }
};

template <bool main_window>
LRESULT CALLBACK procedure(HWND window, UINT message, WPARAM w, LPARAM l)
{
    auto* ui = reinterpret_cast<Launcher*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_NCCREATE)
    {
        ui = static_cast<Launcher*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
        SetWindowLongPtrW(window, GWLP_USERDATA, LONG_PTR(ui));
        if (main_window)
            ui->window = window;
        else
            ui->panel = window;
    }
    if (!ui)
        return DefWindowProcW(window, message, w, l);
    try
    {
        auto result =
            main_window ? ui->main_message(message, w, l) : ui->panel_message(message, w, l);
        if (result)
            return *result;
    }
    catch (const std::exception& e)
    {
        MessageBoxW(window, wide(e.what()).c_str(), L"Launcher", MB_OK | MB_ICONERROR);
    }
    return DefWindowProcW(window, message, w, l);
}
} // namespace

void validate(const Config& config, const std::vector<Field>& fields)
{
    if (config.sections.size() < 2 || config.sections.size() > max_sections || !config.restore ||
        !config.save || !config.launch_command || !config.segment_label || !config.summary ||
        !config.slider_text)
        throw std::runtime_error("Incomplete launcher configuration");
    std::set<std::string> keys;
    int discs = 0;
    for (const auto& field : fields)
    {
        if (field.key.empty() || !keys.insert(field.section + "." + field.key).second ||
            field.category < 0 || field.category >= int(config.sections.size()) - 1)
            throw std::runtime_error("Invalid or duplicate launcher field");
        if (field.kind == Kind::action && !field.disclosure && !config.action_command)
            throw std::runtime_error("Launcher action has no command callback");
        if (field.kind == Kind::disc)
            ++discs;
        if (field.kind == Kind::choice && field.choices.empty())
            throw std::runtime_error("Launcher choice has no options");
        if (field.kind == Kind::slider &&
            (!std::isfinite(field.minimum) || !std::isfinite(field.maximum) ||
             !std::isfinite(field.step) || field.minimum >= field.maximum || field.step <= 0))
            throw std::runtime_error("Invalid launcher slider range");
    }
    if (discs != 1)
        throw std::runtime_error("Launcher requires exactly one disc field");
}

int run(const Config& config)
{
    try
    {
        INITCOMMONCONTROLSEX common{sizeof(common), ICC_STANDARD_CLASSES};
        InitCommonControlsEx(&common);
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        scale = GetDpiForSystem() / 96.f;
        RECT work;
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        scale = std::min(scale, std::min((work.right - work.left) / (window_width + 40),
                                         (work.bottom - work.top) / (window_height + 60)));
        if (!config.restore)
            throw std::runtime_error("Launcher has no settings adapter");
        auto fields = config.restore();
        validate(config, fields);
        Launcher ui(config);
        ui.fields = std::move(fields);
        for (auto& f : ui.fields)
            f.on = ui.target_on(f);
        ui.create_resources();
        const auto instance = GetModuleHandleW(nullptr);
        WNDCLASSW klass{};
        klass.lpfnWndProc = procedure<true>;
        klass.hInstance = instance;
        klass.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        klass.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(config.icon_resource));
        if (!klass.hIcon)
            klass.hIcon = LoadIconW(nullptr, MAKEINTRESOURCEW(32512));
        klass.lpszClassName = L"NativePortsLauncher";
        RegisterClassW(&klass);
        WNDCLASSW panel_class = klass;
        panel_class.lpfnWndProc = procedure<false>;
        panel_class.hIcon = nullptr;
        panel_class.lpszClassName = L"NativePortsLauncherPanel";
        RegisterClassW(&panel_class);
        DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
        RECT r{0, 0, px(window_width), px(window_height)};
        AdjustWindowRectEx(&r, style, FALSE, 0);
        CreateWindowExW(0, klass.lpszClassName, config.title, style,
                        work.left + (work.right - work.left - r.right + r.left) / 2,
                        work.top + (work.bottom - work.top - r.bottom + r.top) / 2,
                        r.right - r.left, r.bottom - r.top, nullptr, nullptr, instance, &ui);
        if (!ui.window)
            throw std::runtime_error("Cannot open launcher");
        BOOL dark = TRUE;
        DwmSetWindowAttribute(ui.window, 20, &dark, sizeof(dark));
        COLORREF caption = RGB(5, 5, 6), caption_text = RGB(155, 162, 170),
                 frame = RGB(36, 39, 43);
        DWORD corners = 2;
        DwmSetWindowAttribute(ui.window, 33, &corners, sizeof(corners));
        DwmSetWindowAttribute(ui.window, 34, &frame, sizeof(frame));
        DwmSetWindowAttribute(ui.window, 35, &caption, sizeof(caption));
        DwmSetWindowAttribute(ui.window, 36, &caption_text, sizeof(caption_text));
        ui.search =
            CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, 0,
                            0, 0, 0, ui.window, HMENU(INT_PTR(21)), instance, nullptr);
        SendMessageW(ui.search, WM_SETFONT, WPARAM(ui.edit_font), TRUE);
        SendMessageW(ui.search, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, 0);
        SendMessageW(ui.search, EM_SETCUEBANNER, TRUE, LPARAM(L"Search settings"));
        MoveWindow(ui.search, px(search_rect.left + 36),
                   px((search_rect.top + search_rect.bottom) / 2) - ui.edit_height / 2,
                   px(search_rect.right - search_rect.left - 36 - 62), ui.edit_height, TRUE);
        CreateWindowExW(WS_EX_CONTROLPARENT, panel_class.lpszClassName, L"Settings",
                        WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN, 0,
                        px(header_height), px(panel_width), px(panel_height), ui.window, nullptr,
                        instance, &ui);
        for (size_t i = 0; i < ui.fields.size(); ++i)
        {
            auto& f = ui.fields[i];
            if (f.kind != Kind::text)
                continue;
            f.control = CreateWindowExW(
                0, L"EDIT", wide(f.value).c_str(),
                WS_CHILD | WS_TABSTOP | ES_AUTOHSCROLL | (f.secret ? ES_PASSWORD : 0), 0, 0, 0, 0,
                ui.panel, HMENU(INT_PTR(100 + i)), instance, nullptr);
            SendMessageW(f.control, WM_SETFONT, WPARAM(ui.edit_font), TRUE);
            SendMessageW(f.control, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, 0);
            if (f.text_limit)
                SendMessageW(f.control, EM_SETLIMITTEXT, f.text_limit, 0);
            if (!f.placeholder.empty())
                SendMessageW(f.control, EM_SETCUEBANNER, TRUE, LPARAM(f.placeholder.c_str()));
        }
        ui.refresh_disc();
        ui.initializing = false;
        ui.layout();
        if (int active = ui.active_section(); active >= 0)
        {
            ui.nav_x = ui.nav_text_x[active];
            ui.nav_w = ui.nav_text_w[active];
        }
        ShowWindow(ui.window, SW_SHOW);
        UpdateWindow(ui.window);
        if (config.gamepad) SetTimer(ui.window, 4, 16, nullptr);
        MSG message;
        while (GetMessageW(&message, nullptr, 0, 0) > 0)
        {
            if (message.message == WM_KEYDOWN && message.wParam == 'F' &&
                GetKeyState(VK_CONTROL) < 0)
            {
                SetFocus(ui.search);
                SendMessageW(ui.search, EM_SETSEL, 0, -1);
                continue;
            }
            if (message.message == WM_KEYDOWN && message.wParam == VK_ESCAPE &&
                message.hwnd == ui.search)
            {
                SetWindowTextW(ui.search, L"");
                continue;
            }
            if (!IsDialogMessageW(ui.window, &message))
            {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
        }
        return 0;
    }
    catch (const std::exception& e)
    {
        MessageBoxW(nullptr, wide(e.what()).c_str(), config.title, MB_OK | MB_ICONERROR);
        return 1;
    }
}

} // namespace recompilation_launcher
