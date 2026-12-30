// libmpeg TS/PS demuxer regression test
// g++ -std=c++11 -Ilibmpeg/include -DMPEG_PACKET_TEST_MAIN libmpeg/test/mpeg-packet-test.cpp libmpeg.a

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <initializer_list>
#include <map>
#include <string>
#include <vector>

extern "C" {
#include "../source/mpeg-pes-internal.h"
#include "../source/mpeg-ts-internal.h"
#include "mpeg-ps.h"
#include "mpeg-ts.h"

int mpeg_h264_find_nalu(const uint8_t* p, size_t bytes, size_t* leading);
}

// check in release build too
#define REQUIRE(expr) ((expr) ? (void)0 : mpeg_packet_test_fail(#expr, __LINE__))

static void mpeg_packet_test_fail(const char* expr, int line)
{
    fprintf(stderr, "%s:%d: %s\n", __FILE__, line, expr);
    abort();
}

struct frame_t
{
    int codecid;
    int flags;
    int64_t pts;
    int64_t dts;
    std::string data;
};
typedef std::vector<frame_t> frames_t;

static std::string bytes(std::initializer_list<int> list)
{
    std::string s;
    for (std::initializer_list<int>::const_iterator i = list.begin(); i != list.end(); ++i)
        s.push_back((char)*i);
    return s;
}

/// payload without start code
static std::string fill(size_t n, int seed)
{
    std::string s;
    for (size_t i = 0; i < n; i++)
        s.push_back((char)(0x40 | ((i * 7 + seed) & 0x3F)));
    return s;
}

static std::string nalu(std::initializer_list<int> header, size_t n, int seed)
{
    return bytes({ 0x00, 0x00, 0x00, 0x01 }) + bytes(header) + fill(n, seed);
}

/// 0-key frame
static std::string h26x_frame(int codecid, int i, size_t n)
{
    switch (codecid)
    {
    case PSI_STREAM_H264:
        return 0 == i ? nalu({ 0x67, 0x64 }, 8, i) + nalu({ 0x68, 0xEE }, 4, i) + nalu({ 0x65, 0x88 }, n, i) : nalu({ 0x41, 0x9A }, n, i);
    case PSI_STREAM_H265:
        return 0 == i ? nalu({ 0x40, 0x01 }, 8, i) + nalu({ 0x42, 0x01 }, 8, i) + nalu({ 0x44, 0x01 }, 4, i) + nalu({ 0x26, 0x01, 0x80 }, n, i) : nalu({ 0x02, 0x01, 0x80 }, n, i);
    default:
        return 0 == i ? nalu({ 0x00, 0x79 }, 8, i) + nalu({ 0x00, 0x81 }, 4, i) + nalu({ 0x00, 0x39, 0x80 }, n, i) : nalu({ 0x00, 0x01, 0x80 }, n, i);
    }
}

static std::string mpeg12_sequence(int codecid)
{
    std::string s = bytes({ 0x00, 0x00, 0x01, 0xB3, 0x16, 0x01, 0x20, 0x13, 0xFF, 0xFF, 0xE0, 0x18 });
    if (PSI_STREAM_MPEG2 == codecid)
        s += bytes({ 0x00, 0x00, 0x01, 0xB5, 0x14, 0x8A, 0x00, 0x01, 0x00, 0x00 });
    return s + bytes({ 0x00, 0x00, 0x01, 0xB2, 0x4D, 0x50 }); // user data
}

static std::string mpeg12_gop()
{
    return bytes({ 0x00, 0x00, 0x01, 0xB8, 0x00, 0x08, 0x00, 0x40 });
}

/// @param[in] type 1-I, 2-P, 3-B
static std::string mpeg12_picture(int codecid, int reference, int type, int slice, size_t n)
{
    std::string s = bytes({ 0x00, 0x00, 0x01, 0x00, reference >> 2, ((reference & 0x03) << 6) | (type << 3), 0xFF, 0xF8 });
    if (PSI_STREAM_MPEG2 == codecid)
        s += bytes({ 0x00, 0x00, 0x01, 0xB5, 0x8F, 0xFF, 0xF3, 0x80, 0x00 });
    for (int i = slice; i < slice + 9; i++)
        s += bytes({ 0x00, 0x00, 0x01, i, 0x81 }) + fill(n, i);
    // not a start code
    return s + bytes({ 0x00, 0x05, 0x01, 0x00, 0x00, 0x08, 0x05, 0x00, 0x01, 0xB8, 0x05, 0x00, 0x00, 0x03, 0x00, 0x05 });
}

static std::string mpeg12_frame(int codecid, int i, size_t n)
{
    return 0 == i ? mpeg12_sequence(codecid) + mpeg12_gop() + mpeg12_picture(codecid, i, 1, 1, n) : mpeg12_picture(codecid, i, 2 + i % 2, 1, n);
}

static std::string video_frame(int codecid, int i, size_t n)
{
    if (PSI_STREAM_MPEG1 == codecid || PSI_STREAM_MPEG2 == codecid)
        return mpeg12_frame(codecid, i, n);
    if (PSI_STREAM_MPEG4 == codecid)
        return (0 == i ? bytes({ 0x00, 0x00, 0x01, 0xB0, 0x01, 0x00, 0x00, 0x01, 0xB5, 0x09, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x20, 0x08 }) : std::string())
            + bytes({ 0x00, 0x00, 0x01, 0xB3, 0x00, 0x10, 0x07, 0x00, 0x00, 0x01, 0xB6, 0x10 }) + fill(n, i);
    return h26x_frame(codecid, i, n);
}

enum
{
    PES_ESCR = 0x20,
    PES_ES_RATE = 0x10,
};

struct pes_option_t
{
    pes_option_t() : length(-1), flags(0), lost(0), uncounted(0) {}

    int length; // -1: actual PES_packet_length
    int flags; // more PES header flags
    int lost; // flags without the field
    size_t uncounted; // optional field bytes not in the PES_header_data_length
};

static std::string timestamp(int prefix, int64_t v)
{
    return bytes({ (prefix << 4) | (int)((v >> 29) & 0x0E) | 0x01, (int)(v >> 22), (int)(v >> 14) | 0x01, (int)(v >> 7), (int)(v << 1) | 0x01 });
}

/// PES packet, pts < 0 if don't have PTS/DTS
static std::string pes_make(int sid, const std::string& payload, int64_t pts, int64_t dts, const pes_option_t& option = pes_option_t())
{
    int flags = option.flags | (pts < 0 ? 0 : (pts == dts ? 0x80 : 0xC0));
    std::string optional;
    if (0x80 & flags)
        optional += timestamp(flags >> 6, pts);
    if ((0x40 & flags) && !(0x40 & option.lost))
        optional += timestamp(1, dts);
    if ((PES_ESCR & flags) && !(PES_ESCR & option.lost))
        optional += bytes({ 0xC4, 0x01, 0x04, 0x01, 0x04, 0x01 });
    if ((PES_ES_RATE & flags) && !(PES_ES_RATE & option.lost))
        optional += bytes({ 0x80, 0x27, 0x11 });

    size_t length = 3 + optional.size() + payload.size();
    if (option.length >= 0)
        length = option.length;
    else if (length > 0xFFFF)
        length = 0;
    return bytes({ 0x00, 0x00, 0x01, sid, (int)(length >> 8), (int)length, 0x80, flags, (int)(optional.size() - option.uncounted) }) + optional + payload;
}

static std::string crc32(const std::string& s)
{
    uint32_t crc = mpeg_crc32(0xFFFFFFFF, (const uint8_t*)s.data(), (uint32_t)s.size());
    return bytes({ (int)(crc & 0xFF), (int)((crc >> 8) & 0xFF), (int)((crc >> 16) & 0xFF), (int)(crc >> 24) });
}

enum { PID_PMT = 0x1000, PID_AV = 0x100 };

class ts_writer
{
public:
    explicit ts_writer(int codecid, int version = 0) { psi(codecid, version); }

    void psi(int codecid, int version)
    {
        std::string pat = bytes({ 0x00, 0xB0, 0x0D, 0x00, 0x01, 0xC1, 0x00, 0x00, 0x00, 0x01, 0xF0, 0x00 });
        std::string pmt = bytes({ 0x02, 0xB0, 0x12, 0x00, 0x01, 0xC1 | (version << 1), 0x00, 0x00, 0xE1, 0x00, 0xF0, 0x00, codecid, 0xE1, 0x00, 0xF0, 0x00 });
        section(0, pat + crc32(pat));
        section(PID_PMT, pmt + crc32(pmt));
    }

    /// @param[in] split split the first bytes(PES header) into some packets with the step
    void pes(const std::string& pes, size_t split = 0, size_t step = 0)
    {
        for (size_t i = 0; i < pes.size();)
        {
            size_t n = 0 == i ? 176 /*PCR*/ : 184;
            if (step > 0 && i + step <= split)
                n = step;
            n = n < pes.size() - i ? n : pes.size() - i;
            packet(PID_AV, 0 == i, pes.substr(i, n), 0 == i);
            i += n;
        }
    }

    void packet(int pid, int start, const std::string& payload, int pcr)
    {
        std::string adaptation;
        if (pcr)
            adaptation = bytes({ 0x10, 0x00, 0x00, 0x12, 0x34, 0x7E, 0x00 });
        if (pcr || payload.size() < 184)
        {
            if (adaptation.empty() && payload.size() < 183)
                adaptation.push_back(0);
            adaptation.resize(183 - payload.size(), (char)0xFF);
            adaptation.insert(adaptation.begin(), (char)adaptation.size());
        }

        packets.push_back(bytes({ 0x47, (start ? 0x40 : 0) | (pid >> 8), pid & 0xFF, (adaptation.empty() ? 0x10 : 0x30) | (cc[pid]++ & 0x0F) }) + adaptation + payload);
        REQUIRE(188 == packets.back().size());
    }

    std::vector<std::string> packets;

private:
    void section(int pid, const std::string& table)
    {
        std::string payload = std::string(1, '\0') + table;
        payload.resize(184, (char)0xFF);
        packet(pid, 1, payload, 0);
    }

    std::map<int, int> cc;
};

struct receiver_t
{
    receiver_t() : error(0) {}

    frames_t frames;
    size_t error; // the handler fails on the frame
};

static int on_ts(void* param, int /*program*/, int /*stream*/, int codecid, int flags, int64_t pts, int64_t dts, const void* data, size_t bytes)
{
    receiver_t* receiver = (receiver_t*)param;
    REQUIRE(bytes > 0);
    frame_t frame = { codecid, flags, pts, dts, std::string((const char*)data, bytes) };
    receiver->frames.push_back(frame);
    return receiver->error == receiver->frames.size() ? -7 : 0;
}

static int on_ps(void* param, int stream, int codecid, int flags, int64_t pts, int64_t dts, const void* data, size_t bytes)
{
    return on_ts(param, 0, stream, codecid, flags, pts, dts, data, bytes);
}

static frames_t ts_demux(const std::vector<std::string>& packets, size_t error = 0, bool flush = true)
{
    receiver_t receiver;
    receiver.error = error;
    struct ts_demuxer_t* ts = ts_demuxer_create(on_ts, &receiver);
    for (size_t i = 0; i < packets.size(); i++)
    {
        uint8_t* p = (uint8_t*)malloc(packets[i].size()); // for address sanitizer
        memcpy(p, packets[i].data(), packets[i].size());
        REQUIRE(0 == ts_demuxer_input(ts, p, packets[i].size()) || error);
        free(p);
    }
    for (int i = 0; flush && i < 2; i++)
        ts_demuxer_flush(ts);
    ts_demuxer_destroy(ts);
    return receiver.frames;
}

