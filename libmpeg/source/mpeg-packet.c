#include "mpeg-pes-internal.h"
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <errno.h>

#define MPEG_PACKET_PAYLOAD_MAX_SIZE (10 * 1024 * 1024)

typedef int (*h2645_find_new_access)(const uint8_t* p, size_t bytes, int* vcl);

enum mpeg12_state_t
{
    MPEG12_NONE = 0, // wait for an access unit
    MPEG12_HEADER,   // access unit without picture, e.g. sequence/GOP header only
    MPEG12_PICTURE,
};

static int mpeg_packet_is_mpeg12(int codecid)
{
    return PSI_STREAM_MPEG1 == codecid || PSI_STREAM_MPEG2 == codecid;
}

static int mpeg_packet_is_h26x(int codecid)
{
    return PSI_STREAM_H264 == codecid || PSI_STREAM_H265 == codecid || PSI_STREAM_H266 == codecid;
}

static int mpeg_packet_append(struct packet_t* pkt, const void* data, size_t size)
{
    void* ptr;
    if (0 == size)
        return 0;

    // fix: pkt->size + size bits wrap
    if (pkt->size + size > MPEG_PACKET_PAYLOAD_MAX_SIZE || pkt->size + size < pkt->size)
        return -EINVAL;

    if (pkt->capacity < pkt->size + size)
    {
        ptr = realloc(pkt->data, pkt->size + size + 2048);
        if (NULL == ptr) return -ENOMEM;
        pkt->data = (uint8_t*)ptr;
        pkt->capacity = pkt->size + size + 2048;
    }

    // append new data
    memcpy(pkt->data + pkt->size, data, size);
    pkt->size += size;
    return 0;
}

static void mpeg_packet_reset(struct packet_t* pkt)
{
    pkt->vcl = 0;
    pkt->size = 0;
    pkt->mpeg12_scan = 0;
    pkt->mpeg12_state = MPEG12_NONE;
}

/// MPEG-1/2 video: a new access unit starts with the first sequence header, GOP header or picture after a picture
/// @param[in] size new appended data
static int mpeg_packet_mpeg12(struct packet_t* pkt, const struct pes_t* pes, size_t size, pes_packet_handler handler, void* param)
{
    int r, flags, previous;
    size_t i, off;
    uint8_t code;
    uint16_t reference;
    int64_t pts, dts;
    const uint8_t* p;

    off = 0;
    p = pkt->data;
    reference = 0;
    pts = pes->pts;
    dts = pes->dts;
    flags = pes->flags & (MPEG_FLAG_PACKET_LOST | MPEG_FLAG_PACKET_CORRUPT);
    if (MPEG_FLAG_PACKET_CORRUPT & flags)
        pkt->flags |= flags; // packet lost in the middle of the pending access unit

    for (i = pkt->mpeg12_scan; i + 3 < pkt->size; i++)
    {
        if (p[i + 2] > 0x01)
        {
            i += 2; // no start code at i, i+1, i+2
            continue;
        }

        code = p[i + 3];
        if (0x00 != p[i] || 0x00 != p[i + 1] || 0x01 != p[i + 2] || (0x00 != code && 0xB3 != code && 0xB8 != code))
            continue;

        // the timestamp belongs to the PES with the first byte of the picture start code
        previous = i + size < pkt->size;
        if (0x00 == code)
        {
            if (i + 5 >= pkt->size)
                break; // need more data: temporal_reference(10) + picture_coding_type(3)

            pts = previous ? pkt->mpeg12_pts : pes->pts;
            dts = previous ? pkt->mpeg12_dts : pes->dts;
            reference = ((uint16_t)p[i + 4] << 2) | (p[i + 5] >> 6);
            if (MPEG12_PICTURE == pkt->mpeg12_state && reference == pkt->mpeg12_reference && pts == pkt->pts && dts == pkt->dts)
                continue; // second field of the frame
        }

        if (MPEG12_HEADER != pkt->mpeg12_state)
        {
            if (MPEG12_PICTURE == pkt->mpeg12_state)
            {
                r = handler(param, pes->pn, pes->pid, pkt->codecid, pkt->flags, pkt->pts, pkt->dts, p + off, i - off);
                if (0 != r)
                {
                    mpeg_packet_reset(pkt);
                    return r;
                }
            }

            off = i;
            pkt->flags = flags;
            pkt->mpeg12_state = MPEG12_HEADER;
        }

        if (0x00 == code)
        {
            pkt->pts = pts;
            pkt->dts = dts;
            pkt->flags |= 1 == ((p[i + 5] >> 3) & 0x07) ? MPEG_FLAG_IDR_FRAME : 0; // I-picture
            pkt->mpeg12_reference = reference;
            pkt->mpeg12_state = MPEG12_PICTURE;
        }
    }

    if (MPEG12_NONE == pkt->mpeg12_state)
        off = i; // drop the data before the first access unit

    // remain data
    if (off > 0)
    {
        memmove(pkt->data, pkt->data + off, pkt->size - off);
        pkt->size -= off;
    }

    pkt->sid = pes->sid;
    pkt->mpeg12_scan = i - off;
    pkt->mpeg12_pts = pes->pts;
    pkt->mpeg12_dts = pes->dts;
    return 0;
}

