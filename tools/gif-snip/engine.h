// GIF Snip engine: screen capture, lossless in-memory clips, resizing, captions, GIF read/write.
#pragma once
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

constexpr double PI = 3.14159265358979323846;

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;

struct Image {   // pixels are 0xXXRRGGBB, top row first
    int w = 0, h = 0;
    std::vector<u32> px;
    void size(int nw, int nh) { w = nw; h = nh; px.resize(size_t(nw) * nh); }
};

inline double now() {
    static const double f = [] { LARGE_INTEGER q; QueryPerformanceFrequency(&q); return 1.0 / q.QuadPart; }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart * f;
}

// Runs f(0..n-1) on the Windows thread pool plus this thread. f must not throw.
template <class F> void parallel(int n, F &&f, int maxThreads = 64) {
    struct Ctx { std::remove_reference_t<F> *f; std::atomic<int> next{0}; int n; } c{&f, {0}, n};
    auto body = [](Ctx &c) { for (int i; (i = c.next++) < c.n;) (*c.f)(i); };
    int extra = std::min({n, maxThreads, int(std::thread::hardware_concurrency())}) - 1;
    PTP_WORK work = extra > 0 ? CreateThreadpoolWork([](PTP_CALLBACK_INSTANCE, void *p, PTP_WORK) {
        Ctx &c = *static_cast<Ctx *>(p);
        for (int i; (i = c.next++) < c.n;) (*c.f)(i);
    }, &c, nullptr) : nullptr;
    if (work) for (int i = 0; i < extra; i++) SubmitThreadpoolWork(work);
    body(c);
    if (work) {
        WaitForThreadpoolWorkCallbacks(work, FALSE);
        CloseThreadpoolWork(work);
    }
}

// ------------------------------------------------------------------ clip storage
// Frames are split into 64x64 tiles. A tile that did not change is shared with the previous frame,
// and changed tiles are packed losslessly with a small QOI-style coder, so any frame decodes alone.

constexpr int TILE = 64;

struct Tile { const u8 *data = nullptr; };

inline u8 *packTile(u8 *o, const u32 *src, int stride, int w, int h) {
    u32 seen[64] = {}, prev = 0;
    int run = 0;
    auto flush = [&] { if (run) { *o++ = u8(0xC0 | (run - 1)); run = 0; } };
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            u32 p = src[size_t(y) * stride + x] & 0xFFFFFF;
            if (p == prev) { if (++run == 62) flush(); continue; }
            flush();
            int r = p >> 16, g = (p >> 8) & 255, b = p & 255;
            u32 &slot = seen[(r * 3 + g * 5 + b * 7) & 63];
            if (slot == p) *o++ = u8((r * 3 + g * 5 + b * 7) & 63);
            else {
                slot = p;
                int dr = int8_t(r - int(prev >> 16)), dg = int8_t(g - int((prev >> 8) & 255)), db = int8_t(b - int(prev & 255));
                int rg = dr - dg, bg = db - dg;
                if (dr >= -2 && dr < 2 && dg >= -2 && dg < 2 && db >= -2 && db < 2)
                    *o++ = u8(0x40 | (dr + 2) << 4 | (dg + 2) << 2 | (db + 2));
                else if (dg >= -32 && dg < 32 && rg >= -8 && rg < 8 && bg >= -8 && bg < 8) {
                    *o++ = u8(0x80 | (dg + 32));
                    *o++ = u8((rg + 8) << 4 | (bg + 8));
                } else { *o++ = 0xFF; *o++ = u8(r); *o++ = u8(g); *o++ = u8(b); }
            }
            prev = p;
        }
    flush();
    return o;
}

inline void unpackTile(const u8 *in, u32 *dst, int stride, int w, int h) {
    u32 seen[64] = {}, p = 0;
    int run = 0;
    for (int y = 0; y < h; y++, dst += stride)
        for (int x = 0; x < w; x++) {
            if (run) run--;
            else {
                int c = *in++;
                if (c == 0xFF) { p = u32(in[0]) << 16 | u32(in[1]) << 8 | in[2]; in += 3; }
                else if (c >= 0xC0) run = c & 63;
                else if (c < 0x40) p = seen[c];
                else {
                    int r = p >> 16, g = (p >> 8) & 255, b = p & 255;
                    if (c < 0x80) { r += ((c >> 4) & 3) - 2; g += ((c >> 2) & 3) - 2; b += (c & 3) - 2; }
                    else {
                        int d = (c & 63) - 32, q = *in++;
                        r += d + (q >> 4) - 8; g += d; b += d + (q & 15) - 8;
                    }
                    p = u32(r & 255) << 16 | u32(g & 255) << 8 | u32(b & 255);
                }
                if (c < 0xC0 || c == 0xFF) seen[((p >> 16) * 3 + ((p >> 8) & 255) * 5 + (p & 255) * 7) & 63] = p;
            }
            dst[x] = p;
        }
}