/// @param[in] first the first chunk size, 0-chunk
static frames_t ps_demux(const std::string& ps, size_t chunk, size_t first = 0)
{
    receiver_t receiver;
    std::string remain;
    struct ps_demuxer_t* demuxer = ps_demuxer_create(on_ps, &receiver);
    for (size_t i = 0, n = first ? first : chunk; i < ps.size(); i += n, n = chunk)
    {
        remain += ps.substr(i, n);
        for (int r = 1; r > 0 && !remain.empty();)
        {
            uint8_t* p = (uint8_t*)malloc(remain.size());
            memcpy(p, remain.data(), remain.size());
            r = (int)ps_demuxer_input(demuxer, p, remain.size());
            free(p);
            REQUIRE(r >= 0 && r <= (int)remain.size());
            remain.erase(0, r);
        }
    }
    ps_demuxer_destroy(demuxer);
    return receiver.frames;
}

static std::string ps_pack()
{
    return bytes({ 0x00, 0x00, 0x01, 0xBA, 0x44, 0x00, 0x04, 0x00, 0x04, 0x01, 0x01, 0x89, 0xC3, 0xF8 });
}

static std::string ps_psm(int codecid, int sid, int version)
{
    std::string psm = bytes({ 0x00, 0x00, 0x01, 0xBC, 0x00, 0x0E, 0xE0 | version, 0xFF, 0x00, 0x00, 0x00, 0x04, codecid, sid, 0x00, 0x00 });
    return psm + crc32(psm);
}

static int64_t pts_of(size_t i) { return 90000 + (int64_t)i * 3600 + 7200; }
static int64_t dts_of(size_t i) { return 90000 + (int64_t)i * 3600; }

static void require_frame(const frame_t& frame, int codecid, int64_t pts, int64_t dts, const std::string& data)
{
    REQUIRE(codecid == frame.codecid);
    REQUIRE(pts == frame.pts);
    REQUIRE(dts == frame.dts);
    REQUIRE(data == frame.data);
    REQUIRE(0 == (MPEG_FLAG_PACKET_CORRUPT & frame.flags));
}

static void find_nalu_test()
{
    // all combinations of 00/01/02 bytes
    for (size_t n = 0, total = 1; n <= 9; n++, total *= 3)
    {
        for (size_t v = 0; v < total; v++)
        {
            std::string s;
            for (size_t i = 0, x = v; i < n; i++, x /= 3)
                s.push_back((char)(x % 3));

            int expect = -1;
            size_t zeros = 0;
            for (size_t i = 0; i + 2 < n && expect < 0; i++)
            {
                if (1 == s[i] && zeros >= 2)
                    expect = (int)i + 1;
                else
                    zeros = 0 == s[i] ? zeros + 1 : 0;
            }

            size_t leading = 0;
            std::vector<uint8_t> data(s.begin(), s.end());
            REQUIRE(expect == mpeg_h264_find_nalu(data.data(), n, &leading));
            REQUIRE(expect < 0 || leading == (zeros > 2 ? 4U : 3U));
        }
    }
}

static void pes_header_test()
{
    struct { int flags, lost; size_t uncounted; int dts; } const cases[] = {
        { 0, 0, 0, 1 },
        { PES_ESCR | PES_ES_RATE, 0, 0, 1 },
        { PES_ESCR, PES_ESCR, 0, 1 }, // the field doesn't exist
        { PES_ES_RATE, PES_ES_RATE, 0, 1 },
        { PES_ESCR | PES_ES_RATE, PES_ESCR | PES_ES_RATE, 0, 1 },
        { 0, 0x40, 0, 0 }, // DTS doesn't exist, use PTS
        { PES_ESCR | PES_ES_RATE, 0x40 | PES_ESCR | PES_ES_RATE, 0, 0 },
        { PES_ESCR, 0, 6, 1 }, // the field isn't in the PES_header_data_length
        { PES_ES_RATE, 0, 3, 1 },
        { 0, 0, 5, 1 }, // DTS
        { 0, 0, 10, 1 }, // PTS + DTS
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        pes_option_t option;
        option.flags = cases[i].flags;
        option.lost = cases[i].lost;
        option.uncounted = cases[i].uncounted;

        std::string ps;
        std::vector<std::string> expects;
        std::vector<std::string> pes;
        for (int j = 0; j < 3; j++)
        {
            std::string data = fill(500, j);
            pes.push_back(pes_make(PES_SID_AUDIO, data, pts_of(j), dts_of(j), option));
            // the uncounted bytes are a part of the payload
            expects.push_back(pes.back().substr(pes.back().size() - data.size() - option.uncounted));
            ps += ps_pack() + pes.back();
        }

        const size_t header = pes[0].size() - expects[0].size();
        for (size_t step = 0; step <= header; step++)
        {
            ts_writer ts(PSI_STREAM_AAC);
            for (size_t j = 0; j < pes.size(); j++)
                ts.pes(pes[j], option.uncounted > 0 ? header - 1 : header, step); // the uncounted fields and the last header byte are in the same packet

            frames_t frames = ts_demux(ts.packets);
            REQUIRE(expects.size() == frames.size());
            for (size_t j = 0; j < frames.size(); j++)
                require_frame(frames[j], PSI_STREAM_AAC, pts_of(j), cases[i].dts ? dts_of(j) : pts_of(j), expects[j]);
        }

        frames_t frames = ps_demux(ps_pack() + ps_psm(PSI_STREAM_AAC, PES_SID_AUDIO, 1) + ps, ps.size() * 2);
        REQUIRE(expects.size() == frames.size());
        for (size_t j = 0; j < frames.size(); j++)
            require_frame(frames[j], PSI_STREAM_AAC, pts_of(j), cases[i].dts ? dts_of(j) : pts_of(j), expects[j]);
    }

    // the data after the header isn't a timestamp
    static const int payload[] = { 0x00, 0x01, 0x10, 0x20, 0x21, 0x31, 0x41 };
    for (size_t i = 0; i < sizeof(payload) / sizeof(payload[0]); i++)
    {
        const std::string data = bytes({ payload[i] }) + fill(20, 0);
        std::string pes = bytes({ 0x00, 0x00, 0x01, PES_SID_AUDIO, 0x00, 0x00, 0x80, 0xC0, 0x05 }) + timestamp(3, pts_of(0)) + data;
        ts_writer dts(PSI_STREAM_AAC);
        dts.pes(pes);
        dts.pes(pes);
        frames_t frames = ts_demux(dts.packets);
        REQUIRE(1 == frames.size());
        require_frame(frames[0], PSI_STREAM_AAC, pts_of(0), pts_of(0), data);

        if (0x21 == payload[i] || 0x31 == payload[i])
            continue;
        for (int length = 0; length < 5; length++) // PES_header_data_length
        {
            pes = bytes({ 0x00, 0x00, 0x01, PES_SID_AUDIO, 0x00, 0x00, 0x80, 0x80, length }) + data;
            ts_writer pts(PSI_STREAM_AAC);
            pts.pes(pes_make(PES_SID_AUDIO, data, pts_of(1), pts_of(1)));
            pts.pes(pes);
            pts.pes(pes);
            frames = ts_demux(pts.packets);
            REQUIRE(2 == frames.size());
            require_frame(frames[1], PSI_STREAM_AAC, pts_of(1), pts_of(1), data.substr(length));
        }
    }

    // less than a timestamp
    ts_writer tail(PSI_STREAM_AAC);
    tail.pes(bytes({ 0x00, 0x00, 0x01, PES_SID_AUDIO, 0x00, 0x0B, 0x80, 0xC0, 0x05 }) + timestamp(3, pts_of(0)) + bytes({ 0x11, 0x22, 0x33 }));
    frames_t frames = ts_demux(tail.packets);
    REQUIRE(1 == frames.size());
    require_frame(frames[0], PSI_STREAM_AAC, pts_of(0), pts_of(0), bytes({ 0x11, 0x22, 0x33 }));

    // any prefix is valid if the timestamp is in the header
    std::string pes = pes_make(PES_SID_AUDIO, fill(20, 0), pts_of(0), dts_of(0));
    pes[9] &= 0x0F;
    pes[14] &= 0x0F;
    ts_writer prefix(PSI_STREAM_AAC);
    prefix.pes(pes);
    frames = ts_demux(prefix.packets);
    REQUIRE(1 == frames.size());
    require_frame(frames[0], PSI_STREAM_AAC, pts_of(0), dts_of(0), fill(20, 0));

    // without timestamp: use the previous one, and split by the PES header
    for (size_t step = 0; step <= 9; step += 9)
    {
        ts_writer ts(PSI_STREAM_AAC);
        pes_option_t option;
        option.length = 0;
        for (int i = 0; i < 4; i++)
            ts.pes(pes_make(PES_SID_AUDIO, fill(300, i), 0 == i ? pts_of(0) : -1, dts_of(0), option), 9, step);
        frames = ts_demux(ts.packets);
        REQUIRE(3 == frames.size());
        for (int i = 0; i < 3; i++)
            require_frame(frames[i], PSI_STREAM_AAC, pts_of(0), dts_of(0), fill(300, i));
    }
}

static void mpeg1_pes_header_test()
{
    const int64_t pts = INT64_C(0x123456789), dts = INT64_C(0x102345678);
    struct { std::string header; int64_t pts, dts; } const cases[] = {
        { bytes({ 0x0F }), PTS_NO_VALUE, PTS_NO_VALUE },
        { bytes({ 0xFF, 0xFF, 0x0F }), PTS_NO_VALUE, PTS_NO_VALUE },
        { bytes({ 0x60, 0x20, 0x0F }), PTS_NO_VALUE, PTS_NO_VALUE }, // STD buffer size
        { bytes({ 0xFF }) + timestamp(2, pts), pts, pts },
        { bytes({ 0x60, 0x20 }) + timestamp(3, pts) + timestamp(1, dts), pts, dts },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        std::string header = bytes({ 0x00, (int)cases[i].header.size() + 17 }) + cases[i].header;
        for (size_t n = 0; n <= header.size(); n++)
        {
            struct pes_t pes;
            struct mpeg_bits_t reader;
            memset(&pes, 0, sizeof(pes));
            pes.pts = pes.dts = PTS_NO_VALUE;
            std::vector<uint8_t> data(header.begin(), header.begin() + n);
            mpeg_bits_init(&reader, data.data(), n);
            REQUIRE((n < header.size() ? MPEG_ERROR_NEED_MORE_DATA : MPEG_ERROR_OK) == pes_read_mpeg1_header(&pes, &reader));
            REQUIRE(n < header.size() || (17 == pes.len && cases[i].pts == pes.pts && cases[i].dts == pes.dts));
        }
    }

    struct pes_t pes;
    struct mpeg_bits_t reader;
    std::string header = bytes({ 0x00, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 });
    memset(&pes, 0, sizeof(pes));
    mpeg_bits_init(&reader, header.data(), header.size());
    REQUIRE(MPEG_ERROR_INVALID_DATA == pes_read_mpeg1_header(&pes, &reader));
}

