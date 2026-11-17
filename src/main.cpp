#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <cmath>
#include <fstream>
#include <sstream>
#include <numeric>
#include <algorithm>
#if defined(_WIN32)
#include <windows.h>
#include "utf8_codecvt_facet.hpp"
#include "strcnv.h"
#endif
#ifdef _MSC_VER
#include "getopt.h"
#else
#include <getopt.h>
#endif
#include "mp4filex.h"
#include "mp4trackx.h"
#include "mp4v2/project.h"

struct Option {
    const char *src, *dst, *timecodeFile;
    bool inplace;
    bool compressDTS;
    bool optimizeTimecode;
    bool printOnly;
    uint32_t originalTimeScale;
    uint32_t timeScale;
    int requestedTimeScale;
    int audioDelay;
    int audioTimeDelta;
    /*
     * Quantization step of each entry of timecodes[] (in units of
     * timeScale), i.e. the precision the source timecodes were rounded to.
     * The true timestamp lies within +-resolutions[i]/2 of timecodes[i].
     * Empty means unknown or not quantized.
     */
    std::vector<double> resolutions;
    std::vector<FPSRange> ranges;
    std::vector<double> timecodes;
    std::vector<std::pair<size_t, double> > averages;

    Option()
    {
        src = 0;
        dst = 0;
        timecodeFile = 0;
        inplace = false;
        compressDTS = false;
        optimizeTimecode = false;
        printOnly = false;
        requestedTimeScale = 0;
        timeScale = 1000;
        audioDelay = 0;
        audioTimeDelta = 0;
    }
    bool modified() {
        return compressDTS || audioDelay || ranges.size()
            || timecodes.size() || optimizeTimecode || requestedTimeScale > 0 || audioTimeDelta > 0;
    }
};

struct WellKnownRate {
    int num, denom;
};

/* in order of preference, when more than one of them fits */
const WellKnownRate wellKnownRates[] = {
    { 24000, 1001 },
    { 30000, 1001 },
    { 60000, 1001 },
    { 25, 1 },
    { 50, 1 },
    { 24, 1 },
    { 30, 1 },
    { 60, 1 },
    { 18000, 1001 }
};
const int numWellKnownRates =
    sizeof(wellKnownRates) / sizeof(wellKnownRates[0]);

/*
 * used by -x when timecodes are not quantized (precision unknown):
 * match averaged time deltas against well-known rates
 */
bool convertToExactRanges(Option &opt)
{
    std::vector<FPSRange> ranges;
    std::vector<std::pair<size_t, double> >::const_iterator dp;
    for (dp = opt.averages.begin(); dp != opt.averages.end(); ++dp) {
        double delta = dp->second;
        double bound = std::max(1.0 / dp->first, 0.00048828125);
        int i;
        for (i = 0; i < numWellKnownRates; ++i) {
            const WellKnownRate &r = wellKnownRates[i];
            /* test if it's close enough to one of the well known rate. */
            double diff = std::abs(delta - static_cast<double>(r.denom)
                                           / r.num * opt.timeScale);
            if (diff < bound) {
                FPSRange range = { static_cast<uint32_t>(dp->first),
                                   r.num, r.denom };
                ranges.push_back(range);
                break;
            }
        }
        if (i == numWellKnownRates)
            return false;
    }
    std::fprintf(stderr, "Converted to exact fps ranges\n");
    for (size_t i = 0; i < ranges.size(); ++i) {
        std::fprintf(stderr, "%d frames: fps %d/%d\n",
            ranges[i].numFrames, ranges[i].fps_num, ranges[i].fps_denom);
    }
    opt.ranges.swap(ranges);
    return true;
}

/*
 * divide sequence like 1, 2, 1, 1, 2, 3, 2, 3, 3, 2, 1, 1, 2
 * into groups:
 * (1, 2, 1, 1, 2), (3, 2, 3, 3, 2), (1, 1, 2)
 *
 * each group can hold continuous numbers within [n, n + 1] for some n.
 */
template <typename T, typename InputIterator>
void groupbyAdjacent(InputIterator begin, InputIterator end,
        std::vector<std::vector<T> > *result)
{
    std::vector<std::vector<T> > groups;
    T low = 1, high = 0;
    for (; begin != end; ++begin) {
        if (*begin < low || *begin > high) {
            groups.push_back(std::vector<T>());
            low = *begin - 1;
            high = *begin + 1;
        } else {
            T prev = groups.back().back();
            if (prev != *begin && high - low == 2) {
                low = std::min(prev, *begin);
                high = std::max(prev, *begin);
            }
        }
        groups.back().push_back(*begin);
    }
    result->swap(groups);
}

