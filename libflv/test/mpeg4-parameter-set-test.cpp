#include "mpeg4-avc.h"
#include "mpeg4-hevc.h"
#include "mpeg4-vvc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <vector>

extern "C" int mpeg4_h264_read_ue(const uint8_t* data, size_t bytes, size_t* offset, uint32_t* value);
extern "C" int mpeg4_avc_update(struct mpeg4_avc_t* avc, const uint8_t* nalu, size_t bytes);
extern "C" int mpeg4_hevc_update(struct mpeg4_hevc_t* hevc, const uint8_t* nalu, size_t bytes);
extern "C" int mpeg4_vvc_update(struct mpeg4_vvc_t* vvc, const uint8_t* nalu, size_t bytes);

// assert is disabled by NDEBUG
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)

namespace
{
int s_invalid_ue = -1; // replace the n-th ue(v) with an invalid one

struct bits_t
{
	std::vector<uint8_t> data; // one bit per item

	bits_t& u(int n, uint64_t v)
	{
		while (n-- > 0)
			data.push_back((uint8_t)((v >> n) & 1));
		return *this;
	}

	bits_t& fill(size_t n, uint8_t v)
	{
		data.insert(data.end(), n, v);
		return *this;
	}

	bits_t& ue(uint32_t v)
	{
		int n = 0;
		if (s_invalid_ue >= 0 && 0 == s_invalid_ue--)
			return fill(32, 0).fill(64, 1); // too many leading zeros

		while (((uint64_t)v + 1) >> (n + 1))
			n++;
		return u(n, 0).u(n + 1, (uint64_t)v + 1);
	}

	std::vector<uint8_t> bytes() const
	{
		std::vector<uint8_t> r((data.size() + 7) / 8);
		for (size_t i = 0; i < data.size(); i++)
			r[i / 8] |= data[i] << (7 - i % 8);
		return r;
	}

