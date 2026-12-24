// ============================================================================
// tests/host/test_kindle_flow.cpp
//
// src/web/KindleFlow.h — where everything on the e-ink page goes, worked out
// for what is on it.
//
// WHAT IS WORTH TESTING HERE
// --------------------------
// Not whether the page looks right — tools/kindle_preview and a photograph of
// the panel answer that. What is worth testing is the arithmetic, because
// every failure of it is a page that renders perfectly and is wrong: a section
// drawn over the one under it, a figure wider than its column (the browser
// clips it; FBInk draws straight over its neighbour), a footer pushed off the
// bottom of an 800 px screen with no scrollbar to say so. So this walks every
// combination of switches and counts and checks those three things, and then
// the handful of pages the change exists for.
//
//   g++ -std=gnu++17 -Wall -Wextra -O1 -g -I tests/host/shims -I.
//       tests/host/test_kindle_flow.cpp -o t && ./t
// ============================================================================
#include <string>
#include <cstring>
#include <cstdio>

#include "src/web/KindleFlow.h"
#include "check.h"

// The widths the default places come to — pressure with its arrow, a dew
// point, a CO2, and the indoor three — so the cases below read as the page.
static unsigned advPress() { return kdFlowWorstAdvance("pressure", "1008", "hPa", true); }
static unsigned advDew()   { return kdFlowWorstAdvance("dew_point", "3.1", "\xC2\xB0", false); }
static unsigned advCo2()   { return kdFlowWorstAdvance("co2", "640", "ppm", false); }
static unsigned advTemp()  { return kdFlowWorstAdvance("temperature", "21.0", "\xC2\xB0", false); }
/// The indoor row's first place, as the collector measures it.
static unsigned advTemp1() { return kdFlowFirstInAdvance("temperature", "21.0", "\xC2\xB0", false); }
static unsigned advHum()   { return kdFlowWorstAdvance("humidity", "44", "%", false); }
static unsigned advAqi()   { return kdFlowWorstAdvance("aqi", "42", "", false); }

/// What the dashboard defaults to: pressure and dew point in the grid, the
/// indoor three under the clock — see kdZonesDefault().
static KdFlowIn defaultPage() {
    KdFlowIn in;
    in.nGrid = 2;
    in.gridAdv[0] = (uint16_t)advPress();
    in.gridAdv[1] = (uint16_t)advDew();
    in.nIn = 3;
    in.inAdv[0] = (uint16_t)advTemp1();
    in.inAdv[1] = (uint16_t)advHum();
    in.inAdv[2] = (uint16_t)advAqi();
    return in;
}

// ---------------------------------------------------------------------------
// The widths a place is sized by
// ---------------------------------------------------------------------------
static void test_worst_advance_is_the_widest_it_gets() {
    // A temperature is sized for a sign and two digits whatever it reads, so
    // 9.8 and -12.4 give one layout and a warm afternoon does not shrink the
    // grid on the next repaint. (Everywhere but the indoor row's first place:
    // see test_first_indoor_place.)
    CHECK_EQ(kdFlowWorstAdvance("temperature", "9.8", "\xC2\xB0", false),
             kdFlowWorstAdvance("temperature", "-12.4", "\xC2\xB0", false));
    // Pressure in hPa is sized for four digits: 999 and 1008 are one layout.
    CHECK_EQ(kdFlowWorstAdvance("pressure", "999", "hPa", false),
             kdFlowWorstAdvance("pressure", "1008", "hPa", false));
    // ...and in mmHg for three.
    CHECK(kdFlowWorstAdvance("pressure", "756", "mmHg", false) <
          kdFlowWorstAdvance("pressure", "1008", "mmHg", false));
    // Humidity for 100.
    CHECK_EQ(kdFlowWorstAdvance("humidity", "44", "%", false),
             kdFlowWorstAdvance("humidity", "100", "%", false));
    // CO2 is sized for four digits and light for five, so a room around
    // 1000 ppm or a sky around 10 000 lx does not resize (and so repaint) the
    // page each time it crosses.
    CHECK_EQ(kdFlowWorstAdvance("co2", "987", "ppm", false),
             kdFlowWorstAdvance("co2", "1012", "ppm", false));
    CHECK_EQ(kdFlowWorstAdvance("lux", "9800", "lx", false),
             kdFlowWorstAdvance("lux", "10200", "lx", false));
    // A metric the table does not know is sized by what it reads, and grows
    // with it.
    CHECK(kdFlowWorstAdvance("voltage", "3.7", "V", false) <
          kdFlowWorstAdvance("voltage", "12.1", "V", false));
    // The decimals are the place's own.
    CHECK(kdFlowWorstAdvance("temperature", "21", "\xC2\xB0", false) <
          kdFlowWorstAdvance("temperature", "21.0", "\xC2\xB0", false));
    // The unit and the arrow are part of the width.
    CHECK(kdFlowWorstAdvance("pressure", "1008", "hPa", true) >
          kdFlowWorstAdvance("pressure", "1008", "hPa", false));
    CHECK(kdFlowWorstAdvance("pressure", "1008", "hPa", false) >
          kdFlowWorstAdvance("pressure", "1008", "", false));
    // Nothing printed is still something to size.
    CHECK(kdFlowWorstAdvance("aqi", "", "", false) > 0);
}

// ---------------------------------------------------------------------------
// The ordinary page is where it was
// ---------------------------------------------------------------------------
static void test_the_ordinary_page_keeps_its_sections() {
    // Everything on and a forecast: there is no room to give, and the
    // sections land exactly where kindle/layout/600x800.conf puts them.
    const KdFlow f = kdFlowCompute(defaultPage());
    CHECK_EQ(f.topBot, 282);
    CHECK_EQ(f.rule2Y, 282);
    CHECK_EQ(f.grY, 308);
    CHECK_EQ(f.grH, 220);
    CHECK_EQ(f.rule3Y, 552);
    CHECK_EQ(f.wkRuleY, 676);
    CHECK_EQ(f.heroSz, 88);
    CHECK_EQ(f.bigSz, 52);
    CHECK_EQ(f.clSize, 96);
    CHECK_EQ(f.labSz, 14);
    CHECK_EQ(f.subY, 128);
    CHECK_EQ(f.sepH, 252);
    CHECK_EQ(f.inRuleY, 124);
    CHECK_EQ(f.inLabY, 134);
    // But the two grid readings are no longer the same size as four would
    // be: one row, set as large as a half-column takes.
    CHECK_EQ(f.gridNRows, 1);
    CHECK_EQ(f.gridRows[0], 2);
    CHECK(f.gridValSz > 34);
}