static int mpeg_packet_h264_h265_filter(uint16_t program, uint16_t stream, struct packet_t* pkt, const uint8_t* data, size_t size, pes_packet_handler handler, void* param)
{
    int i;
    size_t off;
    size_t leading;

    //assert(0 == pes->len || pes->payload.len == pes->len);

    // skip AUD
    for (off = i = 0; off < size; off += i + 1)
    {
        i = mpeg_h264_find_nalu(data + off, size - off, &leading);
        if (i < 0)
            return 0; // ignore, AUD only, the rest of the frame is lost

        //assert(0 == i - leading);
        if (PSI_STREAM_H264 == pkt->codecid ? 9 == (data[off + i] & 0x1f) : 35 == ((data[off + i] >> 1) & 0x3f))
            continue;

        i -= (int)leading; // rewind to 0x00 00 00 01
        break;
    }

    pkt->flags = (pkt->flags & (~MPEG_FLAG_IDR_FRAME)) | (1 == pkt->vcl ? MPEG_FLAG_IDR_FRAME : 0); // update key frame flags
    // TODO: check size > 0 ???
    return handler(param, program, stream, pkt->codecid, pkt->flags, pkt->pts, pkt->dts, data + off + i, size - off - i);
}

/// Output the pending frame: end of stream or codec changed
static int mpeg_packet_flush(struct packet_t* pkt, const struct pes_t* pes, pes_packet_handler handler, void* param)
{
    int r;
    r = 0;
    if (mpeg_packet_is_h26x(pkt->codecid))
    {
        if (pkt->vcl > 0)
            r = mpeg_packet_h264_h265_filter(pes->pn, pes->pid, pkt, pkt->data, pkt->size, handler, param);
    }
    else if (pkt->size > 0 && (MPEG12_PICTURE == pkt->mpeg12_state || !mpeg_packet_is_mpeg12(pkt->codecid)))
    {
        r = handler(param, pes->pn, pes->pid, pkt->codecid, pkt->flags, pkt->pts, pkt->dts, pkt->data, pkt->size);
    }

    mpeg_packet_reset(pkt);
    return r;
}

static int mpeg_packet_mpeg12_input(struct packet_t* pkt, struct pes_t* pes, const void* data, size_t size, pes_packet_handler handler, void* param)
{
    int r;
    if (NULL == data || pkt->codecid != pes->codecid)
    {
        r = mpeg_packet_flush(pkt, pes, handler, param);
        pkt->codecid = pes->codecid;
        if (NULL == data || 0 != r)
            return r;
    }

    r = mpeg_packet_append(pkt, data, size);
    if (0 != r)
    {
        mpeg_packet_reset(pkt); // find next access unit from later data
        return r;
    }
    return mpeg_packet_mpeg12(pkt, pes, size, handler, param);
}