	// with emulation prevention bytes
	std::vector<uint8_t> nalu() const
	{
		int zeros = 0;
		std::vector<uint8_t> r, rbsp(bytes());
		for (size_t i = 0; i < rbsp.size(); i++)
		{
			if (zeros >= 2 && rbsp[i] <= 3)
			{
				r.push_back(3);
				zeros = 0;
			}
			r.push_back(rbsp[i]);
			zeros = 0 == rbsp[i] ? zeros + 1 : 0;
		}
		return r;
	}
};

struct nalu_t
{
	size_t header; // nalu header bytes
	size_t need; // bytes to parse
	std::vector<uint8_t> data;
};

// @param[in] min minimum rbsp bytes
// @param[in] tail the rest of the parameter set, it isn't parsed
nalu_t finish(bits_t bits, size_t header, size_t min, uint8_t tail = 0)
{
	nalu_t r;
	bits_t need(bits);
	if (need.data.size() < min * 8)
		need.fill(min * 8 - need.data.size(), 0);
	r.header = header;
	r.need = need.nalu().size();
	r.data = bits.fill(128, tail).fill(8, 1).nalu();
	return r;
}

nalu_t h264_sps(uint32_t id, uint8_t profile = 0x64, uint8_t level = 0x28)
{
	return finish(bits_t().u(8, 0x67).u(8, profile).u(8, 0x10).u(8, level).ue(id), 1, 0);
}

nalu_t h264_pps(uint32_t id, uint32_t sps, int tail = 0)
{
	return finish(bits_t().u(8, 0x68).ue(id).ue(sps), 1, 0, tail);
}

struct h265_t
{
	int layer, vps, sublayers, nested;
	uint32_t sublayer_flags; // profile + level present flag of every sub layer
	uint8_t profile, level;
	uint32_t sps, chroma, plane, width, window, luma8, chroma8;
};

h265_t h265()
{
	const h265_t v = { 0, 1, 0, 1, 0, 1, 0x5d, 0, 1, 0, 1920, 1, 0, 0 };
	return v;
}

void h265_ptl(bits_t& bits, const h265_t& v)
{
	bits.u(2, 3).u(1, v.profile & 1).u(5, v.profile).u(32, 0x41020304u).u(48, 0x9A0708090A0CULL).u(8, v.level);
	if (v.sublayers > 0)
		bits.u(16, v.sublayer_flags);
	for (int i = 0; i < v.sublayers; i++)
	{
		int flags = (int)(v.sublayer_flags >> (14 - 2 * i)) & 3;
		bits.fill((flags & 2 ? 88 : 0) + (flags & 1 ? 8 : 0), 1);
	}
}

nalu_t h265_vps(const h265_t& v)
{
	bits_t bits;
	bits.u(16, 0x4001).u(4, v.vps).u(8, 0xC0).u(3, v.sublayers).u(1, v.nested).u(16, 0xFFFF);
	h265_ptl(bits, v);
	return finish(bits, 2, 18);
}

nalu_t h265_sps(const h265_t& v)
{
	bits_t bits;
	bits.u(7, 33).u(6, v.layer).u(3, 1).u(4, v.vps).u(3, v.sublayers).u(1, v.nested);
	h265_ptl(bits, v);
	bits.ue(v.sps).ue(v.chroma);
	if (3 == v.chroma)
		bits.u(1, v.plane);
	bits.ue(v.width).ue(1088).u(1, v.window);
	if (v.window)
		bits.ue(0).ue(2).ue(300).ue(4);
	return finish(bits.ue(v.luma8).ue(v.chroma8), 2, 0);
}

nalu_t h265_pps(uint32_t id, uint32_t sps, int tail = 0)
{
	return finish(bits_t().u(16, 0x4401).ue(id).ue(sps), 2, 3, tail);
}

nalu_t h266_vps(int id, int layers = 0)
{
	return finish(bits_t().u(16, 0x0071).u(4, id).u(6, layers), 2, 4);
}

nalu_t h266_sps(int id, int vps, int chroma)
{
	return finish(bits_t().u(16, 0x0079).u(4, id).u(4, vps).u(3, 0).u(2, chroma).u(3, 1), 2, 15);
}

nalu_t h266_pps(int id, int sps, uint32_t width, uint32_t height)
{
	return finish(bits_t().u(16, 0x0081).u(6, id).u(4, sps).u(1, 0).ue(width).ue(height), 2, 0);
}

int count(const mpeg4_avc_t& v) { return v.nb_sps + v.nb_pps; }
int count(const mpeg4_hevc_t& v) { return v.numOfArrays; }
int count(const mpeg4_vvc_t& v) { return v.numOfArrays; }
int update(mpeg4_avc_t* v, const uint8_t* data, size_t bytes) { return mpeg4_avc_update(v, data, bytes); }
int update(mpeg4_hevc_t* v, const uint8_t* data, size_t bytes) { return mpeg4_hevc_update(v, data, bytes); }
int update(mpeg4_vvc_t* v, const uint8_t* data, size_t bytes) { return mpeg4_vvc_update(v, data, bytes); }

/// @return true if update returns r, and an invalid/duplicate parameter set changes nothing
template <class T>
bool update(T& v, const std::vector<uint8_t>& data, int r)
{
	static T old;
	memcpy(&old, &v, sizeof(T));
	std::vector<uint8_t> copy(data); // detect overread by ASan
	int n = update(&v, &copy[0], copy.size());
	if (r > 0)
		return n == r;
	// data + off is a scratch buffer
	return (r < 0 ? n < 0 : 0 == n) && old.off == v.off && 0 == memcmp(&old, &v, offsetof(T, data)) && 0 == memcmp(old.data, v.data, v.off);
}

// every truncated length is an error, or has enough data to parse
// @param[in] stored the same id
template <class T>
void truncated_test(const nalu_t& nalu, const nalu_t& stored)
{
	static T v;
	REQUIRE(nalu.need < nalu.data.size());
	for (size_t i = nalu.header; i <= nalu.data.size(); i++)
	{
		std::vector<uint8_t> data(nalu.data.begin(), nalu.data.begin() + i);
		memset(&v, 0, sizeof(v));
		REQUIRE(update(v, data, i < nalu.need ? -1 : 1));
		memset(&v, 0, sizeof(v));
		REQUIRE(update(v, stored.data, 1));
		REQUIRE(update(v, data, i < nalu.need ? -1 : 1) && 1 == count(v));
	}
}

// @param[in] n number of ue(v)
#define REQUIRE_INVALID_UE(v, n, nalu) \
	for (int i = 0; i <= (n); i++) \
	{ \
		s_invalid_ue = i; \
		const std::vector<uint8_t> data((nalu).data); \
		REQUIRE((n) == i ? 0 == s_invalid_ue : update(v, data, -1)); \
		s_invalid_ue = -1; \
	}

void ue_test()
{
	const uint32_t values[] = { 0, 1, 2, 6, 7, 31, 32, 254, 255, 256, 65535, 65536, 0x7FFFFFFE, 0x7FFFFFFF, 0xFFFFFFFE };
	for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++)
	{
		for (int offset = 0; offset < 8; offset++)
		{
			bits_t bits;
			bits.fill(offset, 1).ue(values[i]);
			std::vector<uint8_t> data(bits.bytes());
			for (size_t bytes = 1; bytes <= data.size(); bytes++)
			{
				uint32_t value = 12345;
				size_t n = offset;
				std::vector<uint8_t> copy(data.begin(), data.begin() + bytes);
				int r = mpeg4_h264_read_ue(&copy[0], bytes, &n, &value);
				if (bytes < data.size())
					REQUIRE(r < 0 && 12345 == value);
				else
					REQUIRE(0 == r && values[i] == value && bits.data.size() == n);
			}
		}
	}

