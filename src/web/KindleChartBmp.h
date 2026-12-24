// ============================================================================
// src/web/KindleChartBmp.h — the 24-hour trend chart, as a 4-bit greyscale BMP
//
// SEPARATED FROM KindleDashboard.cpp FOR THE SAME REASON NodeTable.h IS
// SEPARATED FROM EspNowIngest.cpp: there is no Arduino in here, no web server
// and no filesystem — only arithmetic over a TrendRing snapshot and bytes
// written into a caller's buffer. That makes it reachable from
// tests/host/test_kindle_chart_bmp.cpp, and the parts of this feature most
// likely to be wrong are exactly the parts a host can check: the header
// layout, the bottom-up row order, the 4-bit packing, and the guarantee that
// the same image comes out no matter how the transport chops it up.
//
// It matters because the streamer serves this over the network a chunk at a
// time, and the first version of that code wrote a 118-byte header into
// whatever buffer it was handed without looking at the size.
// ============================================================================
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

#include "../pipeline/TrendRing.h"

// ============================================================================
// 4-bit grayscale BMP streaming for /kindle/graph.bmp
// ============================================================================
// BMP format: 14-byte file header + 40-byte info header + 64-byte palette
// (16 entries × 4 bytes) + pixel data (bottom-up, 4-bit packed).
//
// The ESP32 cannot hold the full image in RAM (even at 560×220 it would be
// 62 KB), so we stream it chunk by chunk using AsyncWebServer's chunked
// response. Each chunk renders a few rows into a small stack buffer.

// 16-shade greyscale palette, matched to the CSS values in the HTML dashboard.
// Index 0 = black (#000), index 15 = white (#fff).
constexpr uint8_t BMP_PALETTE[16] = {
    0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
    0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF
};

// Map a CSS hex grey like 0xD5 to a palette index.
inline uint8_t cssGrey(uint8_t hex) { return hex >> 4; }

/// 14-byte file header + 40-byte info header + 16 palette entries of 4 bytes.
/// Named because the streaming filler indexes into it and a literal 118 in
/// three places is how an off-by-one gets in.
constexpr size_t KD_BMP_HEADER_SIZE = 14 + 40 + 64;

/// The widest row the streamer has to cache: 1000 px at two pixels per byte.
constexpr size_t KD_BMP_MAX_ROW_BYTES = 500;

inline size_t writeBmpHeader(uint8_t* buf, uint16_t w, uint16_t h) {
    const uint16_t rowBytes = w / 2;  // 4-bit, w is always even
    const uint32_t pixelSize = (uint32_t)rowBytes * h;
    const uint32_t headerSize = KD_BMP_HEADER_SIZE;
    const uint32_t fileSize = headerSize + pixelSize;

    // BITMAPFILEHEADER (14 bytes)
    buf[0] = 'B'; buf[1] = 'M';
    memcpy(buf + 2, &fileSize, 4);
    memset(buf + 6, 0, 4);  // reserved
    memcpy(buf + 10, &headerSize, 4);

    // BITMAPINFOHEADER (40 bytes)
    uint32_t infoSize = 40;
    memcpy(buf + 14, &infoSize, 4);
    int32_t sw = w, sh = h;  // signed for BMP
    memcpy(buf + 18, &sw, 4);
    memcpy(buf + 22, &sh, 4);  // positive = bottom-up
    uint16_t planes = 1;
    memcpy(buf + 26, &planes, 2);
    uint16_t bpp = 4;
    memcpy(buf + 28, &bpp, 2);
    memset(buf + 30, 0, 24);  // compression=0, rest zeros

    // Palette: 16 greyscale entries (BGRA)
    for (int i = 0; i < 16; i++) {
        uint8_t v = BMP_PALETTE[i];
        buf[54 + i*4 + 0] = v;  // B
        buf[54 + i*4 + 1] = v;  // G
        buf[54 + i*4 + 2] = v;  // R
        buf[54 + i*4 + 3] = 0;  // A
    }
    return headerSize;  // 118 bytes
}