static ts_writer ts_make(int codecid, size_t count, size_t bytes, size_t step = 0)
{
    ts_writer ts(codecid);
    for (size_t i = 0; i < count; i++)
        ts.pes(pes_make(PES_SID_VIDEO, video_frame(codecid, (int)i, bytes), pts_of(i), dts_of(i)), 19, step);
    return ts;
}

static const int s_video[] = { PSI_STREAM_H264, PSI_STREAM_H265, PSI_STREAM_H266, PSI_STREAM_MPEG1, PSI_STREAM_MPEG2 };

static void ts_packet_test()
{
    for (size_t k = 0; k < sizeof(s_video) / sizeof(s_video[0]); k++)
    {
        const int codecid = s_video[k];
        const size_t count = 20;
        const size_t bytes = codecid < PSI_STREAM_H264 ? 100 : 900;
        const ts_writer ts = ts_make(codecid, count, bytes);

        // PES header crossing TS packets, only a PES header, duplicate packets(new PCR), transport_error_indicator
        for (size_t mode = 0; mode < 32; mode++)
        {
            std::vector<std::string> packets;
            const size_t step = mode < 20 ? mode : 0;
            const std::vector<std::string> source = ts_make(codecid, count, bytes, step).packets;
            for (size_t i = 0; i < source.size(); i++)
            {
                packets.push_back(source[i]);
                if (mode & 1)
                {
                    packets.push_back(source[i]);
                    if ((0x20 & source[i][3]) && (uint8_t)source[i][4] >= 7 && (0x10 & source[i][5]))
                        packets.back()[10] ^= 0x40;
                }
                if (20 == mode)
                    packets.back()[1] |= (char)0x80;
            }

            frames_t frames = ts_demux(packets);
            REQUIRE(count == frames.size());
            for (size_t i = 0; i < count; i++)
            {
                require_frame(frames[i], codecid, pts_of(i), dts_of(i), video_frame(codecid, (int)i, bytes));
                REQUIRE((0 == i) == (0 != (MPEG_FLAG_IDR_FRAME & frames[i].flags)));
            }
        }

        // the frame with lost packets must be reported, and the others are not affected
        std::vector<size_t> starts;
        for (size_t i = 2; i < ts.packets.size(); i++)
        {
            if (0x40 & ts.packets[i][1])
                starts.push_back(i);
        }
        for (size_t n = 1; n < 4; n++)
        {
            std::vector<std::string> packets = ts.packets;
            packets.erase(packets.begin() + starts[5] + 1, packets.begin() + starts[5] + 1 + n);
            frames_t frames = ts_demux(packets);
            REQUIRE(count == frames.size());
            for (size_t i = 0; i < count; i++)
            {
                if (5 == i)
                    REQUIRE(MPEG_FLAG_PACKET_CORRUPT & frames[i].flags);
                else
                    require_frame(frames[i], codecid, pts_of(i), dts_of(i), video_frame(codecid, (int)i, bytes));
            }
        }

        // lost a frame: only the next frame has the LOST flag(and the first frame)
        for (size_t k = 1; k < 3; k++) // k == 2: the first packet has an incomplete start code
        {
            ts_writer small(codecid);
            for (size_t i = 0; i < count; i++)
                small.pes(pes_make(PES_SID_VIDEO, video_frame(codecid, (int)i, 1), pts_of(i), dts_of(i)), 19 + 2, 2 == k ? 19 + 2 : 0);
            REQUIRE(2 + count * k == small.packets.size());
            small.packets.erase(small.packets.begin() + 2 + 5 * k, small.packets.begin() + 2 + 6 * k);
            frames_t others = ts_demux(small.packets);
            REQUIRE(count - 1 == others.size());
            for (size_t i = 0; i < others.size(); i++)
            {
                const size_t n = i < 5 ? i : i + 1;
                require_frame(others[i], codecid, pts_of(n), dts_of(n), video_frame(codecid, (int)n, 1));
                REQUIRE((0 == i || 5 == i) == (0 != (MPEG_FLAG_PACKET_LOST & others[i].flags)));
            }
        }

        // lost the rest of the PES header
        std::vector<std::string> packets = ts_make(codecid, count, bytes, 12).packets;
        for (size_t i = 2, n = 0; i < packets.size(); i++)
        {
            if ((0x40 & packets[i][1]) && 5 == n++)
                packets.erase(packets.begin() + i + 1);
        }
        frames_t frames = ts_demux(packets);
        REQUIRE(count - 1 == frames.size());
        for (size_t i = 0; i < frames.size(); i++)
        {
            const size_t n = i < 5 ? i : i + 1;
            require_frame(frames[i], codecid, pts_of(n), dts_of(n), video_frame(codecid, (int)n, bytes));
        }
    }
}

static void h26x_split_test()
{
    // any chunk size: the start code and nalu header crossing chunks
    static const int codecs[] = { PSI_STREAM_H264, PSI_STREAM_H265, PSI_STREAM_H266 };
    const std::string aud[] = { bytes({ 0x00, 0x00, 0x00, 0x01, 0x09, 0xF0 }), bytes({ 0x00, 0x00, 0x00, 0x01, 0x46, 0x01, 0x50 }), bytes({ 0x00, 0x00, 0x00, 0x01, 0x00, 0xA1, 0x18 }) };
    for (size_t c = 0; c < 3; c++)
    {
        for (int k = 0; k < 2; k++)
        {
            std::string ps = ps_pack() + ps_psm(codecs[c], PES_SID_VIDEO, 1);
            for (int i = 0; i < 6; i++)
                ps += ps_pack() + pes_make(PES_SID_VIDEO, (k ? aud[c] : std::string()) + h26x_frame(codecs[c], i, 50), pts_of(i), dts_of(i));

            for (size_t chunk = 1; chunk < 200; chunk++)
            {
                frames_t frames = ps_demux(ps, chunk);
                REQUIRE(5 == frames.size());
                for (int i = 0; i < 5; i++)
                {
                    // the first zero of the start code maybe belongs to the previous frame, H.266 AUD isn't removed
                    std::string expect = (k && PSI_STREAM_H266 == codecs[c] ? aud[c] : std::string()) + h26x_frame(codecs[c], i, 50);
                    REQUIRE(frames[i].data.size() + 1 >= expect.size() && frames[i].data.size() <= expect.size() + 1);
                    frames[i].data = frames[i].data.substr(frames[i].data.find('\x01'), expect.size() - 3);
                    require_frame(frames[i], codecs[c], pts_of(i), dts_of(i), expect.substr(3));
                    REQUIRE((0 == i) == (0 != (MPEG_FLAG_IDR_FRAME & frames[i].flags)));
                }
            }
        }
    }
}

static void h26x_truncated_frame_test()
{
    // only a part of the frame, maybe without any complete nalu
    static const int codecs[] = { PSI_STREAM_H264, PSI_STREAM_H265, PSI_STREAM_H266 };
    const std::string aud[] = { bytes({ 0x00, 0x00, 0x00, 0x01, 0x09, 0xF0 }), bytes({ 0x00, 0x00, 0x00, 0x01, 0x46, 0x01, 0x50 }), bytes({ 0x00, 0x00, 0x00, 0x01, 0x00, 0xA1, 0x18 }) };
    for (size_t c = 0; c < 3; c++)
    {
        for (size_t n = 1; n < 40; n++)
        {
            std::string ps = ps_pack() + ps_psm(codecs[c], PES_SID_VIDEO, 1);
            for (int i = 0; i < 6; i++)
                ps += ps_pack() + pes_make(PES_SID_VIDEO, (aud[c] + h26x_frame(codecs[c], i, 50)).substr(0, 2 == i ? n : std::string::npos), pts_of(i), dts_of(i));

            for (size_t chunk = 1; chunk < 200; chunk += 7)
            {
                frames_t frames = ps_demux(ps, chunk);
                REQUIRE(4 == frames.size() || 5 == frames.size());
                for (size_t i = 0; i < frames.size(); i++)
                {
                    const int k = i < 2 ? (int)i : (int)(i + 5 - frames.size());
                    if (i > 1 && 2 == k)
                        continue; // truncated
                    const std::string expect = h26x_frame(codecs[c], k, 50).substr(3);
                    REQUIRE(std::string::npos != frames[i].data.find(expect.substr(0, 40)));
                    REQUIRE(codecs[c] == frames[i].codecid && dts_of(k) == frames[i].dts);
                }
            }
        }
    }
}

static void h26x_flags_test()
{
    // lost packets inside the frame. LOST only: before this PES, not in the pending frame
    static const int flags[] = { 0, MPEG_FLAG_PACKET_LOST, MPEG_FLAG_PACKET_CORRUPT, MPEG_FLAG_PACKET_LOST | MPEG_FLAG_PACKET_CORRUPT };
    for (size_t c = 0; c < 3; c++)
    {
        for (size_t i = 0; i < 4; i++)
        {
            size_t consume;
            receiver_t receiver;
            struct pes_t pes;
            memset(&pes, 0, sizeof(pes));
            pes.codecid = (uint8_t)s_video[c];
            const std::string data = h26x_frame(s_video[c], 0, 100);
            for (int j = 0; j < 3; j++)
            {
                pes.pts = pes.dts = pts_of(j);
                pes.flags = 0;
                REQUIRE(0 == pes_packet(&pes.pkt, &pes, data.data(), data.size() - 50, &consume, 1, on_ts, &receiver));
                pes.flags = 1 == j ? flags[i] : 0;
                REQUIRE(0 == pes_packet(&pes.pkt, &pes, data.data() + data.size() - 50, 50, &consume, 0, on_ts, &receiver));
            }
            REQUIRE(2 == receiver.frames.size());
            REQUIRE(MPEG_FLAG_IDR_FRAME == receiver.frames[0].flags);
            REQUIRE((MPEG_FLAG_IDR_FRAME | (MPEG_FLAG_PACKET_CORRUPT & flags[i] ? flags[i] : 0)) == receiver.frames[1].flags);
            free(pes.pkt.data);
        }
    }
}

static void h26x_parameter_sets_test()
{
    // SPS/PPS in a PES with another timestamp
    ts_writer ts(PSI_STREAM_H264);
    const std::string idr = h26x_frame(PSI_STREAM_H264, 0, 300);
    const size_t n = idr.find("\x65") - 4;
    for (int i = 0; i < 4; i++)
    {
        ts.pes(pes_make(PES_SID_VIDEO, idr.substr(0, n), pts_of(2 * i), dts_of(2 * i)));
        ts.pes(pes_make(PES_SID_VIDEO, idr.substr(n), pts_of(2 * i + 1), dts_of(2 * i + 1)));
    }
    frames_t frames = ts_demux(ts.packets);
    REQUIRE(4 == frames.size());
    for (int i = 0; i < 4; i++)
        require_frame(frames[i], PSI_STREAM_H264, pts_of(2 * i + 1), dts_of(2 * i + 1), idr);
}