void averageTimecode(Option &opt)
{
    std::vector<double> &tc = opt.timecodes;
    std::vector<int> deltas;
    int prev = tc[0] + 0.5;
    for (std::vector<double>::const_iterator ii = ++tc.begin();
            ii != tc.end(); ++ii) {
        deltas.push_back(*ii - prev + 0.5);
        prev = *ii + 0.5;
    }

    std::vector<std::vector<int> > groups;
    groupbyAdjacent(deltas.begin(), deltas.end(), &groups);

    for (std::vector<std::vector<int> >::const_iterator kk = groups.begin();
            kk != groups.end(); ++kk) {
        uint64_t sum = std::accumulate(kk->begin(), kk->end(), 0ULL);
        double average = static_cast<double>(sum) / kk->size();
        opt.averages.push_back(std::make_pair(kk->size(), average));
    }
    std::fprintf(stderr, "Divided into %d group%s\n",
            int(groups.size()), (groups.size() == 1) ? "" : "s");
    for (size_t i = 0; i < opt.averages.size(); ++i) {
        std::fprintf(stderr, "%d frames: time delta %g\n",
                int(opt.averages[i].first), opt.averages[i].second);
    }

    tc.clear();
    tc.push_back(0.0);
    for (size_t i = 0; i < groups.size(); ++i) {
        for (size_t j = 0; j < groups[i].size(); ++j)
            tc.push_back(tc.back() + opt.averages[i].second);
    }
    // averaged values are no longer quantized
    opt.resolutions.clear();
}

/*
 * Find the fraction p/q with the smallest denominator in [lo, hi],
 * where 0 < lo <= hi.
 */
static bool simplestFraction(double lo, double hi, int64_t &p, int64_t &q,
                             int depth = 0)
{
    double fl = std::floor(lo);
    if (fl == lo || fl + 1 <= hi) {
        p = static_cast<int64_t>(fl == lo ? fl : fl + 1);
        q = 1;
        return true;
    }
    if (depth > 32)
        return false;
    // lo, hi are in (fl, fl + 1). recurse on the reciprocals of the
    // fractional parts: x = fl + 1 / y
    int64_t p1, q1;
    if (!simplestFraction(1.0 / (hi - fl), 1.0 / (lo - fl), p1, q1, depth + 1))
        return false;
    if (p1 > 1000000)
        return false;
    p = static_cast<int64_t>(fl) * p1 + q1;
    q = p1;
    return true;
}

/*
 * Timecodes have been rescaled to a timescale finer than their original
 * precision (e.g. integer milliseconds rescaled to 30000). Each entry only
 * says that the true timestamp lies within +-halfWidth of it, so pick
 * integer timestamps within those bounds that are as evenly spaced as
 * possible.
 *
 * The sequence is divided greedily into segments. In each segment,
 * timestamps lie on a straight line from the segment's first point, and the
 * segment is extended as long as such a line exists. The slope (frame
 * duration) is an integer if possible, otherwise the simplest fraction.
 * Every result stays within the bounds of the corresponding input.
 */
/*
 * Integer bounds of each timecode in a new timescale, which is scale times
 * the current one. Bounds are at least +-0.5 tick wide, so that they always
 * contain an integer.
 */
static void timecodeBounds(const Option &opt, double scale,
                           std::vector<int64_t> &lo, std::vector<int64_t> &hi)
{
    const double eps = 1e-4;
    size_t n = opt.timecodes.size();
    lo.resize(n);
    hi.resize(n);
    for (size_t i = 0; i < n; ++i) {
        double v = opt.timecodes[i] * scale;
        double h = std::max(opt.resolutions[i] * scale / 2, 0.5);
        lo[i] = static_cast<int64_t>(std::ceil(v - h - eps));
        hi[i] = static_cast<int64_t>(std::floor(v + h + eps));
    }
}

/*
 * The last point a straight line from (first, v) can reach, passing
 * within [lo, hi] of every point.
 */
static size_t lineReach(const std::vector<int64_t> &lo,
                        const std::vector<int64_t> &hi,
                        size_t first, size_t last, int64_t v)
{
    double bmin = 1.0, bmax = HUGE_VAL;
    for (size_t k = first + 1; k <= last; ++k) {
        double d = static_cast<double>(k - first);
        double nmin = std::max(bmin, (lo[k] - v) / d);
        double nmax = std::min(bmax, (hi[k] - v) / d);
        if (nmin > nmax)
            return k - 1;
        bmin = nmin;
        bmax = nmax;
    }
    return last;
}

/*
 * Given out[first], fill out[first+1 .. last] with values within
 * [lo, hi], lying on as few straight lines as possible.
 * Returns the number of lines.
 *
 * With freeStart, out[first] itself may be moved within its bounds, to
 * where the first line reaches farthest. This absorbs a constant offset
 * of the source, such as truncated (instead of rounded) timecodes.
 */
