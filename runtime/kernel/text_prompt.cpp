// Host replacement for the Xbox on-screen keyboard (XamShowKeyboardUI): an in-game style name
// entry screen drawn over the game window (layered popup painted with GDI+), styled after the
// title's main menu (navy panels, cyan selection, bold italic type) over the dimmed game.
//  - Letter grid driven by the controller (D-pad/left stick, A/B/X/Y, START/BACK), the keyboard
//    (typing, arrows, Enter, Esc, Backspace) or the mouse.
//  - "Codes" panel (RB / click): picking one types the cheat code into the name and confirms it
//    (the game's own name-entry cheats, valid when starting a new game).
// Runs its own message loop on the calling thread. Layout is authored at 1280x720 and scaled.
#include "text_prompt.h"

#include <algorithm>
#include <cmath>
#include <string>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objidl.h>
#include <xinput.h>
using std::max;
using std::min;
#include <gdiplus.h>

#pragma comment(lib, "gdiplus.lib")

namespace rt
{
    namespace
    {
        using namespace Gdiplus;

        constexpr int kCols = 10, kCharRows = 4;
        const wchar_t* kUpper[kCharRows] = { L"ABCDEFGHIJ", L"KLMNOPQRST", L"UVWXYZ-.'!", L"0123456789" };
        const wchar_t* kLower[kCharRows] = { L"abcdefghij", L"klmnopqrst", L"uvwxyz-.'!", L"0123456789" };
        enum Action { kCaps, kSpace, kDelete, kDone, kActionCount };
        const int kActionSpan[kActionCount][2] = { { 0, 2 }, { 2, 3 }, { 5, 2 }, { 7, 3 } }; // first column, width

        struct Cheat { const wchar_t* code; const wchar_t* reward; const wchar_t* info; };
        // Xbox 360 name-entry codes (entered as the name when starting a new game).
        const Cheat kCheats[] = {
            { L"33204429", L"1,000 BP", L"Adds 1,000 Battle Points (BP), the money of the game. Spend BP in the shop on new Bakugan and cards." },
            { L"42348294", L"5,000 BP", L"Adds 5,000 Battle Points (BP) to spend in the shop on Bakugan and cards." },
            { L"46836478", L"10,000 BP", L"Adds 10,000 Battle Points (BP) to spend in the shop on Bakugan and cards." },
            { L"18499753", L"100,000 BP", L"Adds 100,000 Battle Points (BP): enough to buy most of the shop early." },
            { L"26037947", L"500,000 BP", L"Adds 500,000 Battle Points (BP): practically unlimited money for the shop." },
        };
        constexpr int kCheatCount = int(sizeof(kCheats) / sizeof(kCheats[0]));

        struct Prompt
        {
            HWND hwnd = nullptr;
            HWND game = nullptr;
            std::wstring title, description, text;
            size_t maxLength = 15;
            int row = 0, col = 0;     // grid cursor (row kCharRows = actions)
            bool inCodes = false;     // cursor in the codes panel
            int cheat = -1;           // highlighted/applied code
            bool lower = false;
            bool done = false, ok = false;
            bool dirty = true;
            // Code being typed automatically, then a short confirmation before closing.
            const Cheat* filling = nullptr;
            size_t fillPos = 0;
            ULONGLONG fillNext = 0, closeAt = 0;
            std::wstring toast;
            RECT area = {};
            // Hit-test rectangles (overlay client coordinates), recomputed each paint.
            RectF cells[kCharRows + 1][kCols];
            RectF cheatRects[kCheatCount];
        };

        HWND FindGameWindow()
        {
            struct Ctx { DWORD pid; HWND found; } ctx = { GetCurrentProcessId(), nullptr };
            EnumWindows([](HWND h, LPARAM lp) -> BOOL {
                auto* c = reinterpret_cast<Ctx*>(lp);
                DWORD pid = 0;
                GetWindowThreadProcessId(h, &pid);
                wchar_t title[128];
                if (pid == c->pid && IsWindowVisible(h) && GetWindowTextW(h, title, 128) && wcsstr(title, L"Bakugan"))
                {
                    c->found = h;
                    return FALSE;
                }
                return TRUE;
            }, reinterpret_cast<LPARAM>(&ctx));
            return ctx.found;
        }