struct Frame { int pic; float secs; };   // which stored picture, and how long it shows
struct Rect { int x0 = 0, y0 = 0, x1 = 0, y1 = 0; int w() const { return x1 - x0; } int h() const { return y1 - y0; } };

class Clip {
public:
    const int w, h, tw, th;
    std::vector<std::vector<Tile>> pics;
    size_t bytes = 0;

    Clip(int w, int h) : w(w), h(h), tw((w + TILE - 1) / TILE), th((h + TILE - 1) / TILE) {}
    ~Clip() { for (u8 *c : chunks) VirtualFree(c, 0, MEM_RELEASE); }
    Clip(const Clip &) = delete;

    // Adds a picture and returns its number, or the previous number when nothing changed.
    int add(const u32 *px, int stride) {
        std::vector<Tile> tiles(size_t(tw) * th);
        const bool first = pics.empty();
        if (first) last.size(w, h);
        std::atomic<bool> changed{false};
        parallel(th, [&](int ty) {
            u8 buf[TILE * TILE * 4 + 8];
            for (int tx = 0; tx < tw; tx++) {
                const int x = tx * TILE, y = ty * TILE, cw = std::min(TILE, w - x), ch = std::min(TILE, h - y);
                Tile &t = tiles[size_t(ty) * tw + tx];
                bool same = !first;
                for (int r = 0; same && r < ch; r++)
                    same = !memcmp(px + size_t(y + r) * stride + x, &last.px[size_t(y + r) * w + x], size_t(cw) * 4);
                if (same) { t = pics.back()[size_t(ty) * tw + tx]; continue; }
                changed = true;
                for (int r = 0; r < ch; r++) memcpy(&last.px[size_t(y + r) * w + x], px + size_t(y + r) * stride + x, size_t(cw) * 4);
                size_t n = packTile(buf, &last.px[size_t(y) * w + x], w, cw, ch) - buf;
                u8 *d = alloc(n);
                if (d) memcpy(d, buf, n);
                t.data = d;
            }
        }, 4);   // stay light on the CPU: something else is being recorded
        if (failed) throw std::runtime_error("Out of memory");
        if (changed) pics.push_back(std::move(tiles));
        return int(pics.size()) - 1;
    }

    // Unpacks the given area of one picture.
    void get(int pic, Rect a, Image &out, bool threaded = false) const {
        out.size(a.w(), a.h());
        const auto &tiles = pics[pic];
        const int ty0 = a.y0 / TILE, ty1 = (a.y1 - 1) / TILE, tx0 = a.x0 / TILE, tx1 = (a.x1 - 1) / TILE;
        parallel(ty1 - ty0 + 1, [&](int i) {
            u32 tmp[TILE * TILE];
            for (int ty = ty0 + i, tx = tx0; tx <= tx1; tx++) {
                const int x = tx * TILE, y = ty * TILE, cw = std::min(TILE, w - x), ch = std::min(TILE, h - y);
                const u8 *data = tiles[size_t(ty) * tw + tx].data;
                const int l = std::max(x, a.x0), r = std::min(x + cw, a.x1), t = std::max(y, a.y0), b = std::min(y + ch, a.y1);
                if (r - l == cw && b - t == ch) {
                    unpackTile(data, &out.px[size_t(y - a.y0) * out.w + (x - a.x0)], out.w, cw, ch);
                    continue;
                }
                unpackTile(data, tmp, cw, cw, ch);
                for (int row = t; row < b; row++)
                    memcpy(&out.px[size_t(row - a.y0) * out.w + (l - a.x0)], tmp + size_t(row - y) * cw + (l - x), size_t(r - l) * 4);
            }
        }, threaded ? 64 : 1);
    }

    void finish() { last = Image(); }   // the comparison copy is only needed while recording

private:
    static constexpr size_t CHUNK = 16 << 20;
    std::vector<u8 *> chunks;
    size_t used = CHUNK;
    std::mutex lock;
    bool failed = false;
    Image last;

