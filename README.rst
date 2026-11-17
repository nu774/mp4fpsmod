=========
mp4fpsmod
=========

What is this?
-------------
Tiny mp4 time code editor.
You can use this for changing fps, delaying audio tracks,
executing DTS compression, extracting time codes of mp4.

Example
-------

Read foo.mp4, change fps to 25, and save to bar.mp4::

    mp4fpsmod -r 0:25 -o bar.mp4 foo.mp4

Read foo.mp4, change fps of first 300 frames to 30000/1001, next 600 frames to 24000/1001, and rest of the movie to 30000/1001 (producing VFR movie)::

    mp4fpsmod -r 300:30000/1001 -r 600:24000/1001 -r 0:30000/1001 -o bar.mp4 foo.mp4

Edit timecodes of foo.mp4 with timecode_v2 described in timecode.txt, and save to bar.mp4::

    mp4fpsmod -t timecode.txt foo.mp4 -o bar.mp4

Same as above example, with DTS compression enabled and timecodes optimization::

    mp4fpsmod -t timecode.txt -x -c foo.mp4 -o bar.mp4

Read timecodes of foo.mp4 and save to timecode.txt::

    mp4fpsmod -p timecode.txt foo.mp4

Execute DTS compression, and save to bar.mp4::

    mp4fpsmod -c foo.mp4 -o bar.mp4

Delay audio by 100ms using edts/elst::

    mp4fpsmod -d 100 foo.mp4 -o bar.mp4

Delay audio by -200ms using DTS/CTS shifting::

    mp4fpsmod -d -200 -c foo.mp4 -o bar.mp4

Usage
-----

::
  -o <file>             Specify MP4 output filename.
  -i, --inplace         Edit in-place instead of creating a new file.
  -p, --print <file>    Output current timecodes into timecode-v2 format.
  -t, --tcfile <file>   Edit timecodes with timecode-v2 file.
  -x, --optimize        Optimize timecode
  -r, --fps <nframes:fps>
                        Edit timecodes with the spec.
                        You can specify -r more than two times, to produce
                        VFR movie.
                        "nframes" is number of frames, which "fps" is
                        aplied to.
                        0 as nframes means "rest of the movie"
                        "fps" is a rational or integer.
                        For example, 25 or 30000/1001.
  -c, --compress-dts    Enable DTS compression.
  -d, --delay <n>       Delay audio by n millisecond.
  -T, --timescale <keep|n>
                        keep: Keep original timescale.
                        n: Set timescale of videotrack to n.
  -A, --static-audio-timedelta <n>
                        Make timedelta of audio track static.
                        Also modify video timestamps to keep them in sync

In any cases, the original mp4 is kept as it is (not touched).
-o is required except when you specify -p.
On the other hand, when you specify -p, other options are ignored.

-t and -r are exclusive, and cannot be set both at the same time.
-c, -d, -x can be set standalone, or with -t or -r.

When you specify one of -t, -r, -x, -c, -d, timecode is edited/rewritten.
Otherwise without -p, input is just copied with moov->mdat order, without
timecode editing.

You should always set -c when you set -t, -r, -d, -x, if you want your output
widely playable with video/audio in sync, especially with hardware players.
Read about DTS compression for details.

Beware that mp4fpsmod ignores edts/elst of input,
and when timecode is edited, edts/elst of video/audio tracks are deleted,
and re-inserted as needed.
Therefore, if the input has already some audio delays, you have to always
specify it with -d.


About timecode optimization
---------------------------

Consider timecode file like this::

  # timecode format v2
  0
  33
  67
  100
  133
  167
  200
    :

This is the example of timecodes for 30000/1001 fps movie.
Since timecode_v2 is in milliseconds, the real timestamps (0, 33.367, 66.733,
100.1, ...) are rounded, and each time delta is 33 or 34.

mp4fpsmod regards each entry as "the real timestamp lies within the rounding
error of this value". The precision is taken from the number of fractional
digits of each entry: integer values are within +-0.5ms, and a value like
33.37 is within +-0.005ms.

Without -x and -T, literal values in the timecode_v2 file are used, with
timescale 1000.

Timescale finer than the timecodes (-T)
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

When -T requests a timescale finer than the precision of the timecodes
(e.g. -T 30000 for integer milliseconds), the timecodes are not just
multiplied. mp4fpsmod picks timestamps within the rounding error of each
entry, as evenly spaced as possible: timecodes are divided into segments,
each of which lies on a straight line, and frame durations are integers
whenever possible.

For the example above, "-T 30000" gives exactly 1001 for every frame
duration, while the timecodes multiplied by 30 would give 990 or 1020.

A constant offset of the whole timecodes, such as truncated (instead of
rounded) values, is also absorbed (by -x too), keeping the first timestamp
as is.

Timecode optimization (-x)
~~~~~~~~~~~~~~~~~~~~~~~~~~

With -x, mp4fpsmod tries to find the following well-known frame rates in the
timecodes: 24000/1001, 30000/1001, 60000/1001, 25, 50, 24, 30, 60 and
18000/1001.