        RECT GameArea(HWND game)
        {
            RECT r = {};
            if (game && GetClientRect(game, &r))
            {
                POINT tl = { r.left, r.top }, br = { r.right, r.bottom };
                ClientToScreen(game, &tl);
                ClientToScreen(game, &br);
                if (br.x - tl.x >= 320 && br.y - tl.y >= 180)
                    return { tl.x, tl.y, br.x, br.y };
            }
            int w = 1280, h = 720;
            int x = (GetSystemMetrics(SM_CXSCREEN) - w) / 2, y = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;
            return { x, y, x + w, y + h };
        }

        int ActionAt(int col)
        {
            for (int a = 0; a < kActionCount; a++)
                if (col >= kActionSpan[a][0] && col < kActionSpan[a][0] + kActionSpan[a][1])
                    return a;
            return 0;
        }

        void RoundRect(GraphicsPath& path, RectF r, float radius)
        {
            float d = radius * 2;
            path.Reset();
            path.AddArc(r.X, r.Y, d, d, 180, 90);
            path.AddArc(r.X + r.Width - d, r.Y, d, d, 270, 90);
            path.AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0, 90);
            path.AddArc(r.X, r.Y + r.Height - d, d, d, 90, 90);
            path.CloseFigure();
        }

        // Paint context: design units (1280x720) -> overlay pixels.
        struct Canvas
        {
            Graphics& g;
            float s, ox, oy;
            RectF R(float x, float y, float w, float h) const { return RectF(ox + x * s, oy + y * s, w * s, h * s); }
            float L(float v) const { return v * s; }
        };

        void Panel(Canvas& c, RectF r)
        {
            GraphicsPath path;
            RoundRect(path, r, c.L(16));
            Pen halo(Color(30, 63, 194, 255), c.L(10));
            c.g.DrawPath(&halo, &path);
            LinearGradientBrush fill(PointF(0, r.Y), PointF(0, r.Y + r.Height), Color(240, 34, 42, 58), Color(240, 14, 18, 28));
            c.g.FillPath(&fill, &path);
            Pen edge(Color(255, 127, 147, 176), c.L(2));
            c.g.DrawPath(&edge, &path);
        }

        enum class KeyLook { Normal, Action, Ok, Selected };

        void Key(Canvas& c, RectF r, const wchar_t* label, Font& font, KeyLook look, StringFormat& sf)
        {
            GraphicsPath path;
            RoundRect(path, r, c.L(7));
            Color top, bottom, edge, text(255, 242, 245, 250);
            float edgeW = 1.5f;
            switch (look)
            {
            case KeyLook::Selected:
            {
                Pen glow(Color(110, 63, 194, 255), c.L(8));
                c.g.DrawPath(&glow, &path);
                top = Color(255, 95, 208, 255); bottom = Color(255, 31, 111, 200); edge = Color(255, 230, 248, 255);
                text = Color(255, 255, 255, 255); edgeW = 2;
                break;
            }
            case KeyLook::Ok: top = Color(255, 224, 51, 60); bottom = Color(255, 142, 15, 22); edge = Color(255, 255, 176, 176); break;
            case KeyLook::Action: top = Color(255, 44, 58, 82); bottom = Color(255, 24, 32, 48); edge = Color(255, 108, 125, 150); break;
            default: top = Color(255, 58, 68, 86); bottom = Color(255, 34, 42, 56); edge = Color(255, 108, 125, 150); break;
            }
            LinearGradientBrush fill(PointF(0, r.Y - 1), PointF(0, r.Y + r.Height + 1), top, bottom);
            c.g.FillPath(&fill, &path);
            Pen pen(edge, c.L(edgeW));
            c.g.DrawPath(&pen, &path);
            SolidBrush tb(text);
            c.g.DrawString(label, -1, &font, r, &sf, &tb);
        }