	// 32 leading zeros don't fit into 32 bits
	uint32_t value;
	size_t n = 0;
	std::vector<uint8_t> data(bits_t().fill(32, 0).fill(40, 1).bytes());
	REQUIRE(mpeg4_h264_read_ue(&data[0], data.size(), &n, &value) < 0);
}

void h264_test()
{
	static mpeg4_avc_t v;
	truncated_test<mpeg4_avc_t>(h264_sps(31), h264_sps(31, 0x42));
	truncated_test<mpeg4_avc_t>(h264_pps(255, 31), h264_pps(255, 31, 1));

	memset(&v, 0, sizeof(v));
	REQUIRE(update(v, h264_sps(0, 0x42, 0x1e).data, 1) && 1 == v.nb_sps && 0x42 == v.profile && 0x10 == v.compatibility && 0x1e == v.level);
	REQUIRE(update(v, h264_sps(0, 0x64, 0x28).data, 1) && 1 == v.nb_sps && 0x64 == v.profile && 0x28 == v.level);
	REQUIRE(update(v, h264_sps(0, 0x64, 0x28).data, 0));
	v.profile = 1;
	REQUIRE(0 == update(&v, &h264_sps(0, 0x64, 0x28).data[0], h264_sps(0).data.size()) && 0x64 == v.profile); // the only SPS
	REQUIRE(update(v, h264_sps(31, 0x4d).data, 1) && 2 == v.nb_sps && 0x4d == v.profile);
	REQUIRE(update(v, h264_sps(0, 0x64, 0x28).data, 0));
	REQUIRE(update(v, h264_sps(256).data, 1) && 3 == v.nb_sps); // isn't 0

	REQUIRE(update(v, h264_pps(0, 0).data, 1) && 1 == v.nb_pps);
	REQUIRE(update(v, h264_pps(0, 0).data, 0));
	REQUIRE(update(v, h264_pps(255, 31).data, 1) && 2 == v.nb_pps);
	REQUIRE(update(v, h264_pps(255, 0).data, 1) && 3 == v.nb_pps);
	REQUIRE(update(v, h264_pps(0, 31).data, 1) && 4 == v.nb_pps);
	REQUIRE(update(v, h264_pps(0, 31, 1).data, 1) && 4 == v.nb_pps);
	REQUIRE(update(v, h264_pps(256, 0).data, 1) && 5 == v.nb_pps);
	REQUIRE(update(v, h264_pps(0, 256).data, 1) && 6 == v.nb_pps);
	// too many leading zeros
	REQUIRE(update(v, bits_t().u(32, 0x67640028).fill(32, 0).fill(64, 1).bytes(), -1));
	REQUIRE(update(v, bits_t().u(8, 0x68).fill(32, 0).fill(64, 1).bytes(), -1));
	REQUIRE(update(v, bits_t().u(8, 0x68).ue(0).fill(32, 0).fill(64, 1).bytes(), -1));
}