static void ts_continuity_test()
{
    // 15 lost packets, or a new segment: the same continuity_counter with another payload
    ts_writer ts(PSI_STREAM_AAC);
    const std::string data = fill(184 * 40, 0);
    ts.pes(pes_make(PES_SID_AUDIO, data, pts_of(0), dts_of(0)));
    ts.pes(pes_make(PES_SID_AUDIO, data, pts_of(1), dts_of(1)));
    std::vector<std::string> packets = ts.packets;
    packets[20][4 + 31] ^= 0x01;
    packets.erase(packets.begin() + 5, packets.begin() + 20);
    frames_t frames = ts_demux(packets);
    REQUIRE(2 == frames.size());
    REQUIRE((MPEG_FLAG_PACKET_CORRUPT & frames[0].flags) && data.size() - 184 * 15 == frames[0].data.size());
    require_frame(frames[1], PSI_STREAM_AAC, pts_of(1), dts_of(1), data);

    // lost packets, the same payload with another continuity_counter
    packets = ts.packets;
    for (size_t i = 3; i < packets.size() / 2; i++)
        memset(&packets[i][4], 0x55, 184);
    packets.erase(packets.begin() + 5);
    frames = ts_demux(packets);
    REQUIRE(2 == frames.size() && (MPEG_FLAG_PACKET_CORRUPT & frames[0].flags));

    // the first packet has only a part of the PES header or the whole header(19 bytes), the next packet is lost
    for (size_t first = 1; first < 30; first++)
    {
        ts_writer header(PSI_STREAM_AAC);
        for (size_t i = 0; i < 3; i++)
            header.pes(pes_make(PES_SID_AUDIO, fill(184 * 3, (int)i), pts_of(i), dts_of(i)), first, first);
        packets = header.packets;
        size_t n = 0;
        for (size_t k = 0; n < packets.size(); n++)
        {
            if ((packets[n][1] & 0x40) && 0x01 == (packets[n][1] & 0x1F) && 2 == ++k)
                break; // the second PES packet
        }
        REQUIRE(n < packets.size());
        packets.erase(packets.begin() + n + 1);
        frames = ts_demux(packets);
        REQUIRE((first < 19 ? 2 : 3) == frames.size());
        require_frame(frames[0], PSI_STREAM_AAC, pts_of(0), dts_of(0), fill(184 * 3, 0));
        require_frame(frames.back(), PSI_STREAM_AAC, pts_of(2), dts_of(2), fill(184 * 3, 2));
        if (first >= 19)
            REQUIRE((MPEG_FLAG_PACKET_CORRUPT & frames[1].flags) && pts_of(1) == frames[1].pts && frames[1].data.size() < 184 * 3);
    }

    // the duplicate packet with a short payload
    for (size_t n = 1; n < 60; n++)
    {
        ts_writer tail(PSI_STREAM_AAC);
        for (size_t i = 0; i < 3; i++)
        {
            tail.pes(pes_make(PES_SID_AUDIO, fill(176 - 19 + n, (int)i), pts_of(i), dts_of(i)));
            tail.packets.push_back(tail.packets.back());
        }
        frames = ts_demux(tail.packets);
        REQUIRE(3 == frames.size());
        for (size_t i = 0; i < 3; i++)
            require_frame(frames[i], PSI_STREAM_AAC, pts_of(i), dts_of(i), fill(176 - 19 + n, (int)i));
    }
}

static void ts_flags_test()
{
    static const int codecs[] = { PSI_STREAM_H264, PSI_STREAM_H265, PSI_STREAM_H266, PSI_STREAM_MPEG1, PSI_STREAM_MPEG2, PSI_STREAM_MPEG4, PSI_STREAM_AAC };
    static const int lost = MPEG_FLAG_PACKET_LOST | MPEG_FLAG_PACKET_CORRUPT;
    for (size_t c = 0; c < sizeof(codecs) / sizeof(codecs[0]); c++)
    {
        // a packet inside the second frame is lost
        ts_writer ts(codecs[c]);
        const int sid = PSI_STREAM_AAC == codecs[c] ? PES_SID_AUDIO : PES_SID_VIDEO;
        for (int i = 0; i < 5; i++)
            ts.pes(pes_make(sid, video_frame(codecs[c], 0, 800), pts_of(i), dts_of(i)));
        const size_t n = (ts.packets.size() - 2) / 5;
        ts.packets.erase(ts.packets.begin() + 2 + n + 2);
        frames_t frames = ts_demux(ts.packets);
        REQUIRE(4 <= frames.size());
        REQUIRE(MPEG_FLAG_PACKET_LOST == (lost & frames[0].flags) && lost == (lost & frames[1].flags));
        REQUIRE(MPEG_FLAG_PACKET_LOST == (lost & frames[2].flags) && 0 == (lost & frames[3].flags));
    }

    // data_alignment_indicator
    ts_writer ts(PSI_STREAM_AAC);
    for (int i = 0; i < 4; i++)
    {
        std::string pes = pes_make(PES_SID_AUDIO, fill(300, i), pts_of(i), dts_of(i));
        pes[6] |= (i & 1) << 2;
        ts.pes(pes);
    }
    frames_t frames = ts_demux(ts.packets);
    REQUIRE(4 == frames.size());
    for (int i = 0; i < 4; i++)
        REQUIRE((i & 1 ? MPEG_FLAG_IDR_FRAME : 0) == (MPEG_FLAG_IDR_FRAME & frames[i].flags));
}

// the rest of an invalid/incomplete PES header isn't a part of the next one
static void ts_pes_header_reset_test()
{
    const std::string valid = pes_make(PES_SID_AUDIO, fill(100, 9), pts_of(9), dts_of(9)).substr(1);
    for (int k = 0; k < 2; k++)
    {
        ts_writer ts(PSI_STREAM_AAC);
        ts.pes(pes_make(PES_SID_AUDIO, fill(100, 0), pts_of(0), dts_of(0)));
        const size_t n = ts.packets.size();
        const size_t first = 0 == k ? 176 : 5; // invalid header or lost packet
        pes_option_t option;
        option.length = 0 == k ? 1 : -1;
        std::string pes = pes_make(PES_SID_AUDIO, fill(184 * 2, 1), pts_of(1), dts_of(1), option);
        pes.resize(first + 184 * k);
        ts.pes(pes + valid, 1 == k ? 5 : 0, 1 == k ? 5 : 0);
        if (1 == k)
            ts.packets.erase(ts.packets.begin() + n + 1);
        ts.pes(pes_make(PES_SID_AUDIO, fill(100, 2), pts_of(2), dts_of(2)));
        frames_t frames = ts_demux(ts.packets);
        REQUIRE(2 == frames.size());
        require_frame(frames[0], PSI_STREAM_AAC, pts_of(0), dts_of(0), fill(100, 0));
        require_frame(frames[1], PSI_STREAM_AAC, pts_of(2), dts_of(2), fill(100, 2));
    }
}

static void ts_adaptation_field_test()
{
    // no payload
    static const int pids[] = { 0, 0x11, PID_PMT, PID_AV };
    for (int i = 0; i < 8; i++)
    {
        ts_writer ts(PSI_STREAM_AAC);
        ts.packets.push_back(bytes({ 0x47, (i / 4 << 6) | (pids[i % 4] >> 8), pids[i % 4] & 0xFF, 0x30, 183, 0x00 }) + fill(182, 0xFF));
        ts.pes(pes_make(PES_SID_AUDIO, fill(300, 1), pts_of(0), dts_of(0)));
        frames_t frames = ts_demux(ts.packets);
        REQUIRE(1 == frames.size() && fill(300, 1) == frames[0].data);
    }

    // invalid adaptation_field_length, any flags
    for (int control = 0; control < 4; control++)
    {
        for (int length = 0; length < 256; length++)
        {
            for (int flags = 0; flags < 256; flags += 5)
            {
                ts_writer ts(PSI_STREAM_AAC);
                std::string packet = bytes({ 0x47, 0x41, 0x00, control << 4, length, flags }) + fill(182, flags);
                ts.packets.push_back(packet);
                packet[1] = 0x01;
                ts.packets.push_back(packet);
                ts.pes(pes_make(PES_SID_AUDIO, fill(300, 1), pts_of(0), dts_of(0)));
                frames_t frames = ts_demux(ts.packets);
                REQUIRE(1 == frames.size() && fill(300, 1) == frames[0].data);
            }
        }
    }

    ts_writer ts(PSI_STREAM_AAC);
    ts.pes(pes_make(PES_SID_AUDIO, fill(900, 1), pts_of(0), dts_of(0)));

    // ignore the invalid packet, and report it as a lost packet
    std::vector<std::string> packets = ts.packets;
    packets[4][3] |= 0x20;
    packets[4][4] = (char)184;
    frames_t frames = ts_demux(packets);
    REQUIRE(frames.empty());
    ts.pes(pes_make(PES_SID_AUDIO, fill(100, 2), pts_of(1), dts_of(1)));
    packets.push_back(ts.packets.back());
    ts.packets.pop_back();
    frames = ts_demux(packets);
    REQUIRE(2 == frames.size() && 900 - 184 == frames[0].data.size() && (MPEG_FLAG_PACKET_CORRUPT & frames[0].flags));
    require_frame(frames[1], PSI_STREAM_AAC, pts_of(1), dts_of(1), fill(100, 2));

    // not a TS packet
    for (int i = 0; i < 2; i++)
    {
        packets = ts.packets;
        packets.insert(packets.begin() + 4, 0 == i ? packets[4].substr(0, 187) : packets[4]);
        packets[4][100] ^= 0x01;
        packets[4][0] = (char)(0x47 + i);
        frames = ts_demux(packets);
        REQUIRE(1 == frames.size());
        require_frame(frames[0], PSI_STREAM_AAC, pts_of(0), dts_of(0), fill(900, 1));
    }
}

static void ts_pes_packet_length_test()
{
    // the payload is longer than PES_packet_length
    static const int codecs[] = { PSI_STREAM_AAC, PSI_STREAM_PRIVATE_DATA, PSI_STREAM_AV1 };
    static const int sids[] = { PES_SID_AUDIO, PES_SID_PRIVATE_1, PES_SID_VIDEO + 1 };
    static const int less[] = { 1, 8, 74, 100, 200, 300, 500 };

    // the complete packet is output at once, any length
    for (size_t n = 1; n < 400; n++)
    {
        ts_writer ts(PSI_STREAM_AAC);
        ts.pes(pes_make(PES_SID_AUDIO, fill(n, 0), pts_of(0), dts_of(0)));
        frames_t frames = ts_demux(ts.packets, 0, false);
        REQUIRE(1 == frames.size() && fill(n, 0) == frames[0].data);
    }

    for (size_t k = 0; k < 3; k++)
    {
        for (size_t j = 0; j < sizeof(less) / sizeof(less[0]); j++)
        {
            ts_writer ts(codecs[k]);
            for (size_t i = 0; i < 5; i++)
            {
                pes_option_t option;
                option.length = 13 + 600 - less[j];
                ts.pes(pes_make(sids[k], fill(600, (int)i), pts_of(i), dts_of(i), option));
            }
            frames_t frames = ts_demux(ts.packets);
            REQUIRE(4 == frames.size());
            for (size_t i = 0; i < 4; i++)
                require_frame(frames[i], codecs[k], pts_of(i), dts_of(i), fill(600, (int)i));
        }
    }

    // ignore the data after the PES packet, whatever it looks like
    for (size_t step = 0; step < 20; step += 12)
    {
        ts_writer ts(PSI_STREAM_AAC);
        for (int i = 0; i < 3; i++)
        {
            const std::string data = fill(0 == step ? 176 + 184 - 19 : 184 + 184 - 7, i);
            pes_option_t option;
            option.length = 13 + (int)data.size();
            ts.pes(pes_make(PES_SID_AUDIO, data + pes_make(PES_SID_AUDIO, fill(20, 9), pts_of(9), dts_of(9)), pts_of(i), dts_of(i), option), 19, step);
        }
        frames_t frames = ts_demux(ts.packets);
        REQUIRE(3 == frames.size());
        for (int i = 0; i < 3; i++)
            require_frame(frames[i], PSI_STREAM_AAC, pts_of(i), dts_of(i), fill(0 == step ? 176 + 184 - 19 : 184 + 184 - 7, i));
    }

    // incomplete PES header
    ts_writer incomplete(PSI_STREAM_AAC);
    incomplete.pes(pes_make(PES_SID_AUDIO, fill(20, 0), pts_of(0), dts_of(0)).substr(0, 12));
    incomplete.pes(pes_make(PES_SID_AUDIO, fill(600, 1), pts_of(1), dts_of(1)));
    frames_t frames = ts_demux(incomplete.packets);
    REQUIRE(1 == frames.size());
    require_frame(frames[0], PSI_STREAM_AAC, pts_of(1), dts_of(1), fill(600, 1));

    // invalid PES_packet_length(less than the PES header): ignore the PES packet
    ts_writer ts(PSI_STREAM_AAC);
    for (size_t i = 0; i < 3; i++)
    {
        pes_option_t option;
        option.length = 1 == i ? 12 : -1;
        ts.pes(pes_make(PES_SID_AUDIO, fill(600, (int)i), pts_of(i), dts_of(i), option));
    }
    frames = ts_demux(ts.packets);
    REQUIRE(2 == frames.size());
    require_frame(frames[0], PSI_STREAM_AAC, pts_of(0), dts_of(0), fill(600, 0));
    require_frame(frames[1], PSI_STREAM_AAC, pts_of(2), dts_of(2), fill(600, 2));
}