        // Button hint: round face button (letter) or rounded pill (text).
        float Hint(Canvas& c, float x, float y, Color color, const wchar_t* glyph, bool round, const wchar_t* text,
                   Font& glyphFont, Font& textFont, Color glyphText = Color(255, 255, 255, 255))
        {
            StringFormat center;
            center.SetAlignment(StringAlignmentCenter);
            center.SetLineAlignment(StringAlignmentCenter);
            RectF gr;
            if (round)
                gr = c.R(x, y, 24, 24);
            else
            {
                RectF m;
                c.g.MeasureString(glyph, -1, &glyphFont, PointF(0, 0), &m);
                gr = RectF(c.ox + x * c.s, c.oy + y * c.s, m.Width + c.L(12), c.L(24));
            }
            SolidBrush fill(color);
            Pen rim(Color(220, 255, 255, 255), c.L(2));
            if (round)
            {
                c.g.FillEllipse(&fill, gr);
                c.g.DrawEllipse(&rim, gr);
            }
            else
            {
                GraphicsPath path;
                RoundRect(path, gr, c.L(8));
                c.g.FillPath(&fill, &path);
                c.g.DrawPath(&rim, &path);
            }
            SolidBrush gt(glyphText);
            c.g.DrawString(glyph, -1, &glyphFont, gr, &center, &gt);
            RectF tm;
            c.g.MeasureString(text, -1, &textFont, PointF(0, 0), &tm);
            StringFormat left;
            left.SetLineAlignment(StringAlignmentCenter);
            SolidBrush tb(Color(255, 230, 236, 245));
            float tx = gr.X + gr.Width + c.L(6);
            c.g.DrawString(text, -1, &textFont, RectF(tx, gr.Y - c.L(4), tm.Width + c.L(4), gr.Height + c.L(8)), &left, &tb);
            return (tx + tm.Width - c.ox) / c.s + 16; // next x in design units
        }