// @param[out] consume used of new append data
static int mpeg_packet_h26x(struct packet_t* pkt, const struct pes_t* pes, size_t size, size_t* consume, pes_packet_handler handler, void* param)
{
    int r, n, vcl;
    const uint8_t* p, *end, *data;
    h2645_find_new_access find;

    n = PSI_STREAM_H264 == pes->codecid ? 4 : 5;
    data = pkt->data;
    end = pkt->data + pkt->size;
    p = pkt->size - size < n ? pkt->data : end - size - n; // start from trailing nalu
 
    // TODO: The first frame maybe not a valid frame, filter it

    if (0 == pkt->codecid)
    {
        pkt->pts = pes->pts;
        pkt->dts = pes->dts;
        pkt->sid = pes->sid;
        pkt->codecid = pes->codecid;
        pkt->flags = pes->flags;
    }

    // PES contain multiple packet
    vcl = pkt->vcl;
    find = PSI_STREAM_H264 == pkt->codecid ? mpeg_h264_find_new_access_unit : (PSI_STREAM_H265 == pkt->codecid ? mpeg_h265_find_new_access_unit : mpeg_h266_find_new_access_unit);
    n = find(p, end - p, &pkt->vcl);
    while (n >= 0)
    {
        assert(pkt->vcl > 0);
        if (MPEG_VCL_CORRUPT == pkt->vcl)
        {
            // video data contain 00 00 01 BA
            // maybe previous packet data lost
            // r == 0: previous packet lost, new start code find
            // r < 0: it begins before the input data, find the next one from the beginning of the input data
            r = (p + n - pkt->data) - (pkt->size - *consume);
            *consume = r < 0 ? 0 : r;
            pkt->flags |= MPEG_FLAG_PACKET_CORRUPT;
            pkt->size = 0; // clear
            pkt->vcl = 0;
            // todo: handle packet data ???
            return 0;
        }

        p += n;
        r = mpeg_packet_h264_h265_filter(pes->pn, pes->pid, pkt, data, p - data, handler, param);
        if (0 != r)
            return r;

        data = p;
        pkt->vcl = 0; // next frame
        n = find(p, end - p, &pkt->vcl);
    }

    if (data != pkt->data || 0 == vcl)
    {
        // save pts/dts
        pkt->pts = pes->pts;
        pkt->dts = pes->dts;
        pkt->sid = pes->sid;
        pkt->flags = pes->flags;
    }
    else
    {
        // the frame has VCL already, the new PES maybe belongs to the next frame(its start code is incomplete)
        if (MPEG_FLAG_PACKET_CORRUPT & pes->flags)
            pkt->flags |= pes->flags & (MPEG_FLAG_PACKET_LOST | MPEG_FLAG_PACKET_CORRUPT);
    }
//    assert(0 == find(p, end - p)); // start with AUD

#if !defined(MPEG_KEDA_H265_FROM_H264)
    pkt->codecid = pes->codecid;
#else
    // fix: keda h.265 stream psm codec id incorrect, e.g. psm codec id 36 -> 27 -> 27 -> 27
    if (pkt->codecid != pes->codecid && 0 == mpeg_h26x_verify(data, end - data, &r) && r < 5 /*H.26x/MPEG-4 only*/)
    {
        static const uint8_t sc_codecid[] = { PSI_STREAM_RESERVED, PSI_STREAM_H264, PSI_STREAM_H265, PSI_STREAM_H266, PSI_STREAM_MPEG4, };
        pkt->codecid = sc_codecid[(r < 0 || r >= sizeof(sc_codecid) / sizeof(sc_codecid[0])) ? PSI_STREAM_RESERVED : r];
    }
#endif

    // remain data
    if (data != pkt->data)
    {
        memmove(pkt->data, data, end - data);
        pkt->size = end - data;
    }

    return 0;
}

/// The codec of the pending data is just detected, it has its own timestamp and flags
static int mpeg_packet_detected(struct packet_t* pkt, const struct pes_t* pes, pes_packet_handler handler, void* param)
{
    size_t consume;
    struct pes_t previous;
    previous = *pes;
    previous.pts = pkt->pts;
    previous.dts = pkt->dts;
    previous.flags = pkt->flags;
    consume = pkt->size;
    return mpeg_packet_is_mpeg12(pes->codecid) ? mpeg_packet_mpeg12(pkt, &previous, pkt->size, handler, param)
        : mpeg_packet_h26x(pkt, &previous, pkt->size, &consume, handler, param);
}

static void pes_packet_codec_verify(struct pes_t* pes, struct packet_t* pkt)
{
    int r;
    size_t i, n;

#if defined(MPEG_GUESS_STREAM) || defined(MPEG_H26X_VERIFY)
    if (pes->codecid == PSI_STREAM_RESERVED && 0 == mpeg_h26x_verify(pkt->data, pkt->size, &r))
    {
        // modify codecid
        static const uint8_t sc_codecid[] = { PSI_STREAM_RESERVED, PSI_STREAM_H264, PSI_STREAM_H265, PSI_STREAM_H266, PSI_STREAM_MPEG4, PSI_STREAM_MPEG1, PSI_STREAM_MPEG2, };
        pkt->codecid = pes->codecid = sc_codecid[(r < 0 || r >= sizeof(sc_codecid) / sizeof(sc_codecid[0])) ? PSI_STREAM_RESERVED : r];
    }
#endif

#if defined(MPEG_DAHUA_AAC_FROM_G711)
    if ((pes->codecid == PSI_STREAM_AUDIO_G711A || pes->codecid == PSI_STREAM_AUDIO_G711U)
        && pkt->size > 7 && 0xFF == pkt->data[0] && 0xF0 == (pkt->data[1] & 0xF0))
    {
        n = 7;
        // calc mpeg4_aac_adts_frame_length
        for (i = 0; i + 7 < pkt->size && n >= 7; i += n)
        {
            // fix n == 0
            n = ((size_t)(pkt->data[i + 3] & 0x03) << 11) | ((size_t)pkt->data[i + 4] << 3) | ((size_t)(pkt->data[i + 5] >> 5) & 0x07);
        }
        pkt->codecid = pes->codecid = i == pkt->size ? PSI_STREAM_AAC : pes->codecid; // fix it
    }
#endif
}