static size_t fitLines(const std::vector<int64_t> &lo,
                       const std::vector<int64_t> &hi,
                       std::vector<int64_t> &out, size_t first, size_t last,
                       bool freeStart = false)
{
    if (freeStart && last > first) {
        const int64_t maxCandidates = 64;
        int64_t step = std::max<int64_t>(
            1, (hi[first] - lo[first]) / maxCandidates);
        // take the middle of the start values reaching farthest; one near
        // the edge leaves little room for the slope (frame duration)
        size_t bestReach = 0;
        int64_t bestLo = out[first], bestHi = out[first];
        for (int64_t v = lo[first]; v <= hi[first]; v += step) {
            size_t reach = lineReach(lo, hi, first, last, v);
            if (reach > bestReach) {
                bestReach = reach;
                bestLo = bestHi = v;
            } else if (reach == bestReach) {
                bestHi = v;
            }
        }
        int64_t mid = bestLo + (bestHi - bestLo) / 2;
        if (lineReach(lo, hi, first, last, out[first]) == bestReach)
            ; // no need to move
        else if (lineReach(lo, hi, first, last, mid) == bestReach)
            out[first] = mid;
        else
            out[first] = bestLo;
    }
    size_t start = first, segments = 0;
    double bmin = 0, bmax = 0;

    // fill out[start+1 .. end] from out[start] with slope in [bmin, bmax]
    auto flush = [&](size_t end) {
        if (end <= start) return;
        int64_t p, q;
        bool exact = true;
        double ilo = std::ceil(bmin), ihi = std::floor(bmax);
        if (ilo <= ihi) {
            double mid = std::floor((bmin + bmax) / 2 + 0.5);
            p = static_cast<int64_t>(std::min(std::max(mid, ilo), ihi));
            q = 1;
        } else {
            exact = simplestFraction(bmin, bmax, p, q);
        }
        double slope = (bmin + bmax) / 2;
        for (size_t k = start + 1; k <= end; ++k) {
            int64_t d = static_cast<int64_t>(k - start);
            int64_t v = exact
                ? out[start] + (2 * p * d + q) / (2 * q)
                : out[start] + static_cast<int64_t>(std::floor(slope * d + 0.5));
            v = std::min(std::max(v, lo[k]), hi[k]);
            out[k] = std::max(v, out[k - 1] + 1);
        }
        ++segments;
    };

    for (size_t k = first + 1; k <= last; ++k) {
        if (k == start + 1) {
            bmin = std::max(1.0, double(lo[k] - out[start]));
            bmax = double(hi[k] - out[start]);
            continue;
        }
        double d = double(k - start);
        double nmin = std::max(bmin, (lo[k] - out[start]) / d);
        double nmax = std::min(bmax, (hi[k] - out[start]) / d);
        if (nmin > nmax) {
            // no straight line fits; start a new segment at k - 1
            flush(k - 1);
            start = k - 1;
            bmin = std::max(1.0, double(lo[k] - out[start]));
            bmax = double(hi[k] - out[start]);
        } else {
            bmin = nmin;
            bmax = nmax;
        }
    }
    flush(last);
    return segments;
}

/*
 * Timecodes have been rescaled to a timescale finer than their original
 * precision (e.g. integer milliseconds rescaled to 30000). Each entry only
 * says that the true timestamp lies within its rounding error, so pick
 * integer timestamps within those bounds that are as evenly spaced as
 * possible.
 *
 * The sequence is divided greedily into segments. In each segment,
 * timestamps lie on a straight line from the segment's first point, and the
 * segment is extended as long as such a line exists. The slope (frame
 * duration) is an integer if possible, otherwise the simplest fraction.
 * Every result stays within the bounds of the corresponding input.
 *
 * timecodes[] are already multiplied by scale, resolutions[] are not.
 */
void interpolateTimecode(Option &opt, double scale)
{
    std::vector<double> &tc = opt.timecodes;
    size_t n = tc.size();
    if (n < 2) return;

    std::vector<int64_t> lo(n), hi(n), out(n);
    for (size_t i = 0; i < n; ++i) {
        double h = std::max(opt.resolutions[i] * scale / 2, 0.5);
        lo[i] = static_cast<int64_t>(std::ceil(tc[i] - h - 1e-4));
        hi[i] = static_cast<int64_t>(std::floor(tc[i] + h + 1e-4));
    }
    int64_t first = static_cast<int64_t>(std::floor(tc[0] + 0.5));
    out[0] = std::min(std::max(first, lo[0]), hi[0]);
    size_t segments = fitLines(lo, hi, out, 0, n - 1, true);

    // Keep the first timestamp as is. The start may have been moved, but
    // stts can't express DTS of the first sample (always 0), and the
    // offset would go into the first frame duration.
    int64_t off = out[0] - first;
    for (size_t i = 0; i < n; ++i)
        tc[i] = static_cast<double>(out[i] - off);
    std::fprintf(stderr, "Interpolated timecodes: %d segment%s\n",
                 int(segments), segments == 1 ? "" : "s");
}

void rescaleTimecode(Option &opt)
{
    size_t n = opt.timecodes.size();
    if (n < 2) return;
    double delta = opt.timecodes[n-1] - opt.timecodes[n-2];
    double duration = opt.timecodes[n-1] + delta;
    double scale = 1;

    if (opt.requestedTimeScale == 0) {
        double scaleMax = 0x7fffffff / duration;
        if (scaleMax < 1.0) {
            while (scale > scaleMax)
                scale /= 10.0;
        } else if (opt.timeScale < 100) {
            scaleMax = std::min(scaleMax, 10000.0 / opt.timeScale);
            while (scale < scaleMax)
                scale *= 10.0;
            scale /= 10.0;
        }
    }
    else if (opt.requestedTimeScale > 0)
        scale = double(opt.requestedTimeScale) / opt.timeScale;
    else
        scale = double(opt.originalTimeScale) / opt.timeScale;

    for (size_t i = 0; i < n; ++i)
       opt.timecodes[i] *= scale;
    opt.timeScale *= scale;

    // source precision is coarser than one tick of the new timescale.
    // the last entry is excluded, as it may be extrapolated
    if (opt.resolutions.size() > 1 &&
        *std::max_element(opt.resolutions.begin(), opt.resolutions.end() - 1)
            * scale > 1.0 + 1e-9)
        interpolateTimecode(opt, scale);
}

