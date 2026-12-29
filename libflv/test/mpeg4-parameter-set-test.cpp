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
	size_t min; // a shorter one is an error
	size_t id; // bytes to read the id
	size_t need; // bytes to read all values
	std::vector<uint8_t> data;
};

size_t nalu_bytes(bits_t bits, size_t bytes)
{
	if (bits.data.size() < bytes * 8)
		bits.fill(bytes * 8 - bits.data.size(), 0);
	return bits.nalu().size();
}

// @param[in] min minimum bytes of the nalu
// @param[in] id minimum rbsp bytes to read the id
// @param[in] need minimum rbsp bytes to read all values
// @param[in] id_bits the bits until the id, 0-all bits
// @param[in] tail the rest of the parameter set, it isn't parsed
nalu_t finish(bits_t bits, size_t min, size_t id = 0, size_t need = 0, size_t id_bits = 0, uint8_t tail = 0)
{
	nalu_t r;
	bits_t head(bits);
	if (id_bits > 0)
		head.data.resize(id_bits);
	r.min = min;
	r.id = nalu_bytes(head, id);
	r.need = nalu_bytes(bits, need);
	r.data = bits.fill(128, tail).fill(8, 1).nalu();
	return r;
}

nalu_t h264_sps(uint32_t id, uint8_t profile = 0x64, uint8_t level = 0x28)
{
	return finish(bits_t().u(8, 0x67).u(8, profile).u(8, 0x10).u(8, level).ue(id), 5);
}

nalu_t h264_pps(uint32_t id, uint32_t sps, uint8_t tail = 0)
{
	return finish(bits_t().u(8, 0x68).ue(id).ue(sps), 2, 0, 0, 0, tail);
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
	return finish(bits, 3, 3, 18, 24);
}

nalu_t h265_sps(const h265_t& v)
{
	bits_t bits;
	const bool ext = v.layer > 0 && 7 == v.sublayers; // sps_ext_or_max_sub_layers_minus1
	bits.u(7, 33).u(6, v.layer).u(3, 1).u(4, v.vps).u(3, v.sublayers);
	if (!ext)
		h265_ptl(bits.u(1, v.nested), v);
	const size_t id = bits.ue(v.sps).data.size();
	bits.ue(v.chroma);
	if (3 == v.chroma)
		bits.u(1, v.plane);
	bits.ue(v.width).ue(1088).u(1, v.window);
	if (v.window)
		bits.ue(0).ue(2).ue(300).ue(4);
	return finish(bits.ue(v.luma8).ue(v.chroma8), ext ? 3 : 15, 0, 0, id);
}

nalu_t h265_pps(uint32_t id, uint32_t sps, uint8_t tail = 0)
{
	return finish(bits_t().u(16, 0x4401).ue(id).ue(sps), 3, 0, 0, 0, tail);
}

nalu_t h266_vps(int id, int layers = 0)
{
	return finish(bits_t().u(16, 0x0071).u(4, id).u(6, layers), 3, 4, 4);
}

nalu_t h266_sps(int id, int vps, int chroma)
{
	return finish(bits_t().u(16, 0x0079).u(4, id).u(4, vps).u(3, 0).u(2, chroma).u(3, 1), 15, 15, 15);
}

nalu_t h266_pps(int id, int sps, uint32_t width, uint32_t height)
{
	return finish(bits_t().u(16, 0x0081).u(6, id).u(4, sps).u(1, 0).ue(width).ue(height), 3, 4, 0, 32);
}

int count(const mpeg4_avc_t& v) { return v.nb_sps + v.nb_pps; }
int count(const mpeg4_hevc_t& v) { return v.numOfArrays; }
int count(const mpeg4_vvc_t& v) { return v.numOfArrays; }
int update(mpeg4_avc_t* v, const uint8_t* data, size_t bytes) { return mpeg4_avc_update(v, data, bytes); }
int update(mpeg4_hevc_t* v, const uint8_t* data, size_t bytes) { return mpeg4_hevc_update(v, data, bytes); }
int update(mpeg4_vvc_t* v, const uint8_t* data, size_t bytes) { return mpeg4_vvc_update(v, data, bytes); }

// the values of avcC/hvcC/vvcC from the parameter sets
std::vector<uint64_t> values(const mpeg4_avc_t&)
{
	return std::vector<uint64_t>(); // only profile/level, before the id
}