    u8 *alloc(size_t n) {
        std::lock_guard g(lock);
        if (used + n > CHUNK) {
            u8 *c = static_cast<u8 *>(VirtualAlloc(nullptr, CHUNK, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            if (!c) { failed = true; return nullptr; }
            chunks.push_back(c);
            used = 0;
        }
        u8 *p = chunks.back() + used;
        used += n;
        bytes += n;
        return p;
    }
};

// ------------------------------------------------------------------ recording

class Grabber {   // create, use and destroy on one thread
public:
    const int x, y, w, h;
    u32 *bits = nullptr;

    explicit Grabber(Rect r) : x(r.x0), y(r.y0), w(r.w()), h(r.h()) {
        screen = GetDC(nullptr);
        mem = CreateCompatibleDC(screen);
        BITMAPINFO bi{{sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB}};
        bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, reinterpret_cast<void **>(&bits), nullptr, 0);
        if (bmp) old = SelectObject(mem, bmp);
    }
    ~Grabber() {
        if (bmp) { SelectObject(mem, old); DeleteObject(bmp); }
        DeleteDC(mem);
        ReleaseDC(nullptr, screen);
    }
    bool grab(bool cursor) {
        if (!bmp || !BitBlt(mem, 0, 0, w, h, screen, x, y, SRCCOPY)) return false;
        CURSORINFO ci{sizeof ci};
        ICONINFO ii;
        if (cursor && GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) && GetIconInfo(ci.hCursor, &ii)) {
            DeleteObject(ii.hbmMask);
            if (ii.hbmColor) DeleteObject(ii.hbmColor);
            DrawIconEx(mem, ci.ptScreenPos.x - int(ii.xHotspot) - x, ci.ptScreenPos.y - int(ii.yHotspot) - y,
                       ci.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
        }
        GdiFlush();
        return true;
    }
private:
    HDC screen, mem;
    HBITMAP bmp;
    HGDIOBJ old = nullptr;
};

class Recorder {
public:
    static constexpr double MAX_SECONDS = 120;
    std::shared_ptr<Clip> clip;
    std::vector<Frame> frames;
    std::wstring error, note;
    const Rect rect;
    const int fps;
    std::atomic<double> started{0};

    Recorder(Rect r, int fps, bool cursor, std::function<void()> done) : rect(r), fps(fps) {
        stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        started = now();
        thread = std::thread([=, this] { run(cursor); done(); });
    }
    ~Recorder() { stop(); thread.join(); CloseHandle(stopEvent); }
    void stop() { SetEvent(stopEvent); }

private:
    HANDLE stopEvent;
    std::thread thread;

    void run(bool cursor) {
        MEMORYSTATUSEX ms{sizeof ms};
        GlobalMemoryStatusEx(&ms);
        const size_t limit = size_t(std::min<uint64_t>(4ull << 30, ms.ullAvailPhys / 2));
        HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 2 /* high resolution */, TIMER_ALL_ACCESS);
        if (!timer) timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        std::vector<double> stamps;
        try {
            clip = std::make_shared<Clip>(rect.w(), rect.h());
            Grabber g(rect);
            const double begin = now(), step = 1.0 / fps;
            started = begin;
            for (long long n = 0;;) {
                const double t = now();
                if (!g.grab(cursor)) throw std::runtime_error("Windows refused the screen capture");
                frames.push_back({clip->add(g.bits, g.w), 0});
                stamps.push_back(t);
                if (t - begin >= MAX_SECONDS || clip->bytes >= limit) {
                    note = L"Recording hit the length limit and stopped by itself.";
                    break;
                }
                // next slot on the clock, skipping any we were too slow for
                n = std::max(n + 1, (long long)std::floor((now() - begin) / step));
                LARGE_INTEGER due;
                due.QuadPart = -std::max(1LL, (long long)((begin + n * step - now()) * 1e7));
                SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
                HANDLE both[] = {stopEvent, timer};
                if (WaitForMultipleObjects(2, both, FALSE, INFINITE) == WAIT_OBJECT_0) break;
            }
            stamps.push_back(std::max(now(), stamps.back() + 0.01));
            for (size_t i = 0; i < frames.size(); i++) frames[i].secs = float(stamps[i + 1] - stamps[i]);
            clip->finish();
        } catch (const std::exception &e) {
            const std::string s = e.what();
            error.assign(s.begin(), s.end());
        }
        CloseHandle(timer);
    }
};

// ------------------------------------------------------------------ resizing and captions

typedef float v4f __attribute__((vector_size(16)));
typedef int32_t v4i __attribute__((vector_size(16)));
typedef u8 v4b __attribute__((vector_size(4)));