// ---------------------------------------------------------------------------
// The pages the change is for
// ---------------------------------------------------------------------------
static void test_no_week_strip_moves_everything_down() {
    KdFlowIn in = defaultPage();
    in.week = false;
    const KdFlow f = kdFlowCompute(in);
    // The 88 px the strip had are given back: the forecast sits on the footer,
    // and the readings above took the space.
    CHECK_EQ(f.wkRuleY, KDF_FOOT_Y);
    CHECK_EQ(f.rule3Y + KDF_FC_H, KDF_FOOT_Y);
    const KdFlow o = kdFlowCompute(defaultPage());
    CHECK(f.topBot > o.topBot);
    CHECK(f.heroSz > o.heroSz);
    CHECK(f.grH >= KDF_CHART_MIN);
}

static void test_no_forecast_is_the_old_standalone_and_more() {
    KdFlowIn in = defaultPage();
    in.forecast = false;
    const KdFlow f = kdFlowCompute(in);
    // The headline and the clock grow to the standalone page's sizes...
    CHECK(f.heroSz >= 103);
    CHECK(f.clSize >= 109);
    // ...the chart keeps its height and ends on the week strip's rule...
    CHECK_EQ(f.rule3Y, 676);
    CHECK(f.grH >= KDF_CHART_MIN);
    // ...and the two grid readings go one under the other, larger than they
    // could ever be side by side.
    CHECK_EQ(f.gridNRows, 2);
    CHECK_EQ(f.gridRows[0], 1);
    CHECK_EQ(f.gridRows[1], 1);
    CHECK(f.gridValSz >= 55);
}

static void test_readings_first_then_the_chart() {
    // With the forecast and the week both off there is more room than the
    // readings can use. They take what makes their type grow, and the chart
    // gets the rest.
    KdFlowIn in = defaultPage();
    in.forecast = false;
    in.week = false;
    const KdFlow f = kdFlowCompute(in);
    const KdFlowIn one = [] { KdFlowIn x = defaultPage(); x.forecast = false; return x; }();
    const KdFlow g = kdFlowCompute(one);
    CHECK_EQ(f.heroSz, g.heroSz);                // the readings were already at their largest
    CHECK(f.grH > g.grH + 60);                   // so the chart got the week's 88
    CHECK_EQ(f.grY + f.grH + KDF_CHART_BELOW, KDF_FOOT_Y);
}

static void test_no_chart_gives_the_readings_everything() {
    KdFlowIn in = defaultPage();
    in.chart = false;
    const KdFlow f = kdFlowCompute(in);
    CHECK_EQ(f.grH, 0);
    CHECK_EQ(f.rule2Y, f.rule3Y);
    CHECK_EQ(f.rule3Y, 552);                     // straight into the forecast
    CHECK(f.topBot == 552);
}

static void test_four_readings_fill_two_rows() {
    KdFlowIn in = defaultPage();
    in.nGrid = 4;
    in.gridAdv[2] = (uint16_t)advCo2();
    in.gridAdv[3] = (uint16_t)advHum();
    const KdFlow f = kdFlowCompute(in);
    CHECK_EQ(f.gridNRows, 2);
    CHECK_EQ(f.gridRows[0], 2);
    CHECK_EQ(f.gridRows[1], 2);
    // Two full rows is the ordinary page's grid, at its size.
    CHECK_EQ(f.gridValSz, 34);
}

static void test_two_indoor_fields_take_the_row() {
    KdFlowIn in = defaultPage();
    in.nIn = 2;
    const KdFlow two = kdFlowCompute(in);
    // Against three on one line: in two columns the first of three is about
    // as large as the first of two, which is the point of the columns.
    KdFlowIn line = defaultPage();
    line.inColOk = false;
    const KdFlow three = kdFlowCompute(line);
    CHECK(two.inValSz1 > three.inValSz1);
    // The first field gets what it needs, not a fixed share.
    CHECK(two.inW1Pm > 500 && two.inW1Pm < 900);
}

// A four-figure pressure, beside the headline and alone in the grid: both
// were cut at the column's right edge.
static void test_a_wide_reading_fits_its_column() {
    // The headline by what it prints; the grid by the widest it gets.
    const unsigned T = kdFlowFieldAdvance("23.5", "\xC2\xB0", false);
    const unsigned P = kdFlowFieldAdvance("1013", "hPa", true);
    CHECK_EQ(P, kdFlowWorstAdvance("pressure", "1013", "hPa", true));
    // Sized with room to spare for figures wider than kdAdvanceMille()'s.
    CHECK(P > kdAdvanceMille("0000") + (250u + kdAdvanceMille("hPa")) * 42u / 100u + 350u);

    // A short pair that fits as it is keeps the layout file's sizes.
    KdFlowIn ord = defaultPage();
    ord.heroAdv = (uint16_t)kdFlowFieldAdvance("8.4", "\xC2\xB0", false);
    ord.bigAdv  = (uint16_t)kdFlowFieldAdvance("71", "%", false);
    CHECK_EQ(kdFlowCompute(ord).heroSz, 88);
    CHECK_EQ(kdFlowCompute(ord).bigSz, 52);

    KdFlowIn in = defaultPage();
    in.heroAdv = (uint16_t)T;
    in.bigAdv  = (uint16_t)P;
    const KdFlow f = kdFlowCompute(in);
    CHECK(f.heroSz * (int)T / 1000 + f.headGap + f.slashW + f.bigSz * (int)P / 1000 <= f.colLW);
    CHECK(f.bigSz >= KDF_BIG_MIN);
    CHECK(f.heroSz < 88);
    // The indoor row does not shrink with it.
    KdFlowIn plain = defaultPage();
    CHECK_EQ(f.inValSz1, kdFlowCompute(plain).inValSz1);

    // The humidity sized for two figures keeps the layout's 52 whatever it
    // reads, and the headline, by what it prints, takes what is left: 71 for
    // "21.7°", 62 for "-38.8°". It used to be the other way round, and the
    // humidity went down to 28 and could not be read.
    const char* temps[] = { "-38.8", "-0.4", "8.4", "21.7", "39.9" };
    const char* hums[]  = { "5", "37", "99" };
    for (const char* t : temps) for (const char* hu : hums) {
        KdFlowIn k = defaultPage();
        k.heroAdv   = (uint16_t)kdFlowFieldAdvance(t, "\xC2\xB0", false);
        k.bigAdv    = (uint16_t)kdFlowFieldAdvance(hu, "%", false);
        k.bigFitAdv = (uint16_t)kdFlowPairAdvance("humidity", hu, "%", false);
        const KdFlow kf = kdFlowCompute(k);
        CHECK_EQ(kf.bigSz, KDF_BIG_SZ);
        CHECK(kf.heroSz > kf.bigSz && kf.heroSz <= 88);
        CHECK(kf.heroSz * (int)k.heroAdv / 1000 + kf.headGap + kf.slashW
              + kf.bigSz * (int)k.bigFitAdv / 1000 <= kf.colLW);
    }
    KdFlowIn year = defaultPage();
    year.heroAdv   = (uint16_t)kdFlowFieldAdvance("21.7", "\xC2\xB0", false);
    year.bigAdv    = (uint16_t)kdFlowFieldAdvance("37", "%", false);
    year.bigFitAdv = (uint16_t)kdFlowPairAdvance("humidity", "37", "%", false);
    const KdFlow y = kdFlowCompute(year);
    CHECK_EQ(y.heroSz, 71);
    // "100%" is wider than it was sized for: both give a little, it fits.
    KdFlowIn fog = year;
    fog.bigAdv = (uint16_t)kdFlowFieldAdvance("100", "%", false);
    const KdFlow fg = kdFlowCompute(fog);
    CHECK(fg.heroSz * (int)fog.heroAdv / 1000 + fg.headGap + fg.slashW
          + fg.bigSz * (int)fog.bigAdv / 1000 <= fg.colLW);
    CHECK(fg.bigSz > KDF_BIG_MIN && fg.bigSz < y.bigSz);
    CHECK(fg.heroSz > KDF_HERO_MIN && fg.heroSz < y.heroSz);

    // The headline alone, with the column to itself, stays as it was.
    KdFlowIn lone = defaultPage();
    lone.heroAdv = (uint16_t)T;
    CHECK_EQ(kdFlowCompute(lone).heroSz, kdFlowCompute(plain).heroSz);

    // One pressure alone in the grid fits its cell.
    KdFlowIn g = defaultPage();
    g.nGrid = 1;
    g.gridAdv[0] = (uint16_t)P;
    const KdFlow gf = kdFlowCompute(g);
    CHECK(gf.gridValSz * (int)P / 1000 <= gf.colLW - KDF_CELL_PAD);
}