int pes_packet(struct packet_t* pkt, struct pes_t* pes, const void* data, size_t size, size_t* consume, int start, pes_packet_handler handler, void* param)
{
    int r;

    *consume = size; // all saved
    if (mpeg_packet_is_mpeg12(pes->codecid))
        return mpeg_packet_mpeg12_input(pkt, pes, data, size, handler, param);

    // the pending data of an unknown codec belongs to the new codec
    // H.26x -> H.26x: the codec id may be wrong(MPEG_KEDA_H265_FROM_H264)
    if (pkt->codecid != pes->codecid && PSI_STREAM_RESERVED != pkt->codecid
        && (mpeg_packet_is_mpeg12(pkt->codecid) || mpeg_packet_is_h26x(pkt->codecid) != mpeg_packet_is_h26x(pes->codecid)))
    {
        r = mpeg_packet_flush(pkt, pes, handler, param); // codec changed
        pkt->codecid = PSI_STREAM_RESERVED;
        if (0 != r)
            return r;
    }

    // use timestamp to split packet
    assert(PTS_NO_VALUE != pes->dts);
    if (pkt->size > 0 && (pkt->dts != pes->dts || start) 
        // WARNING: don't use pes->codecid
        && PSI_STREAM_H264 != pkt->codecid && PSI_STREAM_H265 != pkt->codecid && PSI_STREAM_H266 != pkt->codecid)
    {
        if(0 == pes->codecid)
            pes_packet_codec_verify(pes, pkt); // verify on packet complete

        if (mpeg_packet_is_mpeg12(pes->codecid))
        {
            r = mpeg_packet_detected(pkt, pes, handler, param);
            return 0 == r ? mpeg_packet_mpeg12_input(pkt, pes, data, size, handler, param) : r;
        }

        if (PSI_STREAM_H264 != pes->codecid && PSI_STREAM_H265 != pes->codecid && PSI_STREAM_H266 != pes->codecid)
        {
            assert(PTS_NO_VALUE != pkt->dts);
            r = handler(param, pes->pn, pes->pid, pkt->codecid, pkt->flags, pkt->pts, pkt->dts, pkt->data, pkt->size);
            pkt->size = 0; // new packet start
            if (0 != r)
                return r;
        }
        else
        {
            pkt->codecid = pes->codecid; // update previous packet codec id
            r = mpeg_packet_detected(pkt, pes, handler, param); // find nalu vcl
            if (0 != r)
                return r;
        }
    }

    // merge buffer
    r = mpeg_packet_append(pkt, data, size);
    if (0 != r)
    {
        mpeg_packet_reset(pkt); // find next packet from later data
        return r;
    }

    if (PSI_STREAM_H264 == pes->codecid || PSI_STREAM_H265 == pes->codecid || PSI_STREAM_H266 == pes->codecid)
    {
        return mpeg_packet_h26x(pkt, pes, size, consume, handler, param);
    }
    else
    {
        // save pts/dts
        pkt->pts = pes->pts;
        pkt->dts = pes->dts;
        pkt->sid = pes->sid;
        pkt->codecid = pes->codecid;
        pkt->flags = pes->flags;

        // for audio packet only, H.264/H.265 pes->len maybe incorrect
        assert(PSI_STREAM_H264 != pes->codecid && PSI_STREAM_H265 != pes->codecid && PSI_STREAM_H266 != pes->codecid);
#if !defined(MPEG_LIVING_VIDEO_FRAME_DEMUX)
        if (PES_SID_VIDEO != pes->sid)
#endif
        // pkt.size > pes->len: incorrect PES_packet_length, wait for the next PES
        if (pes->len > 0 && pes->pkt.size == pes->len)
        {
            pes_packet_codec_verify(pes, pkt); // verify on packet complete
            if (PSI_STREAM_H264 == pes->codecid || PSI_STREAM_H265 == pes->codecid || PSI_STREAM_H266 == pes->codecid)
                return mpeg_packet_h26x(pkt, pes, pkt->size, consume, handler, param); // nothing has been scanned yet
            if (mpeg_packet_is_mpeg12(pes->codecid))
                return mpeg_packet_detected(pkt, pes, handler, param);

            r = handler(param, pes->pn, pes->pid, pkt->codecid, pkt->flags, pkt->pts, pkt->dts, pes->pkt.data, pes->len);
            pkt->size = 0; // new packet start
        }
    }

    return r;
}