/// @param[in] offset access unit offset(with a tail end)
/// @param[in] picture picture start code offset
/// @param[in] pes PES payload offset
static void mpeg12_check(int codecid, const std::string& es, const std::vector<size_t>& offset, const std::vector<size_t>& picture, const std::vector<size_t>& pes, int length, int timestamp)
{
    ts_writer ts(codecid);
    for (size_t i = 0; i < pes.size(); i++)
    {
        pes_option_t option;
        option.length = length;
        const size_t end = i + 1 < pes.size() ? pes[i + 1] : es.size();
        ts.pes(pes_make(PES_SID_VIDEO, es.substr(pes[i], end - pes[i]), pts_of(i), dts_of(i), option));
    }

    frames_t frames = ts_demux(ts.packets);
    REQUIRE(offset.size() == frames.size() + 1);
    for (size_t i = 0; i < frames.size(); i++)
    {
        size_t k = 0;
        while (k + 1 < pes.size() && pes[k + 1] <= picture[i])
            k++;
        if (!timestamp)
            k = (size_t)((frames[i].dts - dts_of(0)) / 3600);
        require_frame(frames[i], codecid, pts_of(k), dts_of(k), es.substr(offset[i], offset[i + 1] - offset[i]));
    }
}

static void mpeg12_access_unit_test()
{
    static const int codecs[] = { PSI_STREAM_MPEG1, PSI_STREAM_MPEG2 };
    for (size_t c = 0; c < 2; c++)
    {
        // I P B, sequence + I, GOP + I
        const int codecid = codecs[c];
        std::string es;
        std::vector<size_t> offset, picture;
        for (int i = 0; i < 5; i++)
        {
            offset.push_back(es.size());
            es += 0 == i || 3 == i ? mpeg12_sequence(codecid) : std::string();
            es += 0 == i || 4 == i ? mpeg12_gop() : std::string();
            picture.push_back(es.size());
            es += mpeg12_picture(codecid, i % 3, 0 == i || i > 2 ? 1 : 1 + i, 1, 1);
        }
        offset.push_back(es.size());

        // two PES, any position
        for (size_t n = 1; n < es.size(); n++)
        {
            std::vector<size_t> pes(1, 0);
            pes.push_back(n);
            mpeg12_check(codecid, es, offset, picture, pes, n % 2 ? 0 : -1, 1);
        }

        // PES with n bytes
        for (size_t n = 1; n < 100; n++)
        {
            std::vector<size_t> pes;
            for (size_t i = 0; i < es.size(); i += n)
                pes.push_back(i);
            mpeg12_check(codecid, es, offset, picture, pes, n % 2 ? 0 : -1, n > 4);
        }

        // join at any position: drop the data before the first access unit
        for (size_t n = 1; n < offset[1]; n++)
        {
            ts_writer ts(codecid);
            ts.pes(pes_make(PES_SID_VIDEO, es.substr(n), pts_of(0), dts_of(0)));
            frames_t frames = ts_demux(ts.packets);
            REQUIRE(frames.size() >= 4 && frames.size() <= 5);
            REQUIRE(0 == es.substr(n).find(frames[0].data) || std::string::npos != es.substr(n).find(frames[0].data));
            REQUIRE(es.substr(offset[4]) == frames.back().data);
        }

        // error from the handler: ignore the rest of the PES packet
        ts_writer ts(codecid);
        for (size_t i = 0; i < 5; i++)
            ts.pes(pes_make(PES_SID_VIDEO, es.substr(offset[i], offset[i + 1] - offset[i]), pts_of(i), dts_of(i)));
        frames_t frames = ts_demux(ts.packets, 2);
        REQUIRE(4 == frames.size());
        for (size_t i = 0; i < 4; i++)
        {
            const size_t n = i < 2 ? i : i + 1;
            require_frame(frames[i], codecid, pts_of(n), dts_of(n), es.substr(offset[n], offset[n + 1] - offset[n]));
        }

        // sequence header isn't an access unit
        ts.pes(pes_make(PES_SID_VIDEO, mpeg12_sequence(codecid), pts_of(5), dts_of(5)));
        REQUIRE(5 == ts_demux(ts.packets).size());

        // don't save the data without start code
        size_t consume;
        receiver_t receiver;
        struct pes_t pes;
        memset(&pes, 0, sizeof(pes));
        pes.codecid = (uint8_t)codecid;
        REQUIRE(0 == pes_packet(&pes.pkt, &pes, fill(1000, 0).data(), 1000, &consume, 1, on_ts, &receiver));
        REQUIRE(pes.pkt.size < 4 && receiver.frames.empty());
        free(pes.pkt.data);
    }
}

static void mpeg2_field_test()
{
    // two field pictures(the same temporal_reference) in a PES are a frame
    const std::string sequence = mpeg12_sequence(PSI_STREAM_MPEG2);
    std::string field[4];
    for (int i = 0; i < 4; i++)
        field[i] = mpeg12_picture(PSI_STREAM_MPEG2, i / 2 * 4, 0 == i ? 1 : 2, 1, 10);

    ts_writer ts(PSI_STREAM_MPEG2);
    ts.pes(pes_make(PES_SID_VIDEO, sequence + field[0] + field[1], pts_of(0), dts_of(0)));
    ts.pes(pes_make(PES_SID_VIDEO, field[2] + field[3] + field[0] + field[1], pts_of(1), dts_of(1)));
    frames_t frames = ts_demux(ts.packets);
    REQUIRE(3 == frames.size());
    require_frame(frames[0], PSI_STREAM_MPEG2, pts_of(0), dts_of(0), sequence + field[0] + field[1]);
    require_frame(frames[1], PSI_STREAM_MPEG2, pts_of(1), dts_of(1), field[2] + field[3]);
    require_frame(frames[2], PSI_STREAM_MPEG2, pts_of(1), dts_of(1), field[0] + field[1]);
    REQUIRE((MPEG_FLAG_IDR_FRAME & frames[0].flags) && !(MPEG_FLAG_IDR_FRAME & frames[1].flags));

    // the pictures of a PES have the same timestamp, but another temporal_reference
    for (int i = 1; i < 1024; i <<= 1)
    {
        for (int j = 0; j < 1024; j += 341)
        {
            ts_writer pictures(PSI_STREAM_MPEG2);
            field[1] = mpeg12_picture(PSI_STREAM_MPEG2, j, 2, 1, 10);
            field[2] = mpeg12_picture(PSI_STREAM_MPEG2, j ^ i, 3, 1, 10);
            pictures.pes(pes_make(PES_SID_VIDEO, sequence + field[1] + field[2], pts_of(0), dts_of(0)));
            frames = ts_demux(pictures.packets);
            REQUIRE(2 == frames.size());
            require_frame(frames[0], PSI_STREAM_MPEG2, pts_of(0), dts_of(0), sequence + field[1]);
            require_frame(frames[1], PSI_STREAM_MPEG2, pts_of(0), dts_of(0), field[2]);
        }
    }
    for (int i = 0; i < 4; i++)
        field[i] = mpeg12_picture(PSI_STREAM_MPEG2, i / 2 * 4, 0 == i ? 1 : 2, 1, 10);

    // the same temporal_reference with another PTS or DTS
    for (int i = 0; i < 2; i++)
    {
        ts_writer split(PSI_STREAM_MPEG2);
        split.pes(pes_make(PES_SID_VIDEO, sequence + field[0], pts_of(0), dts_of(0)));
        split.pes(pes_make(PES_SID_VIDEO, field[1], pts_of(i), dts_of(1 - i)));
        frames = ts_demux(split.packets);
        REQUIRE(2 == frames.size());
        require_frame(frames[0], PSI_STREAM_MPEG2, pts_of(0), dts_of(0), sequence + field[0]);
        require_frame(frames[1], PSI_STREAM_MPEG2, pts_of(i), dts_of(1 - i), field[1]);
    }
}