// ---------------------------------------------------------------------------
// Every combination
// ---------------------------------------------------------------------------
static int g_cases = 0;

/// Everything that must hold whatever is on the page.
static void checkPage(const KdFlowIn& in, const KdFlow& f) {
    g_cases++;
    // ── The sections chain, top to bottom, and end on the footer ──
    CHECK(f.topBot - KDF_TOP_Y >= KDF_TOP_MIN);
    CHECK_EQ(f.rule2Y, f.topBot);
    if (in.chart) {
        CHECK_EQ(f.grY, f.rule2Y + KDF_CHART_ABOVE);
        CHECK(f.grH >= KDF_CHART_MIN);
        CHECK_EQ(f.grY + f.grH + KDF_CHART_BELOW, f.rule3Y);
    } else {
        CHECK_EQ(f.rule3Y, f.rule2Y);
        CHECK_EQ(f.grH, 0);
    }
    CHECK_EQ(f.rule3Y + (in.forecast ? KDF_FC_H : 0), f.wkRuleY);
    CHECK_EQ(f.wkRuleY + (in.week ? KDF_WEEK_H : 0), KDF_FOOT_Y);

    // ── The headline and the clock never outgrow what was measured to fit ──
    CHECK(f.heroSz >= 88 && f.heroSz <= 104);
    CHECK(f.clSize >= 96 && f.clSize <= 110);
    CHECK(f.subY > f.heroY + f.heroSz);

    const int bot = f.topBot - 8;

    // ── The grid ──
    int cells = 0;
    for (int r = 0; r < f.gridNRows; r++) {
        CHECK(f.gridRows[r] >= 1 && f.gridRows[r] <= 3);
        cells += f.gridRows[r];
    }
    CHECK_EQ(cells, in.nGrid);
    if (in.nGrid) {
        // Under the line beneath the headline, and inside the block.
        CHECK(f.gridY >= (in.sub ? f.subY + f.subSz : f.subY));
        CHECK(f.gridY + (f.gridNRows - 1) * f.gridRowH + f.labSz + 4 + f.gridValSz <= bot);
        // A caption and its value fit their row, with a gap before the next.
        CHECK(f.labSz + 4 + f.gridValSz + KDF_GRID_GAP <= f.gridRowH);
        // Never larger than the headline.
        CHECK(f.gridValSz <= f.heroSz);
        // Every cell fits its column, or is at the size the ordinary page
        // measured as fitting — the estimate is pessimistic by design.
        int at = 0;
        for (int r = 0; r < f.gridNRows; r++) {
            const int cellW = f.colLW / f.gridRows[r] - KDF_CELL_PAD;
            const int floorV = (f.gridRows[0] >= 3) ? 27 : 34;
            for (int c = 0; c < f.gridRows[r]; c++, at++) {
                const int w = f.gridValSz * in.gridAdv[at] / 1000;
                CHECK(w <= cellW || f.gridValSz <= floorV);
            }
        }
    } else {
        CHECK_EQ(f.gridNRows, 0);
    }

    // ── The indoor row ──
    if (in.clock) CHECK(f.inRuleY > KDF_CL_Y + f.clSize);
    else          CHECK_EQ(f.inLabY, KDF_TOP_Y);
    if (in.nIn) {
        CHECK(f.inValSz1 > 0);
        CHECK(f.inValY >= f.inLabY + f.labSz + 18);
        CHECK(f.inValSz1 <= f.heroSz);
        CHECK(!f.inStack);
        // Only three, upright, are ever two columns; anything else is one
        // line, as are three whose column would not fit.
        if (f.inCol) CHECK(in.nIn == 3 && !in.land);
        if (f.inCol) {
            const int s = f.inValSz, lab = f.labSz;
            // The first field and the lower of the other two share a bottom line.
            CHECK_EQ(f.inVal3Y + s, f.inValY + f.inValSz1);
            CHECK(f.inValY + f.inValSz1 <= bot);
            // The upper one's caption is under the heading, and its value
            // clears the lower one's caption.
            CHECK(f.inVal2Y - lab - 4 >= f.inLabY + lab + 2);
            CHECK(f.inVal2Y + s + 6 <= f.inVal3Y - lab - 4);
            // The column holds the wider of the two, or its caption.
            const int w1 = (f.inW - 12) * f.inW1Pm / 1000;
            const int a2 = in.inAdv[1] > in.inAdv[2] ? in.inAdv[1] : in.inAdv[2];
            CHECK(f.inValSz1 * in.inAdv[0] / 1000 <= w1 || f.inValSz1 <= 20);
            CHECK(s * a2 / 1000 <= f.inW - 12 - w1 || f.inValSz1 <= 20);
        } else if (f.inStack) {
            CHECK(in.nIn >= 2);
            CHECK(f.inVal2Y >= f.inValY + f.inValSz1 + f.labSz + 4);
            CHECK(f.inVal2Y + f.inValSz <= bot);
            CHECK(f.inValSz1 * in.inAdv[0] / 1000 <= f.inW - 12 - KDF_CELL_PAD);
        } else {
            CHECK(f.inValY + f.inValSz1 <= bot);
            CHECK_EQ(f.inVal2Y, f.inValY + f.inValSz1 - f.inValSz);
            // The widths the row was divided by hold what goes in them.
            if (in.nIn > 1) {
                const int w1 = KDF_COL_R * f.inW1Pm / 1000;
                CHECK(f.inValSz1 * in.inAdv[0] / 1000 <= w1 || f.inValSz1 <= 52);
            } else {
                CHECK_EQ(f.inW1Pm, 1000);
            }
        }
    } else {
        CHECK_EQ(f.inValSz1, 0);
    }
    // Nothing in the right column: the outdoor one takes the page's width.
    if (!in.clock && !in.nIn) {
        CHECK_EQ(f.colLW, 564);
        CHECK_EQ(f.sepH, 0);
    } else {
        CHECK_EQ(f.colLW, KDF_COL_L);
        CHECK_EQ(f.sepH, f.topBot - KDF_TOP_Y - 10);
    }
    CHECK_EQ(f.battX, f.colLX + f.colLW - 48);
}