// ── The image's own size and margins, in one place ──────────────────────────
//
// BOTH ARE READ BY SOMETHING THAT IS NOT THE RENDERER. handleKindleGraph()
// picks the size; ChartBmpCtx::init() derives the plot area from it; and
// /kindle/data has to tell the Kindle where that plot area is, because the
// image is a 4-bit BMP with no font in it and the axis labels are drawn on
// top by FBInk. Three copies of `W * 40 / 560` in three files is three copies
// to keep in step, and the one that goes stale first is the one nothing
// compiles — the shell script's.
//
// So they are functions, and every caller asks. A resize or a margin change
// then moves the labels with the image instead of leaving them behind it.
namespace ChartBmp {

/// The image served for a panel of this width. 1072-wide readers get the
/// larger one; everything else the 600-wide panel's.
inline uint16_t imageW(uint16_t panelW) { return (panelW > 600) ? 1000 : 560; }
inline uint16_t imageH(uint16_t panelW) { return (panelW > 600) ? 396 : 220; }

/// The height a reader that follows the layout asks for — /kindle/graph.bmp?h=
/// — held to what that layout can produce: never much under the ordinary
/// chart, never more than three of it. 0 means "not asked", which is the
/// fixed image an older reader has always been sent. The image is streamed a
/// row at a time, so its height costs time on the wire and nothing in memory.
inline uint16_t clampH(uint16_t h, uint16_t panelW) {
    const uint16_t base = imageH(panelW);
    if (h == 0) return base;
    const uint16_t lo = (uint16_t)(base * 9 / 10), hi = (uint16_t)(base * 3);
    return h < lo ? lo : (h > hi ? hi : h);
}

/// The width a reader asks for — /kindle/graph.bmp?w= — held the same way:
/// the landscape page's chart sits beside the readings and is narrower than
/// the upright one. A multiple of 8, because the rows are four-bit pixels
/// padded to whole 32-bit words and every width here is then already one; and
/// never wider than the streamer's row buffer. 0 means "not asked".
inline uint16_t clampW(uint16_t w, uint16_t panelW) {
    const uint16_t base = imageW(panelW);
    if (w == 0) return base;
    uint16_t lo = (uint16_t)(base * 6 / 10), hi = (uint16_t)(base * 3 / 2);
    if (hi > 1000) hi = 1000;
    w = w < lo ? lo : (w > hi ? hi : w);
    return (uint16_t)(w & ~7u);
}

/// The plot area inside that image, in image pixels. The margins are the
/// 560x220 design's, scaled with the image — so each divides by the design's
/// own dimension, 560 across and 220 down.
///
/// THE VERTICAL PAIR DIVIDED BY 200 UNTIL THE CHART GREW. While the design was
/// 200 tall that was the same arithmetic; at 220 it is a factor of 1.1, and the
/// panel plotted its curve into 181 px where the page's SVG — which places its
/// own margins at a flat kdPx(10) and kdPx(26) — used 184, one pixel lower and
/// a percent and a half shorter. Two renderings of one chart, disagreeing by an
/// amount no photograph would ever settle. check_kindle_parity.py compares
/// GR_W/GR_H and not these, so nothing else was going to say so.
inline int marginL(uint16_t w) { return w * 40 / 560; }
/// `right`: the second line has a scale of its own (ChartBmpCtx::ownB), and
/// its values stand right of the plot in a margin as wide as the left one.
inline int marginR(uint16_t w, bool right = false) {
    return w - w * (right ? 40 : 4) / 560;
}
inline int marginT(uint16_t h) { return h * 10 / 220; }
inline int marginB(uint16_t h) { return h - h * 26 / 220; }

}  // namespace ChartBmp

/// The scale one line or two are drawn to, from their lowest and highest
/// readings: 6 % padding either side with a floor of 0.4, the same in the
/// image, the page's SVG and the panel's axis labels — a second opinion in
/// any of them would label the chart with somebody else's scale. Nothing
/// recorded (lo > hi) comes back as an arbitrary span, which no label shows.
/// Widen lo..hi to take in every hour of `h` that has a reading; nothing
/// when !have. Start from lo = 1e9, hi = -1e9.
inline void chartRange(const TrendRing::Hour* h, bool have, float& lo, float& hi) {
    if (!have) return;
    for (int i = 0; i < TrendRing::HOURS; i++) {
        if (!h[i].count) continue;
        if (h[i].min < lo) lo = h[i].min;
        if (h[i].max > hi) hi = h[i].max;
    }
}

inline void chartScale(float& lo, float& hi, float& span) {
    if (lo > hi) { lo = 0.0f; hi = 1.0f; }
    float pad = (hi - lo) * 0.06f;
    if (pad < 0.4f) pad = 0.4f;
    lo -= pad; hi += pad;
    span = hi - lo;
    if (span < 0.001f) span = 1.0f;  // safety
}