/*
 * Timecode optimization (-x) for quantized timecodes.
 *
 * Divide timecodes into segments of well-known frame rates. A segment of
 * rate D from point s is a straight line v + D * (j - s) passing within
 * the rounding error of every point j in it. The start value v is not
 * fixed, but kept as an interval narrowed by each point.
 *
 * Consecutive segments form a "chain" when the next one starts exactly
 * where the previous one ends, as rate changes in a real VFR movie do.
 * The boundary is searched by looking back a few points, since the
 * previous segment may extend a little past the real boundary within the
 * error. Points no well-known rate fits are left unmatched.
 */
class ExactRateFinder {
public:
    struct Segment {
        size_t begin, end; // timecode index; covers frames [begin, end)
        int rate;          // index to wellKnownRates, or -1 if unmatched
        size_t chain;
    };
    std::vector<Segment> segments;
    // possible start value of each chain (in the source timescale)
    std::vector<std::pair<double, double> > chains;

    explicit ExactRateFinder(const Option &opt)
        : m_tc(opt.timecodes), m_err(opt.timecodes.size()),
          m_delta(numWellKnownRates)
    {
        for (size_t i = 0; i < m_tc.size(); ++i)
            m_err[i] = opt.resolutions[i] / 2 + std::fabs(m_tc[i]) * 1e-13;
        for (int i = 0; i < numWellKnownRates; ++i)
            m_delta[i] = static_cast<double>(opt.timeScale)
                       * wellKnownRates[i].denom / wellKnownRates[i].num;
    }
    void run();
private:
    enum { MIN_FREE_LENGTH = 4, LOOKBACK = 4 };
    const std::vector<double> &m_tc;
    std::vector<double> m_err, m_delta;

    // extend rate from point s (value within [lo, hi]) up to limit.
    // returns the last point reached, with [lo, hi] narrowed accordingly.
    size_t fit(size_t s, size_t limit, int rate, double &lo, double &hi) const
    {
        size_t e = s;
        double delta = m_delta[rate];
        for (size_t j = s + 1; j <= limit; ++j) {
            double off = delta * static_cast<double>(j - s);
            double nlo = std::max(lo, m_tc[j] - m_err[j] - off);
            double nhi = std::min(hi, m_tc[j] + m_err[j] - off);
            if (nlo > nhi)
                break;
            lo = nlo;
            hi = nhi;
            e = j;
        }
        return e;
    }
    // the rate reaching farthest from point s, or -1 if none
    int bestFit(size_t s, double lo, double hi, size_t &reach) const
    {
        int best = -1;
        reach = s;
        for (int i = 0; i < numWellKnownRates; ++i) {
            double l = lo, h = hi;
            size_t e = fit(s, m_tc.size() - 1, i, l, h);
            if (e > reach) {
                reach = e;
                best = i;
            }
        }
        return best;
    }
};

void ExactRateFinder::run()
{
    size_t n = m_tc.size();
    size_t s = 0;
    bool anchored = false; // continuing the current chain
    // start value of the current chain is within [clo, chi],
    // value at s is that plus shift
    double clo = 0, chi = 0, shift = 0;

    while (s + 1 < n) {
        if (!anchored) {
            clo = m_tc[s] - m_err[s];
            chi = m_tc[s] + m_err[s];
            shift = 0;
        }
        size_t reach;
        int rate = bestFit(s, clo + shift, chi + shift, reach);
        if (rate < 0 ||
            (!anchored && reach - s < MIN_FREE_LENGTH && reach + 1 < n))
        {
            if (anchored) {
                // can't happen, since the lookback below found a rate
                anchored = false;
                continue;
            }
            // nothing fits here, leave frame s unmatched
            if (segments.size() && segments.back().rate < 0)
                segments.back().end = s + 1;
            else {
                Segment seg = { s, s + 1, -1, 0 };
                segments.push_back(seg);
            }
            ++s;
            continue;
        }
        if (!anchored)
            chains.push_back(std::make_pair(clo, chi));

        // find where the next rate starts
        size_t end = reach, bestReach = reach;
        bool next = false;
        if (reach + 1 < n) {
            for (size_t sp = reach; sp > s && sp + LOOKBACK >= reach; --sp) {
                double lo = clo + shift, hi = chi + shift;
                fit(s, sp, rate, lo, hi);
                double off = m_delta[rate] * static_cast<double>(sp - s);
                size_t r;
                if (bestFit(sp, lo + off, hi + off, r) >= 0 && r > bestReach) {
                    bestReach = r;
                    end = sp;
                    next = true;
                }
            }
        }
        double lo = clo + shift, hi = chi + shift;
        fit(s, end, rate, lo, hi);
        clo = lo - shift;
        chi = hi - shift;
        chains.back() = std::make_pair(clo, chi);

        if (anchored && segments.size() && segments.back().rate == rate &&
            segments.back().chain == chains.size() - 1)
            segments.back().end = end;
        else {
            Segment seg = { s, end, rate, chains.size() - 1 };
            segments.push_back(seg);
        }
        shift += m_delta[rate] * static_cast<double>(end - s);
        s = end;
        anchored = next;
    }
}

