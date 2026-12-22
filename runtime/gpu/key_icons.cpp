// Keyboard and mouse icons (see key_icons.h).
#include "key_icons.h"
#include "vestroia.h"

#include <string>

namespace rt::gpu::icons
{
    namespace
    {
        namespace keys = vestroia::keys;
        using kbm::Context;

        constexpr Rgb kCap{ 238, 241, 246 };   // top of a key, body of the mouse
        constexpr Rgb kSide{ 168, 178, 196 };  // its front edge
        constexpr Rgb kInk{ 24, 28, 40 };
        constexpr Rgb kLit{ 222, 32, 42 };     // the mouse button to press
        constexpr Rgb kWhite{ 255, 255, 255 };

        KeyArt One(const keys::Bindings& b, keys::Action a)
        {
            KeyArt r;
            const keys::Key k = b.key[a][0] ? b.key[a][0] : b.key[a][1];
            if (!k)
                return r;
            if (k & keys::kMouse)
            {
                r.kind = KeyArt::MouseButton;
                r.button = uint8_t(k & 0xF);
                return r;
            }
            r.kind = KeyArt::Keys;
            r.count = 1;
            r.key[0] = k;
            return r;
        }

        // Several keys in one picture; `slot`: the player's first or second choice (letters or arrows).
        KeyArt Many(const keys::Bindings& b, std::initializer_list<keys::Action> actions, int slot = 0)
        {
            KeyArt r;
            for (keys::Action a : actions)
            {
                keys::Key k = b.key[a][slot] ? b.key[a][slot] : b.key[a][slot ^ 1];
                if (k & keys::kMouse)
                    k = b.key[a][slot ^ 1] & keys::kMouse ? keys::Key(0) : b.key[a][slot ^ 1];
                r.key[r.count++] = k;
            }
            r.kind = KeyArt::Keys;
            return r;
        }

        KeyArt Mouse(KeyArt::Kind kind, int button = 0)
        {
            KeyArt r;
            r.kind = kind;
            r.button = uint8_t(button);
            return r;
        }

        // ---- shapes, in fractions of a key `w` x `h` at (x, y) ----
        struct Rect
        {
            float x, y, w, h;
            float cx() const { return x + w / 2; }
            float cy() const { return y + h / 2; }
        };

        float Triangle(float px, float py, float ax, float ay, float bx, float by, float cx, float cy)
        {
            auto side = [](float px, float py, float ax, float ay, float bx, float by) { return (px - bx) * (ay - by) - (ax - bx) * (py - by); };
            const float d1 = side(px, py, ax, ay, bx, by), d2 = side(px, py, bx, by, cx, cy), d3 = side(px, py, cx, cy, ax, ay);
            return !((d1 < 0 || d2 < 0 || d3 < 0) && (d1 > 0 || d2 > 0 || d3 > 0)) ? -1.0f : 1.0f;
        }

        // Arrow of length 2 * r pointing up (0), right (1), down (2), left (3), with a tail.
        bool InArrow(float px, float py, float cx, float cy, float r, int way, float thick)
        {
            const float dx = px - cx, dy = py - cy;
            const float u = way == 0 ? -dy : way == 1 ? dx : way == 2 ? dy : -dx, v = way == 0 || way == 2 ? dx : dy;
            if (u > r || u < -r)
                return false;
            const float head = r * 0.95f;
            return u > r - head ? std::abs(v) <= (r - u) / head * r * 0.85f : std::abs(v) <= thick;
        }