/// The same for the landscape page, 800 x 600.
static void checkLand(const KdFlowIn& in, const KdFlow& f, int footY) {
    g_cases++;
    CHECK(f.land);
    CHECK_EQ(f.pageW, 800);
    CHECK_EQ(f.pageH, 600);
    CHECK_EQ(f.footY, footY);
    // ── The top row, and nothing over it when both are off ──
    if (in.clock || in.week) {
        CHECK(f.topRowY > KDF_TOP_Y);
        CHECK_EQ(f.groupY, f.topRowY + 8);
        if (in.clock) CHECK(f.clY + f.clH <= f.topRowY);
        if (in.week)  CHECK(f.wkY + 58 <= f.topRowY);   // WK_CELL_H
        if (in.clock && in.week) CHECK(f.clX + f.clW <= f.wkX + 4);
        CHECK(f.wkX + 7 * f.wkCellW <= KDF_LAND_X1);
    } else {
        CHECK_EQ(f.topRowY, 0);
        CHECK_EQ(f.groupY, KDF_TOP_Y);
    }
    // ── The band and the footer ──
    CHECK_EQ(f.rule3Y + (in.forecast ? KDF_FC_H : 0), footY);
    CHECK_EQ(f.olN, 5);
    CHECK(f.olX[4] + 88 <= KDF_LAND_X1 + 4);        // OL_PLATE_W
    // ── The readings beside the chart ──
    CHECK_EQ(f.topBot, f.rule3Y);
    if (in.chart) {
        CHECK(f.colLX + f.colLW < f.sepX);
        CHECK(f.sepX < f.grX);
        CHECK(f.grX + f.grW <= KDF_LAND_X1);
        CHECK(f.grY > f.groupY);
        CHECK(f.grH >= 150);
        CHECK(f.grY + f.grH + KDF_CHART_BELOW <= f.rule3Y);
        CHECK_EQ(f.sepY + f.sepH, f.rule3Y - 8);
    } else {
        CHECK_EQ(f.grH, 0);
        CHECK_EQ(f.sepH, 0);
        CHECK_EQ(f.colLX + f.colLW, KDF_LAND_X1);
    }
    // Six readings, the indoor row, the top row and the band on the browser's
    // shorter page is the tightest this gets: the headline gives way first.
    CHECK(f.heroSz >= kdfScale(88, KDF_LAND_GROW_MIN) && f.heroSz <= 104);
    CHECK(f.subY > f.heroY + f.heroSz);
    const int outBot = f.inRuleY - 8;
    if (in.nGrid) {
        CHECK(f.gridY + (f.gridNRows - 1) * f.gridRowH + f.labSz + 4 + f.gridValSz <= outBot);
        CHECK(f.gridValSz <= f.heroSz);
    }
    // ── The indoor row, one line under the outdoor one ──
    CHECK_EQ(f.inX, f.colLX);
    CHECK_EQ(f.inW, f.colLW);
    CHECK(!f.inStack);
    if (in.nIn) {
        CHECK_EQ(f.inRuleY, f.rule3Y - KDF_IN_H);
        CHECK(f.inValY + f.inValSz1 <= f.rule3Y - 8);
        CHECK(f.inLabY > f.inRuleY);
    } else {
        CHECK_EQ(f.inRuleY, f.rule3Y);
        CHECK_EQ(f.inValSz1, 0);
    }
}

static void test_every_combination() {
    const unsigned grid[6] = { advPress(), advDew(), advCo2(), advHum(), advAqi(), advTemp() };
    const unsigned wide[6] = { 3600, 3400, 3200, 3000, 2800, 2600 };   // long units, big numbers
    const unsigned ind[3]  = { advTemp(), advHum(), advAqi() };
    for (int mask = 0; mask < 64; mask++)
    for (int set = 0; set < 2; set++)
    for (int ng = 0; ng <= 6; ng++)
    for (int ni = 0; ni <= 3; ni++) {
        KdFlowIn in;
        in.chart    = mask & 1;
        in.forecast = mask & 2;
        in.week     = mask & 4;
        in.sub      = mask & 8;
        in.clock    = !(mask & 16);
        in.land     = mask & 32;
        in.nGrid = (uint8_t)ng;
        for (int i = 0; i < ng; i++) in.gridAdv[i] = (uint16_t)(set ? wide[i] : grid[i]);
        in.nIn = (uint8_t)ni;
        for (int i = 0; i < ni; i++) in.inAdv[i] = (uint16_t)(set ? wide[i] : ind[i]);
        const KdFlow f = kdFlowCompute(in);
        if (in.land) {
            checkLand(in, f, KDF_LAND_FOOT_Y);
            const KdFlow h = kdFlowComputeHtml(in);
            checkLand(in, h, KDF_LAND_FOOT_Y - kdFlowHtmlExtra(h));
            CHECK_EQ(kdFlowHtmlChartH(h), h.grH);
            continue;
        }
        checkPage(in, f);
        // The browser page: the same, less what its sections cost over the
        // panel's — out of the chart when there is one, else the top block.
        const KdFlow h = kdFlowComputeHtml(in);
        if (in.chart) {
            CHECK_EQ(h.topBot, f.topBot);
            CHECK_EQ(kdFlowHtmlChartH(h), f.grH - kdFlowHtmlExtra(h));
            CHECK(kdFlowHtmlChartH(h) >= 150);
        } else {
            CHECK_EQ(h.topBot, f.topBot - kdFlowHtmlExtra(h));
            CHECK_EQ(kdFlowHtmlChartH(h), 0);
        }
        // The indoor fields on one line have room for their captions too.
        if (ni > 1 && !f.inStack && !f.inCol)
            CHECK(kdFlowInNeed(f.inValSz1, f.inValSz1 ? in.inAdv[0] : 1000, in.inAdv, ni) <=
                  KDF_COL_R || f.inValSz1 <= 40);
    }
    std::printf("  %d pages checked\n", g_cases);
}