        void Paint(Prompt& p)
        {
            int W = p.area.right - p.area.left, H = p.area.bottom - p.area.top;
            if (W <= 0 || H <= 0)
                return;
            float s = min(W / 1280.0f, H / 720.0f);
            Bitmap bmp(W, H, PixelFormat32bppPARGB);
            Graphics g(&bmp);
            g.SetSmoothingMode(SmoothingModeAntiAlias);
            g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
            Canvas c{ g, s, (W - 1280 * s) / 2, (H - 720 * s) / 2 };

            // Backdrop: the game stays visible behind, lightly dimmed so the panels read.
            {
                SolidBrush shade(Color(110, 0, 0, 0));
                g.FillRectangle(&shade, 0, 0, W, H);
            }

            FontFamily family(L"Segoe UI");
            Font titleFont(&family, c.L(44), FontStyleBoldItalic, UnitPixel);
            Font subFont(&family, c.L(20), FontStyleBoldItalic, UnitPixel);
            Font nameFont(&family, c.L(40), FontStyleBoldItalic, UnitPixel);
            Font keyFont(&family, c.L(26), FontStyleBoldItalic, UnitPixel);
            Font actionFont(&family, c.L(19), FontStyleBoldItalic, UnitPixel);
            Font hintFont(&family, c.L(16), FontStyleBoldItalic, UnitPixel);
            Font glyphFont(&family, c.L(13), FontStyleBold, UnitPixel);
            Font pillFont(&family, c.L(12), FontStyleBold, UnitPixel);
            Font h2Font(&family, c.L(24), FontStyleBoldItalic, UnitPixel);
            Font smallFont(&family, c.L(13), FontStyleBoldItalic, UnitPixel);
            Font cheatFont(&family, c.L(18), FontStyleBoldItalic, UnitPixel);
            Font infoTitleFont(&family, c.L(15), FontStyleBoldItalic, UnitPixel);
            Font infoFont(&family, c.L(14), FontStyleRegular, UnitPixel);
            StringFormat center;
            center.SetAlignment(StringAlignmentCenter);
            center.SetLineAlignment(StringAlignmentCenter);
            StringFormat left;
            left.SetLineAlignment(StringAlignmentCenter);
            SolidBrush white(Color(255, 255, 255, 255));
            SolidBrush pink(Color(255, 255, 214, 214));
            SolidBrush grey(Color(255, 195, 204, 217));
            SolidBrush gold(Color(255, 255, 200, 60));

            // Header: cyan slash + "NAME" + the game's prompt.
            {
                PointF bar[4] = { PointF(c.ox + c.L(64), c.oy + c.L(30)), PointF(c.ox + c.L(74), c.oy + c.L(30)),
                                  PointF(c.ox + c.L(60), c.oy + c.L(74)), PointF(c.ox + c.L(50), c.oy + c.L(74)) };
                SolidBrush cyan(Color(255, 63, 194, 255));
                g.FillPolygon(&cyan, bar, 4);
                SolidBrush shadow(Color(255, 58, 0, 6));
                std::wstring title = p.title;
                std::transform(title.begin(), title.end(), title.begin(), ::towupper);
                g.DrawString(title.c_str(), -1, &titleFont, c.R(82, 24 + 3, 400, 56), &left, &shadow);
                g.DrawString(title.c_str(), -1, &titleFont, c.R(82, 24, 400, 56), &left, &white);
                RectF tm;
                g.MeasureString(title.c_str(), -1, &titleFont, PointF(0, 0), &tm);
                g.DrawString(p.description.c_str(), -1, &subFont, RectF(c.ox + c.L(82) + tm.Width + c.L(10), c.oy + c.L(32), c.L(600), c.L(48)), &left, &pink);
            }

            // Left panel: name field, letter grid, actions, hints.
            Panel(c, c.R(56, 104, 740, 560));
            {
                RectF field = c.R(84, 128, 684, 72);
                GraphicsPath fp;
                RoundRect(fp, field, c.L(10));
                SolidBrush ff(Color(255, 7, 11, 20));
                g.FillPath(&ff, &fp);
                Pen fe(Color(255, 63, 194, 255), c.L(2));
                g.DrawPath(&fe, &fp);
                size_t slots = min<size_t>(max<size_t>(p.maxLength, 1), 16);
                float slotW = (684 - 44 - 10.0f * (slots - 1)) / float(slots);
                bool blink = (GetTickCount64() / 400) % 2 == 0;
                for (size_t i = 0; i < slots; i++)
                {
                    float sx = 84 + 22 + (slotW + 10) * i;
                    bool cursor = i == p.text.size() && !p.filling;
                    if (cursor)
                    {
                        SolidBrush cur(Color(blink ? 255 : 110, 63, 194, 255));
                        g.FillRectangle(&cur, c.R(sx, 128 + 72 - 15, slotW, 4));
                    }
                    else
                    {
                        SolidBrush line(Color(255, 76, 91, 114));
                        g.FillRectangle(&line, c.R(sx, 128 + 72 - 14, slotW, 2));
                    }
                    if (i < p.text.size())
                    {
                        wchar_t ch[2] = { p.text[i], 0 };
                        g.DrawString(ch, -1, &nameFont, c.R(sx - 6, 128, slotW + 12, 72 - 12), &center, &white);
                    }
                }

                // Grid (cells: 684 wide, 10 columns, 6 px gaps, 54 px tall).
                float cw = (684 - 9 * 6) / 10.0f;
                for (int r = 0; r <= kCharRows; r++)
                    for (int col = 0; col < kCols; col++)
                        p.cells[r][col] = c.R(84 + col * (cw + 6), 218 + r * 60, cw, 54);
                for (int r = 0; r < kCharRows; r++)
                    for (int col = 0; col < kCols; col++)
                    {
                        wchar_t chs[2] = { (p.lower ? kLower : kUpper)[r][col], 0 };
                        bool sel = !p.inCodes && p.row == r && p.col == col;
                        Key(c, p.cells[r][col], chs, keyFont, sel ? KeyLook::Selected : KeyLook::Normal, center);
                    }
                for (int a = 0; a < kActionCount; a++)
                {
                    RectF first = p.cells[kCharRows][kActionSpan[a][0]];
                    RectF last = p.cells[kCharRows][kActionSpan[a][0] + kActionSpan[a][1] - 1];
                    RectF r(first.X, first.Y, last.X + last.Width - first.X, first.Height);
                    bool sel = !p.inCodes && p.row == kCharRows && ActionAt(p.col) == a;
                    const wchar_t* label = a == kCaps ? (p.lower ? L"ABC" : L"abc") : a == kSpace ? L"SPACE" : a == kDelete ? L"DELETE" : L"OK";
                    Key(c, r, label, actionFont, sel ? KeyLook::Selected : a == kDone ? KeyLook::Ok : KeyLook::Action, center);
                }

                float hx = 84, hy = 616;
                hx = Hint(c, hx, hy, Color(255, 61, 143, 30), L"A", true, L"Select", glyphFont, hintFont);
                hx = Hint(c, hx, hy, Color(255, 196, 40, 40), L"B", true, L"Delete", glyphFont, hintFont);
                hx = Hint(c, hx, hy, Color(255, 36, 98, 200), L"X", true, L"Space", glyphFont, hintFont);
                hx = Hint(c, hx, hy, Color(255, 184, 138, 8), L"Y", true, L"Caps", glyphFont, hintFont, Color(255, 26, 18, 0));
                hx = Hint(c, hx, hy, Color(255, 58, 66, 82), L"RB", false, L"Codes", pillFont, hintFont);
                hx = Hint(c, hx, hy, Color(255, 58, 66, 82), L"START", false, L"OK", pillFont, hintFont);
                Hint(c, hx, hy, Color(255, 58, 66, 82), L"BACK", false, L"Cancel", pillFont, hintFont);
            }

            // Right panel: codes.
            Panel(c, c.R(820, 104, 404, 560));
            {
                PointF bar[4] = { PointF(c.ox + c.L(844), c.oy + c.L(124)), PointF(c.ox + c.L(851), c.oy + c.L(124)),
                                  PointF(c.ox + c.L(843), c.oy + c.L(150)), PointF(c.ox + c.L(836), c.oy + c.L(150)) };
                g.FillPolygon(&gold, bar, 4);
                g.DrawString(L"CODES", -1, &h2Font, c.R(858, 118, 200, 38), &left, &white);
                StringFormat right;
                right.SetAlignment(StringAlignmentFar);
                right.SetLineAlignment(StringAlignmentCenter);
                g.DrawString(L"New game only", -1, &smallFont, c.R(1000, 118, 206, 38), &right, &grey);
                for (int k = 0; k < kCheatCount; k++)
                {
                    p.cheatRects[k] = c.R(838, 166 + k * 52, 368, 44);
                    bool sel = (p.inCodes && p.cheat == k) || (p.filling == &kCheats[k]);
                    GraphicsPath path;
                    RoundRect(path, p.cheatRects[k], c.L(8));
                    if (sel)
                    {
                        Pen glow(Color(110, 63, 194, 255), c.L(8));
                        g.DrawPath(&glow, &path);
                    }
                    LinearGradientBrush fill(PointF(0, p.cheatRects[k].Y - 1), PointF(0, p.cheatRects[k].Y + p.cheatRects[k].Height + 1),
                                             sel ? Color(255, 95, 208, 255) : Color(255, 44, 58, 82), sel ? Color(255, 31, 111, 200) : Color(255, 24, 32, 48));
                    g.FillPath(&fill, &path);
                    Pen edge(sel ? Color(255, 230, 248, 255) : Color(255, 108, 125, 150), c.L(sel ? 2 : 1.5f));
                    g.DrawPath(&edge, &path);
                    RectF tr = p.cheatRects[k];
                    tr.X += c.L(16);
                    tr.Width -= c.L(32);
                    g.DrawString(kCheats[k].reward, -1, &cheatFont, tr, &left, sel ? &white : &gold);
                }
                // Info box.
                RectF info = c.R(838, 482, 368, 100);
                GraphicsPath ip;
                RoundRect(ip, info, c.L(8));
                SolidBrush ib(Color(180, 7, 11, 20));
                g.FillPath(&ib, &ip);
                Pen ie(Color(255, 76, 91, 114), c.L(1.5f));
                g.DrawPath(&ie, &ip);
                const Cheat* shown = p.filling ? p.filling : (p.inCodes && p.cheat >= 0 ? &kCheats[p.cheat] : nullptr);
                g.DrawString(shown ? shown->reward : L"Choose an item", -1, &infoTitleFont, c.R(850, 490, 344, 22), &left, &gold);
                StringFormat wrap;
                g.DrawString(shown ? shown->info : L"Press RB (or click) and pick an item: it is applied right away.", -1, &infoFont,
                             c.R(850, 514, 344, 64), &wrap, &white);
                g.DrawString(L"Press A on an item to apply it right away.", -1, &smallFont, c.R(838, 604, 368, 40), &left, &grey);
            }

            // Confirmation toast.
            if (!p.toast.empty())
            {
                RectF tm;
                g.MeasureString(p.toast.c_str(), -1, &subFont, PointF(0, 0), &tm);
                float tw = tm.Width + c.L(44);
                RectF r(c.ox + c.L(640) - tw / 2, c.oy + c.L(672), tw, c.L(40));
                GraphicsPath tp;
                RoundRect(tp, r, c.L(10));
                SolidBrush tf(Color(255, 14, 42, 74));
                g.FillPath(&tf, &tp);
                Pen te(Color(255, 63, 194, 255), c.L(2));
                g.DrawPath(&te, &tp);
                g.DrawString(p.toast.c_str(), -1, &subFont, r, &center, &white);
            }

            HDC screen = GetDC(nullptr);
            HDC mem = CreateCompatibleDC(screen);
            HBITMAP hbmp = nullptr;
            bmp.GetHBITMAP(Color(0, 0, 0, 0), &hbmp);
            HGDIOBJ old = SelectObject(mem, hbmp);
            POINT dst = { p.area.left, p.area.top }, src = { 0, 0 };
            SIZE size = { W, H };
            BLENDFUNCTION blend = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
            UpdateLayeredWindow(p.hwnd, screen, &dst, &size, mem, &src, 0, &blend, ULW_ALPHA);
            SelectObject(mem, old);
            DeleteObject(hbmp);
            DeleteDC(mem);
            ReleaseDC(nullptr, screen);
        }