std::vector<uint64_t> values(const mpeg4_hevc_t& v)
{
	const uint64_t r[] = { v.general_profile_space, v.general_tier_flag, v.general_profile_idc, v.general_profile_compatibility_flags, v.general_constraint_indicator_flags, v.general_level_idc,
		v.chromaFormat, v.bitDepthLumaMinus8, v.bitDepthChromaMinus8, v.numTemporalLayers, v.temporalIdNested };
	return std::vector<uint64_t>(r, r + sizeof(r) / sizeof(r[0]));
}

std::vector<uint64_t> values(const mpeg4_vvc_t& v)
{
	const uint64_t r[] = { v.chroma_format_idc, v.max_picture_width, v.max_picture_height };
	return std::vector<uint64_t>(r, r + sizeof(r) / sizeof(r[0]));
}

/// @return true if update returns r, and an error/duplicate parameter set changes nothing
template <class T>
bool update(T& v, const std::vector<uint8_t>& data, int r)
{
	static T old;
	memcpy(&old, &v, sizeof(T));
	std::vector<uint8_t> copy(data); // detect overread by ASan
	int n = update(&v, &copy[0], copy.size());
	return n == r && (r > 0 || 0 == memcmp(&old, &v, sizeof(T)));
}

/// @return true if the damaged parameter set is stored, but its values aren't used
template <class T>
bool damaged(T& v, const std::vector<uint8_t>& data, int count2)
{
	const std::vector<uint64_t> old(values(v));
	return update(v, data, 1) && count2 == count(v) && old == values(v);
}

// a parameter set of every truncated length is stored, the values are used only if all of them can be read
// @param[in] stored the same id
template <class T>
void truncated_test(const nalu_t& nalu, const nalu_t& stored)
{
	static T v, all;
	REQUIRE(nalu.min <= nalu.id && nalu.id <= nalu.need && nalu.need < nalu.data.size());
	memset(&all, 0, sizeof(all));
	REQUIRE(update(all, stored.data, 1) && update(all, nalu.data, 1) && 1 == count(all));

	for (size_t i = 1; i <= nalu.data.size(); i++)
	{
		const std::vector<uint8_t> data(nalu.data.begin(), nalu.data.begin() + i);
		memset(&v, 0, sizeof(v));
		if (i < nalu.min)
		{
			// the nalu header of H.265/H.266 has 2 bytes
			REQUIRE((i < 2 && nalu.min != 5 && nalu.min != 2) || update(v, data, -1));
			continue;
		}

		if (i < nalu.need)
			REQUIRE(damaged(v, data, 1));
		else
			REQUIRE(update(v, data, 1) && 1 == count(v));

		// it replaces the stored one only if the id is known
		memset(&v, 0, sizeof(v));
		REQUIRE(update(v, stored.data, 1));
		if (i < nalu.need)
			REQUIRE(damaged(v, data, i < nalu.id ? 2 : 1));
		else
			REQUIRE(update(v, data, 1) && 1 == count(v) && values(all) == values(v));
		REQUIRE(update(v, data, 0));

		// the valid one is used again
		REQUIRE(update(v, stored.data, i < nalu.id ? 0 : 1) && (i < nalu.id ? 2 : 1) == count(v));
	}
}

// emulation prevention bytes at the end of the parsed data
// @param[in] bytes the bytes with all values, without emulation prevention bytes
template <class T>
void tail_test(const std::vector<uint8_t>& nalu, size_t bytes)
{
	static T v, all;
	const uint8_t tail[] = { 0, 0, 3, 1 };
	memset(&all, 0, sizeof(all));
	REQUIRE(update(all, nalu, 1));
	for (size_t i = 240; i < 270; i++)
	{
		std::vector<uint8_t> data(nalu.begin(), nalu.begin() + bytes);
		data.resize(i, 0x55);
		data.insert(data.end(), tail, tail + sizeof(tail));
		memset(&v, 0, sizeof(v));
		REQUIRE(update(v, data, 1) && 1 == count(v) && values(all) == values(v));
	}
}

