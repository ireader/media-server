#include "mpeg-ps.h"
#include "mpeg-ts.h"
#include <assert.h>
#include <string.h>
#include <stdio.h>
#include <map>
#include <string>
#include <vector>

static void* ts_alloc(void* /*param*/, size_t bytes)
{
	static char s_buffer[188];
	assert(bytes <= sizeof(s_buffer));
	return s_buffer;
}

static void ts_free(void* /*param*/, void* /*packet*/)
{
	return;
}

static int ts_write(void* param, const void* packet, size_t bytes)
{
	return 1 == fwrite(packet, bytes, 1, (FILE*)param) ? 0 : ferror((FILE*)param);
}

inline const char* ts_type(int type)
{
	switch (type)
	{
	case PSI_STREAM_MP3: return "MP3";
	case PSI_STREAM_AAC: return "AAC";
	case PSI_STREAM_H264: return "H264";
	case PSI_STREAM_H265: return "H265";
	case PSI_STREAM_VIDEO_AVS3: return "AVS3";
	default: return "*";
	}
}

static int ts_stream(void* ts, int stream, int codecid)
{
    static std::map<int, int> streams;
    std::map<int, int>::const_iterator it = streams.find(stream);
    if (streams.end() != it)
        return it->second;

    int i = mpeg_ts_add_stream(ts, codecid, NULL, 0);
    streams[stream] = i;
    return i;
}

static int on_ts_packet(void* ts, int program, int stream, int avtype, int flags, int64_t pts, int64_t dts, const void* data, size_t bytes)
{
	printf("[%d:%d][%s] pts: %08lu, dts: %08lu%s\n", program, stream, ts_type(avtype), (unsigned long)pts, (unsigned long)dts, flags ? " [I]":"");

    return mpeg_ts_write(ts, ts_stream(ts, stream, avtype), flags, pts, dts, data, bytes);
}

static void mpeg_ts_file(const char* file, void* muxer)
{
	unsigned char ptr[188];
    struct ts_demuxer_t *ts;
	FILE* fp = fopen(file, "rb");

    ts = ts_demuxer_create(on_ts_packet, muxer);
    while (1 == fread(ptr, sizeof(ptr), 1, fp))
    {
        ts_demuxer_input(ts, ptr, sizeof(ptr));
    }
    ts_demuxer_flush(ts);
    ts_demuxer_destroy(ts);
	fclose(fp);
}

//mpeg_ts_test("test/fileSequence0.ts", "test/apple.ts")
void mpeg_ts_test(const char* input)
{
    char output[256] = { 0 };
    snprintf(output, sizeof(output) - 1, "%s.ts", input);

	struct mpeg_ts_func_t tshandler;
	tshandler.alloc = ts_alloc;
	tshandler.write = ts_write;
	tshandler.free = ts_free;
	
	FILE* fp = fopen(output, "wb");
	void* ts = mpeg_ts_create(&tshandler, fp);

	mpeg_ts_file(input, ts);
	
	mpeg_ts_destroy(ts);
	fclose(fp);
}

#define TS_MAX_STREAMS 8

static int ts_streams_write(void* param, const void* packet, size_t bytes)
{
	((std::string*)param)->append((const char*)packet, bytes);
	return 0;
}

static void ts_streams_onstream(void* param, int stream, int /*codecid*/, const void* /*extra*/, int /*bytes*/, int /*finish*/)
{
	((std::vector<int>*)param)->push_back(stream);
}

static int ts_streams_onpacket(void* param, int /*program*/, int stream, int /*codecid*/, int /*flags*/, int64_t /*pts*/, int64_t /*dts*/, const void* data, size_t bytes)
{
	// the payload of every stream is filled with its own pid
	for (size_t i = 0; i < bytes; i++)
		assert((uint8_t)stream == ((const uint8_t*)data)[i]);
	((int*)param)[stream & 0xFF]++;
	return 0;
}

static void ts_streams_demux(const std::string& data, std::vector<int>* streams, int packets[256])
{
	struct ts_demuxer_notify_t notify;
	notify.onstream = ts_streams_onstream;
	memset(packets, 0, 256 * sizeof(packets[0]));
	struct ts_demuxer_t* ts = ts_demuxer_create(ts_streams_onpacket, packets);
	ts_demuxer_set_notify(ts, &notify, streams);
	for (size_t i = 0; i + 188 <= data.size(); i += 188)
		assert(0 == ts_demuxer_input(ts, (const uint8_t*)data.data() + i, 188));
	ts_demuxer_flush(ts);
	ts_demuxer_destroy(ts);
}