        bool Busy(const Prompt& p) { return p.filling || p.closeAt; }

        void Type(Prompt& p, wchar_t c)
        {
            if (p.text.size() < p.maxLength)
                p.text += c;
        }

        void Confirm(Prompt& p, const std::wstring& toast)
        {
            p.ok = true;
            p.toast = toast;
            p.closeAt = GetTickCount64() + 900; // let the player see the confirmation
            p.dirty = true;
        }

        void ApplyCheat(Prompt& p, int k)
        {
            if (Busy(p) || k < 0 || k >= kCheatCount)
                return;
            p.cheat = k;
            p.filling = &kCheats[k];
            p.fillPos = 0;
            p.text.clear();
            p.fillNext = GetTickCount64() + 140;
            p.dirty = true;
        }

        void Activate(Prompt& p)
        {
            if (Busy(p))
                return;
            if (p.inCodes)
            {
                ApplyCheat(p, max(p.cheat, 0));
                return;
            }
            if (p.row < kCharRows)
            {
                Type(p, (p.lower ? kLower : kUpper)[p.row][p.col]);
                return;
            }
            switch (ActionAt(p.col))
            {
            case kCaps: p.lower = !p.lower; break;
            case kSpace: if (!p.text.empty()) Type(p, L' '); break;
            case kDelete: if (!p.text.empty()) p.text.pop_back(); break;
            case kDone: p.ok = true; p.done = true; break;
            }
        }