class Resizer {   // Lanczos-3, weights computed once and reused for every frame
public:
    Resizer(int sw, int sh, int dw, int dh) : sw(sw), sh(sh), dw(dw), dh(dh), hx(sw, dw), vx(sh, dh) {}
    void run(const Image &in, Image &out) const {
        if (sw == dw && sh == dh) { out = in; return; }
        out.size(dw, dh);
        thread_local std::vector<v4f> tmp;
        tmp.resize(size_t(dw) * sh);
        for (int y = 0; y < sh; y++) {
            const u32 *s = &in.px[size_t(y) * sw];
            v4f *d = &tmp[size_t(y) * dw];
            for (int x = 0; x < dw; x++) {
                v4f a{};
                const float *w = &hx.weight[size_t(x) * hx.taps];
                const u32 *p = s + hx.start[x];
                for (int i = 0; i < hx.taps; i++) {
                    v4b b;
                    memcpy(&b, p + i, 4);
                    a += __builtin_convertvector(b, v4f) * w[i];
                }
                d[x] = a;
            }
        }
        thread_local std::vector<v4f> row;
        row.resize(dw);
        for (int y = 0; y < dh; y++) {
            std::fill(row.begin(), row.end(), v4f{});
            for (int i = 0; i < vx.taps; i++) {
                const float w = vx.weight[size_t(y) * vx.taps + i];
                const v4f *s = &tmp[size_t(vx.start[y] + i) * dw];
                for (int x = 0; x < dw; x++) row[x] += s[x] * w;
            }
            u32 *d = &out.px[size_t(y) * dw];
            for (int x = 0; x < dw; x++) {
                v4i v = __builtin_convertvector(row[x] + 0.5f, v4i);
                v = v < 0 ? v4i{} : v;
                v = v > 255 ? v4i{255, 255, 255, 255} : v;
                v4b b = __builtin_convertvector(v, v4b);
                memcpy(d + x, &b, 4);
            }
        }
    }
private:
    struct Axis {
        int taps;
        std::vector<int> start;
        std::vector<float> weight;
        Axis(int s, int d) {
            const double scale = double(s) / d, f = std::max(1.0, scale), support = 3 * f;
            taps = std::min(s, int(std::ceil(support)) * 2 + 1);
            start.resize(d);
            weight.resize(size_t(d) * taps);
            auto sinc = [](double x) { return x == 0 ? 1.0 : std::sin(PI * x) / (PI * x); };
            for (int i = 0; i < d; i++) {
                const double c = (i + 0.5) * scale;
                start[i] = std::clamp(int(std::floor(c - support)), 0, s - taps);
                double sum = 0;
                for (int k = 0; k < taps; k++) {
                    const double x = (start[i] + k + 0.5 - c) / f, w = std::fabs(x) < 3 ? sinc(x) * sinc(x / 3) : 0;
                    weight[size_t(i) * taps + k] = float(w);
                    sum += w;
                }
                for (int k = 0; k < taps; k++) weight[size_t(i) * taps + k] /= float(sum);
            }
        }
    };
    int sw, sh, dw, dh;
    Axis hx, vx;
};

enum class Place { Top, Middle, Bottom };

struct Caption {   // white Impact with a black outline, drawn once and blended onto each frame
    int y = 0;
    Image px;      // premultiplied ARGB
    void draw(const std::wstring &text, Place place, int w, int h) {
        px = Image();
        if (text.find_first_not_of(L" \t") == std::wstring::npos || w < 4 || h < 4) return;
        using namespace Gdiplus;
        FontFamily impact(L"Impact"), fallback(L"Segoe UI");
        const FontFamily &fam = impact.IsAvailable() ? impact : fallback;
        float size = std::max(8.f, std::min(h * 0.14f, w * 0.12f));
        GraphicsPath path;
        RectF box;
        for (int i = 0; i < 4; i++) {
            path.Reset();
            path.AddString(text.c_str(), -1, &fam, FontStyleRegular, size, PointF(0, 0), StringFormat::GenericTypographic());
            path.GetBounds(&box);
            const float full = box.Width + size / 6;
            if (full <= w * 0.96f || size <= 6) break;
            size = std::max(6.f, size * w * 0.955f / full);
        }
        const float line = std::max(2.f, size / 7), pad = line / 2 + 1;
        const int bh = std::min(h, int(std::ceil(box.Height + 2 * pad)));
        y = place == Place::Top ? int(h * 0.03f) : place == Place::Middle ? (h - bh) / 2 : h - bh - int(h * 0.03f);
        y = std::clamp(y, 0, h - bh);
        px.size(w, bh);
        Bitmap bmp(w, bh, w * 4, PixelFormat32bppPARGB, reinterpret_cast<BYTE *>(px.px.data()));
        Graphics g(&bmp);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        Matrix m(1, 0, 0, 1, (w - box.Width) / 2 - box.X, pad - box.Y);
        path.Transform(&m);
        Pen pen(Color(255, 0, 0, 0), line);
        pen.SetLineJoin(LineJoinRound);
        SolidBrush white(Color(255, 255, 255, 255));
        g.DrawPath(&pen, &path);
        g.FillPath(&white, &path);
        g.Flush(FlushIntentionSync);
    }
    void blend(Image &img) const {
        for (int r = 0; r < px.h; r++) {
            u32 *d = &img.px[size_t(y + r) * img.w];
            const u32 *s = &px.px[size_t(r) * px.w];
            for (int x = 0; x < px.w; x++) {
                const u32 a = s[x] >> 24;
                if (!a) continue;
                const u32 k = 255 - a, rb = d[x] & 0xFF00FF, g = d[x] & 0x00FF00;
                d[x] = (s[x] & 0xFFFFFF) + ((((rb * k + 0x800080) >> 8) & 0xFF00FF) | (((g * k + 0x8000) >> 8) & 0x00FF00));
            }
        }
    }
};