static void test_indoor_columns() {
    KdFlowIn in = defaultPage();
    in.nIn = 3;
    in.inAdv[0] = 2600; in.inAdv[1] = 1200; in.inAdv[2] = 1200;
    KdFlow f = kdFlowCompute(in);
    CHECK(f.inCol);
    // A reader that does not know the columns gets the one line.
    in.inColOk = false;
    f = kdFlowCompute(in);
    CHECK(!f.inCol);
    CHECK_EQ(f.inVal2Y, f.inValY + f.inValSz1 - f.inValSz);
    // Readings too wide for any column: one line, not a column that overflows.
    in.inColOk = true;
    in.inAdv[0] = 9000; in.inAdv[1] = 9000; in.inAdv[2] = 9000;
    f = kdFlowCompute(in);
    CHECK(!f.inCol);
    // And the size setting shrinks what fits, never grows it.
    in.inAdv[0] = 2600; in.inAdv[1] = 1200; in.inAdv[2] = 1200;
    const int full = kdFlowCompute(in).inValSz1;
    in.inPct = 70;
    CHECK(kdFlowCompute(in).inValSz1 < full);
}

// The indoor row's first place: an indoor temperature without the reserved
// minus, and still not by the reading's sign.
static void test_first_indoor_place() {
    const char* deg = "\xC2\xB0";
    const unsigned warm = kdFlowFirstInAdvance("temperature", "21.0", deg, false);
    // Narrower than everywhere else, by the sign.
    CHECK(warm < kdFlowWorstAdvance("temperature", "21.0", deg, false));
    // AND ONE LAYOUT ACROSS ZERO. An unheated room, a garage, a greenhouse:
    // sized by the sign, the row would re-lay on every crossing.
    const char* around[] = { "0.4", "-0.4", "-0.0", "0.0", "9.9", "-9.9", "5.0", "-5.0", "99.9" };
    for (const char* t : around)
        CHECK_EQ(kdFlowFirstInAdvance("temperature", t, deg, false), warm);
    // Only below -9.9 is what it prints wider than the reservation, and then
    // it is measured as every other temperature is.
    CHECK_EQ(kdFlowFirstInAdvance("temperature", "-12.4", deg, false),
             kdFlowWorstAdvance("temperature", "-12.4", deg, false));
    // Any other metric there is measured as everywhere: a heated room's dew
    // point is below zero all winter.
    CHECK_EQ(kdFlowFirstInAdvance("dew_point", "-1.2", deg, false),
             kdFlowWorstAdvance("dew_point", "-1.2", deg, false));
    CHECK_EQ(kdFlowFirstInAdvance("dew_point", "1.2", deg, false),
             kdFlowWorstAdvance("dew_point", "1.2", deg, false));
    CHECK_EQ(kdFlowFirstInAdvance("humidity", "44", "%", false),
             kdFlowWorstAdvance("humidity", "44", "%", false));

    // What it buys on the ordinary page: the first reading as large as its
    // room takes, the two beside it a little under six tenths of it.
    const KdFlow f = kdFlowCompute(defaultPage());
    CHECK(f.inCol);
    CHECK_EQ(f.inValSz1, 72);
    CHECK_EQ(f.inValSz, 36);
    // Measured with the sign, the column giving way alone takes it to 65
    // (held at six tenths it was 62): the rest is the sign.
    KdFlowIn old = defaultPage();
    old.inAdv[0] = (uint16_t)advTemp();
    CHECK_EQ(kdFlowCompute(old).inValSz1, 65);
}

// The column's sizes are worked out, not searched for, because this runs for
// every height the flow tries on every render. Held here to the search they
// replace: the largest first field, and beside it the largest side size from
// six tenths of it down to half, that the width and the column's height allow.
static void test_indoor_column_sizes_are_the_search() {
    const unsigned advs[] = { 900, 1200, 1500, 1860, 2196, 2232, 2562, 3000, 3600, 4200 };
    const uint8_t pcts[] = { 100, 90, 60 };
    int checked = 0;
    for (int mask = 0; mask < 32; mask++)
    for (unsigned a1 : advs) for (unsigned a2 : advs) for (unsigned a3 : advs)
    for (uint8_t pct : pcts) {
        KdFlowIn in = defaultPage();
        in.chart = mask & 1; in.forecast = mask & 2; in.week = mask & 4;
        in.sub = mask & 8; in.clock = !(mask & 16);
        in.inAdv[0] = (uint16_t)a1; in.inAdv[1] = (uint16_t)a2; in.inAdv[2] = (uint16_t)a3;
        in.inPct = pct;
        const KdFlow f = kdFlowCompute(in);
        const int bot = f.topBot - 8, colTop = f.inLabY + f.labSz + 6, W = f.inW - 12;
        const int areaH = bot - (f.inLabY + f.labSz + 18);
        const int cap = kdfScale(88, f.grow);
        const int b = (int)(a2 > a3 ? a2 : a3);
        int c1 = 0, cs = 0;
        for (int t = kdfMin(cap, areaH); t >= 20 && !c1; t--)
            for (int s = t * 6 / 10; s >= t / 2 && !c1; s--) {
                const int wR = kdfMax(s * b / 1000 + KDF_CELL_PAD, KDF_IN_CAP_W);
                if (t * (int)a1 / 1000 + KDF_CELL_PAD + wR <= W &&
                    2 * (f.labSz + 4 + s) + 6 <= bot - colTop) { c1 = t; cs = s; }
            }
        CHECK_EQ(f.inCol, c1 != 0);
        if (c1 && f.inCol) {
            const int s1 = kdfMax(20, c1 * pct / 100);
            CHECK_EQ(f.inValSz1, s1);
            CHECK_EQ(f.inValSz, cs * s1 / c1);
        }
        checked++;
    }
    std::printf("  %d indoor rows held to the search\n", checked);
}