bool optimizeTimecode(Option &opt, TrackEditor &editor)
{
    if (opt.resolutions.empty()) {
        // precision is unknown, average time deltas instead
        averageTimecode(opt);
        if (!convertToExactRanges(opt))
            return false;
        editor.SetFPS(&opt.ranges[0], opt.ranges.size(),
                      opt.requestedTimeScale);
        return true;
    }
    std::vector<double> &tc = opt.timecodes;
    size_t n = tc.size();
    if (n < 2)
        return false;

    ExactRateFinder finder(opt);
    finder.run();
    const std::vector<ExactRateFinder::Segment> &segs = finder.segments;

    size_t matched = 0;
    std::fprintf(stderr, "Detected frame rates\n");
    for (size_t i = 0; i < segs.size(); ++i) {
        int frames = int(segs[i].end - segs[i].begin);
        if (segs[i].rate < 0) {
            std::fprintf(stderr, "%d frames: unknown\n", frames);
            continue;
        }
        const WellKnownRate &r = wellKnownRates[segs[i].rate];
        std::fprintf(stderr, "%d frames: fps %d/%d\n", frames, r.num, r.denom);
        matched += frames;
    }
    if (!matched) {
        std::fprintf(stderr, "No well-known frame rate found\n");
        return false;
    }
    if (matched == n - 1 && finder.chains.size() == 1) {
        // exactly representable by fps ranges
        std::vector<FPSRange> ranges;
        for (size_t i = 0; i < segs.size(); ++i) {
            const WellKnownRate &r = wellKnownRates[segs[i].rate];
            FPSRange range = { static_cast<uint32_t>(segs[i].end - segs[i].begin),
                               r.num, r.denom };
            ranges.push_back(range);
        }
        opt.ranges.swap(ranges);
        editor.SetFPS(&opt.ranges[0], opt.ranges.size(),
                      opt.requestedTimeScale);
        return true;
    }

    /*
     * Partially matched. Choose a timescale where every matched rate has
     * an integer frame duration, and fill the rest by interpolation.
     */
    uint32_t timeScale;
    if (opt.requestedTimeScale > 0)
        timeScale = opt.requestedTimeScale;
    else if (opt.requestedTimeScale < 0)
        timeScale = opt.originalTimeScale;
    else {
        std::vector<FPSRange> used;
        for (size_t i = 0; i < segs.size(); ++i) {
            if (segs[i].rate < 0) continue;
            const WellKnownRate &r = wellKnownRates[segs[i].rate];
            FPSRange range = { 0, r.num, r.denom };
            used.push_back(range);
        }
        timeScale = TrackEditor::CalcTimeScale(&used[0],
                                               &used[0] + used.size());
        timeScale = TrackEditor::LimitTimeScale(timeScale,
                (tc[n - 1] - tc[0]) / opt.timeScale);
    }
    double scale = static_cast<double>(timeScale) / opt.timeScale;

    std::vector<int64_t> lo, hi, out(n);
    std::vector<bool> filled(n, false);
    timecodeBounds(opt, scale, lo, hi);

    size_t chain = static_cast<size_t>(-1);
    double value = 0;
    for (size_t i = 0; i < segs.size(); ++i) {
        const ExactRateFinder::Segment &seg = segs[i];
        if (seg.rate < 0) continue;
        if (seg.chain != chain) {
            // start value nearest to the timecode itself
            chain = seg.chain;
            const std::pair<double, double> &c = finder.chains[chain];
            value = std::min(std::max(tc[seg.begin], c.first), c.second)
                  * scale;
        }
        const WellKnownRate &r = wellKnownRates[seg.rate];
        double delta = static_cast<double>(timeScale) * r.denom / r.num;
        for (size_t j = seg.begin; j <= seg.end; ++j) {
            if (filled[j]) continue;
            out[j] = static_cast<int64_t>(std::floor(
                value + delta * static_cast<double>(j - seg.begin) + 0.5));
            filled[j] = true;
        }
        value += delta * static_cast<double>(seg.end - seg.begin);
    }
    int64_t first = static_cast<int64_t>(std::floor(tc[0] * scale + 0.5));
    bool freeStart = !filled[0];
    if (!filled[0]) {
        out[0] = std::min(std::max(first, lo[0]), hi[0]);
        filled[0] = true;
    }
    for (size_t j = 1; j < n; ++j) {
        if (filled[j]) continue;
        size_t k = j;
        while (k < n && !filled[k])
            ++k;
        fitLines(lo, hi, out, j - 1, k - 1, freeStart && j == 1);
        j = k;
    }
    for (size_t j = 1; j < n; ++j)
        out[j] = std::max(out[j], out[j - 1] + 1);

    // keep the first timestamp as is (see interpolateTimecode())
    int64_t off = out[0] - first;
    for (size_t j = 0; j < n; ++j)
        tc[j] = static_cast<double>(out[j] - off);
    opt.timeScale = timeScale;
    std::fprintf(stderr, "Using timescale %u\n", timeScale);
    editor.SetTimeCodes(&tc[0], n, timeScale);
    return true;
}