// ------------------------------------------------------------------ colour reduction

class Palette {
public:
    static constexpr int COLORS = 255;   // slot 255 is "unchanged since the last frame"
    u32 color[256] = {};

    struct Histogram {   // 32x32x32 bins holding a count and the true colour sums
        struct Bin { float n, r, g, b; };
        std::vector<Bin> bin = std::vector<Bin>(32768);
        void add(const Image &img) {
            std::vector<uint64_t> acc(32768 * 4);
            for (u32 p : img.px) {
                const u32 r = (p >> 16) & 255, g = (p >> 8) & 255, b = p & 255;
                uint64_t *a = &acc[size_t((r >> 3) << 10 | (g >> 3) << 5 | b >> 3) * 4];
                a[0]++; a[1] += r; a[2] += g; a[3] += b;
            }
            for (int i = 0; i < 32768; i++)
                if (acc[i * 4]) { bin[i].n += acc[i * 4]; bin[i].r += acc[i * 4 + 1]; bin[i].g += acc[i * 4 + 2]; bin[i].b += acc[i * 4 + 3]; }
        }
        void add(const Histogram &o) {
            for (int i = 0; i < 32768; i++) { bin[i].n += o.bin[i].n; bin[i].r += o.bin[i].r; bin[i].g += o.bin[i].g; bin[i].b += o.bin[i].b; }
        }
    };

    void build(const Histogram &hist) {
        struct P { float c[3], w; };
        std::vector<P> pts;
        for (auto &b : hist.bin)
            // damped weights, so a small bright icon still earns a colour next to a huge flat background
            if (b.n > 0) pts.push_back({{b.r / b.n, b.g / b.n, b.b / b.n}, std::pow(b.n, 0.6f)});
        struct Box { int lo, hi, axis; float mean[3], err; };
        auto measure = [&](int lo, int hi) {
            Box b{lo, hi, 0, {}, 0};
            double n = 0, s[3] = {}, q[3] = {};
            for (int i = lo; i < hi; i++) for (int c = (n += pts[i].w, 0); c < 3; c++) {
                s[c] += double(pts[i].w) * pts[i].c[c];
                q[c] += double(pts[i].w) * pts[i].c[c] * pts[i].c[c];
            }
            double best = -1;
            for (int c = 0; c < 3; c++) {
                b.mean[c] = float(s[c] / n);
                const double v = std::max(0.0, q[c] - s[c] * s[c] / n) * WEIGHT[c];
                b.err += float(v);
                if (v > best) { best = v; b.axis = c; }
            }
            return b;
        };
        std::vector<Box> boxes;
        if (!pts.empty()) boxes.push_back(measure(0, int(pts.size())));
        while (int(boxes.size()) < COLORS) {
            auto it = std::max_element(boxes.begin(), boxes.end(), [](auto &a, auto &b) {
                return (a.hi - a.lo > 1 ? a.err : -1) < (b.hi - b.lo > 1 ? b.err : -1); });
            if (it == boxes.end() || it->hi - it->lo < 2 || it->err <= 0) break;
            const Box b = *it;
            int mid = int(std::partition(pts.begin() + b.lo, pts.begin() + b.hi,
                                         [&](const P &p) { return p.c[b.axis] < b.mean[b.axis]; }) - pts.begin());
            mid = std::clamp(mid, b.lo + 1, b.hi - 1);
            *it = measure(b.lo, mid);
            boxes.push_back(measure(mid, b.hi));
        }
        count = int(boxes.size());
        for (int i = 0; i < count; i++) for (int c = 0; c < 3; c++) pal[c][i] = int(boxes[i].mean[c] + 0.5f);
        for (int round = 0; round < 4; round++) {   // k-means polish
            std::vector<int> owner(pts.size());
            parallel(int(pts.size() + 1023) / 1024, [&](int k) {
                for (size_t i = size_t(k) * 1024; i < std::min(pts.size(), size_t(k + 1) * 1024); i++)
                    owner[i] = nearest(int(pts[i].c[0] + .5f), int(pts[i].c[1] + .5f), int(pts[i].c[2] + .5f)) & 255;
            });
            std::vector<double> sum(256 * 4);
            for (size_t i = 0; i < pts.size(); i++) {
                double *s = &sum[size_t(owner[i]) * 4];
                s[3] += pts[i].w;
                for (int c = 0; c < 3; c++) s[c] += double(pts[i].w) * pts[i].c[c];
            }
            for (int i = 0; i < count; i++) if (sum[i * 4 + 3] > 0)
                for (int c = 0; c < 3; c++) pal[c][i] = int(sum[i * 4 + c] / sum[i * 4 + 3] + 0.5);
        }
        for (int i = 0; i < count; i++) color[i] = u32(pal[0][i]) << 16 | u32(pal[1][i]) << 8 | u32(pal[2][i]);
        // nearest colour for every 6-bit-per-channel cell, plus a flag for "good enough without dithering"
        lut.resize(1 << 18);
        parallel(64, [&](int r) {
            for (int g = 0; g < 64; g++) for (int b = 0; b < 64; b++) {
                const u32 k = nearest(r * 4 + 2, g * 4 + 2, b * 4 + 2);
                lut[size_t(r) << 12 | g << 6 | b] = u16((k & 255) | ((k >> 8) <= 100 ? 256 : 0));
            }
        });
    }