bool h265_same(const mpeg4_hevc_t& v, const h265_t& h)
{
	return 3 == v.general_profile_space && (h.profile & 1) == v.general_tier_flag && h.profile == v.general_profile_idc && 0x41020304u == v.general_profile_compatibility_flags
		&& 0x9A0708090A0CULL == v.general_constraint_indicator_flags && h.level == v.general_level_idc;
}

bool h265_sps_same(const mpeg4_hevc_t& v, const h265_t& h)
{
	return h265_same(v, h) && h.chroma == v.chromaFormat && h.luma8 == v.bitDepthLumaMinus8 && h.chroma8 == v.bitDepthChromaMinus8;
}

void h265_test()
{
	static mpeg4_hevc_t v;
	const uint32_t sublayer_flags[] = { 0x0000, 0xC000, 0x4000, 0x8000, 0xFFF0 };

	h265_t h = h265();
	truncated_test<mpeg4_hevc_t>(h265_pps(63, 15), h265_pps(63, 15, 1));
	truncated_test<mpeg4_hevc_t>(h265_pps(0, 0), h265_pps(0, 0, 1));
	for (h.sublayers = 0; h.sublayers < 7; h.sublayers++)
	{
		for (size_t i = 0; i < sizeof(sublayer_flags) / sizeof(sublayer_flags[0]); i++)
		{
			h.nested = i & 1;
			h.sublayer_flags = sublayer_flags[i];
			h265_t stored(h);
			stored.profile = 2;
			truncated_test<mpeg4_hevc_t>(h265_vps(h), h265_vps(stored));
			truncated_test<mpeg4_hevc_t>(h265_sps(h), h265_sps(stored));
			memset(&v, 0, sizeof(v));
			REQUIRE(update(v, h265_vps(h).data, 1) && h265_same(v, h) && h.sublayers + 1 == v.numTemporalLayers && h.nested == v.temporalIdNested);
			REQUIRE(update(v, h265_sps(h).data, 1) && h265_sps_same(v, h));
		}
	}

	// chroma/window/bit depth
	for (int i = 0; i < 4 * 2 * 2 * 8; i++)
	{
		h = h265();
		h.chroma = i & 3;
		h.plane = (i >> 2) & 1;
		h.window = (i >> 3) & 1;
		h.luma8 = (i >> 4) & 7;
		h.chroma8 = 7 - h.luma8;
		h.profile = 4;
		memset(&v, 0, sizeof(v));
		REQUIRE(update(v, h265_sps(h).data, 1) && h265_sps_same(v, h));
		REQUIRE_INVALID_UE(v, h.window ? 10 : 6, h265_sps(h));
		h265_t stored(h265());
		stored.sps = h.sps = 15;
		truncated_test<mpeg4_hevc_t>(h265_sps(h), h265_sps(stored));
	}

	// conformance_window_flag at different bits of a byte
	h = h265();
	h.profile = 2;
	for (h.width = 480; h.width <= 7680; h.width *= 2)
		truncated_test<mpeg4_hevc_t>(h265_sps(h), h265_sps(h265()));

	// limits
	memset(&v, 0, sizeof(v));
	REQUIRE(update(v, h265_sps(h265()).data, 1));
	h = h265(); h.sps = 16; REQUIRE(update(v, h265_sps(h).data, -1));
	h = h265(); h.sps = 256; REQUIRE(update(v, h265_sps(h).data, -1));
	h = h265(); h.chroma = 4; REQUIRE(update(v, h265_sps(h).data, -1));
	h = h265(); h.chroma = 256; REQUIRE(update(v, h265_sps(h).data, -1));
	h = h265(); h.luma8 = 8; REQUIRE(update(v, h265_sps(h).data, -1));
	h = h265(); h.chroma8 = 8; REQUIRE(update(v, h265_sps(h).data, -1));
	REQUIRE(update(v, h265_pps(64, 0).data, -1));
	REQUIRE(update(v, h265_pps(256, 0).data, -1));
	REQUIRE(update(v, h265_pps(0, 16).data, -1));
	REQUIRE(update(v, h265_pps(0, 256).data, -1));
	REQUIRE_INVALID_UE(v, 2, h265_pps(0, 0));
	REQUIRE(update(v, h265_pps(63, 15).data, 1) && 2 == v.numOfArrays);
	REQUIRE(update(v, h265_pps(63, 15).data, 0));
	REQUIRE(update(v, h265_pps(62, 15).data, 1) && update(v, h265_pps(63, 14).data, 1) && 4 == v.numOfArrays);

	// the same id: the new values. another id: a new item
	h = h265();
	h.profile = 4;
	h.level = 0x78;
	h.chroma = 2;
	h.luma8 = 2;
	h.chroma8 = 4;
	h.sublayers = 2;
	memset(&v, 0, sizeof(v));
	REQUIRE(update(v, h265_vps(h265()).data, 1) && update(v, h265_vps(h).data, 1) && 1 == v.numOfArrays && h265_same(v, h) && 3 == v.numTemporalLayers);
	REQUIRE(update(v, h265_vps(h).data, 0));
	REQUIRE(update(v, h265_sps(h265()).data, 1) && h265_sps_same(v, h265()));
	REQUIRE(update(v, h265_sps(h).data, 1) && 2 == v.numOfArrays && h265_sps_same(v, h));
	REQUIRE(update(v, h265_sps(h).data, 0));
	h.vps = 2;
	REQUIRE(update(v, h265_vps(h).data, 1) && update(v, h265_sps(h).data, 1) && 4 == v.numOfArrays);
	h.sps = 1;
	h.chroma = 3;
	h.profile = 5;
	REQUIRE(update(v, h265_sps(h).data, 1) && 5 == v.numOfArrays);

	// a stored parameter set is received again
	h.sps = 0;
	h.chroma = 2;
	h.profile = 4;
	std::vector<uint8_t> sps(h265_sps(h).data), vps(h265_vps(h).data);
	REQUIRE(0 == update(&v, &sps[0], sps.size()) && 5 == v.numOfArrays && h265_sps_same(v, h));
	v.general_profile_idc = 0;
	REQUIRE(0 == update(&v, &vps[0], vps.size()) && 5 == v.numOfArrays && h265_same(v, h));

	// enhancement layer: sps_ext_or_max_sub_layers_minus1 is 7, without profile_tier_level
	const int layers[] = { 0, 1, 31, 32, 63 };
	for (size_t i = 0; i < sizeof(layers) / sizeof(layers[0]); i++)
	{
		for (h.sublayers = 0; h.sublayers < 8; h.sublayers++)
		{
			h.layer = layers[i];
			bool ignore = h.layer > 0 && 7 == h.sublayers;
			std::vector<uint8_t> data(h265_sps(h).data);
			memset(&v, 0, sizeof(v));
			REQUIRE(update(v, data, ignore ? 0 : 1));
			data.resize(3);
			REQUIRE(update(v, data, ignore ? 0 : -1));
			data.resize(2);
			REQUIRE(update(v, data, -1));
		}
	}
}