        std::wstring Wide(const std::string& s)
        {
            std::wstring w(size_t(MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), nullptr, 0)), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), w.data(), int(w.size()));
            return w;
        }

        // What is printed on the key. The common ones have a symbol, readable even at 20 pixels.
        void Legend(Canvas& c, const Box& clip, const Rect& r, keys::Key k)
        {
            const float m = std::min(r.w, r.h), cx = r.cx(), cy = r.cy(), t = std::max(0.9f, m * 0.055f);
            switch (k)
            {
            case 0x148: case 0x14D: case 0x150: case 0x14B: // arrows
            {
                const int way = k == 0x148 ? 0 : k == 0x14D ? 1 : k == 0x150 ? 2 : 3;
                Fill(c, clip, kInk, [&](float x, float y) { return InArrow(x, y, cx, cy, m * 0.27f, way, m * 0.07f); });
                return;
            }
            case 0x1C: // Enter: down, then left
            {
                const float s = m * 0.26f;
                Fill(c, clip, kInk, [&](float x, float y) {
                    return SegmentDistance(x, y, cx + s, cy - s, cx + s, cy + s * 0.45f) < t || SegmentDistance(x, y, cx + s, cy + s * 0.45f, cx - s * 0.4f, cy + s * 0.45f) < t ||
                           Triangle(x, y, cx - s * 1.15f, cy + s * 0.45f, cx - s * 0.2f, cy - s * 0.35f, cx - s * 0.2f, cy + s * 1.25f) < 0;
                });
                return;
            }
            case 0x2A: case 0x36: // Shift: hollow arrow
            {
                const float s = m * 0.30f;
                auto in = [&](float x, float y, float g) {
                    return Triangle(x, y, cx, cy - s - g * 1.3f, cx - s - g * 2.1f, cy + s * 0.1f + g, cx + s + g * 2.1f, cy + s * 0.1f + g) < 0 ||
                           (std::abs(x - cx) < s * 0.45f + g && y >= cy && y < cy + s * 0.85f + g);
                };
                Fill(c, clip, kInk, [&](float x, float y) { return in(x, y, 0); });
                if (m > 26)
                    Fill(c, clip, kCap, [&](float x, float y) { return in(x, y, -t * 1.5f); });
                return;
            }
            case 0x0F: // Tab: arrow against a bar
            {
                const float s = m * 0.28f;
                Fill(c, clip, kInk, [&](float x, float y) {
                    return SegmentDistance(x, y, cx - s * 1.1f, cy, cx + s * 0.3f, cy) < t || SegmentDistance(x, y, cx + s * 1.1f, cy - s * 0.8f, cx + s * 1.1f, cy + s * 0.8f) < t ||
                           Triangle(x, y, cx + s * 0.95f, cy, cx + s * 0.1f, cy - s * 0.75f, cx + s * 0.1f, cy + s * 0.75f) < 0;
                });
                return;
            }
            case 0x0E: // Backspace: arrow to the left
            {
                const float s = m * 0.30f;
                Fill(c, clip, kInk, [&](float x, float y) {
                    return SegmentDistance(x, y, cx - s * 0.5f, cy, cx + s, cy) < t * 1.1f || Triangle(x, y, cx - s * 1.1f, cy, cx - s * 0.1f, cy - s * 0.8f, cx - s * 0.1f, cy + s * 0.8f) < 0;
                });
                return;
            }
            case 0x39: // space bar
                if (r.h < 40 || r.w < 90) // no room for the word
                {
                    const float s = r.w * 0.28f, up = m * 0.16f, y0 = cy + m * 0.10f;
                    Fill(c, clip, kInk, [&](float x, float y) {
                        return SegmentDistance(x, y, cx - s, y0, cx + s, y0) < t * 1.1f || SegmentDistance(x, y, cx - s, y0, cx - s, y0 - up) < t * 1.1f ||
                               SegmentDistance(x, y, cx + s, y0, cx + s, y0 - up) < t * 1.1f;
                    });
                    return;
                }
                break;
            }
            std::wstring text = Wide(keys::KeyName(k));
            CharUpperBuffW(text.data(), DWORD(text.size()));
            const bool letter = text.size() == 1;
            Text(c, text.c_str(), cx, cy, std::max(3, int(r.w * 0.82f)), std::max(4, int(m * (letter ? 0.56f : text.size() <= 3 ? 0.40f : 0.30f))), kInk);
        }

        void Key(Canvas& c, const Box& clip, const Rect& r, keys::Key k)
        {
            const float m = std::min(r.w, r.h), line = std::max(0.8f, m * 0.05f), lip = m * 0.13f, corner = m * 0.20f;
            const float x0 = r.x + line, y0 = r.y + line, x1 = r.x + r.w - line, y1 = r.y + r.h - line;
            Fill(c, clip, kDark, [&](float x, float y) { return InRoundRect(x, y, x0, y0, x1, y1, corner, corner, line); });
            Fill(c, clip, kSide, [&](float x, float y) { return InRoundRect(x, y, x0, y0, x1, y1, corner, corner); });
            Fill(c, clip, kCap, [&](float x, float y) { return InRoundRect(x, y, x0, y0, x1, y1 - lip, corner, corner); });
            if (k)
                Legend(c, clip, Rect{ x0, y0, x1 - x0, y1 - lip - y0 }, k);
        }

        // Mouse from above, as tall as `r`.
        void MouseBody(Canvas& c, const Box& clip, const Rect& r, int lit, bool wheel)
        {
            const float h = r.h, w = std::min(r.w, h * 0.70f), line = std::max(0.8f, h * 0.045f);
            const float x0 = r.cx() - w / 2 + line, x1 = r.cx() + w / 2 - line, y0 = r.y + line, y1 = r.y + h - line, cx = r.cx();
            const float top = (x1 - x0) * 0.46f, bottom = (x1 - x0) * 0.5f, split = y0 + (y1 - y0) * 0.44f;
            auto body = [&](float x, float y, float g) { return InRoundRect(x, y, x0, y0, x1, y1, top, bottom, g); };
            Fill(c, clip, kDark, [&](float x, float y) { return body(x, y, line); });
            Fill(c, clip, kCap, [&](float x, float y) { return body(x, y, 0); });
            if (lit == 1 || lit == 2)
                Fill(c, clip, kLit, [&](float x, float y) { return body(x, y, 0) && y < split && (lit == 1 ? x < cx : x > cx); });
            Fill(c, clip, kDark, [&](float x, float y) {
                return body(x, y, 0) && (std::abs(y - split) < line * 0.5f || (y < split && std::abs(x - cx) < line * 0.5f));
            });
            const float ww = std::max(1.0f, w * 0.09f), wy0 = y0 + (split - y0) * 0.28f, wy1 = y0 + (split - y0) * 0.80f;
            const bool hot = wheel || lit == 3;
            const float g = hot ? std::max(1.0f, w * 0.05f) : 0;
            Fill(c, clip, kDark, [&](float x, float y) { return InRoundRect(x, y, cx - ww - g, wy0 - g, cx + ww + g, wy1 + g, ww, ww, line * 0.6f); });
            Fill(c, clip, hot ? kLit : kSide, [&](float x, float y) { return InRoundRect(x, y, cx - ww - g, wy0 - g, cx + ww + g, wy1 + g, ww, ww); });
            if (lit >= 4) // side buttons
                Fill(c, clip, kLit, [&](float x, float y) {
                    const float at = split + (y1 - split) * (lit == 4 ? 0.42f : 0.14f);
                    return body(x, y, 0) && x < x0 + w * 0.22f && std::abs(y - at) < h * 0.055f;
                });
        }

        void Arrow(Canvas& c, const Box& clip, float cx, float cy, float r, int way)
        {
            const float line = std::max(0.8f, r * 0.28f);
            auto in = [&](float x, float y, float g) { return InArrow(x, y, cx, cy, r + g, way, 0); };
            Fill(c, clip, kDark, [&](float x, float y) { return in(x, y, line); });
            Fill(c, clip, kWhite, [&](float x, float y) { return in(x, y, 0); });
        }
    }

    KeyArt Resolve(Glyph glyph, Context context, const keys::Bindings& k, bool mouse)
    {
        const bool steers = context == Context::Drive || context == Context::Power;
        const bool choosing = context == Context::Pick || context == Context::Gate;
        const auto Left = Mouse(KeyArt::MouseButton, 1), Right = Mouse(KeyArt::MouseButton, 2), Middle = Mouse(KeyArt::MouseButton, 3),
                   Move = Mouse(KeyArt::MouseMove), Shake = Mouse(KeyArt::MouseShake), Wheel = Mouse(KeyArt::MouseWheel);
        switch (glyph)
        {
        case Glyph::Cross:
            switch (context)
            {
            case Context::Aim: return mouse ? Left : One(k, keys::Lock);
            case Context::Timing: return mouse ? Right : One(k, keys::Hit);
            default: return mouse ? Left : One(k, keys::Ok);
            }
        case Glyph::Circle: return mouse && context != Context::Aim ? Right : One(k, keys::Back);
        case Glyph::Square: return context != Context::Timing ? One(k, keys::X) : mouse ? Left : One(k, keys::Hit2);
        case Glyph::Triangle: return mouse && context == Context::Aim ? Middle : One(k, keys::Y);
        case Glyph::L1: return mouse && choosing ? Wheel : One(k, keys::LB);
        case Glyph::R1: return mouse && choosing ? Wheel : One(k, keys::RB);
        case Glyph::L2: return mouse ? Right : One(k, keys::Brake);
        case Glyph::R2:
            return mouse ? Left : One(k, context == Context::Drive ? keys::Gas : context == Context::Shooting ? keys::Hit : keys::Power);
        case Glyph::Share: return One(k, keys::Select);
        case Glyph::Options: return One(k, keys::Start);
        case Glyph::StickL:
        case Glyph::LabelL:
            switch (context)
            {
            case Context::Aim:
            case Context::Intercept: return mouse ? Move : Many(k, { keys::AimUp, keys::AimLeft, keys::AimDown, keys::AimRight });
            case Context::Drive: return mouse ? Move : Many(k, { keys::SteerLeft, keys::SteerRight });
            case Context::PowerBattle: return mouse ? Shake : Many(k, { keys::LLeft, keys::LRight });
            case Context::Timing: return mouse ? Middle : Many(k, { keys::LUp, keys::LLeft, keys::LDown, keys::LRight });
            case Context::Shooting: return mouse ? Move : Many(k, { keys::LUp, keys::LLeft, keys::LDown, keys::LRight });
            default: return mouse ? Move : Many(k, { keys::Up, keys::Left, keys::Down, keys::Right });
            }
        // The stick of the Power Battle moves by itself over its socket: the keys stay in the place of the socket, the
        // mouse moves in the place of the stick.
        case Glyph::StickBase: return mouse ? Mouse(KeyArt::Clear) : Resolve(Glyph::StickL, context, k, false);
        case Glyph::StickTop: return Mouse(mouse ? KeyArt::MouseButton : KeyArt::Clear);
        // Steering with the keys: the four of them, large, in the place of the arrows and the ball; RT is one of them.
        // The panel opens while the throw is still ending.
        case Glyph::SteerArrows:
            return steers && !mouse ? Many(k, { keys::Gas, keys::SteerLeft, keys::Brake, keys::SteerRight }) : KeyArt{};
        case Glyph::SteerBall: return steers && !mouse ? Mouse(KeyArt::Clear) : KeyArt{};
        case Glyph::SteerGas: return context == Context::Drive && !mouse ? Mouse(KeyArt::Clear) : Resolve(Glyph::R2, context, k, mouse);
        case Glyph::StickR:
            switch (context)
            {
            case Context::Drive: return mouse ? Move : Many(k, { keys::SharpLeft, keys::SharpRight });
            case Context::PowerBattle: return mouse ? Shake : Many(k, { keys::RLeft, keys::RRight });
            default: return Middle; // turns what is on show
            }
        case Glyph::StickL3: return mouse ? Right : One(k, keys::Zoom);
        case Glyph::StickR3: return {};
        case Glyph::DpadUD: return Many(k, { keys::Up, keys::Down }, 1);
        case Glyph::DpadLR: return Many(k, { keys::Left, keys::Right }, 1);
        case Glyph::DpadR: return Many(k, { keys::Right }, 1);
        case Glyph::DpadL: return Many(k, { keys::Left }, 1);
        case Glyph::Dpad: return Many(k, { keys::Up, keys::Left, keys::Down, keys::Right }, 1);
        case Glyph::Pad:
        case Glyph::PadGlow: return Mouse(KeyArt::Devices);
        default: return Mouse(KeyArt::Clear);
        }
    }

    void PaintKeyArt(Canvas& c, const Box& box, bool round, bool glow, const KeyArt& art)
    {
        if (art.kind == KeyArt::None)
            return;
        Rect r{ float(box.x0), float(box.y0), float(box.x1 - box.x0 + 1), float(box.y1 - box.y0 + 1) };
        if (round) // on other artwork: a dark disc in the place of the button, the icon inside it
        {
            const float cx = r.cx(), cy = r.cy(), d = std::min(r.w, r.h), rad = d / 2 - 0.2f;
            for (int y = box.y0; y <= box.y1; y++)
                for (int x = box.x0; x <= box.x1; x++)
                    if (std::hypot(x + 0.5f - cx, y + 0.5f - cy) < rad)
                        c.Clear(x, y, x, y);
            Fill(c, box, kDark, [&](float x, float y) { return std::hypot(x - cx, y - cy) < rad; });
            const float s = d * 0.72f;
            r = { cx - s / 2, cy - s / 2, s, s };
        }
        else
            c.Clear(box.x0, box.y0, box.x1, box.y1);

        const float m = std::min(r.w, r.h);
        switch (art.kind)
        {
        case KeyArt::Keys:
            if (art.count == 1)
            {
                // Named keys may use more of the width than letters.
                const bool wide = art.key[0] == 0x39 || (art.key[0] < 0x100 && keys::KeyName(art.key[0]).size() > 3);
                const float h = std::min(r.h, r.w), w = wide ? std::min(r.w, h * 1.9f) : h;
                Key(c, box, { r.cx() - w / 2, r.cy() - h / 2, w, h }, art.key[0]);
            }
            else if (art.count == 2)
            {
                // Side by side, or one over the other when they are up and down.
                const bool tall = art.key[0] == 0x148 || art.key[0] == 0x150;
                const float s = tall ? std::min(r.h / 2, r.w) : std::min(r.w / 2, r.h);
                for (int i = 0; i < 2; i++)
                    Key(c, box, tall ? Rect{ r.cx() - s / 2, r.cy() + (i - 1) * s, s, s } : Rect{ r.cx() + (i - 1) * s, r.cy() - s / 2, s, s }, art.key[i]);
            }
            else
            {
                const float s = std::min(r.w / 3, r.h / 2), x = r.cx(), y = r.cy();
                Key(c, box, { x - s / 2, y - s, s, s }, art.key[0]);
                for (int i = 0; i < 3; i++)
                    Key(c, box, { x + (i - 1.5f) * s, y, s, s }, art.key[i + 1]);
            }
            break;
        case KeyArt::MouseButton:
            MouseBody(c, box, r, art.button, false);
            break;
        case KeyArt::MouseMove:
        {
            const float a = m * 0.13f, h = m * 0.56f;
            MouseBody(c, box, { r.cx() - h / 2, r.cy() - h / 2, h, h }, 0, false);
            for (int way = 0; way < 4; way++)
            {
                const float reach = (way % 2 ? std::min(r.w, m * 1.15f) : m) / 2 - a - m * 0.03f;
                Arrow(c, box, r.cx() + (way == 1 ? reach : way == 3 ? -reach : 0), r.cy() + (way == 2 ? reach : way == 0 ? -reach : 0), a, way);
            }
            break;
        }
        case KeyArt::MouseShake:
        {
            const float a = m * 0.17f, h = m * 0.80f, reach = std::min(r.w / 2 - a - m * 0.03f, h * 0.35f + a * 1.5f);
            MouseBody(c, box, { r.cx() - h / 2, r.cy() - h / 2, h, h }, 0, false);
            Arrow(c, box, r.cx() + reach, r.cy(), a, 1);
            Arrow(c, box, r.cx() - reach, r.cy(), a, 3);
            break;
        }
        case KeyArt::MouseWheel:
        {
            const float a = m * 0.14f;
            MouseBody(c, box, { r.cx() - m / 2 - a * 0.8f, r.cy() - m / 2, m, m }, 0, true);
            const float x = std::min(r.cx() + m * 0.35f + a * 0.6f, r.x + r.w - a * 1.2f);
            Arrow(c, box, x, r.cy() - a * 1.5f, a, 0);
            Arrow(c, box, x, r.cy() + a * 1.5f, a, 2);
            break;
        }
        case KeyArt::Devices:
        {
            const float pad = glow ? r.w * 0.05f : 0;
            r = { r.x + pad, r.y + pad, r.w - 2 * pad, r.h - 2 * pad };
            const float mh = std::min(r.h * 0.72f, r.w * 0.36f), mw = mh * 0.70f, gap = r.w * 0.03f;
            const float kw = r.w - mw - gap, kh = std::min(kw * 0.52f, r.h), kx0 = r.x + 1, ky0 = r.cy() - kh / 2, kx1 = r.x + kw - 1, ky1 = r.cy() + kh / 2;
            const float line = std::max(0.9f, r.w * 0.010f), corner = kh * 0.12f;
            const Rect mouse{ r.x + r.w - mw, r.cy() - mh / 2, mw, mh };
            if (glow)
                for (int i = 4; i >= 1; i--)
                {
                    const float d = pad * i / 4;
                    Fill(c, box, Rgb{ 230, 30, 30 }, [&](float x, float y) {
                        return InRoundRect(x, y, kx0, ky0, kx1, ky1, corner, corner, d) ||
                               InRoundRect(x, y, mouse.x, mouse.y, mouse.x + mw, mouse.y + mh, mw * 0.45f, mw * 0.5f, d);
                    }, 0.28f);
                }
            Fill(c, box, kDark, [&](float x, float y) { return InRoundRect(x, y, kx0, ky0, kx1, ky1, corner, corner); });
            Fill(c, box, Rgb{ 70, 78, 94 }, [&](float x, float y) { return InRoundRect(x, y, kx0, ky0, kx1, ky1, corner, corner, -line); });
            const int rows = kw > 60 ? 4 : 3, columns = kw > 60 ? 10 : 6;
            const float m0 = line * 2.2f, cw = (kx1 - kx0 - 2 * m0) / columns, ch = (ky1 - ky0 - 2 * m0) / rows, g = std::max(0.35f, cw * 0.09f);
            Fill(c, box, kCap, [&](float x, float y) {
                const int row = int(std::floor((y - ky0 - m0) / ch));
                if (row < 0 || row >= rows || x < kx0 + m0 || x > kx1 - m0)
                    return false;
                const float top = ky0 + m0 + row * ch;
                if (row == rows - 1) // the space bar between two keys on each side
                {
                    const float u = (x - kx0 - m0) / cw, side = columns > 6 ? 2.0f : 1.0f;
                    const float from = u < side ? std::floor(u) : u > columns - side ? std::floor(u) : side, to = u < side || u > columns - side ? from + 1 : columns - side;
                    return InRoundRect(x, y, kx0 + m0 + from * cw + g, top + g, kx0 + m0 + to * cw - g, top + ch - g, ch * 0.18f, ch * 0.18f);
                }
                const float at = kx0 + m0 + std::floor((x - kx0 - m0) / cw) * cw;
                return InRoundRect(x, y, at + g, top + g, at + cw - g, top + ch - g, ch * 0.18f, ch * 0.18f);
            });
            MouseBody(c, box, mouse, 0, false);
            break;
        }
        default: break;
        }
    }
}
