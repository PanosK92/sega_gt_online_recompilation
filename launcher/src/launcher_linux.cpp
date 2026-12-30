#include "recompilation_launcher.h"

#include <SDL3/SDL.h>
#include <ft2build.h>
#include FT_FREETYPE_H

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <limits.h>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <spawn.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace recompilation_launcher
{
std::wstring wide(const std::string& s)
{
    std::wstring out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size())
    {
        unsigned char c = static_cast<unsigned char>(s[i]);
        uint32_t cp = 0;
        size_t extra = 0;
        if (c < 0x80)
        {
            cp = c;
            extra = 0;
        }
        else if ((c & 0xE0) == 0xC0)
        {
            cp = c & 0x1F;
            extra = 1;
        }
        else if ((c & 0xF0) == 0xE0)
        {
            cp = c & 0x0F;
            extra = 2;
        }
        else if ((c & 0xF8) == 0xF0)
        {
            cp = c & 0x07;
            extra = 3;
        }
        else
        {
            throw std::runtime_error("Invalid UTF-8 text");
        }
        if (i + extra >= s.size())
            throw std::runtime_error("Invalid UTF-8 text");
        for (size_t k = 1; k <= extra; ++k)
        {
            unsigned char b = static_cast<unsigned char>(s[i + k]);
            if ((b & 0xC0) != 0x80)
                throw std::runtime_error("Invalid UTF-8 text");
            cp = (cp << 6) | (b & 0x3F);
        }
        if ((extra == 1 && cp < 0x80) || (extra == 2 && cp < 0x800) || (extra == 3 && cp < 0x10000) ||
            cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
            throw std::runtime_error("Invalid UTF-8 text");
        out.push_back(static_cast<wchar_t>(cp));
        i += 1 + extra;
    }
    return out;
}

std::string utf8(const std::wstring& s)
{
    std::string out;
    out.reserve(s.size());
    for (wchar_t wc : s)
    {
        uint32_t cp = static_cast<uint32_t>(wc);
        if (cp < 0x80)
        {
            out.push_back(static_cast<char>(cp));
        }
        else if (cp < 0x800)
        {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
        else if (cp < 0x10000)
        {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
        else
        {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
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
                       return wchar_t(std::towlower(c));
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
    std::vector<char> buf(4096);
    for (;;)
    {
        const ssize_t n = readlink("/proc/self/exe", buf.data(), buf.size());
        if (n < 0)
            throw std::runtime_error("Cannot locate the game executable");
        if (static_cast<size_t>(n) < buf.size())
            return std::filesystem::path(std::string(buf.data(), static_cast<size_t>(n)));
        buf.resize(buf.size() * 2);
    }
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
        if (f.kind == Kind::action || f.transient)
            continue;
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

void validate(const Config& config, const std::vector<Field>& fields)
{
    if (config.sections.size() < 2 || config.sections.size() > 16 || !config.restore ||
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

namespace
{
// Parse a command line produced by quote() into argv tokens.
std::vector<std::string> split_quoted_command(const std::wstring& command)
{
    std::vector<std::string> out;
    std::wstring cur;
    bool in_quotes = false;
    bool has_token = false;
    size_t i = 0;
    while (i < command.size())
    {
        while (!in_quotes && i < command.size() && (command[i] == L' ' || command[i] == L'\t'))
            ++i;
        if (i >= command.size())
            break;
        cur.clear();
        has_token = true;
        while (i < command.size())
        {
            wchar_t c = command[i];
            if (!in_quotes && (c == L' ' || c == L'\t'))
                break;
            if (c == L'\\')
            {
                unsigned slashes = 0;
                while (i < command.size() && command[i] == L'\\')
                {
                    ++slashes;
                    ++i;
                }
                if (i < command.size() && command[i] == L'"')
                {
                    cur.append(slashes / 2, L'\\');
                    if (slashes % 2 == 1)
                    {
                        cur.push_back(L'"');
                        ++i;
                    }
                    else
                    {
                        in_quotes = !in_quotes;
                        ++i;
                    }
                }
                else
                {
                    cur.append(slashes, L'\\');
                }
            }
            else if (c == L'"')
            {
                in_quotes = !in_quotes;
                ++i;
            }
            else
            {
                cur.push_back(c);
                ++i;
            }
        }
        if (has_token)
            out.push_back(utf8(cur));
    }
    return out;
}

constexpr uint32_t k_bg = 0x080B11;
constexpr uint32_t k_sidebar = 0x0B0F17;
constexpr uint32_t k_surface = 0x0E131C;
constexpr uint32_t k_surface_hover = 0x151C29;
constexpr uint32_t k_field_fill = 0x0A0E15;
constexpr uint32_t k_border = 0x1C2332;
constexpr uint32_t k_ink = 0xEEF2F8;
constexpr uint32_t k_soft_ink = 0xC4CCD8;
constexpr uint32_t k_muted = 0x8A95A8;
constexpr uint32_t k_faint = 0x566073;
constexpr uint32_t k_accent = 0x3DDCC8;
constexpr uint32_t k_accent_blue = 0x4C8DFF;
constexpr uint32_t k_good = 0x3DDC84;
constexpr uint32_t k_warn = 0xF5B547;
constexpr uint32_t k_danger = 0xFF5A5F;
constexpr uint32_t k_track_off = 0x252D3D;
constexpr uint32_t k_selected_fill = 0x222D40;

void set_color(SDL_Renderer* r, uint32_t rgb, uint8_t a = 255)
{
    SDL_SetRenderDrawColor(r, uint8_t((rgb >> 16) & 0xFF), uint8_t((rgb >> 8) & 0xFF), uint8_t(rgb & 0xFF), a);
}

void fill_rect(SDL_Renderer* r, SDL_FRect rc, uint32_t rgb, uint8_t a = 255)
{
    set_color(r, rgb, a);
    SDL_RenderFillRect(r, &rc);
}

void stroke_rect(SDL_Renderer* r, SDL_FRect rc, uint32_t rgb, uint8_t a = 255)
{
    set_color(r, rgb, a);
    SDL_RenderRect(r, &rc);
}

bool pt_in(const SDL_FRect& rc, float x, float y)
{
    return x >= rc.x && x < rc.x + rc.w && y >= rc.y && y < rc.y + rc.h;
}

std::string find_system_font(bool bold)
{
    const char* bold_candidates[] = {
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
        "/usr/share/fonts/truetype/ubuntu/Ubuntu-B.ttf",
        "/usr/share/fonts/truetype/noto/NotoSans-Bold.ttf",
        "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/liberation-sans/LiberationSans-Bold.ttf",
    };
    const char* reg_candidates[] = {
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/truetype/ubuntu/Ubuntu-R.ttf",
        "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
        "/usr/share/fonts/liberation-sans/LiberationSans-Regular.ttf",
    };
    if (bold)
    {
        for (const char* p : bold_candidates)
            if (std::filesystem::is_regular_file(p))
                return p;
    }
    for (const char* p : reg_candidates)
        if (std::filesystem::is_regular_file(p))
            return p;
    return {};
}

class TextEngine
{
    FT_Library ft_ = nullptr;
    FT_Face face_reg_ = nullptr;
    FT_Face face_bold_ = nullptr;
    SDL_Renderer* renderer_ = nullptr;

    struct CachedText
    {
        SDL_Texture* tex = nullptr;
        float w = 0, h = 0;
        uint64_t age = 0;
    };
    std::map<std::tuple<std::string, int, bool>, CachedText> cache_;
    uint64_t tick_ = 0;

    static std::vector<uint32_t> decode_utf8(const std::string& s)
    {
        std::vector<uint32_t> cps;
        size_t i = 0;
        while (i < s.size())
        {
            unsigned char c = static_cast<unsigned char>(s[i]);
            uint32_t cp = '?';
            size_t adv = 1;
            if (c < 0x80)
            {
                cp = c;
            }
            else if ((c & 0xE0) == 0xC0 && i + 1 < s.size())
            {
                cp = ((c & 0x1F) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3F);
                adv = 2;
            }
            else if ((c & 0xF0) == 0xE0 && i + 2 < s.size())
            {
                cp = ((c & 0x0F) << 12) | ((static_cast<unsigned char>(s[i + 1]) & 0x3F) << 6) |
                     (static_cast<unsigned char>(s[i + 2]) & 0x3F);
                adv = 3;
            }
            else if ((c & 0xF8) == 0xF0 && i + 3 < s.size())
            {
                cp = ((c & 0x07) << 18) | ((static_cast<unsigned char>(s[i + 1]) & 0x3F) << 12) |
                     ((static_cast<unsigned char>(s[i + 2]) & 0x3F) << 6) |
                     (static_cast<unsigned char>(s[i + 3]) & 0x3F);
                adv = 4;
            }
            cps.push_back(cp);
            i += adv;
        }
        return cps;
    }

    CachedText& get_or_build(const std::string& text, int px, bool bold)
    {
        const auto key = std::make_tuple(text, px, bold);
        if (auto it = cache_.find(key); it != cache_.end())
        {
            it->second.age = ++tick_;
            return it->second;
        }
        if (cache_.size() >= 768)
        {
            auto oldest = std::min_element(cache_.begin(), cache_.end(),
                                           [](const auto& a, const auto& b) { return a.second.age < b.second.age; });
            if (oldest->second.tex)
                SDL_DestroyTexture(oldest->second.tex);
            cache_.erase(oldest);
        }
        FT_Face face = (bold && face_bold_) ? face_bold_ : face_reg_;
        if (!face || text.empty())
        {
            return cache_.emplace(key, CachedText{nullptr, 0.f, float(px), ++tick_}).first->second;
        }
        FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(px));
        const auto cps = decode_utf8(text);
        int ascender = static_cast<int>(face->size->metrics.ascender >> 6);
        int descender = static_cast<int>(-face->size->metrics.descender >> 6);
        int height = std::max(px + 4, ascender + descender + 4);
        int pen_x = 1;
        for (uint32_t cp : cps)
        {
            if (FT_Load_Char(face, cp, FT_LOAD_DEFAULT) == 0)
                pen_x += static_cast<int>(face->glyph->advance.x >> 6);
        }
        int width = std::max(2, pen_x + 2);
        std::vector<uint8_t> rgba(size_t(width) * size_t(height) * 4, 0);
        int x = 1;
        const int baseline = ascender + 1;
        for (uint32_t cp : cps)
        {
            if (FT_Load_Char(face, cp, FT_LOAD_RENDER) != 0)
                continue;
            const FT_Bitmap& bm = face->glyph->bitmap;
            const int gx = x + face->glyph->bitmap_left;
            const int gy = baseline - face->glyph->bitmap_top;
            for (unsigned row = 0; row < bm.rows; ++row)
            {
                const int dy = gy + int(row);
                if (dy < 0 || dy >= height)
                    continue;
                for (unsigned col = 0; col < bm.width; ++col)
                {
                    const int dx = gx + int(col);
                    if (dx < 0 || dx >= width)
                        continue;
                    const uint8_t a = bm.buffer[row * bm.pitch + col];
                    uint8_t* dst = rgba.data() + (size_t(dy) * width + dx) * 4;
                    dst[0] = 255;
                    dst[1] = 255;
                    dst[2] = 255;
                    dst[3] = std::max(dst[3], a);
                }
            }
            x += static_cast<int>(face->glyph->advance.x >> 6);
        }
        SDL_Texture* tex = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, width, height);
        if (tex)
        {
            SDL_UpdateTexture(tex, nullptr, rgba.data(), width * 4);
            SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
            SDL_SetTextureScaleMode(tex, SDL_SCALEMODE_LINEAR);
        }
        return cache_.emplace(key, CachedText{tex, float(width), float(height), ++tick_}).first->second;
    }

public:
    explicit TextEngine(SDL_Renderer* r) : renderer_(r)
    {
        if (FT_Init_FreeType(&ft_) == 0)
        {
            const std::string reg = find_system_font(false);
            const std::string bld = find_system_font(true);
            if (!reg.empty())
                FT_New_Face(ft_, reg.c_str(), 0, &face_reg_);
            if (!bld.empty())
                FT_New_Face(ft_, bld.c_str(), 0, &face_bold_);
        }
    }

    ~TextEngine()
    {
        // SDL_DestroyRenderer releases all textures still in the cache.
        if (face_bold_)
            FT_Done_Face(face_bold_);
        if (face_reg_)
            FT_Done_Face(face_reg_);
        if (ft_)
            FT_Done_FreeType(ft_);
    }

    float measure(const std::string& text, int px, bool bold = false)
    {
        if (text.empty())
            return 0.f;
        if (!face_reg_)
            return float(text.size()) * (px * 0.6f);
        return get_or_build(text, px, bold).w;
    }

    void draw(const std::string& text, float x, float y, int px, uint32_t rgb, bool bold = false,
              float max_w = 0.f, uint8_t alpha = 255)
    {
        if (text.empty())
            return;
        std::string shown = text;
        if (max_w > 0.f && measure(shown, px, bold) > max_w)
        {
            while (shown.size() > 3 && measure(shown + "...", px, bold) > max_w)
            {
                shown.pop_back();
                while (!shown.empty() && (static_cast<unsigned char>(shown.back()) & 0xC0) == 0x80)
                    shown.pop_back();
            }
            shown += "...";
        }
        if (!face_reg_)
        {
            set_color(renderer_, rgb, alpha);
            SDL_RenderDebugText(renderer_, x, y + 2.f, shown.c_str());
            return;
        }
        auto& item = get_or_build(shown, px, bold);
        if (!item.tex)
            return;
        SDL_SetTextureColorMod(item.tex, uint8_t((rgb >> 16) & 0xFF), uint8_t((rgb >> 8) & 0xFF), uint8_t(rgb & 0xFF));
        SDL_SetTextureAlphaMod(item.tex, alpha);
        SDL_FRect dst{std::floor(x), std::floor(y), item.w, item.h};
        SDL_RenderTexture(renderer_, item.tex, nullptr, &dst);
    }

    void draw_centered(const std::string& text, const SDL_FRect& box, int px, uint32_t rgb, bool bold = false,
                       uint8_t alpha = 255)
    {
        if (text.empty())
            return;
        const float max_w = std::max(8.f, box.w - 8.f);
        std::string shown = text;
        if (measure(shown, px, bold) > max_w)
        {
            while (shown.size() > 3 && measure(shown + "...", px, bold) > max_w)
            {
                shown.pop_back();
                while (!shown.empty() && (static_cast<unsigned char>(shown.back()) & 0xC0) == 0x80)
                    shown.pop_back();
            }
            shown += "...";
        }
        const float w = measure(shown, px, bold);
        const float h = face_reg_ ? get_or_build(shown, px, bold).h : float(px);
        const float x = box.x + std::max(4.f, (box.w - w) * 0.5f);
        draw(shown, x, box.y + (box.h - h) * 0.5f, px, rgb, bold, 0.f, alpha);
    }
};

enum class ChildKind { game, settings, cleanup };

struct ChildProcess
{
    pid_t pid = -1;
    int read_fd = -1;
    ChildKind kind = ChildKind::game;
    std::string buffer;

    bool active() const { return pid > 0; }

    void start(const std::vector<std::string>& args, ChildKind child_kind)
    {
        if (active())
            throw std::runtime_error("A session is already running");
        if (args.empty())
            throw std::runtime_error("Empty launch command");
        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (const auto& a : args)
            argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);

        // posix_spawn on Linux waits for exec, so a close right after launch
        // can't be swallowed by the launcher's inherited SDL signal handler.
        int pipefd[2];
        if (pipe2(pipefd, O_CLOEXEC) != 0)
            throw std::runtime_error("Cannot create child output pipe");
        posix_spawn_file_actions_t actions;
        pid_t child = -1;
        int error = posix_spawn_file_actions_init(&actions);
        if (!error)
        {
            if (fcntl(pipefd[0], F_SETFL, O_NONBLOCK) < 0)
                error = errno;
            if (!error)
                error = posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
            if (!error)
                error = posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDERR_FILENO);
            if (!error)
                error = posix_spawn(&child, argv[0], &actions, nullptr, argv.data(), environ);
            posix_spawn_file_actions_destroy(&actions);
        }
        close(pipefd[1]);
        if (error)
        {
            close(pipefd[0]);
            throw std::runtime_error(std::string("Cannot start child process: ") + std::strerror(error));
        }
        pid = child;
        read_fd = pipefd[0];
        kind = child_kind;
        buffer.clear();
    }

    bool request_close() const
    {
        // SDL turns SIGTERM into a quit event for the game and settings windows.
        // Leave cache cleanup alone so it can finish deleting the requested files.
        return !active() || kind == ChildKind::cleanup || kill(pid, SIGTERM) == 0 || errno == ESRCH;
    }

    void poll(std::vector<std::string>& log_lines, std::string& status_msg, bool& exited, int& exit_code)
    {
        exited = false;
        exit_code = 0;
        if (read_fd >= 0)
        {
            char tmp[1024];
            for (;;)
            {
                ssize_t n = read(read_fd, tmp, sizeof(tmp));
                if (n > 0)
                {
                    buffer.append(tmp, size_t(n));
                    size_t nl;
                    while ((nl = buffer.find('\n')) != std::string::npos)
                    {
                        std::string line = buffer.substr(0, nl);
                        if (!line.empty() && line.back() == '\r')
                            line.pop_back();
                        buffer.erase(0, nl + 1);
                        if (!line.empty())
                        {
                            log_lines.push_back(line);
                            if (log_lines.size() > 60)
                                log_lines.erase(log_lines.begin());
                        }
                    }
                }
                else
                {
                    break;
                }
            }
        }
        if (pid > 0)
        {
            int status = 0;
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid || (w < 0 && errno == ECHILD))
            {
                if (!buffer.empty())
                {
                    log_lines.push_back(buffer);
                    buffer.clear();
                }
                if (read_fd >= 0)
                {
                    close(read_fd);
                    read_fd = -1;
                }
                pid = -1;
                exited = true;
                exit_code = w > 0 && WIFEXITED(status) ? WEXITSTATUS(status) : 1;
                status_msg = exit_code == 0 ? "Session finished." : ("Exited with code " + std::to_string(exit_code));
            }
        }
    }
};

struct FileDialogState
{
    std::mutex mutex;
    bool ready = false;
    std::string chosen;
};

void SDLCALL on_disc_picked(void* userdata, const char* const* filelist, int)
{
    auto* st = static_cast<FileDialogState*>(userdata);
    std::lock_guard<std::mutex> lock(st->mutex);
    if (filelist && filelist[0] && filelist[0][0])
    {
        st->chosen = filelist[0];
        st->ready = true;
    }
}

struct HitBox
{
    SDL_FRect rect{};
    int field_index = -1;
    int choice_index = -1;
    bool is_slider = false;
};

struct Dropdown
{
    static constexpr float row_h = 30.f;
    SDL_FRect rect{};
    int field_index = -1, first = 0, rows = 0, cursor = -1;

    void open(const HitBox& button, const Field& f, float top, float bottom)
    {
        field_index = button.field_index;
        const auto& b = button.rect;
        const int count = int(f.choices.size());
        const float above = b.y - top - 4.f, below = bottom - (b.y + b.h) - 4.f;
        const bool up = below < count * row_h && above > below;
        rows = std::clamp(int((up ? above : below) / row_h), 1, count);
        const float h = rows * row_h;
        rect = {b.x, up ? b.y - 4.f - h : b.y + b.h + 4.f, b.w, h};
        const auto it = std::find(f.choices.begin(), f.choices.end(), f.value);
        cursor = it == f.choices.end() ? 0 : int(it - f.choices.begin());
        first = std::clamp(cursor - rows / 2, 0, count - rows);
    }

    int item_at(float x, float y) const
    {
        return pt_in(rect, x, y) ? first + std::min(rows - 1, int((y - rect.y) / row_h)) : -1;
    }
};

} // namespace

int run(const Config& config)
{
    try
    {
        if (!config.restore)
            throw std::runtime_error("Launcher has no settings adapter");
        auto fields = config.restore();
        validate(config, fields);

        if (!SDL_Init(SDL_INIT_VIDEO))
            throw std::runtime_error(SDL_GetError());
        struct QuitSdl
        {
            const Config& config;
            ~QuitSdl()
            {
                if (config.gamepad) config.gamepad(false);
                SDL_Quit();
            }
        } quit_sdl{config};

        int win_w = 1200, win_h = 760;
        const std::string title = utf8(config.title ? config.title : L"Launcher");
        SDL_Window* window = SDL_CreateWindow(title.c_str(), win_w, win_h, SDL_WINDOW_RESIZABLE);
        if (!window)
            throw std::runtime_error(SDL_GetError());
        SDL_SetWindowMinimumSize(window, 960, 620);
        SDL_Renderer* renderer = SDL_CreateRenderer(window, nullptr);
        if (!renderer)
        {
            SDL_DestroyWindow(window);
            throw std::runtime_error(SDL_GetError());
        }
        SDL_SetRenderVSync(renderer, 1);
        SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);

        TextEngine text(renderer);
        const int section_count = int(config.sections.size());
        const int nav_count = section_count - 1;

        int active_section = 0;
        float scroll_y = 0.f;
        float max_scroll = 0.f;
        std::string search_query;
        int focused_field = -2; // -1 = search box, >=0 = text field index, -2 = none
        int hovered_field = -1, pad_focus = -1;
        bool focus_first = false;
        int dragging_slider = -1;
        SDL_FRect dragging_slider_rect{};
        Dropdown dropdown;
        bool dirty = false;
        uint64_t dirty_since_ms = 0;
        bool confirm_cleanup = false;
        std::string status_text = "Ready";
        uint32_t status_color = k_good;
        std::vector<std::string> activity_lines;
        ChildProcess child;
        FileDialogState dialog_state;

        auto find_disc_index = [&]() -> int
        {
            for (int i = 0; i < int(fields.size()); ++i)
                if (fields[i].kind == Kind::disc)
                    return i;
            return -1;
        };

        auto field_dimmed_impl = [&](auto&& self, const Field& f, int depth) -> bool
        {
            if (f.transient || f.disclosure) return false;
            if (f.hidden) return true;
            if (depth > 8)
                return false;
            if (f.unavailable)
                return true;
            if (config.graphics_master && config.graphics_master[0])
            {
                for (const auto& item : fields)
                {
                    if (item.key == config.graphics_master)
                    {
                        if (&item != &f && !f.ignores_master && f.category == item.category && item.value == "false")
                            return true;
                        break;
                    }
                }
            }
            if (!f.depends_on.empty())
            {
                for (const auto& item : fields)
                {
                    if (item.key == f.depends_on && &item != &f)
                    {
                        const char* off = f.depends_off.empty() ? "false" : f.depends_off.c_str();
                        if (item.value == off || self(self, item, depth + 1))
                            return true;
                        break;
                    }
                }
            }
            return false;
        };

        auto field_enabled = [&](const Field& f) -> bool
        {
            if (field_dimmed_impl(field_dimmed_impl, f, 0))
                return false;
            if (child.active() && !f.disclosure && (f.kind == Kind::action || f.kind == Kind::binding))
                return false;
            if (child.active() && child.kind == ChildKind::game && (f.restart || (!f.live && !f.next_start)))
                return false;
            return true;
        };

        auto persist = [&]()
        {
            try
            {
                config.save(fields);
                dirty = false;
                status_text = "Settings saved";
                status_color = k_good;
            }
            catch (const std::exception& e)
            {
                status_text = e.what();
                status_color = k_danger;
            }
        };

        auto mark_dirty = [&]()
        {
            dirty = true;
            dirty_since_ms = SDL_GetTicks();
            status_text = "Saving...";
            status_color = k_warn;
        };

        auto choose = [&](Field& f, int index)
        {
            f.value = f.choices[index];
            if (config.refresh) config.refresh(fields, &f);
            mark_dirty();
        };

        auto dropdown_button = [&](const Field& f, const SDL_FRect& card)
        {
            float width = 86.f;
            for (const auto& choice : f.choices)
                width = std::max(width, text.measure(utf8(config.segment_label(f, choice)), 12, true) + 36.f);
            width = std::min(width, card.w * 0.56f);
            return SDL_FRect{card.x + card.w - width - 14.f, card.y + 10.f, width, 30.f};
        };

        auto set_slider = [&](Field& f, float val)
        {
            val = std::round((val - f.minimum) / f.step) * f.step + f.minimum;
            val = std::clamp(val, f.minimum, f.maximum);
            char buf[64];
            if (f.whole)
                std::snprintf(buf, sizeof(buf), "%d", int(std::lround(val)));
            else
                std::snprintf(buf, sizeof(buf), "%.2f", val);
            if (f.value != buf)
            {
                f.value = buf;
                mark_dirty();
            }
        };

        auto update_slider_from_mouse = [&](int idx, const SDL_FRect& bar, float mx)
        {
            auto& f = fields[idx];
            const float t = std::clamp((mx - bar.x) / std::max(1.f, bar.w), 0.f, 1.f);
            set_slider(f, f.minimum + t * (f.maximum - f.minimum));
        };

        auto browse = [&]()
        {
            static const SDL_DialogFileFilter filters[] = {
                {"Xbox disc images or extracted default.xbe", "iso;xiso;xbe"},
                {"All files", "*"},
            };
            SDL_ShowOpenFileDialog(on_disc_picked, &dialog_state, window, filters, 2, nullptr, false);
        };

        auto launch = [&]()
        {
            try
            {
                persist();
                const auto cmd = config.launch_command(fields);
                const auto args = split_quoted_command(cmd);
                activity_lines.clear();
                activity_lines.push_back("Launching game...");
                if (config.gamepad) config.gamepad(false);
                child.start(args, ChildKind::game);
                status_text = "Game running";
                status_color = k_accent;
            }
            catch (const std::exception& e)
            {
                status_text = e.what();
                status_color = k_danger;
            }
        };

        auto activate = [&](Field& f)
        {
            if (f.kind == Kind::toggle)
            {
                f.value = (f.value == "true") ? "false" : "true";
                if (f.value == "true" && !f.exclusive_with.empty())
                {
                    auto matches_key = [](const std::string& list, const std::string& key)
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
                    };
                    for (auto& other : fields)
                    {
                        if (&other != &f && other.section == f.section &&
                            matches_key(f.exclusive_with, other.key) &&
                            other.kind == Kind::toggle && other.value == "true")
                        {
                            other.value = "false";
                        }
                    }
                }
                if (config.refresh) config.refresh(fields, &f);
                mark_dirty();
            }
            else if (f.disclosure)
            {
                f.expanded = !f.expanded;
            }
            else if ((f.kind == Kind::action && config.action_command) ||
                     (f.kind == Kind::binding && config.binding_command))
            {
                try
                {
                    persist();
                    const bool binding = f.kind == Kind::binding;
                    const auto cmd = binding ? config.binding_command(f, fields) : config.action_command(f.key, fields);
                    if (config.gamepad) config.gamepad(false);
                    child.start(split_quoted_command(cmd), ChildKind::settings);
                    status_text = binding ? "Calibrating control..." : "Running tool...";
                    status_color = k_accent;
                }
                catch (const std::exception& e)
                {
                    status_text = e.what();
                    status_color = k_danger;
                }
            }
        };

        bool closing = false;
        for (;;)
        {
            SDL_GetWindowSize(window, &win_w, &win_h);
            const float header_h = 88.f;
            const float help_h = 46.f;
            const float dock_h = 74.f;
            const float footer_h = help_h + dock_h;
            const float content_x = 0.f;
            const float content_w = std::max(300.f, float(win_w));
            const float content_h = std::max(200.f, float(win_h) - header_h - footer_h);

            // Check async file picker result
            {
                std::lock_guard<std::mutex> lock(dialog_state.mutex);
                if (dialog_state.ready)
                {
                    dialog_state.ready = false;
                    const int di = find_disc_index();
                    if (di >= 0 && !dialog_state.chosen.empty())
                    {
                        fields[di].value = dialog_state.chosen;
                        persist();
                    }
                }
            }

            // Poll child process
            if (child.active())
            {
                bool exited = false;
                int code = 0;
                std::string msg;
                child.poll(activity_lines, msg, exited, code);
                if (exited)
                {
                    if (closing)
                        break;
                    if (child.kind == ChildKind::game && code && unsigned(code) == config.close_launcher_code)
                    {
                        if (dirty) persist();
                        if (!dirty) break;
                        continue;
                    }
                    dropdown = {};
                    pad_focus = -1;
                    status_text = msg;
                    status_color = code == 0 ? k_good : k_danger;
                    // Reload settings in case calibration changed wheel bindings.
                    try
                    {
                        fields = config.restore();
                    }
                    catch (...)
                    {
                    }
                }
            }

            if (dirty && SDL_GetTicks() - dirty_since_ms >= 350)
                persist();

            // Bottom horizontal dock geometry (Disc + Activity/Status + Maintenance + Play)
            const float dock_y = float(win_h) - dock_h + 8.f;
            const float dock_item_h = dock_h - 16.f;
            const float dock_pad = 22.f;
            const float dock_gap = 10.f;
            const float dock_usable = std::max(300.f, float(win_w) - dock_pad * 2.f);
            const float disc_w = std::clamp(dock_usable * 0.30f, 280.f, 370.f);
            const float play_w = std::clamp(dock_usable * 0.17f, 160.f, 220.f);
            const float maint_w = 132.f;
            const SDL_FRect disc_card{dock_pad, dock_y, disc_w, dock_item_h};
            const SDL_FRect browse_btn{disc_card.x + disc_card.w - 94.f, disc_card.y + 13.f, 84.f, 32.f};
            const SDL_FRect play_btn{float(win_w) - dock_pad - play_w, dock_y, play_w, dock_item_h};
            const SDL_FRect maint_btn{play_btn.x - dock_gap - maint_w, dock_y, maint_w, dock_item_h};
            const SDL_FRect activity_card{disc_card.x + disc_card.w + dock_gap, dock_y,
                                          std::max(120.f, maint_btn.x - dock_gap - (disc_card.x + disc_card.w + dock_gap)),
                                          dock_item_h};
            const SDL_FRect search_box{float(win_w) - 246.f, 10.f, 224.f, 32.f};

            // Build visible fields list
            std::vector<int> visible;
            const std::wstring q_low = lower(wide(search_query));
            for (int i = 0; i < int(fields.size()); ++i)
            {
                const auto& f = fields[i];
                if (f.kind == Kind::disc || f.preparation || !visible_setting(fields, f, !q_low.empty()))
                    continue;
                if (!q_low.empty())
                {
                    auto hay = lower(f.label + L" " + f.summary + L" " + wide(f.help + " " + f.key + " " + f.group) +
                                     L" " + config.sections[f.category].name);
                    for (const auto& parent : fields)
                        if (parent.disclosure && parent.key == f.group)
                            hay += L" " + lower(parent.label);
                    if (hay.find(q_low) == std::wstring::npos)
                        continue;
                }
                else if (f.category != active_section)
                {
                    continue;
                }
                visible.push_back(i);
            }
            std::stable_sort(visible.begin(), visible.end(),
                             [&](int a, int b)
                             {
                                 if (fields[a].category != fields[b].category)
                                     return fields[a].category < fields[b].category;
                                 return fields[a].rank < fields[b].rank;
                             });

            // Compute layout for cards (3 columns at default 1200px, dynamic 2-4 columns)
            std::vector<SDL_FRect> card_rects(visible.size());
            std::vector<HitBox> hits;
            const float pad = 22.f;
            const float gap = 12.f;
            const float inner_w = content_w - pad * 2.f;
            const int cols = std::clamp(int(inner_w / 340.f), 2, 4);
            const float col_w = (inner_w - gap * float(cols - 1)) / float(cols);
            float y = header_h + 16.f - scroll_y;
            int col = 0;
            float row_h = 0.f;

            for (size_t vi = 0; vi < visible.size(); ++vi)
            {
                const int fi = visible[vi];
                const auto& f = fields[fi];
                const bool segments = f.kind == Kind::choice && !f.dropdown;
                int span = 1;
                if (f.wide || (segments && f.choices.size() > 4))
                    span = cols;
                else if (segments && f.choices.size() >= 3)
                    span = std::min(2, cols);
                if (col > 0 && col + span > cols)
                {
                    y += row_h + gap;
                    col = 0;
                    row_h = 0.f;
                }
                const float w = col_w * float(span) + gap * float(span - 1);
                float h = 80.f;
                if (segments && f.choices.size() > 3)
                    h = 100.f;
                const float x = content_x + pad + float(col) * (col_w + gap);
                card_rects[vi] = {x, y, w, h};

                if (f.kind == Kind::toggle)
                {
                    hits.push_back({{x + w - 64.f, y + 24.f, 48.f, 26.f}, fi, -1, false});
                }
                else if (f.kind == Kind::choice && f.dropdown)
                {
                    hits.push_back({dropdown_button(f, card_rects[vi]), fi});
                }
                else if (segments)
                {
                    const int n = int(f.choices.size());
                    const bool stacked = n > 3;
                    const float bw_total = stacked ? (w - 28.f) : std::min(w * 0.56f, float(n) * 116.f);
                    const float bx0 = stacked ? (x + 14.f) : (x + w - bw_total - 14.f);
                    const float by = stacked ? (y + 56.f) : (y + 24.f);
                    const float seg_w = bw_total / float(std::max(1, n));
                    for (int ci = 0; ci < n; ++ci)
                        hits.push_back({{bx0 + ci * seg_w, by, seg_w - 2.f, 30.f}, fi, ci, false});
                }
                else if (f.kind == Kind::slider)
                {
                    hits.push_back({{x + 14.f, y + 52.f, w - 28.f, 18.f}, fi, -1, true});
                }
                else if (f.kind == Kind::text)
                {
                    hits.push_back({{x + 14.f, y + 44.f, w - 28.f, 28.f}, fi, -1, false});
                }
                else if (f.kind == Kind::action || f.kind == Kind::binding)
                {
                    hits.push_back({f.disclosure ? card_rects[vi] : SDL_FRect{x + w - 160.f, y + 22.f, 146.f, 32.f}, fi, -1, false});
                }

                row_h = std::max(row_h, h);
                col += span;
                if (col >= cols)
                {
                    y += row_h + gap;
                    col = 0;
                    row_h = 0.f;
                }
            }
            if (col > 0)
                y += row_h + gap;
            const float total_h = (y + scroll_y) - (header_h + 16.f) + 24.f;
            max_scroll = std::max(0.f, total_h - content_h);
            scroll_y = std::clamp(scroll_y, 0.f, max_scroll);

            // Nav tab rects (full width on tier 2 of header)
            std::vector<SDL_FRect> nav_rects(nav_count);
            int nav_size = 14;
            for (;;)
            {
                float nx = 22.f;
                for (int s = 0; s < nav_count; ++s)
                {
                    const std::string name = utf8(config.sections[s].name);
                    const float tw = text.measure(name, nav_size, true) + (nav_size == 14 ? 22.f : 10.f);
                    nav_rects[s] = {nx, 50.f, tw, 34.f};
                    nx += tw + 6.f;
                }
                if (nx - 6.f <= win_w - 22.f || nav_size == 10)
                    break;
                --nav_size;
            }

            // Events
            SDL_Event ev;
            while (SDL_PollEvent(&ev))
            {
                if (closing)
                    continue;
                if (ev.type == SDL_EVENT_QUIT ||
                    (ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED && ev.window.windowID == SDL_GetWindowID(window)))
                {
                    if (dirty)
                        persist();
                    closing = child.request_close();
                    if (!child.active())
                        break;

                    // Keep draining output and pumping events until waitpid reaps the child.
                    if (closing)
                        status_text = child.kind == ChildKind::cleanup ? "Waiting for cache cleanup..." : "Closing session...";
                    else
                    {
                        status_text = std::string("Cannot close session: ") + std::strerror(errno);
                        status_color = k_danger;
                    }
                    continue;
                }
                if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN || ev.type == SDL_EVENT_MOUSE_MOTION ||
                    ev.type == SDL_EVENT_MOUSE_WHEEL || ev.type == SDL_EVENT_KEY_DOWN)
                    pad_focus = -1;
                if (dropdown.field_index >= 0)
                {
                    // The menu owns input until dismissed, including clicks outside its bounds.
                    auto& f = fields[dropdown.field_index];
                    const int count = int(f.choices.size());
                    if (ev.type == SDL_EVENT_WINDOW_FOCUS_LOST || ev.type == SDL_EVENT_WINDOW_RESIZED ||
                        (ev.type == SDL_EVENT_KEY_DOWN && ev.key.key == SDLK_ESCAPE) || !field_enabled(f))
                    {
                        dropdown = {};
                    }
                    else if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN)
                    {
                        const int index = dropdown.item_at(ev.button.x, ev.button.y);
                        if (ev.button.button == SDL_BUTTON_LEFT && index >= 0)
                            choose(f, index);
                        dropdown = {};
                    }
                    else if (ev.type == SDL_EVENT_MOUSE_MOTION)
                    {
                        dropdown.cursor = dropdown.item_at(ev.motion.x, ev.motion.y);
                    }
                    else if (ev.type == SDL_EVENT_MOUSE_WHEEL && ev.wheel.y != 0.f)
                    {
                        const int step = ev.wheel.y > 0.f ? -1 : 1;
                        dropdown.first = std::clamp(dropdown.first + step, 0, count - dropdown.rows);
                        dropdown.cursor = dropdown.item_at(ev.wheel.mouse_x, ev.wheel.mouse_y);
                    }
                    else if (ev.type == SDL_EVENT_KEY_DOWN && (ev.key.key == SDLK_UP || ev.key.key == SDLK_DOWN))
                    {
                        const int step = ev.key.key == SDLK_UP ? -1 : 1;
                        dropdown.cursor = dropdown.cursor < 0 ? dropdown.first : std::clamp(dropdown.cursor + step, 0, count - 1);
                        dropdown.first = std::clamp(dropdown.first, dropdown.cursor - dropdown.rows + 1, dropdown.cursor);
                    }
                    else if (ev.type == SDL_EVENT_KEY_DOWN && ev.key.key == SDLK_RETURN && dropdown.cursor >= 0)
                    {
                        choose(f, dropdown.cursor);
                        dropdown = {};
                    }
                }
                else if (ev.type == SDL_EVENT_MOUSE_WHEEL)
                {
                    scroll_y = std::clamp(scroll_y - ev.wheel.y * 42.f, 0.f, max_scroll);
                }
                else if (ev.type == SDL_EVENT_MOUSE_MOTION)
                {
                    const float mx = ev.motion.x, my = ev.motion.y;
                    if (dragging_slider >= 0)
                    {
                        update_slider_from_mouse(dragging_slider, dragging_slider_rect, mx);
                    }
                    hovered_field = -1;
                    if (my >= header_h && my < float(win_h) - footer_h)
                    {
                        for (size_t vi = 0; vi < visible.size(); ++vi)
                        {
                            if (pt_in(card_rects[vi], mx, my))
                            {
                                hovered_field = visible[vi];
                                break;
                            }
                        }
                    }
                }
                else if (ev.type == SDL_EVENT_MOUSE_BUTTON_UP && ev.button.button == SDL_BUTTON_LEFT)
                {
                    dragging_slider = -1;
                }
                else if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN && ev.button.button == SDL_BUTTON_LEFT)
                {
                    const float mx = ev.button.x, my = ev.button.y;
                    if (focused_field != -2)
                    {
                        SDL_StopTextInput(window);
                        focused_field = -2;
                    }

                    if (pt_in(search_box, mx, my))
                    {
                        focused_field = -1;
                        SDL_StartTextInput(window);
                    }
                    else if (pt_in(browse_btn, mx, my) && !child.active())
                    {
                        browse();
                    }
                    else if (pt_in(play_btn, mx, my) && !child.active())
                    {
                        launch();
                    }
                    else if (pt_in(maint_btn, mx, my) && !child.active())
                    {
                        if (!confirm_cleanup)
                        {
                            confirm_cleanup = true;
                            status_text = "Click Clean Cache again to confirm deleting cached runtime files.";
                            status_color = k_warn;
                        }
                        else
                        {
                            confirm_cleanup = false;
                            try
                            {
                                child.start({executable().string(), "--clear-assets-confirmed"}, ChildKind::cleanup);
                                status_text = "Cleaning cache...";
                                status_color = k_warn;
                            }
                            catch (const std::exception& e)
                            {
                                status_text = e.what();
                                status_color = k_danger;
                            }
                        }
                    }
                    else
                    {
                        confirm_cleanup = false;
                        // Nav tabs
                        bool handled = false;
                        for (int s = 0; s < nav_count; ++s)
                        {
                            if (pt_in(nav_rects[s], mx, my))
                            {
                                active_section = s;
                                scroll_y = 0.f;
                                search_query.clear();
                                handled = true;
                                break;
                            }
                        }
                        // Controls inside content viewport
                        if (!handled && my >= header_h && my < float(win_h) - footer_h)
                        {
                            for (const auto& hb : hits)
                            {
                                if (!pt_in(hb.rect, mx, my))
                                    continue;
                                auto& f = fields[hb.field_index];
                                if (!field_enabled(f))
                                    break;
                                if (f.kind == Kind::choice && f.dropdown)
                                {
                                    hovered_field = hb.field_index;
                                    dropdown.open(hb, f, header_h, float(win_h) - footer_h);
                                }
                                else if (f.kind == Kind::choice && hb.choice_index >= 0)
                                {
                                    choose(f, hb.choice_index);
                                }
                                else if (f.kind == Kind::slider && hb.is_slider)
                                {
                                    dragging_slider = hb.field_index;
                                    dragging_slider_rect = hb.rect;
                                    update_slider_from_mouse(hb.field_index, hb.rect, mx);
                                }
                                else if (f.kind == Kind::text)
                                {
                                    focused_field = hb.field_index;
                                    SDL_StartTextInput(window);
                                }
                                else
                                    activate(f);
                                break;
                            }
                        }
                    }
                }
                else if (ev.type == SDL_EVENT_TEXT_INPUT)
                {
                    if (focused_field == -1)
                    {
                        search_query += ev.text.text;
                        scroll_y = 0.f;
                    }
                    else if (focused_field >= 0)
                    {
                        auto& f = fields[focused_field];
                        if (f.text_limit == 0 || f.value.size() + std::strlen(ev.text.text) <= f.text_limit)
                        {
                            f.value += ev.text.text;
                            mark_dirty();
                        }
                    }
                }
                else if (ev.type == SDL_EVENT_KEY_DOWN)
                {
                    if (ev.key.key == SDLK_ESCAPE)
                    {
                        if (focused_field != -2)
                        {
                            SDL_StopTextInput(window);
                            focused_field = -2;
                        }
                    }
                    else if (ev.key.key == SDLK_BACKSPACE)
                    {
                        auto pop_utf8 = [](std::string& s)
                        {
                            if (s.empty())
                                return;
                            s.pop_back();
                            while (!s.empty() && (static_cast<unsigned char>(s.back()) & 0xC0) == 0x80)
                                s.pop_back();
                        };
                        if (focused_field == -1)
                        {
                            pop_utf8(search_query);
                            scroll_y = 0.f;
                        }
                        else if (focused_field >= 0)
                        {
                            pop_utf8(fields[focused_field].value);
                            mark_dirty();
                        }
                    }
                    else if (ev.key.key == SDLK_RETURN && focused_field >= 0)
                    {
                        SDL_StopTextInput(window);
                        focused_field = -2;
                        persist();
                    }
                }
            }

            if (closing && !child.active())
                break;

            const bool pad_active = !closing && !child.active() && SDL_GetKeyboardFocus() == window;
            const auto pad_input = config.gamepad ? config.gamepad(pad_active) : PadInput{};
            const auto key = pad_input.pressed;
            if (key != PadButton::none || focus_first)
            {
                confirm_cleanup = false;
                if (focused_field != -2)
                {
                    SDL_StopTextInput(window);
                    focused_field = -2;
                }
                dropdown = {};
                hovered_field = -1;
                if (key == PadButton::previous || key == PadButton::next)
                {
                    const int step = key == PadButton::next ? 1 : -1;
                    active_section = (active_section + step + nav_count) % nav_count;
                    search_query.clear();
                    scroll_y = 0;
                    pad_focus = -1;
                    focus_first = true;
                    continue; // Recompute cards for the new section first.
                }
                if (key == PadButton::back)
                    pad_focus = -1;
                else if (key == PadButton::play || (key == PadButton::confirm && pad_focus < 0))
                {
                    const int disc = find_disc_index();
                    if (disc < 0 || fields[disc].value.empty()) browse();
                    else launch();
                }
                else if (focus_first || key == PadButton::up || key == PadButton::down)
                {
                    const int step = key == PadButton::up ? -1 : 1;
                    int pos = int(std::find(visible.begin(), visible.end(), pad_focus) - visible.begin());
                    if (pos == int(visible.size())) pos = step < 0 ? pos : -1;
                    for (pos += step; pos >= 0 && pos < int(visible.size()); pos += step)
                    {
                        const auto& f = fields[visible[pos]];
                        if (f.kind == Kind::notice || f.kind == Kind::text || !field_enabled(f)) continue;
                        pad_focus = visible[pos];
                        const auto& r = card_rects[pos];
                        scroll_y += std::min(0.f, r.y - header_h - 8.f) +
                                    std::max(0.f, r.y + r.h - header_h - content_h + 8.f);
                        scroll_y = std::clamp(scroll_y, 0.f, max_scroll);
                        break;
                    }
                }
                else if (pad_focus >= 0 && field_enabled(fields[pad_focus]))
                {
                    auto& f = fields[pad_focus];
                    const int step = key == PadButton::left ? -1 : key == PadButton::right ? 1 : 0;
                    if (f.kind == Kind::choice)
                    {
                        const int pos = int(std::find(f.choices.begin(), f.choices.end(), f.value) - f.choices.begin());
                        const int n = int(f.choices.size());
                        choose(f, step ? std::clamp(pos + step, 0, n - 1) : (pos + 1) % n);
                    }
                    else if (step && f.kind == Kind::slider)
                        set_slider(f, float(std::atof(f.value.c_str())) + step * f.step);
                    else if (!step || (f.kind == Kind::toggle && (f.value == "true") != (step > 0)) ||
                             (f.disclosure && f.expanded != (step > 0)))
                        activate(f);
                }
                focus_first = false;
            }
            if (pad_focus >= 0) hovered_field = pad_focus;

            // Render frame
            fill_rect(renderer, {0, 0, float(win_w), float(win_h)}, k_bg);

            // Full-width top header bar (brand + search + nav tabs)
            fill_rect(renderer, {0, 0, float(win_w), header_h}, k_sidebar);
            fill_rect(renderer, {0, header_h - 1.f, float(win_w), 1.f}, k_border);
            const std::string wm = utf8(config.wordmark ? config.wordmark : L"GAME");
            const std::string sub = utf8(config.subtitle ? config.subtitle : L"NATIVE");
            text.draw(wm, 22.f, 8.f, 22, k_ink, true, 320.f);
            text.draw(sub + "  NATIVE PC", 22.f, 32.f, 11, k_accent, true, 320.f);
            for (int s = 0; s < nav_count; ++s)
            {
                const bool active = (s == active_section) && search_query.empty();
                fill_rect(renderer, nav_rects[s], active ? k_selected_fill : k_sidebar);
                if (active)
                    fill_rect(renderer, {nav_rects[s].x, nav_rects[s].y + nav_rects[s].h - 2.f, nav_rects[s].w, 2.f}, k_accent);
                text.draw_centered(utf8(config.sections[s].name), nav_rects[s], nav_size, active ? k_ink : k_muted, active);
            }
            fill_rect(renderer, search_box, k_field_fill);
            stroke_rect(renderer, search_box, focused_field == -1 ? k_accent : k_border);
            if (search_query.empty())
                text.draw("Search settings...", search_box.x + 10.f, search_box.y + 8.f, 13, k_faint);
            else
                text.draw(search_query + (focused_field == -1 ? "|" : ""), search_box.x + 10.f, search_box.y + 8.f, 13,
                          k_ink, false, search_box.w - 20.f);

            // Scrollable cards viewport
            SDL_Rect clip{int(content_x), int(header_h), int(content_w), int(content_h)};
            SDL_SetRenderClipRect(renderer, &clip);
            for (size_t vi = 0; vi < visible.size(); ++vi)
            {
                const int fi = visible[vi];
                const auto& f = fields[fi];
                const auto& rc = card_rects[vi];
                if (rc.y + rc.h < header_h || rc.y > float(win_h) - footer_h)
                    continue;
                const bool en = field_enabled(f);
                const bool hov = en && (hovered_field == fi);
                fill_rect(renderer, rc, en ? (hov ? k_surface_hover : k_surface) : k_field_fill);
                if (f.caution)
                {
                    fill_rect(renderer, rc, k_warn, 30);
                    fill_rect(renderer, {rc.x, rc.y, 5.f, rc.h}, k_warn);
                }
                stroke_rect(renderer, rc, f.caution ? k_warn : hov ? k_accent_blue : k_border);

                const uint8_t alpha = en ? 255 : 105;
                std::string sum = utf8(config.summary(f));
                if (sum.empty())
                    sum = utf8(f.summary);
                if (f.kind == Kind::choice && f.dropdown)
                {
                    const auto button = dropdown_button(f, rc);
                    const bool open = dropdown.field_index == fi;
                    text.draw(utf8(f.label), rc.x + 14.f, rc.y + 16.f, 14, f.caution ? k_warn : en ? k_ink : k_muted, true,
                              rc.w - button.w - 36.f, alpha);
                    text.draw(sum, rc.x + 14.f, rc.y + 48.f, 12, f.caution ? k_ink : en ? k_muted : k_faint, false, rc.w - 28.f, alpha);
                    fill_rect(renderer, button, open ? k_selected_fill : k_field_fill, alpha);
                    stroke_rect(renderer, button, open ? k_accent : k_border, alpha);
                    const uint32_t ink = en ? k_accent : k_muted;
                    text.draw_centered(utf8(config.segment_label(f, f.value)),
                                       {button.x, button.y, button.w - 20.f, button.h}, 12, ink, true, alpha);
                    const float cx = button.x + button.w - 14.f, cy = button.y + button.h * 0.5f;
                    const float dy = open ? -2.f : 2.f;
                    set_color(renderer, ink, alpha);
                    SDL_RenderLine(renderer, cx - 4.f, cy - dy, cx, cy + dy);
                    SDL_RenderLine(renderer, cx, cy + dy, cx + 4.f, cy - dy);
                    continue;
                }
                float text_max = rc.w - 28.f;
                if (f.kind == Kind::toggle)
                    text_max = rc.w - 86.f;
                else if (f.kind == Kind::choice && f.choices.size() <= 3)
                {
                    const float bw_total = std::min(rc.w * 0.56f, float(f.choices.size()) * 116.f);
                    text_max = std::max(80.f, rc.w - bw_total - 36.f);
                }
                else if (f.kind == Kind::action || f.kind == Kind::binding)
                {
                    text_max = rc.w - 182.f;
                }
                text.draw(utf8(f.label), rc.x + 14.f, rc.y + 12.f, 14, f.caution ? k_warn : en ? k_ink : k_muted, true, text_max, alpha);

                if (f.kind != Kind::text && f.kind != Kind::slider)
                    text.draw(sum, rc.x + 14.f, rc.y + 38.f, 12, f.caution ? k_ink : en ? k_muted : k_faint, false, text_max, alpha);

                if (f.kind == Kind::toggle)
                {
                    const bool on = en && (f.value == "true");
                    SDL_FRect track{rc.x + rc.w - 64.f, rc.y + 24.f, 48.f, 26.f};
                    fill_rect(renderer, track, on ? k_accent : k_track_off, alpha);
                    SDL_FRect knob{on ? (track.x + track.w - 22.f) : (track.x + 4.f), track.y + 4.f, 18.f, 18.f};
                    fill_rect(renderer, knob, en ? k_ink : k_muted, alpha);
                }
                else if (f.kind == Kind::choice)
                {
                    const int n = int(f.choices.size());
                    const bool stacked = n > 3;
                    const float bw_total = stacked ? (rc.w - 28.f) : std::min(rc.w * 0.56f, float(n) * 116.f);
                    const float bx0 = stacked ? (rc.x + 14.f) : (rc.x + rc.w - bw_total - 14.f);
                    const float by = stacked ? (rc.y + 58.f) : (rc.y + 24.f);
                    const float seg_w = bw_total / float(std::max(1, n));
                    for (int ci = 0; ci < n; ++ci)
                    {
                        SDL_FRect sb{bx0 + ci * seg_w, by, seg_w - 2.f, 30.f};
                        const bool sel = (f.choices[ci] == f.value);
                        const uint32_t bg = sel ? (en ? k_accent : k_track_off) : k_field_fill;
                        const uint32_t bd = sel ? (en ? k_accent : k_border) : k_border;
                        const uint32_t fg = sel ? (en ? k_bg : k_muted) : (en ? k_soft_ink : k_faint);
                        fill_rect(renderer, sb, bg, alpha);
                        stroke_rect(renderer, sb, bd, alpha);
                        const std::string lbl = utf8(config.segment_label(f, f.choices[ci]));
                        text.draw_centered(lbl, sb, 12, fg, sel && en, alpha);
                    }
                }
                else if (f.kind == Kind::slider)
                {
                    const std::string val_txt = utf8(config.slider_text(f));
                    const float vw = text.measure(val_txt, 13, true);
                    text.draw(val_txt, rc.x + rc.w - vw - 14.f, rc.y + 12.f, 13, k_accent, true, 0.f, alpha);
                    float cur = f.minimum;
                    try
                    {
                        cur = std::stof(f.value);
                    }
                    catch (...)
                    {
                    }
                    const float t = std::clamp((cur - f.minimum) / std::max(1e-5f, f.maximum - f.minimum), 0.f, 1.f);
                    SDL_FRect bar{rc.x + 14.f, rc.y + 58.f, rc.w - 28.f, 6.f};
                    fill_rect(renderer, bar, k_track_off, alpha);
                    fill_rect(renderer, {bar.x, bar.y, bar.w * t, bar.h}, k_accent, alpha);
                    fill_rect(renderer, {bar.x + bar.w * t - 6.f, bar.y - 5.f, 12.f, 16.f}, k_ink, alpha);
                }
                else if (f.kind == Kind::text)
                {
                    SDL_FRect tb{rc.x + 14.f, rc.y + 44.f, rc.w - 28.f, 28.f};
                    fill_rect(renderer, tb, k_field_fill, alpha);
                    stroke_rect(renderer, tb, focused_field == fi ? k_accent : k_border, alpha);
                    const std::string shown = f.value.empty() ? utf8(f.placeholder) : (f.value + (focused_field == fi ? "|" : ""));
                    text.draw(shown, tb.x + 8.f, tb.y + 6.f, 13, f.value.empty() ? k_faint : k_ink, false, tb.w - 16.f, alpha);
                }
                else if (f.kind == Kind::action || f.kind == Kind::binding)
                {
                    SDL_FRect bb{rc.x + rc.w - 160.f, rc.y + 22.f, 146.f, 32.f};
                    fill_rect(renderer, bb, k_selected_fill, alpha);
                    stroke_rect(renderer, bb, k_border, alpha);
                    const std::string lbl = (f.kind == Kind::binding && config.binding_text)
                                                ? utf8(config.binding_text(f))
                                                : f.disclosure ? (f.expanded ? "Hide" : "Show") : utf8(f.action_label);
                    text.draw_centered(lbl, bb, 12, k_ink, true, alpha);
                }
            }
            // Draw the list last so the next card cannot paint over it.
            if (dropdown.field_index >= 0)
            {
                const auto& f = fields[dropdown.field_index];
                const auto& menu = dropdown.rect;
                fill_rect(renderer, {menu.x + 3.f, menu.y + 4.f, menu.w, menu.h}, 0, 110);
                fill_rect(renderer, menu, k_surface);
                for (int i = 0; i < dropdown.rows; ++i)
                {
                    const int index = dropdown.first + i;
                    const auto& choice = f.choices[index];
                    const bool selected = f.value == choice;
                    const SDL_FRect row{menu.x, menu.y + i * Dropdown::row_h, menu.w, Dropdown::row_h};
                    if (index == dropdown.cursor)
                        fill_rect(renderer, row, k_selected_fill);
                    if (selected)
                        fill_rect(renderer, {row.x, row.y + 5.f, 3.f, row.h - 10.f}, k_accent);
                    text.draw_centered(utf8(config.segment_label(f, choice)), row, 12, selected ? k_accent : k_ink, selected);
                }
                if (dropdown.rows < int(f.choices.size()))
                {
                    const float scale = menu.h / float(f.choices.size());
                    fill_rect(renderer, {menu.x + menu.w - 5.f, menu.y + dropdown.first * scale,
                                         3.f, dropdown.rows * scale}, k_muted);
                }
                stroke_rect(renderer, menu, k_accent);
            }
            SDL_SetRenderClipRect(renderer, nullptr);

            // Help bar + horizontal bottom dock
            const float fy = float(win_h) - footer_h;
            fill_rect(renderer, {0, fy, float(win_w), help_h}, k_bg);
            fill_rect(renderer, {0, fy, float(win_w), 1.f}, k_border);
            std::string help_line = (hovered_field >= 0 && !fields[hovered_field].help.empty())
                                        ? fields[hovered_field].help
                                        : utf8(config.sections[active_section].note);
            text.draw(help_line, 22.f, fy + 14.f, 12, k_soft_ink, false, float(win_w) - 44.f);

            const float dock_top = float(win_h) - dock_h;
            fill_rect(renderer, {0, dock_top, float(win_w), dock_h}, k_sidebar);
            fill_rect(renderer, {0, dock_top, float(win_w), 1.f}, k_border);

            // Disc card
            fill_rect(renderer, disc_card, k_surface);
            stroke_rect(renderer, disc_card, k_border);
            const int di = find_disc_index();
            const std::string disc_path = (di >= 0) ? fields[di].value : "";
            const bool disc_ok = !disc_path.empty() && std::filesystem::is_regular_file(disc_path);
            const std::string disc_label = disc_path.empty()
                                               ? "No disc selected"
                                               : std::filesystem::path(disc_path).filename().string();
            const float disc_text_w = std::max(80.f, browse_btn.x - disc_card.x - 20.f);
            text.draw(disc_ok ? "GAME DISC  ·  Ready" : "GAME DISC  ·  Not found", disc_card.x + 12.f, disc_card.y + 8.f,
                      11, disc_ok ? k_good : k_warn, true, disc_text_w);
            text.draw(disc_label, disc_card.x + 12.f, disc_card.y + 28.f, 13, disc_ok ? k_ink : k_warn, true, disc_text_w);
            fill_rect(renderer, browse_btn, k_selected_fill);
            stroke_rect(renderer, browse_btn, k_border);
            text.draw_centered(disc_ok ? "Change" : "Choose", browse_btn, 12, k_ink, true);

            // Activity & status card
            fill_rect(renderer, activity_card, k_surface);
            stroke_rect(renderer, activity_card, k_border);
            text.draw(status_text, activity_card.x + 12.f, activity_card.y + 8.f, 12, status_color, true, activity_card.w - 24.f);
            if (activity_lines.empty())
                text.draw("Launch output and asset preparation progress appear here.", activity_card.x + 12.f,
                          activity_card.y + 30.f, 11, k_faint, false, activity_card.w - 24.f);
            else
                text.draw(activity_lines.back(), activity_card.x + 12.f, activity_card.y + 30.f, 11, k_soft_ink, false,
                          activity_card.w - 24.f);

            // Maintenance cleanup button
            fill_rect(renderer, maint_btn, confirm_cleanup ? k_danger : k_surface);
            stroke_rect(renderer, maint_btn, confirm_cleanup ? k_danger : k_border);
            text.draw_centered(confirm_cleanup ? "Confirm Clean" : "Clean Cache", maint_btn, 12,
                               confirm_cleanup ? k_bg : k_soft_ink, true);

            // Play button
            const uint32_t play_bg = child.active() ? k_selected_fill : (disc_ok ? k_accent : k_track_off);
            const uint32_t play_fg = child.active() ? k_soft_ink : (disc_ok ? k_bg : k_muted);
            fill_rect(renderer, play_btn, play_bg);
            const auto play_text = pad_input.confirm && pad_focus < 0 ?
                utf8(std::wstring(1, pad_input.confirm)) + "   PLAY" : "LAUNCH GAME";
            text.draw_centered(child.active() ? "RUNNING..." : play_text, play_btn, 15, play_fg, true);

            SDL_RenderPresent(renderer);
        }

        SDL_DestroyRenderer(renderer);
        SDL_DestroyWindow(window);
        return 0;
    }
    catch (const std::exception& e)
    {
        std::fprintf(stderr, "Launcher error: %s\n", e.what());
        return 1;
    }
}
} // namespace recompilation_launcher