        void ToggleCodes(Prompt& p)
        {
            if (Busy(p))
                return;
            p.inCodes = !p.inCodes;
            if (p.inCodes && p.cheat < 0)
                p.cheat = 0;
        }

        void Move(Prompt& p, int dr, int dc)
        {
            if (Busy(p))
                return;
            if (p.inCodes)
            {
                if (dr)
                    p.cheat = (max(p.cheat, 0) + dr + kCheatCount) % kCheatCount;
                if (dc < 0) // back to the grid
                    p.inCodes = false;
                return;
            }
            if (dr)
            {
                int oldRow = p.row;
                p.row = (p.row + dr + kCharRows + 1) % (kCharRows + 1);
                if (oldRow == kCharRows)
                    p.col = kActionSpan[ActionAt(p.col)][0];
            }
            if (dc)
            {
                bool lastCol = p.row == kCharRows ? ActionAt(p.col) == kActionCount - 1 : p.col == kCols - 1;
                if (dc > 0 && lastCol) // off the right edge -> codes panel
                {
                    ToggleCodes(p);
                    return;
                }
                if (p.row == kCharRows)
                    p.col = kActionSpan[(ActionAt(p.col) + dc + kActionCount) % kActionCount][0];
                else
                    p.col = (p.col + dc + kCols) % kCols;
            }
        }