static void codec_change_test()
{
    // PSM: the last frame of the previous codec is output
    const int codecs[] = { PSI_STREAM_MPEG2, PSI_STREAM_H266, PSI_STREAM_MPEG1, PSI_STREAM_MPEG2, PSI_STREAM_H264, PSI_STREAM_MPEG2, PSI_STREAM_H265, PSI_STREAM_MPEG1, PSI_STREAM_MPEG4, PSI_STREAM_MPEG2,
        PSI_STREAM_MPEG4, PSI_STREAM_H264, PSI_STREAM_MPEG4, PSI_STREAM_H265, PSI_STREAM_MPEG4, PSI_STREAM_H266, PSI_STREAM_MPEG4, PSI_STREAM_MPEG2 };
    const int count = sizeof(codecs) / sizeof(codecs[0]);
    std::string ps;
    for (int i = 0; i < count; i++)
    {
        ps += ps_pack() + ps_psm(codecs[i], PES_SID_VIDEO, i + 1);
        for (int j = 0; j < 3; j++)
            ps += pes_make(PES_SID_VIDEO, video_frame(codecs[i], (j + 2) % 3, 100), pts_of(i * 3 + j), dts_of(i * 3 + j));
    }

    frames_t frames = ps_demux(ps, 1400);
    REQUIRE(3 * count - 1 == (int)frames.size());
    for (int i = 0; i < (int)frames.size(); i++)
    {
        require_frame(frames[i], codecs[i / 3], pts_of(i), dts_of(i), video_frame(codecs[i / 3], (i + 2) % 3, 100));
        REQUIRE(PSI_STREAM_MPEG4 == codecs[i / 3] || (1 == i % 3) == !!(MPEG_FLAG_IDR_FRAME & frames[i].flags));
    }

    // the last frame is a key frame, and an error from the handler
    const int changes[][2] = { { PSI_STREAM_MPEG2, PSI_STREAM_MPEG1 }, { PSI_STREAM_MPEG2, PSI_STREAM_H264 }, { PSI_STREAM_H264, PSI_STREAM_MPEG2 }, { PSI_STREAM_H265, PSI_STREAM_MPEG2 }, { PSI_STREAM_H266, PSI_STREAM_MPEG2 }, { PSI_STREAM_MPEG4, PSI_STREAM_MPEG1 },
        { PSI_STREAM_MPEG4, PSI_STREAM_H264 }, { PSI_STREAM_MPEG4, PSI_STREAM_H265 }, { PSI_STREAM_MPEG4, PSI_STREAM_H266 }, { PSI_STREAM_H264, PSI_STREAM_MPEG4 }, { PSI_STREAM_H265, PSI_STREAM_MPEG4 }, { PSI_STREAM_H266, PSI_STREAM_MPEG4 } };
    for (size_t i = 0; i < sizeof(changes) / sizeof(changes[0]); i++)
    {
        for (size_t error = 0; error < 2; error++)
        {
            size_t consume;
            receiver_t receiver;
            receiver.error = error;
            struct pes_t pes;
            memset(&pes, 0, sizeof(pes));
            for (int j = 0; j < 3; j++)
            {
                pes.codecid = (uint8_t)changes[i][j > 0];
                const std::string data = video_frame(pes.codecid, 0, 100);
                pes.pts = pes.dts = pts_of(j);
                REQUIRE((1 == j && error ? -7 : 0) == pes_packet(&pes.pkt, &pes, data.data(), data.size(), &consume, 1, on_ts, &receiver));
            }
            REQUIRE((error ? 1 : 2) == receiver.frames.size());
            for (int j = 0; j < (int)receiver.frames.size(); j++)
            {
                require_frame(receiver.frames[j], changes[i][j], pts_of(j), pts_of(j), video_frame(changes[i][j], 0, 100));
                REQUIRE(PSI_STREAM_MPEG4 == changes[i][j] || (MPEG_FLAG_IDR_FRAME & receiver.frames[j].flags));
            }
            free(pes.pkt.data);
        }
    }

    // the last frame isn't a key frame, but has the data_alignment_indicator
    for (size_t c = 0; c < 3; c++)
    {
        ps = ps_pack() + ps_psm(s_video[c], PES_SID_VIDEO, 1);
        for (int i = 0; i < 4; i++)
        {
            if (2 == i)
                ps += ps_pack() + ps_psm(PSI_STREAM_MPEG2, PES_SID_VIDEO, 2);
            std::string pes = pes_make(PES_SID_VIDEO, video_frame(i < 2 ? s_video[c] : PSI_STREAM_MPEG2, i % 2, 100), pts_of(i), dts_of(i));
            pes[6] |= 0x04;
            ps += pes;
        }
        frames = ps_demux(ps, 1400);
        REQUIRE(3 == frames.size());
        for (int i = 0; i < 3; i++)
        {
            require_frame(frames[i], i < 2 ? s_video[c] : PSI_STREAM_MPEG2, pts_of(i), dts_of(i), video_frame(i < 2 ? s_video[c] : PSI_STREAM_MPEG2, i % 2, 100));
            REQUIRE((1 == i ? 0 : MPEG_FLAG_IDR_FRAME) == (MPEG_FLAG_IDR_FRAME & frames[i].flags));
        }
    }

    // unknown codec before the first PSM
    for (size_t c = 0; c < 3; c++)
    {
        ps = ps_pack();
        for (int i = 0; i < 4; i++)
            ps += (1 == i ? ps_psm(s_video[c], PES_SID_VIDEO, 1) : std::string()) + pes_make(PES_SID_VIDEO, video_frame(s_video[c], i, 100), pts_of(i), dts_of(i));
        frames = ps_demux(ps, 1400);
        REQUIRE(3 == frames.size());
        for (int i = 0; i < 3; i++)
            require_frame(frames[i], s_video[c], pts_of(i), dts_of(i), video_frame(s_video[c], i, 100));
    }

    // the last frame of any size
    for (size_t n = 0; n < 3; n++)
    {
        size_t consume;
        receiver_t receiver;
        struct pes_t pes;
        memset(&pes, 0, sizeof(pes));
        pes.codecid = PSI_STREAM_MPEG4;
        const std::string data = fill(n, 0), mpeg2 = mpeg12_frame(PSI_STREAM_MPEG2, 0, 10);
        REQUIRE(0 == pes_packet(&pes.pkt, &pes, data.data(), data.size(), &consume, 1, on_ts, &receiver));
        pes.codecid = PSI_STREAM_MPEG2;
        REQUIRE(0 == pes_packet(&pes.pkt, &pes, mpeg2.data(), mpeg2.size(), &consume, 1, on_ts, &receiver));
        REQUIRE((n > 0 ? 1 : 0) == receiver.frames.size() && (0 == n || data == receiver.frames[0].data));
        free(pes.pkt.data);
    }

    // PSM: H.264 -> H.265, but MPEG-2 data
    size_t consume;
    receiver_t receiver;
    struct pes_t pes;
    memset(&pes, 0, sizeof(pes));
    pes.codecid = PSI_STREAM_H264;
    std::string data = h26x_frame(PSI_STREAM_H264, 0, 10);
    REQUIRE(0 == pes_packet(&pes.pkt, &pes, data.data(), data.size(), &consume, 1, on_ts, &receiver));
    pes.codecid = PSI_STREAM_H265;
    data = h26x_frame(PSI_STREAM_H264, 1, 10) + mpeg12_sequence(PSI_STREAM_MPEG2).substr(0, 22); // without user data
    REQUIRE(0 == pes_packet(&pes.pkt, &pes, data.data(), data.size(), &consume, 1, on_ts, &receiver));
    REQUIRE(PSI_STREAM_H264 == pes.pkt.codecid || PSI_STREAM_H265 == pes.pkt.codecid);
    free(pes.pkt.data);

    // PMT: a new stream doesn't inherit anything
    struct pmt_t pmt;
    memset(&pmt, 0, sizeof(pmt));
    memset(&pmt.streams[0], 0x5A, sizeof(pmt.streams[0]));
    pmt.stream_count = 1;
    pmt.streams[0].pkt.data = (uint8_t*)malloc(16);
    pmt.streams[0].esinfo = (uint8_t*)malloc(16);
    pmt_clear(&pmt);
    struct pes_t empty;
    memset(&empty, 0, sizeof(empty));
    REQUIRE(0 == pmt.stream_count && 0 == memcmp(&empty, &pmt.streams[0], sizeof(empty)));
}

static void codec_change_parameter_sets_test()
{
    // parameter sets only: not a frame
    for (size_t c = 0; c < 3; c++)
    {
        size_t consume;
        receiver_t receiver;
        struct pes_t pes;
        memset(&pes, 0, sizeof(pes));
        for (int i = 0; i < 3; i++)
        {
            pes.codecid = (uint8_t)(0 == i ? s_video[c] : PSI_STREAM_MPEG2);
            pes.pts = pes.dts = pts_of(i);
            const std::string data = 0 == i ? h26x_frame(s_video[c], 0, 0).substr(0, 12) : mpeg12_frame(PSI_STREAM_MPEG2, i, 10);
            REQUIRE(0 == pes_packet(&pes.pkt, &pes, data.data(), data.size(), &consume, 1, on_ts, &receiver));
        }
        REQUIRE(1 == receiver.frames.size());
        require_frame(receiver.frames[0], PSI_STREAM_MPEG2, pts_of(1), pts_of(1), mpeg12_frame(PSI_STREAM_MPEG2, 1, 10));
        free(pes.pkt.data);
    }

    // MPEG-1/2 headers only
    for (size_t c = 0; c < 2; c++)
    {
        const int codec = 0 == c ? PSI_STREAM_MPEG1 : PSI_STREAM_MPEG2;
        const std::string ps = ps_pack() + ps_psm(codec, PES_SID_VIDEO, 1) + pes_make(PES_SID_VIDEO, mpeg12_sequence(codec) + mpeg12_gop(), pts_of(0), dts_of(0))
            + ps_pack() + ps_psm(PSI_STREAM_MPEG4, PES_SID_VIDEO, 2) + pes_make(PES_SID_VIDEO, video_frame(PSI_STREAM_MPEG4, 0, 10), pts_of(1), dts_of(1))
            + pes_make(PES_SID_VIDEO, video_frame(PSI_STREAM_MPEG4, 1, 10), pts_of(2), dts_of(2));
        frames_t frames = ps_demux(ps, 1400);
        REQUIRE(1 == frames.size());
        require_frame(frames[0], PSI_STREAM_MPEG4, pts_of(1), dts_of(1), video_frame(PSI_STREAM_MPEG4, 0, 10));
    }

#if defined(MPEG_KEDA_H265_FROM_H264)
    // the same option as libmpeg.a. PSM: H.265 -> H.264, but H.265 data, or H.264 data
    for (int k = 0; k < 2; k++)
    {
        size_t consume;
        receiver_t receiver;
        struct pes_t pes;
        memset(&pes, 0, sizeof(pes));
        for (int i = 0; i < 6; i++)
        {
            pes.codecid = 0 == i ? PSI_STREAM_H265 : PSI_STREAM_H264;
            pes.pts = pes.dts = pts_of(i);
            // looks like MPEG-2/MPEG-1, it isn't a new codec
            const std::string tail = 2 == i ? bytes({ 0x00, 0x00, 0x01, 0xB5, 0x10, 0x01 })
                : 4 == i ? bytes({ 0x00, 0x00, 0x01, 0xB3, 0x16, 0x01, 0x00, 0x13, 0x00, 0x00, 0x01, 0x00, 0x00, 0x08, 0xFF, 0xFF }) : std::string();
            const std::string data = 0 == k || 0 == i ? h26x_frame(PSI_STREAM_H265, i % 3, 10) + tail : h26x_frame(PSI_STREAM_H264, i % 3, 10);
            REQUIRE(0 == pes_packet(&pes.pkt, &pes, data.data(), data.size(), &consume, 1, on_ts, &receiver));
        }
        REQUIRE(1 == k || 5 == receiver.frames.size());
        for (size_t i = 0; 0 == k && i < receiver.frames.size(); i++)
            REQUIRE(PSI_STREAM_H265 == receiver.frames[i].codecid && pts_of((int)i) == receiver.frames[i].pts);
        REQUIRE((0 == k ? PSI_STREAM_H265 : PSI_STREAM_H264) == receiver.frames.back().codecid); // detected by the next key frame
        free(pes.pkt.data);
    }
#endif
}