static void test_switching_a_section_off_never_shrinks_anything() {
    for (int mask = 0; mask < 8; mask++) {
        KdFlowIn in = defaultPage();
        in.chart = mask & 1; in.forecast = mask & 2; in.week = mask & 4;
        const KdFlow f = kdFlowCompute(in);
        for (int bit = 1; bit < 8; bit <<= 1) {
            if (!(mask & bit)) continue;
            KdFlowIn less = in;
            if (bit == 1) less.chart = false;
            if (bit == 2) less.forecast = false;
            if (bit == 4) less.week = false;
            const KdFlow g = kdFlowCompute(less);
            CHECK(g.heroSz >= f.heroSz);
            CHECK(g.clSize >= f.clSize);
            CHECK(g.gridValSz >= f.gridValSz);
            CHECK(g.inValSz1 >= f.inValSz1);
            CHECK(g.topBot >= f.topBot);
        }
    }
}

// ---------------------------------------------------------------------------
// What the two renderers are sent
// ---------------------------------------------------------------------------
static int keyOf(const KdFlowKV* kv, int n, const char* key) {
    for (int i = 0; i < n; i++) if (!strcmp(kv[i].key, key)) return kv[i].value;
    return -9999;
}

static void test_panel_keys() {
    const KdFlow f = kdFlowCompute(defaultPage());
    KdFlowKV kv[KDF_PANEL_KEYS];
    const int n = kdFlowPanelKeys(f, 600, kv);
    CHECK_EQ(n, KDF_PANEL_BASE);
    // At 600 they are the design's own numbers — the ordinary page's layout
    // file, key for key, where nothing moved.
    CHECK_EQ(keyOf(kv, n, "RULE2_Y"), 282);
    CHECK_EQ(keyOf(kv, n, "LAB_CHART_Y"), 288);
    CHECK_EQ(keyOf(kv, n, "GR_Y"), 308);
    CHECK_EQ(keyOf(kv, n, "GR_H"), 220);
    CHECK_EQ(keyOf(kv, n, "KEY_Y"), 530);
    CHECK_EQ(keyOf(kv, n, "RULE3_Y"), 552);
    CHECK_EQ(keyOf(kv, n, "LAB_FC_Y"), 558);
    CHECK_EQ(keyOf(kv, n, "FC_ICON_Y"), 580);
    CHECK_EQ(keyOf(kv, n, "FC_TEMP_Y"), 614);
    CHECK_EQ(keyOf(kv, n, "FC_WIND_Y"), 652);
    CHECK_EQ(keyOf(kv, n, "OL0_Y"), 564);
    CHECK_EQ(keyOf(kv, n, "WK_HDG_RULE_Y"), 676);
    CHECK_EQ(keyOf(kv, n, "WK_HDG_Y"), 681);
    CHECK_EQ(keyOf(kv, n, "WK_Y"), 700);
    CHECK_EQ(keyOf(kv, n, "HERO_SZ"), 88);
    CHECK_EQ(keyOf(kv, n, "CL_SIZE"), 96);
    CHECK_EQ(keyOf(kv, n, "CL_H"), 97);
    CHECK_EQ(keyOf(kv, n, "IN_RULE_Y"), 124);
    CHECK_EQ(keyOf(kv, n, "FC_BAND"), 1);
    // Every key is a name the reader's list carries — no two the same.
    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n; j++) CHECK(strcmp(kv[i].key, kv[j].key) != 0);

    // At 1072 every position and size scales with the panel, as the 1072
    // layout file does; the share and the switches do not.
    KdFlowKV big[KDF_PANEL_KEYS];
    kdFlowPanelKeys(f, 1072, big);
    CHECK_EQ(keyOf(big, n, "RULE2_Y"), 504);     // 1072x1448.conf's own RULE2_Y
    CHECK_EQ(keyOf(big, n, "RULE3_Y"), 986);
    CHECK_EQ(keyOf(big, n, "WK_Y"), 1251);
    CHECK_EQ(keyOf(big, n, "HERO_SZ"), 157);
    CHECK_EQ(keyOf(big, n, "IN_W1"), keyOf(kv, n, "IN_W1"));
    CHECK_EQ(keyOf(big, n, "FC_BAND"), 1);

    char rows[16];
    kdFlowRowsText(f, rows, sizeof(rows));
    CHECK_STREQ(rows, "2");
    KdFlowIn in = defaultPage();
    in.forecast = false;
    kdFlowRowsText(kdFlowCompute(in), rows, sizeof(rows));
    CHECK_STREQ(rows, "1 1");
    in.nGrid = 0;
    kdFlowRowsText(kdFlowCompute(in), rows, sizeof(rows));
    CHECK_STREQ(rows, "");

    // Upright with no clock and no indoor row: the outdoor column's width.
    in = defaultPage();
    in.clock = false; in.nIn = 0;
    KdFlowKV wide[KDF_PANEL_KEYS];
    const int nw = kdFlowPanelKeys(kdFlowCompute(in), 600, wide);
    CHECK_EQ(nw, KDF_PANEL_BASE + 2);
    CHECK_EQ(keyOf(wide, nw, "COL_L_W"), 564);
    CHECK_EQ(keyOf(wide, nw, "SEP_H"), 0);

    // Landscape: the x too, scaled by the panel's SHORT side.
    in = defaultPage();
    in.land = true;
    const KdFlow l = kdFlowCompute(in);
    KdFlowKV lk[KDF_PANEL_KEYS];
    const int nl = kdFlowPanelKeys(l, 600, lk);
    CHECK(nl > KDF_PANEL_BASE && nl <= KDF_PANEL_KEYS);
    for (int i = 0; i < nl; i++)
        for (int j = i + 1; j < nl; j++) CHECK(strcmp(lk[i].key, lk[j].key) != 0);
    CHECK_EQ(keyOf(lk, nl, "LAND"), 1);
    CHECK_EQ(keyOf(lk, nl, "OL_N"), 5);
    CHECK_EQ(keyOf(lk, nl, "GR_W"), 440);
    CHECK_EQ(keyOf(lk, nl, "FOOT_RULE_Y"), 564);
    CHECK_EQ(keyOf(lk, nl, "WK_HDG_RULE_W"), 0);
    KdFlowKV lb[KDF_PANEL_KEYS];
    kdFlowPanelKeys(l, 1072, lb);
    CHECK_EQ(keyOf(lb, nl, "FOOT_RULE_Y"), 1008);      // 564 * 1072 / 600
    CHECK_EQ(keyOf(lb, nl, "GR_W") % 8, 0);
}