A range of frames is regarded as one of these rates when timestamps
advancing exactly at the rate stay within the rounding error of every entry
in the range. Changes of the rate (VFR) are also detected, so that each
range starts exactly where the previous one ends.
Detected ranges are printed, like this::

  Detected frame rates
  300 frames: fps 30000/1001
  600 frames: fps 24000/1001
  1200 frames: fps 30000/1001

Then,

- If the whole movie is covered by these ranges, the result is the same as
  specifying them with -r (in the case above,
  "-r 300:30000/1001 -r 600:24000/1001 -r 0:30000/1001").
- If only some ranges are found, they get exact timestamps, and the rest
  ("unknown" frames) are interpolated in the same way as -T.
  Timescale is chosen so that every detected rate has an integer frame
  duration, unless -T is given.
- If nothing is found, the result is the same as without -x.

In any case, every timestamp stays within the rounding error of the
corresponding entry.

Without -t, -x is applied to the timecodes of the input movie itself, whose
precision is one unit of its timescale.

When the precision of the timecodes is unknown (values in exponent notation,
or timecodes adjusted by -A), the time deltas are grouped and averaged
instead, and each group is converted to a well-known rate when its average
is close enough to it.

About DTS Compression
---------------------

By default, mp4fpsmod produces rather straightforward DTS.
For example, when you specify -r 300:30000/1001 -r400 24000/1001,

- TimeScale is set to 120000, which is LCM of 30000 and 24000
- DTS is like 0, 4004, 8008,... for first 300 frames.
  For next 400 frames, DTS delta is 5005.
- CTS is like DTS, except that it is arranged in the composition
  order, instead of decoding/frame order.

In the mp4 container, stts box(which holds DTS delta) will look like this::

    <TimeToSampleEntry SampleDelta="4004" SampleCount="300"/>
    <TimeToSampleEntry SampleDelta="5005" SampleCount="400"/>

Timecodes of this movie will be something like this, if B-frame is used::

    ------------ --------
    DTS          CTS
    ------------ --------
    0            0(I)
    4004         12012(P)
    8008         4004(B)
    12012        8008(B)
    16016        24024(P)
    20020        16016(B)
    ------------ --------

However, this doesn't satisfy DTS <= CTS, for some frames.
Therefore, we have to shift(delay) CTS.  Finally, we get::

    ------------ -----
    DTS          CTS
    ------------ -----
    0            4004
    4004         16016
    8008         8008
    12012        12012
    16016        28028
    20020        20020
    ------------ -----

As you can see, CTS of first frame is non-zero value, therefore has delay of
4004, in timescale unit.
This delay value is, by default, saved into edts/elst box.
If your player handles edts/elst properly, this is fine.
However, there's many players in the wild, which lacks edts support.
If you are using them, you might find video/audio out of sync.

DTS compression comes for this reason.
If you enable DTS compression with "-c" option, mp4fpsmod produces smaller 
DTS at beginning, and minimizes the CTS delay without the help of
edts/elst box.
With DTS compression, DTS and CTS will be something like this::

    ----------- -----
    DTS          CTS
    ----------- -----
    0           0
    2002        12012
    4004        4004
    8008        8008
    12012       24024
    16016       16016
    ----------- -----

About audio delay
-----------------

You can specify audio delay with -d option.
Delay is in milliseconds, and both positive and negative values are valid.

When you don't enable DTS compression with -c, delay is just achieved with
edts/elst setting. If positive, video track's edts is set. Otherwise,
each audio track's edts is set.

When you enable DTS compression, DTS/CTS are directly shifted to reflect
the delay.
When delay is positive, smaller DTS/CTS are assigned for the beginning of
movie, so that video plays faster and audio is delayed,
until it reaches the specified delay time.
Negative delay is achieved mostly like the positive case, except that
bigger DTS/CTS are used, and video plays slower.

About static audio time delta
-----------------------------

With a codec of fixed frame length such as AAC (1024 samples per frame),
time delta of the audio track should be constant.
However, some files (typically from recorders) have audio timestamps whose
time delta is not constant, because of jitter on recording and so on.

-A option fixes such files. For example, for AAC::

    mp4fpsmod -A 1024 -o bar.mp4 foo.mp4

The argument is the time delta to be used, in the timescale of the audio
track (which is usually the sampling rate, therefore 1024 for AAC).

What -A does is:

- Time delta of every sample of the (first) audio track is set to the given
  value. Therefore, audio timestamps no longer jitter, and duration of the
  audio track can change a bit.
- Video timestamps are stretched/shrunk to keep video in sync with audio.
  Each video timestamp is mapped from the original audio timeline onto the
  fixed one, by linear interpolation between timestamps of audio samples.
  Video timestamps after the end of the audio track are just shifted.
- The mapped video timestamps are smoothed (moving average of frame
  durations), so that jitter of audio timestamps doesn't turn into jitter of
  video frame durations. When the smoothed timestamp is too far (more than
  0.1 second) from the mapped one, as on a discontinuity of the timestamps,
  it jumps to the mapped one instead.

Video timescale is kept as original, unless -T is given.
-x can be used together, to convert the resulting video timestamps to a
well-known frame rate (by averaging, see About timecode optimization).

-A requires an audio track, and can't be used with -t or -r.