// hvcC/vvcC with a parameter set of any length, it isn't the same one as a complete parameter set
template <class T>
void short_test(int type, const nalu_t& nalu)
{
	static T v;
	for (size_t i = 0; i < nalu.min; i++)
	{
		memset(&v, 0, sizeof(v));
		v.numOfArrays = 1;
		v.nalu[0].type = (uint8_t)type;
		v.nalu[0].bytes = (uint16_t)i;
		v.nalu[0].data = v.data;
		memcpy(v.data, &nalu.data[0], i);
		v.off = i;
		REQUIRE(update(v, nalu.data, 1) && 2 == count(v));
	}
}

// VPS, SPS and PPS with the same content are different items
template <class T>
void type_test(size_t offset, const uint8_t* header, std::vector<uint8_t> data)
{
	static T v;
	for (int i = 0; i < 9; i++)
	{
		memset(&v, 0, sizeof(v));
		data[offset] = header[i / 3];
		REQUIRE(update(v, data, 1));
		data[offset] = header[i % 3];
		REQUIRE(update(v, data, i / 3 == i % 3 ? 0 : 1) && (i / 3 == i % 3 ? 1 : 2) == count(v));
	}
}

// @param[in] n number of ue(v)
// @param[in] ids number of ue(v) until the id
#define REQUIRE_INVALID_UE(v, n, ids, nalu) \
	for (int i = 0; i <= (n); i++) \
	{ \
		memset(&v, 0, sizeof(v)); \
		REQUIRE(update(v, (nalu).data, 1)); \
		s_invalid_ue = i; \
		const std::vector<uint8_t> data((nalu).data); \
		REQUIRE((n) == i ? 0 == s_invalid_ue : damaged(v, data, i < (ids) ? 2 : 1)); \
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
					REQUIRE(r < 0 && UINT32_MAX == value);
				else
					REQUIRE(0 == r && values[i] == value && bits.data.size() == n);
			}
		}
	}

	// 32 leading zeros don't fit into 32 bits
	uint32_t value;
	size_t n = 0;
	std::vector<uint8_t> data(bits_t().fill(32, 0).fill(40, 1).bytes());
	REQUIRE(mpeg4_h264_read_ue(&data[0], data.size(), &n, &value) < 0 && UINT32_MAX == value);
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
	for (size_t i = 1; i < 5; i++) // too short
	{
		const std::vector<uint8_t> other(h264_sps(0, 0x42, 0x1e).data);
		REQUIRE(update(v, std::vector<uint8_t>(other.begin(), other.begin() + i), -1));
	}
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
	// all SPS with an unreadable id are the same one
	REQUIRE(update(v, bits_t().u(32, 0x67640028).fill(32, 0).fill(64, 1).bytes(), 1) && 4 == v.nb_sps);
	REQUIRE(update(v, bits_t().u(32, 0x67640028).fill(33, 0).fill(64, 1).bytes(), 1) && 4 == v.nb_sps);
	REQUIRE(update(v, h264_sps(0, 0x64, 0x28).data, 0) && update(v, h264_sps(0, 0x42).data, 1) && 4 == v.nb_sps);
	REQUIRE(update(v, bits_t().u(8, 0x68).fill(32, 0).fill(64, 1).bytes(), 1) && 7 == v.nb_pps);
	REQUIRE(update(v, bits_t().u(8, 0x68).fill(32, 0).fill(72, 1).bytes(), 1) && 7 == v.nb_pps);
	REQUIRE(update(v, bits_t().u(8, 0x68).ue(0).fill(32, 0).fill(64, 1).bytes(), 1) && 8 == v.nb_pps);
	REQUIRE(update(v, h264_pps(0, 0).data, 0) && update(v, h264_pps(0, 0, 1).data, 1) && 8 == v.nb_pps);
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
	for (int i = 0; i < 4 * 2 * 2 * 9; i++)
	{
		h = h265();
		h.chroma = i & 3;
		h.plane = (i >> 2) & 1;
		h.window = (i >> 3) & 1;
		h.luma8 = i >> 4;
		h.chroma8 = 8 - h.luma8;
		h.profile = 4;
		memset(&v, 0, sizeof(v));
		REQUIRE(update(v, h265_sps(h).data, 1) && h265_sps_same(v, h));
		REQUIRE_INVALID_UE(v, h.window ? 10 : 6, 1, h265_sps(h));
		h265_t stored(h265());
		stored.sps = h.sps = 15;
		truncated_test<mpeg4_hevc_t>(h265_sps(h), h265_sps(stored));
	}

	// conformance_window_flag at different bits of a byte
	h = h265();
	h.profile = 2;
	for (h.width = 480; h.width <= 7680; h.width *= 2)
		truncated_test<mpeg4_hevc_t>(h265_sps(h), h265_sps(h265()));

	// 16 bits per sample is valid, but hvcC has only 3 bits for it
	uint8_t hvcc[256];
	h = h265();
	h.luma8 = h.chroma8 = 8;
	memset(&v, 0, sizeof(v));
	v.configurationVersion = 1;
	REQUIRE(update(v, h265_sps(h).data, 1) && h265_sps_same(v, h));
	REQUIRE(mpeg4_hevc_decoder_configuration_record_save(&v, hvcc, sizeof(hvcc)) > 23 && 0xF8 == hvcc[17] && 0xF8 == hvcc[18]);

	// limits
	memset(&v, 0, sizeof(v));
	h = h265(); h.sps = 3; REQUIRE(update(v, h265_sps(h).data, 1));
	h = h265(); h.sps = 3; h.chroma = 4; REQUIRE(damaged(v, h265_sps(h).data, 1));
	h = h265(); h.sps = 3; h.chroma = 256; REQUIRE(damaged(v, h265_sps(h).data, 1));
	h = h265(); h.sps = 3; h.luma8 = 9; REQUIRE(damaged(v, h265_sps(h).data, 1));
	h = h265(); h.sps = 3; h.luma8 = 256; REQUIRE(damaged(v, h265_sps(h).data, 1));
	h = h265(); h.sps = 3; h.chroma8 = 9; REQUIRE(damaged(v, h265_sps(h).data, 1));
	h = h265(); h.sps = 3; h.chroma8 = 256; REQUIRE(damaged(v, h265_sps(h).data, 1));
	h = h265(); h.sps = 16; REQUIRE(damaged(v, h265_sps(h).data, 2));
	h = h265(); h.sps = 256; REQUIRE(damaged(v, h265_sps(h).data, 2)); // all SPS with an unknown id are the same one
	h = h265(); h.sps = 256; h.vps = 2; REQUIRE(damaged(v, h265_sps(h).data, 2));

	memset(&v, 0, sizeof(v));
	REQUIRE_INVALID_UE(v, 2, 2, h265_pps(0, 0));
	REQUIRE(damaged(v, h265_pps(64, 0).data, 2));
	REQUIRE(damaged(v, h265_pps(256, 0).data, 2));
	REQUIRE(damaged(v, h265_pps(0, 16).data, 2));
	REQUIRE(damaged(v, h265_pps(0, 256).data, 2));
	memset(&v, 0, sizeof(v));
	REQUIRE(update(v, h265_pps(63, 15).data, 1) && 1 == v.numOfArrays);
	REQUIRE(update(v, h265_pps(63, 15).data, 0));
	REQUIRE(update(v, h265_pps(62, 15).data, 1) && update(v, h265_pps(63, 14).data, 1) && 3 == v.numOfArrays);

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

	h.vps = 3;
	REQUIRE(update(v, h265_sps(h).data, 1) && 6 == v.numOfArrays); // the same id, another VPS
	h.vps = 2;

	// a stored parameter set is received again
	h.sps = 0;
	h.chroma = 2;
	h.profile = 4;
	std::vector<uint8_t> sps(h265_sps(h).data), vps(h265_vps(h).data);
	REQUIRE(0 == update(&v, &sps[0], sps.size()) && 6 == v.numOfArrays && h265_sps_same(v, h));
	v.general_profile_idc = 0;
	REQUIRE(0 == update(&v, &vps[0], vps.size()) && 6 == v.numOfArrays && h265_same(v, h));

	// temporal layers of all VPS
	h = h265();
	h.nested = 0;
	h.sublayers = 2;
	memset(&v, 0, sizeof(v));
	REQUIRE(update(v, h265_vps(h).data, 1) && 3 == v.numTemporalLayers && 0 == v.temporalIdNested);
	REQUIRE(update(v, h265_vps(h265()).data, 1) && 3 == v.numTemporalLayers && 1 == v.temporalIdNested);
	h.sublayers = 3;
	REQUIRE(update(v, h265_vps(h).data, 1) && 4 == v.numTemporalLayers && 1 == v.temporalIdNested);

	// Enhancement layer SPS: sps_ext_or_max_sub_layers_minus1 is 7, without profile_tier_level.
	// It is stored, but hvcC describes the base layer only.
	const int layers[] = { 1, 2, 31, 32, 63 };
	h = h265();
	h.sublayers = 7;
	memset(&v, 0, sizeof(v));
	REQUIRE(update(v, h265_sps(h265()).data, 1));
	for (int k = 0; k < 2; k++) // the same id as the base layer, another id
	{
		for (int i = 0; i < 5; i++)
		{
			h.layer = layers[i];
			h.sps = k * (i + 1);
			REQUIRE(damaged(v, h265_sps(h).data, 2 + k * 5 + i));
		}
	}

	// all of them are repeated by the next key frame
	REQUIRE(update(v, h265_sps(h265()).data, 0));
	for (int i = 0; i < 10; i++)
	{
		h.layer = layers[i % 5];
		h.sps = i / 5 * (i % 5 + 1);
		REQUIRE(update(v, h265_sps(h).data, 0));
	}
	h.width = 640;
	REQUIRE(damaged(v, h265_sps(h).data, 11)); // new content
	REQUIRE(update(v, h265_sps(h265()).data, 0) && h265_sps_same(v, h265()));

	for (int i = 2; i <= 16; i++) // the same id, another VPS
	{
		h.vps = i % 16;
		REQUIRE(damaged(v, h265_sps(h).data, 10 + i));
	}
	h.vps = 1;

	for (h.sps = 0; h.sps < 16; h.sps++)
	{
		h265_t stored(h);
		stored.width = 1920;
		truncated_test<mpeg4_hevc_t>(h265_sps(h), h265_sps(stored));
	}
	memset(&v, 0, sizeof(v));
	h.sps = 0;
	REQUIRE(update(v, h265_sps(h265()).data, 1) && damaged(v, h265_sps(h).data, 2));
	h.sps = 16;
	REQUIRE(damaged(v, h265_sps(h).data, 3)); // unknown id
	h.sps = 17;
	h.layer = 1;
	REQUIRE(damaged(v, h265_sps(h).data, 3));
	h.layer = 0;
	h.sublayers = 0;
	REQUIRE(damaged(v, h265_sps(h).data, 3));

	// other SPS
	for (int i = 0; i < 6; i++)
	{
		h = h265();
		h.layer = i > 0 ? layers[i - 1] : 0;
		h.profile = 2;
		for (h.sublayers = 0; h.sublayers < (h.layer > 0 ? 7 : 8); h.sublayers++)
		{
			std::vector<uint8_t> data(h265_sps(h).data);
			for (int k = 0; k < 2; k++)
			{
				memset(&v, 0, sizeof(v));
				REQUIRE(update(v, h265_sps(h265()).data, 1) && update(v, data, 1) && 1 == count(v) && h265_sps_same(v, h));
				data[1] |= 0x07; // nuh_temporal_id_plus1
			}
		}
	}

	const uint8_t layer1[] = { 0x42, 0x09, 0x0e, 0x82, 0x10, 0x49, 0x24, 0x92, 0x49, 0x24, 0x92, 0x49, 0x24, 0x92, 0x49, 0x24, 0x92, 0x49, 0x20 };
	h = h265();
	h.vps = 0;
	h.sps = 1;
	memset(&v, 0, sizeof(v));
	REQUIRE(update(v, h265_sps(h).data, 1));
	REQUIRE(damaged(v, std::vector<uint8_t>(layer1, layer1 + sizeof(layer1)), 2)); // layer 1, SPS 1
	h.layer = 1;
	h.sublayers = 7;
	REQUIRE(damaged(v, h265_sps(h).data, 2) && 0 == memcmp(v.nalu[1].data, &h265_sps(h).data[0], v.nalu[1].bytes));

	// the free space for new parameter sets doesn't matter
	std::vector<uint8_t> sps0(h265_sps(h265()).data), sps1;
	h = h265();
	h.sps = 1;
	h.chroma = 2;
	sps1 = h265_sps(h).data;
	sps0.resize(2047, 0x55);
	sps1.resize(2047, 0x55);
	memset(&v, 0, sizeof(v));
	REQUIRE(update(v, sps0, 1) && update(v, sps1, 1));
	REQUIRE(0 == update(&v, &sps0[0], sps0.size()) && h265_sps_same(v, h265()));
	REQUIRE(0 == update(&v, &sps1[0], sps1.size()) && h265_sps_same(v, h) && 2 == v.numOfArrays);

	h = h265();
	h.window = 0;
	tail_test<mpeg4_hevc_t>(h265_vps(h).data, h265_vps(h).need);
	tail_test<mpeg4_hevc_t>(h265_sps(h).data, h265_sps(h).need);
	tail_test<mpeg4_hevc_t>(h265_pps(1, 1).data, h265_pps(1, 1).need);
	short_test<mpeg4_hevc_t>(32, h265_vps(h));
	short_test<mpeg4_hevc_t>(33, h265_sps(h));
	short_test<mpeg4_hevc_t>(34, h265_pps(1, 1));

	const uint8_t types[] = { 32 << 1, 33 << 1, 34 << 1 };
	type_test<mpeg4_hevc_t>(0, types, h265_sps(h).data);

	// only 4 bits of VPS are the id
	std::vector<uint8_t> vps1(h265_vps(h).data);
	memset(&v, 0, sizeof(v));
	REQUIRE(update(v, vps1, 1));
	vps1[2] ^= 0x0F;
	REQUIRE(update(v, vps1, 1) && 1 == v.numOfArrays);
	vps1[2] ^= 0x10;
	REQUIRE(update(v, vps1, 1) && 2 == v.numOfArrays);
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
	REQUIRE(damaged(v, h266_pps(1, 1, 65536, 480).data, 6));
	REQUIRE(damaged(v, h266_pps(1, 1, 65536 + 320, 480).data, 6));
	REQUIRE(damaged(v, h266_pps(1, 1, 640, 65536 + 240).data, 6));
	REQUIRE(damaged(v, h266_pps(1, 1, 320, 65536).data, 6));
	REQUIRE(update(v, h266_pps(1, 1, 640, 480).data, 1) && 6 == v.numOfArrays);
	REQUIRE(update(v, h266_pps(1, 2, 65535, 65535).data, 1) && 65535 == v.max_picture_width && 65535 == v.max_picture_height && 7 == v.numOfArrays);
	REQUIRE(update(v, h266_pps(2, 2, 8, 8).data, 1) && 8 == v.max_picture_width && 8 == v.max_picture_height && 8 == v.numOfArrays);

	// a stored parameter set is received again
	std::vector<uint8_t> sps(h266_sps(1, 2, 2).data), pps(h266_pps(1, 1, 640, 480).data);
	REQUIRE(0 == update(&v, &sps[0], sps.size()) && 2 == v.chroma_format_idc && 8 == v.numOfArrays);
	REQUIRE(0 == update(&v, &pps[0], pps.size()) && 640 == v.max_picture_width && 480 == v.max_picture_height && 8 == v.numOfArrays);
	REQUIRE_INVALID_UE(v, 2, 0, h266_pps(1, 1, 8, 8));

	tail_test<mpeg4_vvc_t>(h266_vps(1, 63).data, 4);
	tail_test<mpeg4_vvc_t>(h266_sps(1, 2, 3).data, 4);
	tail_test<mpeg4_vvc_t>(h266_pps(1, 1, 640, 480).data, h266_pps(1, 1, 640, 480).need);
	short_test<mpeg4_vvc_t>(14, h266_vps(1));
	short_test<mpeg4_vvc_t>(15, h266_sps(1, 2, 1));
	short_test<mpeg4_vvc_t>(16, h266_pps(1, 1, 640, 480));
	const uint8_t types[] = { 14 << 3 | 1, 15 << 3 | 1, 16 << 3 | 1 };
	type_test<mpeg4_vvc_t>(1, types, h266_sps(1, 2, 1).data);
}