void parseTimecodeV2(Option &opt, std::istream &is, size_t count)
{
    std::string line;
    bool exponent = false;
    size_t nline = 0;
    while (opt.timecodes.size() < count && std::getline(is, line)) {
        ++nline;
        if (line.size() && line[0] == '#')
            continue;
        double stamp;
        if (std::sscanf(line.c_str(), "%lf", &stamp) == 1) {
            if (std::strpbrk(line.c_str(), "eE"))
                exponent = true;
            // count fractional digits to know the precision of the entry.
            // timecode v2 is in milliseconds, and opt.timeScale is 1000 here
            int digits = 0;
            const char *dot = std::strchr(line.c_str(), '.');
            if (dot) {
                while (std::isdigit(static_cast<unsigned char>(dot[1 + digits])))
                    ++digits;
            }
            if (opt.timecodes.size() && stamp <= opt.timecodes.back()) {
                std::stringstream msg;
                msg << "Timecode is not monotone increasing! at line " << nline;
                throw std::runtime_error(msg.str());
            }
            opt.timecodes.push_back(stamp);
            opt.resolutions.push_back(std::pow(10.0, -digits));
        }
    }
    if (!opt.timecodes.size())
        throw std::runtime_error("No entry in the timecode file");
    if (opt.timecodes.size() == count -1 && opt.timecodes.size() >= 2) {
        double last = opt.timecodes[opt.timecodes.size()-1];
        double prev = opt.timecodes[opt.timecodes.size()-2];
        opt.timecodes.push_back(last * 2 - prev);
        // carries errors of both
        size_t k = opt.resolutions.size();
        opt.resolutions.push_back(opt.resolutions[k-1] * 2
                                  + opt.resolutions[k-2]);
    }
    if (exponent)
        opt.resolutions.clear();
}

#ifdef _WIN32
void loadTimecodeV2(Option &option, size_t count)
{
    std::wstring wfname = m2w(option.timecodeFile, utf8_codecvt_facet());

    HANDLE fh = CreateFileW(wfname.c_str(), GENERIC_READ,
        FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0);
    if (fh == INVALID_HANDLE_VALUE)
        throw std::runtime_error("Can't open timecode file");

    DWORD nread;
    char buffer[8192];
    std::stringstream ss;
    while (ReadFile(fh, buffer, sizeof buffer, &nread, 0) && nread > 0)
        ss.write(buffer, nread);
    CloseHandle(fh);

    ss.seekg(0);
    parseTimecodeV2(option, ss, count);
}
#else
void loadTimecodeV2(Option &option, size_t count)
{
    std::ifstream ifs(option.timecodeFile);
    if (!ifs)
        throw std::runtime_error("Can't open timecode file");
    parseTimecodeV2(option, ifs, count);
}
#endif

void printTimeCodes(const Option &opt, TrackEditor &track)
{
#ifdef _WIN32
    utf8_codecvt_facet u8codec;
    std::wstring wname = m2w(opt.timecodeFile, utf8_codecvt_facet());
    FILE *fp = std::strcmp(opt.timecodeFile, "-")
               ? _wfopen(wname.c_str(), L"w")
               : stdout;
#else
    FILE *fp = std::strcmp(opt.timecodeFile, "-")
               ? std::fopen(opt.timecodeFile, "w")
               : stdout;
#endif
    if (!fp)
        throw std::runtime_error("Can't open timecode file");
    uint32_t timeScale = track.GetTimeScale();
    std::fputs("# timecode format v2\n", fp);
    if (track.GetFrameCount()) {
        uint64_t off = track.CTS(0);
        for (size_t i = 0; i < track.GetFrameCount(); ++i) {
            uint64_t cts = track.CTS(i) - off;
            std::fprintf(fp, "%.15g\n",
                static_cast<double>(cts) / timeScale * 1000.0);
        }
    }
    std::fclose(fp);
}

