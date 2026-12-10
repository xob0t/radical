#include "text/raster.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace radical::text {

namespace {

// FT_MulFix: a * b / 65536, rounded half away from zero.
int32_t mul_fix(int64_t a, int64_t b) {
    int s = 1;
    if (a < 0) a = -a, s = -s;
    if (b < 0) b = -b, s = -s;
    const int64_t c = (a * b + 0x8000) >> 16;
    return int32_t(s > 0 ? c : -c);
}

struct Pt {
    int32_t x, y;  // 26.6
};

// Exact-area coverage accumulation (non-zero fill for the outlines fonts have). Each line adds, to the cells of the
// rows it crosses, the change in "area right of the edge" from one pixel to the next; a prefix sum along a row then
// gives each pixel its signed covered area.
class Coverage {
public:
    Coverage(int w, int h) : w_(w), h_(h), stride_(w + 2), acc_(size_t(w + 2) * size_t(h), 0.0) {}

    // A line in bitmap pixels (x right, y down).
    void line(double x0, double y0, double x1, double y1) {
        if (y0 == y1) return;
        double dir = 1.0;
        if (y0 > y1) {
            std::swap(x0, x1);
            std::swap(y0, y1);
            dir = -1.0;
        }
        const double dxdy = (x1 - x0) / (y1 - y0);
        const int r0 = std::max(0, int(std::floor(y0)));
        const int r1 = std::min(h_, int(std::ceil(y1)));
        for (int row = r0; row < r1; row++) {
            const double ya = std::max(y0, double(row)), yb = std::min(y1, double(row + 1));
            if (yb <= ya) continue;
            const double xa = x0 + (ya - y0) * dxdy, xb = x0 + (yb - y0) * dxdy;
            span(row, std::min(xa, xb), std::max(xa, xb), (yb - ya) * dir);
        }
    }

    // FreeType's 8-bit value of each pixel (see raster.h); `negate` flips the orientation that counts as positive.
    void resolve(std::vector<uint8_t>& out) const {
        out.assign(size_t(w_) * size_t(h_), 0);
        for (int y = 0; y < h_; y++) {
            const double* a = &acc_[size_t(y) * stride_];
            double s = 0;
            for (int x = 0; x < w_; x++) {
                s += a[x];
                // Clockwise outlines (TrueType's, y up) add negative area here; FreeType counts them positive.
                const double area = -s;
                const double v = std::floor(area * 256.0);
                int c;
                if (v >= 0) c = v >= 255.0 ? 255 : int(v);
                else c = v <= -256.0 ? 255 : int(-v) - 1;  // ~v
                out[size_t(y) * w_ + x] = uint8_t(c);
            }
        }
    }

private:
    void put(double* a, int i, double v) { a[std::clamp(i, 0, w_ + 1)] += v; }

    // One row's piece of an edge running from x = xl to xr (in either direction) over `d` of the row's height (signed
    // by direction). Pixel i gets d times the share of its strip that lies right of the edge.
    void span(int row, double xl, double xr, double d) {
        double* a = &acc_[size_t(row) * stride_];
        if (xr - xl < 1e-12) {  // vertical
            const double x = std::clamp(xl, 0.0, double(w_));
            const int i = int(std::floor(x));
            const double f = x - i;
            put(a, i, d * (1.0 - f));
            put(a, i + 1, d * f);
            return;
        }
        const double inv = 1.0 / (xr - xl);
        // share(i): the average over the edge of clamp(i + 1 - x, 0, 1).
        auto share = [&](int i) {
            double s = 0;
            const double full_end = std::min(xr, double(i));
            if (full_end > xl) s += full_end - xl;
            const double qa = std::max(xl, double(i)), qb = std::min(xr, double(i + 1));
            if (qb > qa) s += (qb - qa) * (double(i + 1) - (qa + qb) * 0.5);
            return s * inv;
        };
        const int i0 = int(std::floor(xl)), i1 = int(std::floor(xr));
        double prev = 0;
        for (int i = i0; i <= i1; i++) {
            const double cur = share(i);
            put(a, i, d * (cur - prev));
            prev = cur;
        }
        put(a, i1 + 1, d * (1.0 - prev));
    }