    // Maps pixels to palette slots. The dither depends only on position, so still areas stay still.
    void map(const Image &img, u8 *out) const {
        static const auto offsets = [] {
            std::vector<int8_t> m(64);
            for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x++) {
                int v = 0;
                for (int b = 0; b < 3; b++) v |= ((((x ^ y) >> b) & 1) << (5 - 2 * b)) | (((y >> b) & 1) << (4 - 2 * b));
                m[y * 8 + x] = int8_t(std::lround((v - 31.5) / 63 * 10));
            }
            return m;
        }();
        for (int y = 0; y < img.h; y++) {
            const u32 *s = &img.px[size_t(y) * img.w];
            const int8_t *row = &offsets[(y & 7) * 8];
            for (int x = 0; x < img.w; x++) {
                const u32 p = s[x];
                u16 k = lut[(p >> 18 & 63) << 12 | (p >> 10 & 63) << 6 | (p >> 2 & 63)];
                if (!(k & 256)) {
                    const int d = row[x & 7];
                    const int r = std::clamp(int(p >> 16 & 255) + d, 0, 255), g = std::clamp(int(p >> 8 & 255) + d, 0, 255),
                              b = std::clamp(int(p & 255) + d, 0, 255);
                    k = lut[(r >> 2) << 12 | (g >> 2) << 6 | b >> 2];
                }
                *out++ = u8(k);
            }
        }
    }

private:
    static constexpr int WEIGHT[3] = {3, 4, 2};   // roughly how much the eye cares about R, G, B
    int count = 0;
    alignas(32) int pal[3][256] = {};
    std::vector<u16> lut;

    u32 nearest(int r, int g, int b) const {   // returns distance << 8 | slot
        u32 best = ~0u;
        for (int i = 0; i < count; i++) {
            const int dr = pal[0][i] - r, dg = pal[1][i] - g, db = pal[2][i] - b;
            const u32 d = u32(dr * dr * WEIGHT[0] + dg * dg * WEIGHT[1] + db * db * WEIGHT[2]) << 8 | u32(i);
            best = d < best ? d : best;
        }
        return best;
    }
};

// ------------------------------------------------------------------ GIF writing

inline void lzw(const u8 *px, size_t n, std::vector<u8> &out) {
    static constexpr u32 EMPTY = ~0u;
    u32 table[8192];
    uint64_t acc = 0;
    int bits = 0, size = 9;
    u32 next = 258;
    size_t block = out.size() + 1;
    out.push_back(8);
    out.push_back(0);
    auto byte = [&](u8 b) {
        out.push_back(b);
        if (out.size() - block == 256) { out[block] = 255; block = out.size(); out.push_back(0); }
    };
    auto emit = [&](u32 c) {
        acc |= uint64_t(c) << bits;
        for (bits += size; bits >= 8; bits -= 8, acc >>= 8) byte(u8(acc));
    };
    memset(table, 0xFF, sizeof table);
    emit(256);
    u32 prefix = px[0];
    for (size_t i = 1; i < n; i++) {
        const u32 key = prefix << 8 | px[i];
        u32 h = key * 0x9E3779B1u >> 19;
        while (table[h] != EMPTY && table[h] >> 12 != key) h = (h + 1) & 8191;
        if (table[h] != EMPTY) { prefix = table[h] & 4095; continue; }
        emit(prefix);
        if (next < 4096) {
            table[h] = key << 12 | next;
            if (next == 1u << size) size++;
            next++;
        } else {
            emit(256);
            memset(table, 0xFF, sizeof table);
            size = 9;
            next = 258;
        }
        prefix = px[i];
    }
    emit(prefix);
    if (next < 4096 && next == 1u << size) size++;
    emit(257);
    if (bits) byte(u8(acc));
    out[block] = u8(out.size() - block - 1);
    if (out[block]) out.push_back(0);
}