std::list<double> fixAudioTimeCodes(Option& opt, mp4v2::impl::MP4File &file, TrackEditor &vtrackeditor)
{
    MP4TrackId atrackId = file.FindTrackId(0, MP4_AUDIO_TRACK_TYPE);
    MP4TrackX* atrack = reinterpret_cast<MP4TrackX*>(file.GetTrack(atrackId));
    double timescale = atrack->GetTimeScale();
    TrackEditor aeditor(reinterpret_cast<MP4TrackX*>(atrack));
    size_t cnt = aeditor.GetFrameCount();
    std::list<double> vctsList, fixedVctsList;
    for (size_t i = 0; i < vtrackeditor.GetFrameCount() + 1; ++i)
        vctsList.push_back(vtrackeditor.CTS(i));

    const double a2v = double(vtrackeditor.GetTimeScale()) / aeditor.GetTimeScale();
    const double alpha = 0.2;
    // Minimum step between output timecodes (in video timescale units),
    // so that DTS stays strictly increasing after rounding.
    const double minDelta = 1.0;
    // If smoothing would put a frame further than this from its target
    // (i.e. at a timestamp discontinuity), jump to the target instead.
    const double maxSmoothingError = 0.1 * vtrackeditor.GetTimeScale();
    double timeDelta = 0;

    // Appends a target timecode, smoothed by EMA but never going backwards.
    // When monotonicity has to be enforced, momentum is dropped so that the
    // smoothed curve doesn't keep overshooting the target.
    auto push = [&](double target) {
        if (!fixedVctsList.size()) {
            fixedVctsList.push_back(target);
            return;
        }
        double last = fixedVctsList.back();
        double next;
        if (timeDelta == 0) {
            next = target;
        } else {
            timeDelta = alpha * (target - last) + (1.0 - alpha) * timeDelta;
            next = last + timeDelta;
            if (std::fabs(next - target) > maxSmoothingError)
                next = target;
        }
        if (next < last + minDelta)
            next = last + minDelta;
        timeDelta = next - last;
        fixedVctsList.push_back(next);
    };

    // Map each video CTS from the original audio timeline onto the fixed one
    // (sample i starts at audioTimeDelta * i), by piecewise linear
    // interpolation between audio sample boundaries. This is monotone by
    // construction, unlike scaling with a single ratio.
    double offset = 0; // fixed - original, at the end of the audio track
    size_t i = 1;
    while (vctsList.size()) {
        double vcts = vctsList.front();
        double t = vcts / a2v;
        while (i <= cnt && t > aeditor.DTS(i))
            ++i;
        if (i > cnt)
            break;
        double d0 = aeditor.DTS(i - 1), d1 = aeditor.DTS(i);
        double f0 = double(opt.audioTimeDelta) * (i - 1);
        double mapped = d1 > d0
            ? f0 + (t - d0) * opt.audioTimeDelta / (d1 - d0)
            : f0 + opt.audioTimeDelta;
        push(mapped * a2v);
        vctsList.pop_front();
    }
    if (cnt)
        offset = (double(opt.audioTimeDelta) * cnt - aeditor.DTS(cnt)) * a2v;
    while (vctsList.size()) {
        push(vctsList.front() + offset);
        vctsList.pop_front();
    }

    int nstts = atrack->SttsCountProperty()->GetValue();
    atrack->SttsCountProperty()->IncrementValue(-1 * nstts);
    atrack->SttsSampleCountProperty()->SetCount(0);
    atrack->SttsSampleDeltaProperty()->SetCount(0);
    atrack->SttsCountProperty()->IncrementValue();
    atrack->SttsSampleCountProperty()->AddValue(cnt);
    atrack->SttsSampleDeltaProperty()->AddValue(opt.audioTimeDelta);
    atrack->MediaDurationProperty()->SetValue(0);
    atrack->UpdateDurationsX(cnt * opt.audioTimeDelta);

    return fixedVctsList;
}

void execute(Option &opt)
{
    try {
        //mp4v2::impl::log.setVerbosity(MP4_LOG_VERBOSE3);
        mp4v2::impl::log.setVerbosity(MP4_LOG_NONE);
        mp4v2::impl::MP4File file;
        std::fprintf(stderr, "Reading MP4 stream...\n");
        if (opt.inplace)
            file.Modify(opt.src, 0, 0);
        else
            file.Read(opt.src, 0, 0, 0);
        std::fprintf(stderr, "Done reading\n");
        MP4TrackId trackId = file.FindTrackId(0, MP4_VIDEO_TRACK_TYPE);
        mp4v2::impl::MP4Track *track = file.GetTrack(trackId);
        // XXX
        TrackEditor editor(reinterpret_cast<MP4TrackX*>(track));
        opt.originalTimeScale = editor.GetTimeScale();
        if (opt.printOnly) {
            printTimeCodes(opt, editor);
            return;
        }
        editor.SetAudioDelay(opt.audioDelay);
        if (opt.compressDTS)
            editor.EnableDTSCompression(true);
        if (opt.ranges.size())
            editor.SetFPS(&opt.ranges[0], opt.ranges.size(),
                          opt.requestedTimeScale);
        else if (opt.timecodeFile || opt.modified()) {
            if (opt.timecodeFile)
                loadTimecodeV2(opt, editor.GetFrameCount() + 1);
            else if (opt.audioTimeDelta > 0) {
                std::list<double> vctsList = fixAudioTimeCodes(opt, file, editor);
                opt.timeScale = opt.originalTimeScale;
                // start from 0, as the other paths do
                double off = vctsList.size() ? vctsList.front() : 0;
                for (auto it = vctsList.begin(); it != vctsList.end(); ++it) {
                    opt.timecodes.push_back(*it - off);
                }
            }
            else {
                uint64_t off = editor.CTS(0);
                opt.timeScale = opt.originalTimeScale;
                for (size_t i = 0; i < editor.GetFrameCount() + 1; ++i)
                    opt.timecodes.push_back(editor.CTS(i) - off);
                opt.resolutions.assign(opt.timecodes.size(), 1.0);
            }
            if (opt.optimizeTimecode && optimizeTimecode(opt, editor))
                ;
            else {
                rescaleTimecode(opt);
                editor.SetTimeCodes(&opt.timecodes[0],
                        opt.timecodes.size(),
                        opt.timeScale);
            }
        }
        if (opt.modified()) {
            editor.AdjustTimeCodes();
            editor.DoEditTimeCodes();
        }
        if (opt.inplace)
            file.Close();
        else {
            std::fprintf(stderr, "Saving MP4 stream...\n");
            MP4FileCopy copier(&file);
            copier.start(opt.dst);
            uint64_t count = copier.getTotalChunks();
            for (uint64_t i = 1; copier.copyNextChunk(); ++i) {
                std::fprintf(stderr, "\rWriting chunk %" PRId64 "/%" PRId64 "...",
                        i, count);
            }
        }
        std::fprintf(stderr, "\nOperation completed with no problem\n");
    } catch (mp4v2::impl::Exception *e) {
        handle_mp4error(e);
    }
}