/// Where an alert's limit falls between the top and the bottom of the plot, or
/// -1 when it is not on it.
inline int chartLimitY(float v, float lo, float hi, int top, int bottom) {
    if (!(v >= lo && v <= hi) || !(hi > lo)) return -1;
    return top + (int)((hi - v) / (hi - lo) * (float)(bottom - top));
}

// Rendering context for the BMP chart, computed once and shared across chunks.
struct ChartBmpCtx {
    uint16_t W, H;
    uint16_t rowBytes;
    int L, R, T, B;
    float dx;
    float lo, hi, span;
    TrendRing::Hour tOut[TrendRing::HOURS];
    TrendRing::Hour tIn[TrendRing::HOURS];
    bool haveOut, haveIn;
    /// The wall page's line behind the headline (/kindle/graph.bmp?line=1):
    /// the outdoor mean alone, light grey and thick, edge to edge, with no
    /// grid, band or indoor line — the headline's figures are drawn over it.
    bool lineOnly = false;
    /// ...and on black, for a place set white on black: a mid grey line.
    bool lineInv = false;
    /// The second line on a scale of its own, when it is not the same metric
    /// as the first — a temperature and a pressure share no axis. Its values
    /// go down the right; ChartBmp::marginR(w, true) leaves room for them.
    bool ownB = false;
    /// The limit of an alert that is firing on each line's reading, or NaN: a
    /// dashed rule across the plot, when it is inside the scale. The scale is
    /// the readings' alone — a limit far off would press the curve flat.
    float limit[2] = {NAN, NAN};
    int   limitY[2];
    float yScale;  // (B - T) / span
    float loB, hiB, spanB, yScaleB;  // the second line's, when ownB

    // Precomputed X positions for each hour
    int hourX[TrendRing::HOURS];
    // Precomputed outdoor band Y (min/max) and mean Y for each hour
    int outMinY[TrendRing::HOURS];
    int outMaxY[TrendRing::HOURS];
    int outMeanY[TrendRing::HOURS];
    int inMeanY[TrendRing::HOURS];
    bool hourValid[TrendRing::HOURS];    // outdoor has data
    bool inHourValid[TrendRing::HOURS];  // indoor has data

    // Grid line Y positions (5 lines)
    //
    // THE LINES HAVE NO LABELS, and that is a real gap rather than an
    // oversight in this struct. A gridLabel[5][8] used to be computed here and
    // was never read: nothing in renderRow() draws it, and drawing text into a
    // 4-bit BMP would need a bitmap font on the ESP32 that this firmware does
    // not carry. The Kindle draws every other string on the dashboard itself
    // with FBInk, so if the axis is to be labelled, the values belong in
    // /kindle/data next to the rest of the text and the script should place
    // them — not here. Removed rather than left in place, because a populated
    // array that no code reads reads as a feature that works.
    int gridY[5];

    void init(uint16_t width, uint16_t height) {
        W = width;
        H = height;
        rowBytes = W / 2;
        L = ChartBmp::marginL(W);
        if (lineOnly) ownB = false;
        R = ChartBmp::marginR(W, ownB);
        T = ChartBmp::marginT(H);
        B = ChartBmp::marginB(H);
        if (lineOnly) { L = 0; R = W - 1; T = 4; B = H - 5; haveIn = false; }
        dx = (float)(R - L) / (float)(TrendRing::HOURS - 1);

        // Compute Y scale
        lo = loB = 1e9f; hi = hiB = -1e9f;
        chartRange(tOut, haveOut, lo, hi);
        chartRange(tIn, haveIn, ownB ? loB : lo, ownB ? hiB : hi);
        chartScale(lo, hi, span);
        yScale = (float)(B - T) / span;
        if (ownB) {
            chartScale(loB, hiB, spanB);
        } else {
            loB = lo; hiB = hi; spanB = span;
        }
        yScaleB = (float)(B - T) / spanB;

        limitY[0] = chartLimitY(limit[0], lo, hi, T, B);
        limitY[1] = haveIn ? chartLimitY(limit[1], loB, hiB, T, B) : -1;

        // Precompute positions
        for (int i = 0; i < TrendRing::HOURS; i++) {
            hourX[i] = L + (int)(dx * (float)i);
            hourValid[i] = haveOut && tOut[i].count > 0;
            inHourValid[i] = haveIn && tIn[i].count > 0;
            if (hourValid[i]) {
                outMinY[i] = T + (int)((hi - tOut[i].min) * yScale);
                outMaxY[i] = T + (int)((hi - tOut[i].max) * yScale);
                outMeanY[i] = T + (int)((hi - tOut[i].sum / tOut[i].count) * yScale);
            }
            if (inHourValid[i]) {
                inMeanY[i] = T + (int)((hiB - tIn[i].sum / tIn[i].count) * yScaleB);
            }
        }

        // Grid lines
        for (int k = 0; k <= 4; k++)
            gridY[k] = T + (int)((float)(B - T) * (float)k / 4.0f);
    }