void h266_test()
{
	static mpeg4_vvc_t v;
	truncated_test<mpeg4_vvc_t>(h266_vps(1), h266_vps(1, 63));
	truncated_test<mpeg4_vvc_t>(h266_sps(1, 2, 3), h266_sps(1, 2, 1));
	truncated_test<mpeg4_vvc_t>(h266_pps(63, 15, 16, 16), h266_pps(63, 15, 8, 8));
	truncated_test<mpeg4_vvc_t>(h266_pps(0, 0, 65535, 65535), h266_pps(0, 0, 640, 480));
	REQUIRE(4 == h266_pps(0, 0, 0, 0).need); // the shortest
	truncated_test<mpeg4_vvc_t>(h266_pps(0, 0, 0, 0), h266_pps(0, 0, 640, 480));

	memset(&v, 0, sizeof(v));
	REQUIRE(update(v, h266_vps(2).data, 1));
	REQUIRE(update(v, h266_vps(2).data, 0));
	REQUIRE(update(v, h266_vps(2, 63).data, 1) && 1 == v.numOfArrays);
	REQUIRE(update(v, h266_vps(3).data, 1) && 2 == v.numOfArrays);

	REQUIRE(update(v, h266_sps(1, 2, 1).data, 1) && 1 == v.chroma_format_idc);
	REQUIRE(update(v, h266_sps(1, 2, 2).data, 1) && 2 == v.chroma_format_idc && 3 == v.numOfArrays);
	REQUIRE(update(v, h266_sps(1, 2, 2).data, 0));
	REQUIRE(update(v, h266_sps(1, 3, 3).data, 1) && 3 == v.chroma_format_idc && 4 == v.numOfArrays);
	REQUIRE(update(v, h266_sps(2, 3, 1).data, 1) && 1 == v.chroma_format_idc && 5 == v.numOfArrays);

	REQUIRE(update(v, h266_pps(1, 1, 1920, 1080).data, 1) && 1920 == v.max_picture_width && 1080 == v.max_picture_height);
	REQUIRE(update(v, h266_pps(1, 1, 640, 480).data, 1) && 640 == v.max_picture_width && 480 == v.max_picture_height && 6 == v.numOfArrays);
	REQUIRE(update(v, h266_pps(1, 1, 640, 480).data, 0));
	REQUIRE(update(v, h266_pps(1, 1, 65536, 480).data, -1));
	REQUIRE(update(v, h266_pps(1, 1, 640, 65536).data, -1));
	REQUIRE(update(v, h266_pps(1, 2, 65535, 65535).data, 1) && 65535 == v.max_picture_width && 65535 == v.max_picture_height && 7 == v.numOfArrays);
	REQUIRE(update(v, h266_pps(2, 2, 8, 8).data, 1) && 8 == v.max_picture_width && 8 == v.max_picture_height && 8 == v.numOfArrays);
	REQUIRE_INVALID_UE(v, 2, h266_pps(1, 1, 8, 8));

	// a stored parameter set is received again
	std::vector<uint8_t> sps(h266_sps(1, 2, 2).data), pps(h266_pps(1, 1, 640, 480).data);
	REQUIRE(0 == update(&v, &sps[0], sps.size()) && 2 == v.chroma_format_idc && 8 == v.numOfArrays);
	REQUIRE(0 == update(&v, &pps[0], pps.size()) && 640 == v.max_picture_width && 480 == v.max_picture_height && 8 == v.numOfArrays);
}
}

extern "C" void mpeg4_parameter_set_test(void)
{
	ue_test();
	h264_test();
	h265_test();
	h266_test();
}

#if defined(MPEG4_PARAMETER_SET_TEST_MAIN)
int main()
{
	mpeg4_parameter_set_test();
	printf("mpeg4 parameter set test: OK\n");
	return 0;
}
#endif