struct ExportJob {
    std::shared_ptr<const Clip> clip;
    std::vector<Frame> frames;
    Rect crop;
    double scale = 1, speed = 1;
    int fps = 20;
    std::wstring text;
    Place place = Place::Bottom;
};

struct Canceled : std::runtime_error { Canceled() : runtime_error("Canceled") {} };

// Returns the finished file. progress(0..1) may return false to cancel. maxBytes stops early (returns empty).
inline std::vector<u8> makeGif(const ExportJob &job, const std::function<bool(double)> &progress, size_t maxBytes = SIZE_MAX) {
    const int w = std::clamp(int(std::lround(job.crop.w() * job.scale)), 1, 65535);
    const int h = std::clamp(int(std::lround(job.crop.h() * job.scale)), 1, 65535);
    const Resizer resizer(job.crop.w(), job.crop.h(), w, h);
    Caption caption;
    caption.draw(job.text, job.place, w, h);
    auto render = [&](int pic, Image &out) {
        thread_local Image full;
        job.clip->get(pic, job.crop, full);
        resizer.run(full, out);
        caption.blend(out);
    };

    // which picture shows when, in GIF ticks of 1/100 s; repeats just show for longer
    struct Shot { int pic, start; };
    std::vector<Shot> shots;
    double total = 0;
    for (auto &f : job.frames) total += f.secs;
    const int count = std::max(1, int(std::lround(total / job.speed * job.fps)));
    size_t at = 0;
    double end = job.frames[0].secs;
    for (int i = 0; i < count; i++) {
        const double t = (i + 0.5) / job.fps * job.speed;
        while (at + 1 < job.frames.size() && t >= end) end += job.frames[++at].secs;
        if (shots.empty() || shots.back().pic != job.frames[at].pic) shots.push_back({job.frames[at].pic, int(std::lround(i * 100.0 / job.fps))});
    }
    const int finish = std::max(int(std::lround(count * 100.0 / job.fps)), shots.back().start + 2), n = int(shots.size());

    Palette palette;
    {
        Palette::Histogram sum;
        std::mutex lock;
        const int samples = std::min(n, 96);
        std::atomic<bool> stop{false};
        std::atomic<int> done{0};
        parallel(samples, [&](int i) {
            if (stop) return;
            thread_local Image img;
            render(shots[size_t(i) * n / samples].pic, img);
            Palette::Histogram one;
            one.add(img);
            std::lock_guard g(lock);
            sum.add(one);
            if (!progress(0.25 * ++done / samples)) stop = true;
        });
        if (stop) throw Canceled();
        palette.build(sum);
    }

    std::vector<u8> out;
    auto word = [&](int v) { out.push_back(u8(v)); out.push_back(u8(v >> 8)); };
    for (char c : {'G', 'I', 'F', '8', '9', 'a'}) out.push_back(u8(c));
    word(w); word(h);
    for (int c : {0xF7, 0, 0}) out.push_back(u8(c));
    for (u32 c : palette.color) { out.push_back(u8(c >> 16)); out.push_back(u8(c >> 8)); out.push_back(u8(c)); }
    for (int c : {0x21, 0xFF, 11}) out.push_back(u8(c));
    for (char c : {'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0'}) out.push_back(u8(c));
    for (int c : {3, 1, 0, 0, 0}) out.push_back(u8(c));

    struct Packed { Rect r; bool clear; std::vector<u8> data; };
    auto write = [&](const Packed &p, int from, int to) {
        for (int c : {0x21, 0xF9, 4, p.clear ? 5 : 4}) out.push_back(u8(c));
        word(std::min(to - from, 65535));
        out.push_back(p.clear ? 255 : 0); out.push_back(0); out.push_back(0x2C);
        word(p.r.x0); word(p.r.y0); word(p.r.w()); word(p.r.h());
        out.push_back(0);
        out.insert(out.end(), p.data.begin(), p.data.end());
    };

    // map a batch of frames to the palette, then compress each against the one before it
    const size_t area = size_t(w) * h;
    const int batch = int(std::clamp<size_t>((192u << 20) / area, 4, 48));
    std::vector<std::vector<u8>> idx(batch + 1);   // idx[0] is the last frame of the batch before
    std::vector<Packed> packed(batch);
    Packed held;
    int heldStart = 0;
    for (int b = 0; b < n; b += batch) {
        const int m = std::min(batch, n - b);
        parallel(m, [&](int i) {
            thread_local Image img;
            render(shots[b + i].pic, img);
            idx[i + 1].resize(area);
            palette.map(img, idx[i + 1].data());
        });
        parallel(m, [&](int i) {
            Packed &p = packed[i];
            p = Packed{{0, 0, w, h}, false, {}};
            const u8 *cur = idx[i + 1].data(), *old = b + i ? idx[i].data() : nullptr;
            if (old) {
                Rect r{w, h, 0, 0};
                for (int y = 0; y < h; y++) {
                    const u8 *c = cur + size_t(y) * w, *o = old + size_t(y) * w;
                    if (!memcmp(c, o, w)) continue;
                    int l = 0, e = w;
                    while (c[l] == o[l]) l++;
                    while (c[e - 1] == o[e - 1]) e--;
                    r = {std::min(r.x0, l), std::min(r.y0, y), std::max(r.x1, e), y + 1};
                }
                p.r = r;
                if (r.x1 <= r.x0) return;   // looks identical once reduced
            }
            std::vector<u8> solid(size_t(p.r.w()) * p.r.h());
            for (int y = 0; y < p.r.h(); y++) memcpy(&solid[size_t(y) * p.r.w()], cur + size_t(p.r.y0 + y) * w + p.r.x0, p.r.w());
            lzw(solid.data(), solid.size(), p.data);
            if (!old) return;
            size_t same = 0;
            for (int y = 0; y < p.r.h(); y++) {
                const u8 *o = old + size_t(p.r.y0 + y) * w + p.r.x0;
                u8 *s = &solid[size_t(y) * p.r.w()];
                for (int x = 0; x < p.r.w(); x++) { const bool eq = s[x] == o[x]; same += eq; s[x] = eq ? 255 : s[x]; }
            }
            if (same * 20 < solid.size()) return;
            std::vector<u8> alt;
            lzw(solid.data(), solid.size(), alt);
            if (alt.size() < p.data.size()) { p.data.swap(alt); p.clear = true; }
        });
        for (int i = 0; i < m; i++) {
            if (packed[i].data.empty()) continue;
            if (b + i) write(held, heldStart, shots[b + i].start);
            held = std::move(packed[i]);
            heldStart = shots[b + i].start;
        }
        std::swap(idx[0], idx[m]);
        if (!progress(0.25 + 0.75 * (b + m) / n)) throw Canceled();
        if (out.size() + held.data.size() > maxBytes) return {};
    }
    write(held, heldStart, finish);
    out.push_back(0x3B);
    if (out.size() > maxBytes) return {};
    return out;
}