std::vector<uint8_t> annexb(const std::vector<std::vector<uint8_t> >& nalus)
{
	std::vector<uint8_t> r;
	for (size_t i = 0; i < nalus.size(); i++)
	{
		const uint8_t startcode[] = { 0, 0, 0, 1 };
		r.insert(r.end(), startcode, startcode + 4);
		r.insert(r.end(), nalus[i].begin(), nalus[i].end());
	}
	return r;
}

// the first n bytes, without tailing zero(it isn't a part of the nalu)
std::vector<uint8_t> truncate(const nalu_t& nalu, size_t n)
{
	std::vector<uint8_t> r(nalu.data.begin(), nalu.data.begin() + (n < nalu.data.size() ? n : nalu.data.size()));
	if (0 == r.back())
		r.back() = 1;
	return r;
}

// avcC/hvcC of a stream with damaged parameter sets
void from_nalu_test()
{
	static mpeg4_avc_t avc;
	static mpeg4_hevc_t hevc;
	static uint8_t record[1024], out[1024];
	int vcl, update;

	const nalu_t h264[] = { h264_sps(0), h264_pps(0, 0) };
	for (size_t i = 1; i <= h264[0].data.size(); i++)
	{
		for (size_t j = 1; j <= h264[1].data.size(); j++)
		{
			std::vector<std::vector<uint8_t> > nalus;
			nalus.push_back(truncate(h264[0], i));
			nalus.push_back(truncate(h264[1], j));
			std::vector<uint8_t> data(annexb(nalus));
			const bool ok = i >= 5 && j >= 2;
			memset(&avc, 0, sizeof(avc));
			REQUIRE((ok ? (int)data.size() : 0) == mpeg4_avc_from_nalu(&data[0], data.size(), &avc));
			REQUIRE((i >= 5 ? 1 : 0) == avc.nb_sps && (j >= 2 ? 1 : 0) == avc.nb_pps);
			REQUIRE(!ok || mpeg4_avc_decoder_configuration_record_save(&avc, record, sizeof(record)) > 0);

			// the frame isn't dropped
			const uint8_t idr[] = { 0x65, 0x88, 0x84 };
			nalus.push_back(std::vector<uint8_t>(idr, idr + sizeof(idr)));
			data = annexb(nalus);
			memset(&avc, 0, sizeof(avc));
			REQUIRE((ok ? (int)data.size() : 0) == h264_annexbtomp4(&avc, &data[0], data.size(), out, sizeof(out), &vcl, &update) && 1 == vcl);
			REQUIRE(!ok || 1 == update);
		}
	}

	const nalu_t h265_[] = { h265_vps(h265()), h265_sps(h265()), h265_pps(0, 0) };
	for (int k = 0; k < 3; k++) // the complete one
	{
		const nalu_t& a = h265_[0 == k ? 1 : 0];
		const nalu_t& b = h265_[2 == k ? 1 : 2];
		for (size_t i = 2; i <= a.data.size(); i++)
		{
			for (size_t j = 2; j <= b.data.size(); j++)
			{
				std::vector<std::vector<uint8_t> > nalus;
				nalus.push_back(truncate(a, i));
				nalus.push_back(truncate(b, j));
				nalus.insert(nalus.begin() + k, h265_[k].data);
				std::vector<uint8_t> data(annexb(nalus));
				const int n = 1 + (i >= a.min ? 1 : 0) + (j >= b.min ? 1 : 0);
				memset(&hevc, 0, sizeof(hevc));
				hevc.configurationVersion = 1;
				REQUIRE((n > 1 ? (int)data.size() : 0) == mpeg4_hevc_from_nalu(&data[0], data.size(), &hevc) && n == hevc.numOfArrays);
				REQUIRE(n < 2 || mpeg4_hevc_decoder_configuration_record_save(&hevc, record, sizeof(record)) > 0);

				const uint8_t idr[] = { 0x26, 0x01, 0xaf };
				nalus.push_back(std::vector<uint8_t>(idr, idr + sizeof(idr)));
				data = annexb(nalus);
				memset(&hevc, 0, sizeof(hevc));
				REQUIRE((3 == n ? (int)data.size() : 0) == h265_annexbtomp4(&hevc, &data[0], data.size(), out, sizeof(out), &vcl, &update) && 1 == vcl && 1 == update);
			}
		}
	}
}
}

extern "C" void mpeg4_parameter_set_test(void)
{
	ue_test();
	h264_test();
	h265_test();
	h266_test();
	from_nalu_test();
}

#if defined(MPEG4_PARAMETER_SET_TEST_MAIN)
int main()
{
	mpeg4_parameter_set_test();
	printf("mpeg4 parameter set test: OK\n");
	return 0;
}
#endif