        LRESULT CALLBACK PromptProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
        {
            auto* p = reinterpret_cast<Prompt*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            if (!p)
                return DefWindowProcW(hwnd, msg, wp, lp);
            switch (msg)
            {
            case WM_CHAR:
                if (wp >= 0x20 && wp != 0x7F && !Busy(*p))
                {
                    Type(*p, wchar_t(wp));
                    p->dirty = true;
                }
                return 0;
            case WM_KEYDOWN:
                if (Busy(*p))
                    return 0;
                switch (wp)
                {
                case VK_RETURN: p->ok = true; p->done = true; break;
                case VK_ESCAPE: p->done = true; break;
                case VK_BACK: if (!p->text.empty()) p->text.pop_back(); break;
                case VK_TAB: ToggleCodes(*p); break;
                case VK_UP: Move(*p, -1, 0); break;
                case VK_DOWN: Move(*p, 1, 0); break;
                case VK_LEFT: Move(*p, 0, -1); break;
                case VK_RIGHT: Move(*p, 0, 1); break;
                default: return DefWindowProcW(hwnd, msg, wp, lp);
                }
                p->dirty = true;
                return 0;
            case WM_LBUTTONDOWN:
            {
                if (Busy(*p))
                    return 0;
                float x = float(short(LOWORD(lp))), y = float(short(HIWORD(lp)));
                for (int k = 0; k < kCheatCount; k++)
                    if (p->cheatRects[k].Contains(x, y))
                    {
                        p->inCodes = true;
                        ApplyCheat(*p, k);
                        return 0;
                    }
                for (int r = 0; r <= kCharRows; r++)
                    for (int c = 0; c < kCols; c++)
                        if (p->cells[r][c].Contains(x, y))
                        {
                            p->inCodes = false;
                            p->row = r;
                            p->col = c;
                            Activate(*p);
                            p->dirty = true;
                            return 0;
                        }
                return 0;
            }
            case WM_CLOSE:
                p->done = true;
                return 0;
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        }

        // Controller: edge-triggered buttons, held directions auto-repeat.
        struct PadReader
        {
            WORD last = 0xFFFF; // ignore whatever is held when the screen opens
            int dirHeld = 0;
            ULONGLONG dirSince = 0, dirRepeat = 0;

            void Poll(Prompt& p)
            {
                WORD buttons = 0;
                SHORT lx = 0, ly = 0;
                for (DWORD i = 0; i < 4; i++)
                {
                    XINPUT_STATE st;
                    if (XInputGetState(i, &st) == ERROR_SUCCESS)
                    {
                        buttons |= st.Gamepad.wButtons;
                        if (std::abs(st.Gamepad.sThumbLX) > std::abs(lx)) lx = st.Gamepad.sThumbLX;
                        if (std::abs(st.Gamepad.sThumbLY) > std::abs(ly)) ly = st.Gamepad.sThumbLY;
                    }
                }
                if (lx > 16000) buttons |= XINPUT_GAMEPAD_DPAD_RIGHT;
                if (lx < -16000) buttons |= XINPUT_GAMEPAD_DPAD_LEFT;
                if (ly > 16000) buttons |= XINPUT_GAMEPAD_DPAD_UP;
                if (ly < -16000) buttons |= XINPUT_GAMEPAD_DPAD_DOWN;
                if (last == 0xFFFF)
                {
                    last = buttons;
                    return;
                }
                WORD pressed = buttons & ~last;
                last = buttons;
                if (pressed)
                    p.dirty = true;
                if (Busy(p))
                    return;
                if (pressed & XINPUT_GAMEPAD_A) Activate(p);
                if ((pressed & XINPUT_GAMEPAD_B) && !p.text.empty()) p.text.pop_back();
                if ((pressed & XINPUT_GAMEPAD_X) && !p.text.empty()) Type(p, L' ');
                if (pressed & XINPUT_GAMEPAD_Y) p.lower = !p.lower;
                if (pressed & (XINPUT_GAMEPAD_RIGHT_SHOULDER | XINPUT_GAMEPAD_LEFT_SHOULDER)) ToggleCodes(p);
                if (pressed & XINPUT_GAMEPAD_START) { p.ok = true; p.done = true; }
                if (pressed & XINPUT_GAMEPAD_BACK) p.done = true;

                int dir = (buttons & XINPUT_GAMEPAD_DPAD_UP) ? 1 : (buttons & XINPUT_GAMEPAD_DPAD_DOWN) ? 2
                        : (buttons & XINPUT_GAMEPAD_DPAD_LEFT) ? 3 : (buttons & XINPUT_GAMEPAD_DPAD_RIGHT) ? 4 : 0;
                ULONGLONG now = GetTickCount64();
                bool fire = false;
                if (dir != dirHeld)
                {
                    dirHeld = dir;
                    dirSince = dirRepeat = now;
                    fire = dir != 0;
                }
                else if (dir && now - dirSince > 400 && now - dirRepeat > 110)
                {
                    dirRepeat = now;
                    fire = true;
                }
                if (fire)
                {
                    Move(p, dir == 1 ? -1 : dir == 2 ? 1 : 0, dir == 3 ? -1 : dir == 4 ? 1 : 0);
                    p.dirty = true;
                }
            }
        };

        // Advances the automatic code typing and the closing delay.
        void Tick(Prompt& p)
        {
            ULONGLONG now = GetTickCount64();
            if (p.filling && now >= p.fillNext)
            {
                std::wstring code = p.filling->code;
                if (p.fillPos < code.size())
                {
                    wchar_t d = code[p.fillPos++];
                    Type(p, d);
                    p.inCodes = false;
                    p.row = 3; // digit row
                    p.col = std::clamp(int(d - L'0'), 0, kCols - 1); // the key being "pressed"
                    p.fillNext = now + 140;
                }
                else
                {
                    const Cheat* c = p.filling;
                    p.filling = nullptr;
                    p.row = kCharRows;
                    p.col = kActionSpan[kDone][0];
                    Confirm(p, std::wstring(c->reward) + L" applied!");
                }
                p.dirty = true;
            }
            if (p.closeAt && now >= p.closeAt)
                p.done = true;
        }
    }