inline bool writeFile(const std::wstring &path, const std::vector<u8> &data) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    size_t at = 0;
    DWORD n = 0;
    while (at < data.size() && WriteFile(f, &data[at], DWORD(std::min<size_t>(data.size() - at, 64 << 20)), &n, nullptr) && n) at += n;
    CloseHandle(f);
    return at == data.size();
}

// ------------------------------------------------------------------ GIF reading (GDI+ handles the format)

inline std::shared_ptr<Clip> loadGif(const std::wstring &path, std::vector<Frame> &frames) {
    using namespace Gdiplus;
    Bitmap bmp(path.c_str());
    if (bmp.GetLastStatus() != Ok) return nullptr;
    const int w = bmp.GetWidth(), h = bmp.GetHeight();
    const UINT n = std::max(1u, bmp.GetFrameCount(&FrameDimensionTime));
    std::vector<u8> prop(bmp.GetPropertyItemSize(PropertyTagFrameDelay) + 1);
    auto *delays = reinterpret_cast<PropertyItem *>(prop.data());
    const bool have = prop.size() > sizeof(PropertyItem) && bmp.GetPropertyItem(PropertyTagFrameDelay, UINT(prop.size() - 1), delays) == Ok;
    auto clip = std::make_shared<Clip>(w, h);
    ::Image img;
    img.size(w, h);
    for (UINT i = 0; i < n; i++) {
        bmp.SelectActiveFrame(&FrameDimensionTime, i);
        {
            Bitmap view(w, h, w * 4, PixelFormat32bppRGB, reinterpret_cast<BYTE *>(img.px.data()));
            Graphics g(&view);
            g.Clear(Color(255, 255, 255, 255));
            g.DrawImage(&bmp, Gdiplus::Rect(0, 0, w, h), 0, 0, w, h, UnitPixel);
        }
        int cs = have && i < delays->length / 4 ? static_cast<LONG *>(delays->value)[i] : 10;
        frames.push_back({clip->add(img.px.data(), w), (cs > 1 ? cs : 10) / 100.f});
    }
    clip->finish();
    return clip;
}