struct Css {
    std::string s;
    Css& operator+=(const char* c) { s += c;                 return *this; }
    Css& operator+=(int n)         { s += std::to_string(n); return *this; }
    bool has(const char* needle) const { return s.find(needle) != std::string::npos; }
};

static void test_page_css() {
    const KdFlow f = kdFlowCompute(defaultPage());
    auto ident = [](int v) { return v; };
    Css c;
    kdFlowCss(c, f, 0, ident);
    CHECK(c.has(".v1{font-size:88px}"));
    CHECK(c.has(".col-l,.col-r{height:250px}"));
    CHECK(c.has(".clock{font-size:96px;line-height:100px}"));
    // What stands in for the clock, and the slash, at the sheet's own sizes on
    // the ordinary page — and grown with the rest without a forecast.
    CHECK(c.has(".clock-x{font-size:44px;line-height:100px}"));
    CHECK(c.has(".slash{padding:0 7px;top:-5px}"));
    KdFlowIn noFc = defaultPage(); noFc.forecast = false;
    Css g;  kdFlowCss(g, kdFlowCompute(noFc), 0, ident);
    CHECK(g.has(".clock-x{font-size:48px;line-height:114px}"));
    CHECK(g.has(".slash{padding:0 8px;top:-6px}"));
    CHECK(c.has(".grid td{vertical-align:middle;height:115px}"));
    // Each clock style gets its own arm, at this layout's size.
    Css boxed;  kdFlowCss(boxed, f, 1, ident);
    CHECK(boxed.has(".clock{height:96px;line-height:96px;font-size:84px}"));
    Css dated;  kdFlowCss(dated, f, 3, ident);
    CHECK(dated.has(".clock-d{height:24px;font-size:15px}"));
    // Scaled by what the firmware passes — kdPx() at another page width.
    Css wide;
    kdFlowCss(wide, f, 0, [](int v) { return (v * 1072 + 300) / 600; });
    CHECK(wide.has(".v1{font-size:157px}"));
    // No grid, no grid rules.
    KdFlowIn in = defaultPage();
    in.nGrid = 0;
    Css none;
    kdFlowCss(none, kdFlowCompute(in), 0, ident);
    CHECK(!none.has(".gv"));
    CHECK_EQ(kdFlowHtmlChartH(kdFlowCompute(defaultPage())), 220 - 50);
}

// ---------------------------------------------------------------------------
// The wall page
// ---------------------------------------------------------------------------
static KdFlowIn wallPage() {
    KdFlowIn in = defaultPage();
    in.wall = true;
    in.chart = false;
    in.week = false;
    in.forecast = true;
    in.clock = true;
    in.sub = true;
    in.heroAdv = (uint16_t)kdFlowWorstAdvance("temperature", "-38.8", "\xC2\xB0", false);
    in.bigAdv  = (uint16_t)kdFlowPairAdvance("humidity", "37", "%", false);
    return in;
}

/// Every block in its own band, top to bottom, none over the next.
static void checkWallStacks(const KdFlow& f) {
    CHECK(f.wall);
    CHECK(!f.chart && !f.week);
    CHECK(f.heroY + f.heroSz <= f.subY);
    CHECK(f.subY < f.headRuleY);   // the line under it, when it has one, above the rule
    CHECK(f.headRuleY < f.gridY);
    if (f.gridNRows)
        CHECK(f.gridY + (f.gridNRows - 1) * f.gridRowH + f.labSz + 4 + f.gridValSz
              <= f.rule3Y);
    if (f.inValSz1) {
        CHECK(f.inVcol);
        CHECK(f.inVal3Y >= f.inVal2Y && f.inVal2Y > f.inValY);
    }
    CHECK(f.inValY + f.inValSz1 <= f.rule3Y);
    if (f.clock) {
        CHECK(f.clY + f.clH <= f.footY);
        // Its box on the screen, and in the middle of the band when alone.
        CHECK(f.clX >= 18 && f.clX + f.clW <= 582);
        if (!f.sep2H) CHECK_EQ(f.clX - 18, 582 - (f.clX + f.clW));
    }
    if (f.forecast) {
        CHECK(f.fcWindY + f.fcWindSz <= f.footY);
        // The word in the heading's place, the large icon under it with the
        // wind's three lines beside it, the high and low under the icon at no
        // more than the band leaves.
        CHECK(f.fcTextY + f.fcTextSz <= f.fcIconY);
        CHECK(f.fcTextX + f.fcTextW <= 582);
        CHECK(f.fcWindX >= f.fcIconX + KDF_WALL_FC_ICON);
        CHECK(f.fcWindY >= f.fcIconY);
        CHECK(f.fcWindY + 3 * f.fcWindSz + 2 * 6 <= f.fcIconY + KDF_WALL_FC_ICON);
        CHECK(f.fcTempY >= f.fcIconY + KDF_WALL_FC_ICON);
        CHECK(f.fcTempSz <= kdWallFcTempMax(f));
        CHECK(kdWallFcTempMax(f) >= 50);
        CHECK(f.fcTempY + kdWallFcTempMax(f) <= f.footY);
        CHECK(f.fcIconX >= (f.sep2H ? f.sep2X : 18));
    }
    if (f.clock || f.forecast) CHECK(f.rule3Y < f.footY);
}

static void test_wall_page() {
    // Two outdoor places: everything larger than on the desk page.
    const KdFlow desk = kdFlowCompute(defaultPage());
    const KdFlow f = kdFlowCompute(wallPage());
    checkWallStacks(f);
    // "-38.8° / 37%", the widest it reads, with the air both sides of the
    // slash.
    CHECK(f.heroSz >= 125);
    CHECK_EQ(f.bigSz, KDF_WALL_BIG);
    CHECK(f.gridValSz > desk.gridValSz);
    CHECK(f.inValSz > desk.inValSz);
    CHECK_EQ(f.clSize, 124);

    // THE HEADLINE'S ROW IS ONE HEIGHT whatever it reads: a narrower reading
    // sets the headline larger and moves nothing under it.
    KdFlowIn warm = wallPage();
    warm.heroAdv = (uint16_t)kdFlowWorstAdvance("temperature", "8.4", "\xC2\xB0", false);
    const KdFlow w = kdFlowCompute(warm);
    CHECK(w.heroSz >= f.heroSz);
    CHECK_EQ(w.subY, f.subY);
    CHECK_EQ(w.headRuleY, f.headRuleY);
    CHECK_EQ(w.heroY + w.heroSz, f.heroY + f.heroSz);
}