    int w_, h_, stride_;
    std::vector<double> acc_;
};

// Flattens the scaled outline into the coverage, in FreeType's steps.
class Flattener {
public:
    Flattener(Coverage& cov, int left, int top) : cov_(cov), left_(left), top_(top) {}

    void move(Pt p) {
        close();
        cur_ = start_ = p;
        open_ = true;
    }
    void line(Pt p) {
        emit(cur_, p);
        cur_ = p;
    }
    // A conic: 2^n even steps, n the number of times the deviation (in 1/256 pixel) must be quartered to reach a
    // quarter pixel (gray_render_conic).
    void conic(Pt c, Pt p) {
        const int64_t ax = (int64_t(cur_.x) - 2 * c.x + p.x) * 4, ay = (int64_t(cur_.y) - 2 * c.y + p.y) * 4;
        int64_t d = std::max(std::llabs(ax), std::llabs(ay));
        if (d <= 64) {
            line(p);
            return;
        }
        int shift = 0;
        do {
            d >>= 2;
            shift++;
        } while (d > 64);
        const int n = 1 << std::min(shift, 16);
        const double x0 = cur_.x, y0 = cur_.y;
        double px = x0, py = y0;
        for (int i = 1; i <= n; i++) {
            const double t = double(i) / n, u = 1 - t;
            const double x = u * u * x0 + 2 * u * t * c.x + t * t * p.x;
            const double y = u * u * y0 + 2 * u * t * c.y + t * t * p.y;
            emitd(px, py, x, y);
            px = x, py = y;
        }
        cur_ = p;
    }
    // A cubic: bisected until its control points lie within half a pixel of the chord's trisection points
    // (gray_render_cubic).
    void cubic(Pt c1, Pt c2, Pt p) {
        cubic_rec(cur_.x, cur_.y, c1.x, c1.y, c2.x, c2.y, p.x, p.y, 0);
        cur_ = p;
    }
    void close() {
        if (open_ && (cur_.x != start_.x || cur_.y != start_.y)) emit(cur_, start_);
        cur_ = start_;
        open_ = false;
    }

private:
    void cubic_rec(double x0, double y0, double x1, double y1, double x2, double y2, double x3, double y3, int depth) {
        // In 1/256 pixel, against half a pixel, as FreeType measures it (its arc runs from the end point back).
        const double k = 4.0, lim = 128.0;
        const bool flat = std::fabs((2 * x3 - 3 * x2 + x0) * k) <= lim && std::fabs((2 * y3 - 3 * y2 + y0) * k) <= lim &&
                          std::fabs((x3 - 3 * x1 + 2 * x0) * k) <= lim && std::fabs((y3 - 3 * y1 + 2 * y0) * k) <= lim;
        if (flat || depth >= 16) {
            emitd(x0, y0, x3, y3);
            return;
        }
        const double ax = (x0 + x1) / 2, ay = (y0 + y1) / 2, bx = (x1 + x2) / 2, by = (y1 + y2) / 2;
        const double cx = (x2 + x3) / 2, cy = (y2 + y3) / 2;
        const double dx = (ax + bx) / 2, dy = (ay + by) / 2, ex = (bx + cx) / 2, ey = (by + cy) / 2;
        const double mx = (dx + ex) / 2, my = (dy + ey) / 2;
        cubic_rec(x0, y0, ax, ay, dx, dy, mx, my, depth + 1);
        cubic_rec(mx, my, ex, ey, cx, cy, x3, y3, depth + 1);
    }
    void emit(Pt a, Pt b) { emitd(a.x, a.y, b.x, b.y); }
    void emitd(double ax, double ay, double bx, double by) {
        cov_.line(ax / 64.0 - left_, top_ - ay / 64.0, bx / 64.0 - left_, top_ - by / 64.0);
    }

    Coverage& cov_;
    int left_, top_;
    Pt cur_{0, 0}, start_{0, 0};
    bool open_ = false;
};

constexpr int kMaxSide = 4096;

}  // namespace