    // Render one row of pixels. `y` is in image coordinates (0=top).
    // `bmpY` is the BMP row (bottom-up: bmpY = H-1-y).
    void renderRow(uint8_t* row, int y) const {
        // Fill with white (palette index 15)
        memset(row, lineInv ? 0x00 : 0xFF, rowBytes);
        if (lineOnly) { renderLine(row, y, 2, cssGrey(lineInv ? 0x77 : 0xC0)); return; }

        // ── Vertical grid lines (every 3h + "now") ──
        if (y >= T && y <= B) {
            uint8_t vgridGrey = cssGrey(0xD5);  // #d5d5d5 → palette ~13
            for (int i = 0; i < TrendRing::HOURS; i += 3)
                setPixel4(row, hourX[i], vgridGrey);
            setPixel4(row, hourX[TrendRing::HOURS - 1], vgridGrey);
        }

        // ── Horizontal grid lines ──
        for (int k = 0; k <= 4; k++) {
            if (y == gridY[k]) {
                uint8_t c = (k == 4) ? cssGrey(0x77) : cssGrey(0xC4);
                for (int x = L; x <= R; x++)
                    setPixel4(row, x, c);
            }
        }

        // ── Outdoor min-max band ──
        if (haveOut) {
            for (int i = 0; i < TrendRing::HOURS - 1; i++) {
                if (!hourValid[i] || !hourValid[i+1]) continue;
                // Interpolate band for this row between hour i and i+1
                int x0 = hourX[i], x1 = hourX[i+1];
                auto lerp = [&](const int* v, int x) {
                    float t = (x1 > x0) ? (float)(x - x0) / (float)(x1 - x0) : 0;
                    return v[i] + (int)(t * (v[i+1] - v[i]));
                };
                for (int x = x0; x <= x1; x++) {
                    int minY = lerp(outMinY, x);
                    int maxY = lerp(outMaxY, x);
                    if (y >= maxY && y <= minY) {
                        // Inside band: fill with #d8d8d8
                        setPixel4(row, x, cssGrey(0xD8));
                    }
                    // Band outline (#8f8f8f), joined to the next column's, so
                    // a steep hour is a line and not a column of dots.
                    const int nx = x < x1 ? x + 1 : x;
                    if (inSpan(y, maxY, lerp(outMaxY, nx), 0) ||
                        inSpan(y, minY, lerp(outMinY, nx), 0)) {
                        setPixel4(row, x, cssGrey(0x8F));
                    }
                }
            }
        }

        // ── The limit of a firing alert (2px, #000, dashed 12-6) ──
        for (int s = 0; s < 2; s++)
            if (limitY[s] >= 0 && (y == limitY[s] || y == limitY[s] + 1))
                for (int x = L; x <= R; x++)
                    if ((x - L) % 18 < 12) setPixel4(row, x, 0);

        // ── Outdoor mean line (3px wide, #000) ──
        renderLine(row, y, 1, 0);

        // ── Indoor mean line (2px wide, #777, dashed 7-5) ──
        if (haveIn) {
            for (int i = 0; i < TrendRing::HOURS - 1; i++) {
                if (!inHourValid[i] || !inHourValid[i+1]) continue;
                int x0 = hourX[i], x1 = hourX[i+1];
                for (int x = x0; x <= x1; x++) {
                    // Dash pattern: 7px on, 5px off
                    int phase = (x - x0) % 12;
                    if (phase >= 7) continue;  // gap
                    auto at = [&](int xx) {
                        float t = (x1 > x0) ? (float)(xx - x0) / (float)(x1 - x0) : 0;
                        return inMeanY[i] + (int)(t * (inMeanY[i+1] - inMeanY[i]));
                    };
                    const int my = at(x), myN = at(x < x1 ? x + 1 : x);
                    if (inSpan(y, my, myN, 0) || inSpan(y, my + 1, myN + 1, 0))
                        setPixel4(row, x, cssGrey(0x77));
                }
            }
        }
    }