const char *getversion();

void usage()
{
    std::fprintf(stderr,
"mp4fpsmod %s\n"
"(libmp4v2 " MP4V2_PROJECT_version ")\n"
"usage: mp4fpsmod [options] FILE\n"
"  -o <file>             Specify MP4 output filename.\n"
"  -i, --inplace         Edit in-place instead of creating a new file.\n"
"  -p, --print <file>    Output current timecodes into timecode-v2 format.\n"
"  -t, --tcfile <file>   Edit timecodes with timecode-v2 file.\n"
"  -x, --optimize        Optimize timecode\n"
"  -r, --fps <nframes:fps>\n"
"                        Edit timecodes with the spec.\n"
"                        You can specify -r more than two times, to produce\n"
"                        VFR movie.\n"
"                        \"nframes\" is number of frames, which \"fps\" is\n"
"                        aplied to.\n"
"                        0 as nframes means \"rest of the movie\"\n"
"                        \"fps\" is a rational or integer.\n"
"                        For example, 25 or 30000/1001.\n"
"  -c, --compress-dts    Enable DTS compression.\n"
"  -d, --delay <n>       Delay audio by n millisecond.\n"
"  -T, --timescale <keep|n>\n"
"                        keep: Keep original timescale.\n"
"                        n: Set timescale of videotrack to n.\n"
"  -A, --static-audio-timedelta <n>\n"
"                        Make timedelta of audio track static.\n"
"                        Also modify video timestamps to keep them in sync\n"
    , getversion());
    std::exit(1);
}

static struct option long_options[] = {
    { "inplace", no_argument, 0, 'i' },
    { "print", required_argument, 0, 'p' },
    { "fps", required_argument, 0, 'r' },
    { "tcfile", required_argument, 0, 't' },
    { "delay", required_argument, 0, 'd' },
    { "optimize", no_argument, 0, 'x' },
    { "compress-dts", no_argument, 0, 'c' },
    { "keep-timescale", no_argument, 0, 'k' },
    { "timescale", required_argument, 0, 'T' },
    { 0, 0, 0, 0 }
};

int main1(int argc, char **argv)
{
    try {
        std::setbuf(stderr, 0);

        Option option;
        int ch;

        while ((ch = getopt_long(argc, argv, "io:p:r:t:d:T:A:xcQ",
                        long_options, 0)) != EOF) {
            if (ch == 'i') {
                option.inplace = true;
            } else if (ch == 'r') {
                int nframes, num, denom = 1;
                if (std::sscanf(optarg, "%d:%d/%d", &nframes, &num, &denom) < 2)
                    usage();
                FPSRange range = { (uint32_t)nframes, num, denom };
                option.ranges.push_back(range);
            } else if (ch == 'p') {
                option.printOnly = true;
                option.timecodeFile = optarg;
            } else if (ch == 't') {
                option.timecodeFile = optarg;
            } else if (ch == 'd') {
                int delay;
                if (std::sscanf(optarg, "%d", &delay) != 1)
                    usage();
                option.audioDelay = delay;
            } else if (ch == 'o') {
                option.dst = optarg;
            } else if (ch == 'x') {
                option.optimizeTimecode = true;
            } else if (ch == 'c') {
                option.compressDTS = true;
            } else if (ch == 'T') {
                if (!std::strcmp(optarg, "keep"))
                    option.requestedTimeScale = -1;
                else {
                    unsigned n;
                    if (std::sscanf(optarg, "%u", &n) != 1)
                        usage();
                    option.requestedTimeScale = n;
                }
            } else if (ch == 'A') {
                int delta;
                if (std::sscanf(optarg, "%d", &delta) != 1)
                    usage();
                option.audioTimeDelta = delta;
            }
        }
        argc -= optind;
        argv += optind;
        if (argc == 0 || (!option.printOnly && !option.inplace && !option.dst))
            usage();
        if (!option.printOnly && option.timecodeFile && option.ranges.size()) {
            fprintf(stderr, "-t and -r are exclusive\n");
            return 1;
        }
        if (!option.printOnly && option.audioTimeDelta > 0 &&
            (option.timecodeFile || option.ranges.size())) {
            fprintf(stderr, "-A can't be used with -t or -r\n");
            return 1;
        }
        option.src = argv[0];
        execute(option);
        return 0;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 2;
    }
}

#if defined(_WIN32)
int wmain1(int argc, wchar_t **argv)
{
    utf8_codecvt_facet codec;
    std::vector<std::string> args;
    std::vector<char*> cargs;
    for (int i = 0; i < argc; ++i)
        args.push_back(w2m(argv[i], codec));
    for (std::vector<std::string>::const_iterator ii = args.begin();
        ii != args.end(); ++ii)
        cargs.push_back(const_cast<char*>(ii->c_str()));
    cargs.push_back(0);
    return main1(argc, &cargs[0]);
}

int main()
{
    int argc;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    int rc = wmain1(argc, argv);
    GlobalFree(argv);
    return rc;
}
#else
int main(int argc, char **argv)
{
    return main1(argc, argv);
}
#endif