static void size_limit_test()
{
    // too large packet is dropped, continue with the next one
    static const int codecs[] = { PSI_STREAM_H264, PSI_STREAM_H265, PSI_STREAM_MPEG2, PSI_STREAM_AAC };
    for (size_t c = 0; c < sizeof(codecs) / sizeof(codecs[0]); c++)
    {
        size_t consume;
        receiver_t receiver;
        struct pes_t pes;
        memset(&pes, 0, sizeof(pes));
        pes.codecid = (uint8_t)codecs[c];
        pes.sid = PES_SID_VIDEO;

        std::string data = video_frame(codecs[c], 0, 10);
        REQUIRE(0 == pes_packet(&pes.pkt, &pes, data.data(), 0, &consume, 1, on_ts, &receiver)); // empty
        REQUIRE(0 == pes_packet(&pes.pkt, &pes, data.data(), data.size(), &consume, 1, on_ts, &receiver));
        data = fill(1024 * 1024, 0);
        for (int i = 0; i < 11; i++)
            REQUIRE((9 == i) == (0 != pes_packet(&pes.pkt, &pes, data.data(), data.size(), &consume, 0, on_ts, &receiver)));
        REQUIRE(receiver.frames.empty() && pes.pkt.size <= 1024 * 1024);

        for (int i = 0; i < 4; i++)
        {
            pes.pts = pes.dts = pts_of(i);
            data = video_frame(codecs[c], i, 10);
            REQUIRE(0 == pes_packet(&pes.pkt, &pes, data.data(), data.size(), &consume, 1, on_ts, &receiver));
            REQUIRE(0 == pes_packet(&pes.pkt, &pes, data.data(), 0, &consume, 0, on_ts, &receiver)); // empty
        }
        REQUIRE((PSI_STREAM_AAC == codecs[c] ? 4 : 3) == receiver.frames.size());
        for (int i = 1; i < 3; i++)
            require_frame(receiver.frames[receiver.frames.size() - 3 + i], codecs[c], pts_of(i), pts_of(i), video_frame(codecs[c], i, 10));
        free(pes.pkt.data);
    }
}

/// PS without PSM
static void ps_codec_detect_test()
{
    static const int codecs[] = { PSI_STREAM_H264, PSI_STREAM_H265, PSI_STREAM_H266, PSI_STREAM_MPEG1, PSI_STREAM_MPEG2, PSI_STREAM_MPEG4 };
    for (size_t c = 0; c < sizeof(codecs) / sizeof(codecs[0]); c++)
    {
        for (int sid = PES_SID_VIDEO; sid < PES_SID_VIDEO + 2; sid++)
        {
            for (size_t zeros = 0; zeros < 4; zeros++) // trailing_zero_8bits
            {
                std::string ps;
                std::vector<std::string> expects;
                for (int i = 0; i < 6; i++)
                {
                    expects.push_back(video_frame(codecs[c], i, 200) + std::string(zeros, '\0'));
                    ps += ps_pack() + pes_make(sid, expects.back(), pts_of(i), dts_of(i));
                }

                // the tail zeros belong to the next H.26x start code(3 bytes at most)
                frames_t frames = ps_demux(ps, 100000);
                REQUIRE(5 <= frames.size());
                for (size_t i = 0; i < 5; i++)
                {
                    REQUIRE(codecs[c] == frames[i].codecid);
                    REQUIRE(pts_of(i) == frames[i].pts && dts_of(i) == frames[i].dts);
                    REQUIRE(std::string::npos != frames[i].data.find(video_frame(codecs[c], (int)i, 200)));
                }
                for (size_t chunk = 1; chunk < 1500; chunk = chunk * 3 + 1)
                    REQUIRE(frames.size() == ps_demux(ps, chunk).size());
            }
        }
    }
}

/// PTS/DTS behind the PES header, at the end of the data
static void pes_header_boundary_test()
{
    pes_option_t option;
    option.uncounted = 10;
    const std::string header = pes_make(PES_SID_VIDEO, std::string(), pts_of(1), dts_of(1), option).substr(4);
    for (size_t n = header.size() - 10; n <= header.size(); n++)
    {
        struct pes_t pes;
        struct mpeg_bits_t reader;
        memset(&pes, 0, sizeof(pes));
        uint8_t* p = (uint8_t*)malloc(n); // for address sanitizer
        memcpy(p, header.data(), n);
        mpeg_bits_init(&reader, p, n);
        REQUIRE(MPEG_ERROR_OK == pes_read_header(&pes, &reader));
        REQUIRE((n < header.size() - 5 ? 0 : pts_of(1)) == pes.pts);
        REQUIRE((n < header.size() ? pes.pts : dts_of(1)) == pes.dts);
        free(p);
    }

    // PTS only, the payload looks like DTS
    {
        struct pes_t pes;
        struct mpeg_bits_t reader;
        memset(&pes, 0, sizeof(pes));
        const std::string s = pes_make(PES_SID_AUDIO, bytes({ 0x11, 0x00, 0x01, 0x00, 0x01 }), pts_of(1), pts_of(1)).substr(4);
        mpeg_bits_init(&reader, s.data(), s.size());
        REQUIRE(MPEG_ERROR_OK == pes_read_header(&pes, &reader) && 2 == pes.PTS_DTS_flags);
        REQUIRE(pts_of(1) == pes.pts && pts_of(1) == pes.dts && s.size() - 5 == mpeg_bits_tell(&reader));
    }

    // DTS only(forbidden), don't change PTS. Without the DTS field: don't change DTS
    for (int length = 0; length <= 5; length += 5)
    {
        struct pes_t pes;
        struct mpeg_bits_t reader;
        memset(&pes, 0, sizeof(pes));
        pes.pts = pts_of(3);
        const std::string s = bytes({ 0x00, 0x00, 0x80, 0x40, length }) + (length ? timestamp(1, dts_of(1)) : std::string());
        mpeg_bits_init(&reader, s.data(), s.size());
        REQUIRE(MPEG_ERROR_OK == pes_read_header(&pes, &reader) && pts_of(3) == pes.pts && (length ? dts_of(1) : 0) == pes.dts);
    }

    // 33 bits
    static const int64_t timestamps[] = { 0, 1, 0x40000000LL, 0x80000000LL, 0x100000000LL, 0x155555555LL, 0x0AAAAAAAALL, 0x1FFFFFFFFLL };
    for (size_t i = 0; i < sizeof(timestamps) / sizeof(timestamps[0]); i++)
    {
        struct pes_t pes;
        struct mpeg_bits_t reader;
        memset(&pes, 0, sizeof(pes));
        const std::string s = pes_make(PES_SID_AUDIO, std::string(), timestamps[i], timestamps[7 - i]).substr(4);
        mpeg_bits_init(&reader, s.data(), s.size());
        REQUIRE(MPEG_ERROR_OK == pes_read_header(&pes, &reader) && timestamps[i] == pes.pts && timestamps[7 - i] == pes.dts);
    }

    // stuffing bytes only, without ESCR and ES_rate
    {
        struct pes_t pes;
        struct mpeg_bits_t reader;
        memset(&pes, 0, sizeof(pes));
        std::string s = pes_make(PES_SID_AUDIO, fill(9, 0xFF), pts_of(1), dts_of(1)).substr(4);
        s[4] += 9;
        mpeg_bits_init(&reader, s.data(), s.size());
        REQUIRE(MPEG_ERROR_OK == pes_read_header(&pes, &reader) && s.size() == mpeg_bits_tell(&reader));
        REQUIRE(pts_of(1) == pes.pts && dts_of(1) == pes.dts && 0 == pes.ESCR_base && 0 == pes.ES_rate);
    }

    // ESCR and ES_rate: 6 and 3 bytes, ignored if the header is too short
    option.flags = PES_ESCR | PES_ES_RATE;
    for (int n = 0; n <= 9; n++)
    {
        struct pes_t pes;
        struct mpeg_bits_t reader;
        memset(&pes, 0, sizeof(pes));
        option.uncounted = 9 - n;
        const std::string s = pes_make(PES_SID_VIDEO, std::string(), pts_of(1), dts_of(1), option).substr(4);
        mpeg_bits_init(&reader, s.data(), s.size());
        REQUIRE(MPEG_ERROR_OK == pes_read_header(&pes, &reader));
        REQUIRE((n < 6 ? 0 : (0x20 << 15) + (1 << 5)) == (int64_t)pes.ESCR_base);
        if (n < 3 || n >= 6) // otherwise it is a part of the ESCR
            REQUIRE((9 == n ? 5000 : 0) == (int)pes.ES_rate);
    }
}

/// @return 0-unknown
static int codec_detect(const std::string& data)
{
    int codec = 0;
    uint8_t* p = (uint8_t*)malloc(data.size()); // for address sanitizer
    memcpy(p, data.data(), data.size());
    codec = 0 == mpeg_h26x_verify(p, data.size(), &codec) ? codec : 0;
    free(p);
    return codec;
}

static void mpeg_video_detect_test()
{
    const std::string picture = mpeg12_picture(PSI_STREAM_MPEG1, 0, 1, 1, 10);
    const std::string user = bytes({ 0x00, 0x00, 0x01, 0xB2, 0x4D, 0x50 });

    // MPEG-1: sequence header + picture. 352x256, low bit rate
    const std::string sequence = bytes({ 0x00, 0x00, 0x01, 0xB3, 0x16, 0x01, 0x00, 0x13, 0x00, 0xA0, 0x23, 0x80 });
    REQUIRE(5 == codec_detect(sequence + picture));
    REQUIRE(5 == codec_detect(sequence + user + mpeg12_gop() + picture));
    REQUIRE(0 == codec_detect(sequence + user + mpeg12_gop()));
    REQUIRE(0 == codec_detect(user + mpeg12_gop() + picture));
    REQUIRE(0 == codec_detect(sequence + bytes({ 0x00, 0x00, 0x01, 0xB5, 0x23, 0x05 }) + picture)); // not the sequence extension
    for (size_t i = 1; i < sequence.size(); i++)
        REQUIRE(0 == codec_detect(sequence.substr(0, i)));

    // MPEG-2: any profile
    for (int i = 0; i < 256; i++)
        REQUIRE((0x10 == (0xF0 & i) ? 6 : 0) == codec_detect(sequence + bytes({ 0x00, 0x00, 0x01, 0xB5, i, 0x8A, 0x00, 0x01, 0x00, 0x00 })));

    // MPEG-4: visual_object_sequence. The group_of_vop has the start code of the MPEG-1/2 sequence header
    REQUIRE(4 == codec_detect(bytes({ 0x00, 0x00, 0x01, 0xB0, 0x01, 0x00, 0x00, 0x01, 0xB5, 0x09 })));
    REQUIRE(0 == codec_detect(bytes({ 0x00, 0x00, 0x01, 0xB0, 0x30, 0x00, 0x00, 0x01, 0xB5, 0x09 })));
    REQUIRE(0 == codec_detect(bytes({ 0x00, 0x00, 0x01, 0xB3, 0x10, 0x10, 0x07 }) + picture));
}