// THE GRID IS LAID OUT BY HOW MANY READINGS IT HAS: two one under the other,
// four 2 x 2, six three rows of two, an odd one alone on the last row. The
// indoor readings stay a column of their own on the right whatever it holds.
static void test_wall_grid_by_count() {
    static const uint8_t want[7][3] = {
        {0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {2, 1, 0}, {2, 2, 0}, {2, 2, 1}, {2, 2, 2}};
    for (int g = 1; g <= 6; g++) {
        KdFlowIn in = wallPage();
        in.nGrid = (uint8_t)g;
        for (int i = 0; i < g; i++) in.gridAdv[i] = (uint16_t)advPress();
        const KdFlow f = kdFlowCompute(in);
        checkWallStacks(f);
        CHECK_EQ(f.gridNRows, g <= 2 ? g : (g + 1) / 2);
        for (int r = 0; r < f.gridNRows; r++) CHECK_EQ(f.gridRows[r], want[g][r]);
        CHECK_EQ(f.colLW, KDF_WALL_COL);
        CHECK(f.inVcol);
        CHECK_EQ(f.inX, KDF_WALL_RX);
    }

    // Pressure, dew point, PM2.5 and PM10: 2 x 2, each cell as large as the
    // widest of them allows across half the column.
    KdFlowIn in = wallPage();
    in.nGrid = 4;
    in.gridAdv[2] = (uint16_t)kdFlowWorstAdvance("pm25", "6", "\xC2\xB5g/m\xC2\xB3", false);
    in.gridAdv[3] = (uint16_t)kdFlowWorstAdvance("pm10", "14", "\xC2\xB5g/m\xC2\xB3", false);
    const KdFlow f = kdFlowCompute(in);
    CHECK_EQ(f.gridNRows, 2);
    const int cell = KDF_WALL_COL / 2 - KDF_CELL_PAD;
    int widest = 0;
    for (int i = 0; i < 4; i++) widest = kdfMax(widest, (int)in.gridAdv[i]);
    CHECK_EQ(f.gridValSz, cell * 1000 / widest);

    // Every combination of places and bands stacks.
    for (int g = 0; g <= 6; g++)
        for (int m = 0; m <= 3; m++)
            for (int b = 0; b < 4; b++) {
                KdFlowIn c = wallPage();
                c.nGrid = (uint8_t)g;
                for (int i = 0; i < g; i++) c.gridAdv[i] = (uint16_t)advPress();
                c.nIn = (uint8_t)m;
                c.clock = (b & 1) != 0;
                c.forecast = (b & 2) != 0;
                c.sub = g != 3;
                checkWallStacks(kdFlowCompute(c));
            }
}

static void test_wall_panel_keys() {
    KdFlowIn in = wallPage();
    in.nGrid = 4;
    in.gridAdv[2] = in.gridAdv[3] = (uint16_t)advPress();
    const KdFlow f = kdFlowCompute(in);
    KdFlowKV kv[KDF_PANEL_KEYS];
    const int n = kdFlowPanelKeys(f, 600, kv);
    CHECK(n <= KDF_PANEL_KEYS);
    CHECK_EQ(keyOf(kv, n, "WALL"), 1);
    CHECK_EQ(keyOf(kv, n, "IN_VCOL"), f.inVcol ? 1 : 0);
    CHECK_EQ(keyOf(kv, n, "HEAD_RULE_Y"), f.headRuleY);
    CHECK_EQ(keyOf(kv, n, "COL_L_W"), f.colLW);
    CHECK_EQ(keyOf(kv, n, "OL_N"), 0);
    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n; j++) CHECK(strcmp(kv[i].key, kv[j].key) != 0);
}

// A tie between two ways of breaking the grid goes to the one with even rows;
// and the line under the headline keeps a size that can be read.
static void test_ties_and_floors() {
    int even = 0;
    for (int bot = 200; bot <= 420; bot += 4) {
        KdFlowIn in = defaultPage();
        in.nGrid = 4;
        for (int i = 0; i < 4; i++) in.gridAdv[i] = 1700;
        KdFlow f = kdFlowCompute(in);
        kdFlowGrid(in, 150, bot, f);
        int sum = 0;
        for (int r = 0; r < f.gridNRows; r++) sum += f.gridRows[r];
        CHECK_EQ(sum, 4);
        CHECK(!(f.gridNRows == 3));      // 2+1+1 is never better than 2+2 here
        if (f.gridNRows == 2 && f.gridRows[0] == 2 && f.gridRows[1] == 2) even++;
    }
    CHECK(even > 0);
    for (int land = 0; land <= 1; land++)
        for (int n = 0; n <= 6; n++) {
            KdFlowIn in = defaultPage();
            in.land = land != 0;
            in.nGrid = (uint8_t)n;
            for (int i = 0; i < n; i++) in.gridAdv[i] = (uint16_t)advPress();
            CHECK(kdFlowCompute(in).subSz >= KDF_SUB_MIN);
        }
}

int main() {
    RUN(test_worst_advance_is_the_widest_it_gets);
    RUN(test_the_ordinary_page_keeps_its_sections);
    RUN(test_no_week_strip_moves_everything_down);
    RUN(test_no_forecast_is_the_old_standalone_and_more);
    RUN(test_readings_first_then_the_chart);
    RUN(test_no_chart_gives_the_readings_everything);
    RUN(test_four_readings_fill_two_rows);
    RUN(test_two_indoor_fields_take_the_row);
    RUN(test_a_wide_reading_fits_its_column);
    RUN(test_every_combination);
    RUN(test_indoor_columns);
    RUN(test_first_indoor_place);
    RUN(test_indoor_column_sizes_are_the_search);
    RUN(test_switching_a_section_off_never_shrinks_anything);
    RUN(test_panel_keys);
    RUN(test_page_css);
    RUN(test_wall_page);
    RUN(test_wall_grid_by_count);
    RUN(test_wall_panel_keys);
    RUN(test_ties_and_floors);
    return SUMMARY();
}