// 8 streams in one program, the 9th one is rejected by the muxer
static void mpeg_ts_max_streams_test(void)
{
	std::string data;
	struct mpeg_ts_func_t func;
	memset(&func, 0, sizeof(func));
	func.alloc = ts_alloc;
	func.free = ts_free;
	func.write = ts_streams_write;
	void* ts = mpeg_ts_create(&func, &data);

	std::vector<int> pids;
	for (int i = 0; i < TS_MAX_STREAMS; i++)
	{
		pids.push_back(mpeg_ts_add_stream(ts, PSI_STREAM_MP3, NULL, 0));
		assert(pids.back() > 0);
	}
	assert(mpeg_ts_add_stream(ts, PSI_STREAM_MP3, NULL, 0) < 0);

	for (int n = 0; n < 3; n++)
	{
		for (size_t i = 0; i < pids.size(); i++)
		{
			std::string payload(300, (char)pids[i]);
			assert(0 == mpeg_ts_write(ts, pids[i], 0, 9000 + n * 2160, 9000 + n * 2160, payload.data(), payload.size()));
		}
	}
	mpeg_ts_destroy(ts);

	int packets[256];
	std::vector<int> streams;
	ts_streams_demux(data, &streams, packets);
	assert(streams == pids);
	for (size_t i = 0; i < pids.size(); i++)
		assert(3 == packets[pids[i] & 0xFF]);
}

static void ts_streams_section(std::string* data, int pid, int cc, const std::string& section)
{
	std::string packet;
	packet.push_back(0x47);
	packet.push_back((char)(0x40 | (pid >> 8)));
	packet.push_back((char)pid);
	packet.push_back((char)(0x10 | cc));
	packet.push_back(0x00); // pointer
	packet += section;
	assert(packet.size() <= 188);
	packet.append(188 - packet.size(), (char)0xFF);
	*data += packet;
}

// PAT and PMT with 9 streams, followed by one frame of each stream
static void ts_streams_program(std::string* data, int cc, int version)
{
	std::string pat("\x00\xB0\x0D\x00\x01\xC1\x00\x00\x00\x01\xF0\x00\x00\x00\x00\x00", 16);
	std::string pmt("\x02\xB0\x00\x00\x01\xC1\x00\x00\xE1\x01\xF0\x00", 12);
	pmt[2] = (char)(9 + 5 * (TS_MAX_STREAMS + 1) + 4);
	pmt[5] = (char)(0xC1 | (version << 1));
	for (int i = 0; i <= TS_MAX_STREAMS; i++)
	{
		pmt.push_back((char)PSI_STREAM_MP3);
		pmt.push_back((char)0xE1);
		pmt.push_back((char)(i + 1));
		pmt.append("\xF0\x00", 2);
	}
	pmt.append(4, 0x00); // crc32
	ts_streams_section(data, 0, cc, pat);
	ts_streams_section(data, 0x1000, cc, pmt);

	for (int i = 0; i <= TS_MAX_STREAMS; i++)
	{
		// ts header, pes header with pts, payload
		std::string packet("\x47\x41\x00\x10\x00\x00\x01\xC0\x00\xB2\x80\x80\x05\x21\x00\x01\x00\x01", 18);
		packet[2] = (char)(i + 1);
		packet[3] = (char)(0x10 | cc);
		packet.append(188 - packet.size(), (char)(i + 1));
		*data += packet;
	}
}

// the PMT declares 9 streams, the first 8 are kept and the last one is ignored
static void mpeg_ts_too_many_streams_test(void)
{
	std::string data;
	ts_streams_program(&data, 0, 0);
	ts_streams_program(&data, 1, 0);
	ts_streams_program(&data, 2, 1); // the streams are read again on a new version

	int packets[256];
	std::vector<int> streams;
	ts_streams_demux(data, &streams, packets);
	assert((size_t)TS_MAX_STREAMS * 2 == streams.size());
	for (int i = 0; i < TS_MAX_STREAMS; i++)
	{
		assert(0x101 + i == streams[i]);
		assert(0x101 + i == streams[TS_MAX_STREAMS + i]);
		assert(3 == packets[i + 1]);
	}
	assert(0 == packets[TS_MAX_STREAMS + 1]);
}

extern "C" void mpeg_ts_streams_test(void)
{
	mpeg_ts_max_streams_test();
	mpeg_ts_too_many_streams_test();
}