    /// The outdoor mean line on row `y`, 2 * `half` + 1 px thick.
    void renderLine(uint8_t* row, int y, int half, uint8_t palIdx) const {
        if (!haveOut) return;
        for (int i = 0; i < TrendRing::HOURS - 1; i++) {
            if (!hourValid[i] || !hourValid[i+1]) continue;
            int x0 = hourX[i], x1 = hourX[i+1];
            auto at = [&](int x) {
                return outMeanY[i] + (x1 > x0 ? (x - x0) * (outMeanY[i+1] - outMeanY[i])
                                                  / (x1 - x0) : 0);
            };
            for (int x = x0; x <= x1; x++) {
                // From this column's height to the next one's: a rise steeper
                // than a pixel a column is still one unbroken line.
                if (inSpan(y, at(x), at(x < x1 ? x + 1 : x), half))
                    setPixel4(row, x, palIdx);
            }
        }
    }

    /// Whether row `y` is on the run from height `a` to `b`, `half` px either side.
    static bool inSpan(int y, int a, int b, int half) {
        const int lo = a < b ? a : b, hi = a < b ? b : a;
        return y >= lo - half && y <= hi + half;
    }

    // Set a single pixel in a 4-bit packed row buffer.
    void setPixel4(uint8_t* row, int x, uint8_t palIdx) const {
        if (x < 0 || x >= W) return;
        int byteIdx = x / 2;
        if (x & 1)
            row[byteIdx] = (row[byteIdx] & 0xF0) | (palIdx & 0x0F);
        else
            row[byteIdx] = (palIdx << 4) | (row[byteIdx] & 0x0F);
    }
};

// ---------------------------------------------------------------------------
// Serving the image a piece at a time
// ---------------------------------------------------------------------------

/// The whole file — header and pixels — as a byte sequence a caller can read
/// any slice of, in order.
///
/// This exists as a type of its own rather than as a lambda in the web handler
/// because the transport decides the slice sizes and the transport is not
/// available to a test. `maxLen` on the real path is whatever is left of the
/// TCP window after the response headers: usually about 1.4 kB, occasionally a
/// handful of bytes, and by construction smallest when the connection is
/// already under pressure. Code that assumed otherwise wrote a 118-byte header
/// into a buffer it never measured.
///
/// One rendered row is cached, so a row split across several reads is drawn
/// once. Reads must advance — this is a stream, not random access.
struct ChartBmpReader {
    ChartBmpCtx ctx;
    uint8_t     header[KD_BMP_HEADER_SIZE];
    uint32_t    sent  = 0;
    uint32_t    total = 0;

    int         cachedRow = -1;
    uint8_t     row[KD_BMP_MAX_ROW_BYTES];

    /// Lay out the header and compute the total size. Call after ctx.init().
    void begin() {
        writeBmpHeader(header, ctx.W, ctx.H);
        total     = (uint32_t)KD_BMP_HEADER_SIZE + (uint32_t)ctx.rowBytes * ctx.H;
        sent      = 0;
        cachedRow = -1;
    }

    bool done() const { return sent >= total; }

    /// Copy up to `maxLen` more bytes into `out`. Returns how many, which is 0
    /// only at the end of the image. Correct for every `maxLen >= 1`.
    size_t read(uint8_t* out, size_t maxLen) {
        size_t n = 0;
        while (n < maxLen && sent < total) {
            size_t take;
            if (sent < KD_BMP_HEADER_SIZE) {
                take = KD_BMP_HEADER_SIZE - sent;
                if (take > maxLen - n) take = maxLen - n;
                memcpy(out + n, header + sent, take);
            } else {
                const uint32_t px  = sent - (uint32_t)KD_BMP_HEADER_SIZE;
                const int      r   = (int)(px / ctx.rowBytes);
                const uint32_t off = px % ctx.rowBytes;
                if (cachedRow != r) {
                    // BMP rows run bottom-up; the renderer thinks top-down.
                    ctx.renderRow(row, ctx.H - 1 - r);
                    cachedRow = r;
                }
                take = ctx.rowBytes - off;
                if (take > maxLen - n) take = maxLen - n;
                memcpy(out + n, row + off, take);
            }
            n    += take;
            sent += (uint32_t)take;
        }
        return n;
    }
};
