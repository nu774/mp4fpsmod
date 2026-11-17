#include <cstdio>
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
     * Quantization step of timecodes[] (in units of timeScale), i.e. the
     * precision the source timecodes were rounded to. 0 means unknown or
     * not quantized (no interpolation is done).
     */
    double timecodeResolution;
    /* the last entry of timecodes[] was extrapolated, not read from file */
    bool lastExtrapolated;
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
        timecodeResolution = 0;
        lastExtrapolated = false;
    }
    bool modified() {
        return compressDTS || audioDelay || ranges.size()
            || timecodes.size() || optimizeTimecode || requestedTimeScale > 0 || audioTimeDelta > 0;
    }
};

bool convertToExactRanges(Option &opt)
{
    struct FPSSpec {
        double delta;
        int num, denom;
    } wellKnown[] = {
        { 0, 18000, 1001 },
        { 0, 24000, 1001 },
        { 0, 25, 1 },
        { 0, 30000, 1001 },
        { 0, 50, 1 },
        { 0, 60000, 1001 }
    };
    FPSSpec *sp, *spEnd = wellKnown + sizeof(wellKnown) / sizeof(wellKnown[0]);
    for (sp = wellKnown; sp != spEnd; ++sp)
        sp->delta = static_cast<double>(sp->denom) / sp->num * opt.timeScale;

    std::vector<FPSRange> ranges;
    std::vector<std::pair<size_t, double> >::const_iterator dp;
    for (dp = opt.averages.begin(); dp != opt.averages.end(); ++dp) {
        double delta = dp->second;
        double bound = std::max(1.0 / dp->first, 0.00048828125);
        for (sp = wellKnown; sp != spEnd; ++sp) {
            /* test if it's close enough to one of the well known rate. */
            double diff = std::abs(delta - sp->delta);
            if (diff < bound) {
                FPSRange range = { static_cast<uint32_t>(dp->first), sp->num, sp->denom };
                ranges.push_back(range);
                break;
            }
        }
        if (sp == spEnd)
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
    opt.timecodeResolution = 0;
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
void interpolateTimecode(Option &opt, double halfWidth)
{
    std::vector<double> &tc = opt.timecodes;
    size_t n = tc.size();
    if (n < 2) return;

    const double eps = 1e-4;
    std::vector<int64_t> lo(n), hi(n), out(n);
    for (size_t i = 0; i < n; ++i) {
        // extrapolated entry carries error of two more source timecodes
        double h = (opt.lastExtrapolated && i == n - 1)
                 ? halfWidth * 3 : halfWidth;
        lo[i] = static_cast<int64_t>(std::ceil(tc[i] - h - eps));
        hi[i] = static_cast<int64_t>(std::floor(tc[i] + h + eps));
    }
    out[0] = std::min(std::max(static_cast<int64_t>(std::floor(tc[0] + 0.5)),
                               lo[0]), hi[0]);

    size_t start = 0, segments = 0;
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

    for (size_t k = 1; k < n; ++k) {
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
    flush(n - 1);

    for (size_t i = 0; i < n; ++i)
        tc[i] = static_cast<double>(out[i]);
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

    // source precision is coarser than one tick of the new timescale
    double halfWidth = opt.timecodeResolution * scale / 2;
    if (halfWidth > 0.5 + 1e-9)
        interpolateTimecode(opt, halfWidth);
}

void parseTimecodeV2(Option &opt, std::istream &is, size_t count)
{
    std::string line;
    int maxDigits = 0;
    bool exponent = false;
    size_t nline = 0;
    while (opt.timecodes.size() < count && std::getline(is, line)) {
        ++nline;
        if (line.size() && line[0] == '#')
            continue;
        double stamp;
        if (std::sscanf(line.c_str(), "%lf", &stamp) == 1) {
            // count fractional digits to know the precision of the file
            if (std::strpbrk(line.c_str(), "eE"))
                exponent = true;
            const char *dot = std::strchr(line.c_str(), '.');
            if (dot) {
                int digits = 0;
                while (std::isdigit(static_cast<unsigned char>(dot[1 + digits])))
                    ++digits;
                maxDigits = std::max(maxDigits, digits);
            }
            if (opt.timecodes.size() && stamp <= opt.timecodes.back()) {
                std::stringstream msg;
                msg << "Timecode is not monotone increasing! at line " << nline;
                throw std::runtime_error(msg.str());
            }
            opt.timecodes.push_back(stamp);
        }
    }
    if (!opt.timecodes.size())
        throw std::runtime_error("No entry in the timecode file");
    if (opt.timecodes.size() == count -1 && opt.timecodes.size() >= 2) {
        double last = opt.timecodes[opt.timecodes.size()-1];
        double prev = opt.timecodes[opt.timecodes.size()-2];
        opt.timecodes.push_back(last * 2 - prev);
        opt.lastExtrapolated = true;
    }
    // timecode v2 is in milliseconds, and opt.timeScale is 1000 here
    opt.timecodeResolution = exponent ? 0 : std::pow(10.0, -maxDigits);
    if (opt.optimizeTimecode)
        averageTimecode(opt);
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
                if (opt.optimizeTimecode)
                    averageTimecode(opt);
            }
            else {
                uint64_t off = editor.CTS(0);
                opt.timeScale = opt.originalTimeScale;
                for (size_t i = 0; i < editor.GetFrameCount() + 1; ++i)
                    opt.timecodes.push_back(editor.CTS(i) - off);
                opt.timecodeResolution = 1;
                if (opt.optimizeTimecode)
                    averageTimecode(opt);
            }
            if (opt.optimizeTimecode && convertToExactRanges(opt))
                editor.SetFPS(&opt.ranges[0], opt.ranges.size(),
                              opt.requestedTimeScale);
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