    bool PromptText(const std::wstring& title, const std::wstring& description, std::wstring& text, size_t maxLength)
    {
        static ULONG_PTR gdiplusToken = [] {
            ULONG_PTR token = 0;
            GdiplusStartupInput input;
            GdiplusStartup(&token, &input, nullptr);
            return token;
        }();
        (void)gdiplusToken;

        static const wchar_t* kClass = L"BakuganNameEntry";
        static bool registered = false;
        if (!registered)
        {
            WNDCLASSW wc = {};
            wc.lpfnWndProc = PromptProc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = kClass;
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            RegisterClassW(&wc);
            registered = true;
        }

        Prompt p;
        p.title = title.empty() || title == L"Bakugan" ? L"Name" : title;
        p.description = description.empty() ? L"Enter a name:" : description;
        p.text = text;
        p.maxLength = maxLength ? maxLength : 15;
        if (p.text.size() > p.maxLength)
            p.text.resize(p.maxLength);
        p.game = FindGameWindow();
        p.area = GameArea(p.game);
        // Owned by the game window (not topmost): it stays above the game only, hides when the game is
        // minimized and leaves other apps alone on Alt+Tab.
        p.hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW, kClass, L"Bakugan - Name", WS_POPUP,
                                 p.area.left, p.area.top, p.area.right - p.area.left, p.area.bottom - p.area.top,
                                 p.game, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!p.hwnd)
            return false;
        SetWindowLongPtrW(p.hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&p));
        Paint(p);
        ShowWindow(p.hwnd, SW_SHOW);
        SetForegroundWindow(p.hwnd);
        SetFocus(p.hwnd);

        PadReader pad;
        ULONGLONG lastBlink = 0;
        while (!p.done)
        {
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
            {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            // Alt+Tab back to the game activates the game window: hand the focus to the overlay so
            // typing keeps working. The pad only counts while the game (or the overlay) is in front.
            HWND fg = GetForegroundWindow();
            if (fg == p.game && p.game)
                SetForegroundWindow(p.hwnd);
            if (fg == p.game || fg == p.hwnd)
                pad.Poll(p);
            else
                pad.last = 0xFFFF; // re-arm: ignore buttons held while switching back
            Tick(p);
            RECT area = GameArea(p.game); // follow the game window
            if (memcmp(&area, &p.area, sizeof(area)) != 0)
            {
                p.area = area;
                p.dirty = true;
            }
            ULONGLONG blink = GetTickCount64() / 400;
            if (blink != lastBlink)
            {
                lastBlink = blink;
                p.dirty = true;
            }
            if (p.dirty)
            {
                p.dirty = false;
                Paint(p);
            }
            Sleep(16);
        }
        DestroyWindow(p.hwnd);
        if (p.game)
            SetForegroundWindow(p.game);
        while (!p.text.empty() && p.text.back() == L' ')
            p.text.pop_back();
        if (p.ok)
            text = p.text;
        return p.ok;
    }
}