int32_t scale_16_16(int pixel_size, int units_per_em) {
    if (units_per_em <= 0 || pixel_size <= 0) return 0;
    const int64_t a = int64_t(pixel_size) * 64;
    return int32_t(((a << 16) + units_per_em / 2) / units_per_em);
}

int32_t to_26_6(float units, int32_t scale) {
    const double u = units;
    if (u == std::floor(u) && std::fabs(u) < 1e9) return mul_fix(int64_t(u), scale);
    const double v = u * double(scale) / 65536.0;  // CFF's fractional coordinates
    return int32_t(v < 0 ? -std::floor(-v + 0.5) : std::floor(v + 0.5));
}

float advance_pixels(int advance_units, int pixel_size, int units_per_em) {
    return float(to_26_6(float(advance_units), scale_16_16(pixel_size, units_per_em))) / 64.0f;
}

int embolden_pixels(int pixel_size) { return std::max(1, (pixel_size + 12) / 24); }

void rasterize(const Path& path, int units_per_em, const RasterParams& params, GlyphBitmap& out) {
    out = GlyphBitmap{};
    if (path.empty() || params.pixel_size <= 0) return;
    const int32_t scale = scale_16_16(params.pixel_size, units_per_em);
    auto tr = [&](float x, float y) {
        Pt p{to_26_6(x, scale), to_26_6(y, scale)};
        if (params.oblique) p.x += mul_fix(p.y, 0x0366A);
        return p;
    };
    struct Cmd {
        PathCmd::Kind kind;
        Pt p[3];
    };
    std::vector<Cmd> cmds;
    cmds.reserve(path.size());
    int32_t xmin = INT32_MAX, ymin = INT32_MAX, xmax = INT32_MIN, ymax = INT32_MIN;
    for (const PathCmd& c : path) {
        Cmd s{c.kind, {}};
        const int n = c.kind == PathCmd::Close ? 0 : c.kind == PathCmd::Quad ? 2 : c.kind == PathCmd::Cubic ? 3 : 1;
        for (int i = 0; i < n; i++) {
            s.p[i] = tr(c.x[i], c.y[i]);
            xmin = std::min(xmin, s.p[i].x), xmax = std::max(xmax, s.p[i].x);
            ymin = std::min(ymin, s.p[i].y), ymax = std::max(ymax, s.p[i].y);
        }
        cmds.push_back(s);
    }
    if (xmin > xmax) return;
    // The control box, out to whole pixels.
    const int left = xmin >> 6, right = (xmax + 63) >> 6, bottom = ymin >> 6, top = (ymax + 63) >> 6;
    const int w = right - left, h = top - bottom;
    if (w <= 0 || h <= 0 || w > kMaxSide || h > kMaxSide) return;

    Coverage cov(w, h);
    Flattener fl(cov, left, top);
    for (const Cmd& c : cmds) {
        switch (c.kind) {
            case PathCmd::Move: fl.move(c.p[0]); break;
            case PathCmd::Line: fl.line(c.p[0]); break;
            case PathCmd::Quad: fl.conic(c.p[0], c.p[1]); break;
            case PathCmd::Cubic: fl.cubic(c.p[0], c.p[1], c.p[2]); break;
            case PathCmd::Close: fl.close(); break;
        }
    }
    fl.close();

    out.width = w;
    out.height = h;
    out.left = left;
    out.top = top;
    cov.resolve(out.coverage);
    if (params.mode == RasterMode::Mono)
        for (uint8_t& v : out.coverage) v = v >= 128 ? 255 : 0;
    if (params.embolden) {  // widened to the right by the extra advance bold gets
        const int k = embolden_pixels(params.pixel_size);
        const int nw = w + k;
        std::vector<uint8_t> wide(size_t(nw) * size_t(h), 0);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < nw; x++) {
                uint8_t m = 0;
                for (int s = std::max(0, x - k); s <= std::min(w - 1, x); s++) m = std::max(m, out.coverage[size_t(y) * w + s]);
                wide[size_t(y) * nw + x] = m;
            }
        out.width = nw;
        out.coverage = std::move(wide);
    }
}

}  // namespace radical::text