/// PS without PSM: the input is cut at any position of the first frames
static void ps_codec_detect_cut_test()
{
    static const int codecs[] = { PSI_STREAM_H264, PSI_STREAM_H265, PSI_STREAM_H266, PSI_STREAM_MPEG1, PSI_STREAM_MPEG2, PSI_STREAM_MPEG4 };
    for (size_t c = 0; c < sizeof(codecs) / sizeof(codecs[0]); c++)
    {
        for (int sid = PES_SID_VIDEO; sid < PES_SID_VIDEO + 2; sid++)
        {
            std::string ps;
            for (int i = 0; i < 4; i++)
                ps += ps_pack() + pes_make(sid, video_frame(codecs[c], i, 20), pts_of(i), dts_of(i));
            for (size_t cut = 1; cut < ps.size(); cut++)
            {
                frames_t frames = ps_demux(ps, ps.size(), cut);
                REQUIRE(3 <= frames.size());
                for (int i = 0; i < 3; i++)
                {
                    // the first zero of a start code maybe belongs to the previous frame(trailing_zero_8bits)
                    const std::string expect = video_frame(codecs[c], i, 20);
                    const size_t off = expect.find('\x01') - frames[i].data.find('\x01');
                    REQUIRE(off <= 1);
                    frames[i].data = expect.substr(0, off) + frames[i].data;
                    if (frames[i].data.size() == expect.size() + 1 && 0 == frames[i].data[expect.size()])
                        frames[i].data.resize(expect.size());
                    require_frame(frames[i], codecs[c], pts_of(i), dts_of(i), expect);
                }
            }
        }
    }

    // H.264, the length of the first PES is wrong, it ends in the 4th one. All frames of the last input must be found
    std::string ps;
    size_t offset[7];
    for (int i = 0; i < 7; i++)
    {
        pes_option_t option;
        option.length = 0 == i ? 350 : -1;
        offset[i] = ps.size();
        ps += ps_pack() + pes_make(PES_SID_VIDEO + 1, h26x_frame(PSI_STREAM_H264, i, 60), pts_of(i), dts_of(i), option);
    }
    const size_t end = 14 + 6 + 350; // pack header, PES header
    REQUIRE(offset[3] < end && end < offset[4]);
    for (size_t n = 1, cut = offset[1]; cut < end; cut++)
    {
        n += offset[n] < cut ? 1 : 0;
        frames_t frames = ps_demux(ps, ps.size(), cut);
        REQUIRE(frames.size() >= 6 - n);
        for (size_t i = n; i < 6; i++)
            require_frame(frames[frames.size() - 6 + i], PSI_STREAM_H264, pts_of(i), dts_of(i), h26x_frame(PSI_STREAM_H264, (int)i, 60));
    }

    // H.266 parameter sets with a temporal id
    const std::string sps = nalu({ 0x00, 0x79 }, 8, 0), pps = nalu({ 0x00, 0x81 }, 4, 0), idr = nalu({ 0x00, 0x39, 0x80 }, 20, 0);
    std::string data = sps + pps + idr;
    REQUIRE(3 == codec_detect(data));
    for (int tid = 0; tid < 8; tid++)
    {
        if (1 == tid)
            continue; // nuh_temporal_id_plus1
        data = nalu({ 0x00, 0x78 | tid }, 8, 0) + pps + idr;
        REQUIRE(0 == codec_detect(data));
        data = sps + nalu({ 0x00, 0x80 | tid }, 4, 0) + idr;
        REQUIRE(0 == codec_detect(data));
    }
}

static void codec_detect_packet_test()
{
    // TS stream_type 0, the frame with lost packets is the first one
    ts_writer ts(PSI_STREAM_RESERVED);
    for (int i = 0; i < 4; i++)
        ts.pes(pes_make(PES_SID_VIDEO, mpeg12_frame(PSI_STREAM_MPEG2, i, 100), pts_of(i), dts_of(i)));
    ts.packets.erase(ts.packets.begin() + 4);
    frames_t frames = ts_demux(ts.packets);
    REQUIRE(4 == frames.size() && (MPEG_FLAG_PACKET_CORRUPT & frames[0].flags));
    for (int i = 1; i < 4; i++)
        require_frame(frames[i], PSI_STREAM_MPEG2, pts_of(i), dts_of(i), mpeg12_frame(PSI_STREAM_MPEG2, i, 100));

    // access units crossing PES
    for (int sid = PES_SID_VIDEO; sid < PES_SID_VIDEO + 2; sid++)
    {
        std::string es, ps;
        for (int i = 0; i < 4; i++)
            es += mpeg12_frame(PSI_STREAM_MPEG2, i, 10);
        const size_t half = mpeg12_frame(PSI_STREAM_MPEG2, 0, 10).size() + mpeg12_frame(PSI_STREAM_MPEG2, 1, 10).size() + 50;
        ps = ps_pack() + pes_make(sid, es.substr(0, half), pts_of(0), dts_of(0)) + ps_pack() + pes_make(sid, es.substr(half), pts_of(1), dts_of(1));
        frames = ps_demux(ps, ps.size());
        REQUIRE(3 == frames.size());
        for (int i = 0; i < 3; i++)
            require_frame(frames[i], PSI_STREAM_MPEG2, pts_of(0), dts_of(0), mpeg12_frame(PSI_STREAM_MPEG2, i, 10));
    }

    // error from the handler
    static const int codecs[] = { PSI_STREAM_MPEG2, PSI_STREAM_H264, PSI_STREAM_H265, PSI_STREAM_H266 };
    for (size_t c = 0; c < sizeof(codecs) / sizeof(codecs[0]); c++)
    {
        size_t consume;
        receiver_t receiver;
        receiver.error = 1;
        struct pes_t pes;
        memset(&pes, 0, sizeof(pes));
        pes.sid = PES_SID_VIDEO;
        std::string data = video_frame(codecs[c], 0, 10) + video_frame(codecs[c], 1, 10);
        REQUIRE(0 == pes_packet(&pes.pkt, &pes, data.data(), data.size(), &consume, 1, on_ts, &receiver));
        REQUIRE(-7 == pes_packet(&pes.pkt, &pes, data.data(), data.size(), &consume, 1, on_ts, &receiver));
        REQUIRE(1 == receiver.frames.size() && codecs[c] == receiver.frames[0].codecid);
        free(pes.pkt.data);
    }

    // a pack start code crosses two inputs, find the next one from the first byte of the new input
    for (size_t n = 1; n < 5; n++)
    {
        size_t consume;
        receiver_t receiver;
        struct pes_t pes;
        memset(&pes, 0, sizeof(pes));
        pes.sid = PES_SID_VIDEO;
        pes.codecid = PSI_STREAM_H264;
        const std::string first = h26x_frame(PSI_STREAM_H264, 0, 10) + bytes({ 0x00, 0x00, 0x01, 0xBA }), data = first.substr(first.size() - n) + ps_pack();
        REQUIRE(0 == pes_packet(&pes.pkt, &pes, first.data(), first.size() - n, &consume, 1, on_ts, &receiver));
        REQUIRE(first.size() - n == consume);
        REQUIRE(0 == pes_packet(&pes.pkt, &pes, data.data(), data.size(), &consume, 0, on_ts, &receiver) && 0 == consume);
        REQUIRE(0 == pes.pkt.size && receiver.frames.empty());
        free(pes.pkt.data);
    }

    // H.264 with a pack start code: lost packets in the first PES
    std::string ps = ps_pack() + pes_make(PES_SID_VIDEO, h26x_frame(PSI_STREAM_H264, 0, 100) + bytes({ 0x00, 0x00, 0x01, 0xBA }) + fill(100, 0), pts_of(0), dts_of(0));
    const size_t chunk = ps.size();
    for (int i = 1; i < 5; i++)
        ps += ps_pack() + pes_make(PES_SID_VIDEO, h26x_frame(PSI_STREAM_H264, i % 4, 100), pts_of(i), dts_of(i));
    frames = ps_demux(ps, chunk);
    REQUIRE(2 <= frames.size());
    require_frame(frames.back(), PSI_STREAM_H264, pts_of(3), dts_of(3), h26x_frame(PSI_STREAM_H264, 3, 100));

    // MPEG-4: join from the GOV header, it's the same start code as the MPEG-1 sequence header
    ps.clear();
    for (int i = 0; i < 4; i++)
    {
        const std::string gov = video_frame(PSI_STREAM_MPEG4, 1, 100);
        ps += ps_pack() + pes_make(PES_SID_VIDEO, i < 2 ? gov + video_frame(PSI_STREAM_MPEG4, 0, 100) : video_frame(PSI_STREAM_MPEG4, 0, 100), pts_of(i), dts_of(i));
    }
    frames = ps_demux(ps, ps.size());
    REQUIRE(3 == frames.size());
    REQUIRE(PSI_STREAM_RESERVED == frames[0].codecid && PSI_STREAM_RESERVED == frames[1].codecid && PSI_STREAM_MPEG4 == frames[2].codecid);
}

static void ps_mpeg12_join_test()
{
    // any bytes before the first sequence header, e.g. 4 bytes start code
    for (size_t n = 0; n < 6; n++)
    {
        const std::string ps = ps_pack() + ps_psm(PSI_STREAM_MPEG2, PES_SID_VIDEO, 1) + pes_make(PES_SID_VIDEO, std::string(n, '\0') + mpeg12_frame(PSI_STREAM_MPEG2, 0, 10), pts_of(0), dts_of(0))
            + pes_make(PES_SID_VIDEO, mpeg12_frame(PSI_STREAM_MPEG2, 1, 10), pts_of(1), dts_of(1));
        frames_t frames = ps_demux(ps, 1400);
        REQUIRE(1 == frames.size());
        require_frame(frames[0], PSI_STREAM_MPEG2, pts_of(0), dts_of(0), mpeg12_frame(PSI_STREAM_MPEG2, 0, 10));
    }

    // join from the middle of a GOP: slices look like H.264/H.265/H.266 nalu header
    static const int codecs[] = { PSI_STREAM_MPEG1, PSI_STREAM_MPEG2 };
    static const int slices[] = { 1, 5, 7, 0x1F, 0x25, 0x40, 0x44, 0x85, 0xA5 };
    for (size_t c = 0; c < 2; c++)
    {
        for (int sid = PES_SID_VIDEO; sid < PES_SID_VIDEO + 2; sid++)
        {
            for (size_t k = 0; k < sizeof(slices) / sizeof(slices[0]); k++)
            {
                for (int quantiser = 0; quantiser < 32; quantiser++)
                {
                    std::string ps;
                    std::vector<std::string> expects;
                    for (int i = 0; i < 6; i++)
                    {
                        std::string data = mpeg12_picture(codecs[c], i, 3 == i ? 1 : 2, slices[k], 40);
                        for (size_t j = 0, q = quantiser; j + 4 < data.size(); j++)
                        {
                            const int code = (uint8_t)data[j + 3];
                            if (0 == data[j] && 0 == data[j + 1] && 1 == data[j + 2] && 0 < code && code < 0xB0)
                                data[j + 4] = (char)((1 + q++ % 31) << 3 | 0x01);
                        }
                        expects.push_back((3 == i ? mpeg12_sequence(codecs[c]) : std::string()) + (i % 2 ? mpeg12_gop() : std::string()) + data);
                        ps += ps_pack() + pes_make(sid, expects.back(), pts_of(i), dts_of(i));
                    }

                    frames_t frames = ps_demux(ps, 100000);
                    REQUIRE(5 == frames.size());
                    for (size_t i = 0; i < 5; i++)
                        require_frame(frames[i], i < 3 ? 0 : codecs[c], pts_of(i), dts_of(i), expects[i]);
                }
            }
        }
    }
}

extern "C" void mpeg_packet_test(void)
{
    find_nalu_test();
    pes_header_test();
    mpeg1_pes_header_test();
    ts_packet_test();
    h26x_split_test();
    h26x_truncated_frame_test();
    h26x_flags_test();
    h26x_parameter_sets_test();
    ts_continuity_test();
    ts_flags_test();
    ts_pes_header_reset_test();
    ts_adaptation_field_test();
    ts_pes_packet_length_test();
    mpeg12_access_unit_test();
    mpeg2_field_test();
    size_limit_test();
    codec_change_test();
    codec_change_parameter_sets_test();
    ps_codec_detect_test();
    ps_codec_detect_cut_test();
    mpeg_video_detect_test();
    pes_header_boundary_test();
    ps_mpeg12_join_test();
    codec_detect_packet_test();
}

#if defined(MPEG_PACKET_TEST_MAIN)
int main()
{
    mpeg_packet_test();
    return 0;
}
#endif
