#include "mpeg4-hevc.h"
#include "mpeg4-avc.h"
#include <string.h>
#include <assert.h>
#include <errno.h>

#define H265_NAL_BLA_W_LP	16
#define H265_NAL_RSV_IRAP	23
#define H265_NAL_VPS		32
#define H265_NAL_SPS		33
#define H265_NAL_PPS		34
#define H265_NAL_AUD		35
#define H265_NAL_SEI_PREFIX	39
#define H265_NAL_SEI_SUFFIX	40

#define MAX(x, y) ((x) > (y) ? (x) : (y))

#define BIT(ptr, off) (((ptr)[(off) / 8] >> (7 - ((off) % 8))) & 0x01)

#define MAX_RBSP_BYTES 256 // max_sps_luma_bit_depth_offset

struct h265_annexbtomp4_handle_t
{
	struct mpeg4_hevc_t* hevc;
	int errcode;
	int* update; // avc sps/pps update flags
	int* vcl;

	uint8_t* out;
	size_t bytes;
	size_t capacity;
};

struct hevc_sps_info_t
{
	int valid; // 0-can't be parsed, don't use the values
	uint8_t general_profile_space;
	uint8_t general_tier_flag;
	uint8_t general_profile_idc;
	uint32_t general_profile_compatibility_flags;
	uint64_t general_constraint_indicator_flags;
	uint8_t general_level_idc;
	uint8_t chromaFormat;
	uint8_t bitDepthLumaMinus8;
	uint8_t bitDepthChromaMinus8;
};

struct hevc_vps_info_t
{
	struct hevc_sps_info_t ptl; // valid for all values
	uint8_t numTemporalLayers;
	uint8_t temporalIdNested;
};

int mpeg4_h264_read_ue(const uint8_t* data, size_t bytes, size_t* offset, uint32_t* value);

// @param[out] sodb MAX_RBSP_BYTES + 1
static size_t hevc_rbsp_decode(const uint8_t* nalu, size_t bytes, uint8_t* sodb)
{
	size_t i, j;
	for (j = i = 0; i < bytes && i < MAX_RBSP_BYTES; i++)
	{
		if (i + 2 < bytes && 0 == nalu[i] && 0 == nalu[i + 1] && 0x03 == nalu[i + 2])
		{
			sodb[j++] = nalu[i];
			sodb[j++] = nalu[i + 1];
			i += 2;
		}
		else
		{
			sodb[j++] = nalu[i];
		}
	}
	return j;
}

static int hevc_profile_tier_level(const uint8_t* nalu, size_t bytes, uint8_t maxNumSubLayersMinus1, struct hevc_sps_info_t* info)
{
	size_t n;
	uint8_t i;
	uint8_t sub_layer_profile_present_flag[8];
	uint8_t sub_layer_level_present_flag[8];

	if (bytes < 12)
		return -1;

	info->general_profile_space = (nalu[0] >> 6) & 0x03;
	info->general_tier_flag = (nalu[0] >> 5) & 0x01;
	info->general_profile_idc = nalu[0] & 0x1f;

	info->general_profile_compatibility_flags = 0;
	info->general_profile_compatibility_flags |= ((uint32_t)nalu[1]) << 24;
	info->general_profile_compatibility_flags |= ((uint32_t)nalu[2]) << 16;
	info->general_profile_compatibility_flags |= ((uint32_t)nalu[3]) << 8;
	info->general_profile_compatibility_flags |= (uint32_t)nalu[4];

	info->general_constraint_indicator_flags = 0;
	info->general_constraint_indicator_flags |= ((uint64_t)nalu[5]) << 40;
	info->general_constraint_indicator_flags |= ((uint64_t)nalu[6]) << 32;
	info->general_constraint_indicator_flags |= ((uint64_t)nalu[7]) << 24;
	info->general_constraint_indicator_flags |= ((uint64_t)nalu[8]) << 16;
	info->general_constraint_indicator_flags |= ((uint64_t)nalu[9]) << 8;
	info->general_constraint_indicator_flags |= nalu[10];

	info->general_level_idc = nalu[11];
	if (maxNumSubLayersMinus1 < 1)
		return 12;

	if (bytes < 14)
		return -1; // error

	for (i = 0; i < maxNumSubLayersMinus1; i++)
	{
		sub_layer_profile_present_flag[i] = BIT(nalu, 12 * 8 + i * 2);
		sub_layer_level_present_flag[i] = BIT(nalu, 12 * 8 + i * 2 + 1);
	}

	n = 12 + 2;
	for (i = 0; i < maxNumSubLayersMinus1; i++)
	{
		if(sub_layer_profile_present_flag[i])
			n += 11;
		if (sub_layer_level_present_flag[i])
			n += 1;
	}

	return bytes >= n ? (int)n : -1;
}

static void hevc_profile_tier_level_apply(struct mpeg4_hevc_t* hevc, const struct hevc_sps_info_t* info)
{
	hevc->general_profile_space = info->general_profile_space;
	hevc->general_tier_flag = info->general_tier_flag;
	hevc->general_profile_idc = info->general_profile_idc;
	hevc->general_profile_compatibility_flags = info->general_profile_compatibility_flags;
	hevc->general_constraint_indicator_flags = info->general_constraint_indicator_flags;
	hevc->general_level_idc = info->general_level_idc;
}

/// @return 0xFF-unknown id
static uint8_t hevc_vps_id(const uint8_t* rbsp, size_t bytes, struct hevc_vps_info_t* info)
{
	size_t sodb;
	uint8_t ptr[MAX_RBSP_BYTES + 1];
	uint8_t vps_max_sub_layers_minus1;
	uint8_t vps_temporal_id_nesting_flag;

	info->ptl.valid = 0;
	sodb = hevc_rbsp_decode(rbsp, bytes, ptr);
	if (sodb < 3)
		return 0xFF;

	if (sodb >= 16 + 2)
	{
		vps_max_sub_layers_minus1 = (ptr[3] >> 1) & 0x07;
		vps_temporal_id_nesting_flag = ptr[3] & 0x01;
		info->numTemporalLayers = vps_max_sub_layers_minus1 + 1;
		info->temporalIdNested = vps_temporal_id_nesting_flag;
		info->ptl.valid = hevc_profile_tier_level(ptr + 6, sodb - 6, vps_max_sub_layers_minus1, &info->ptl) > 0;
	}

	return ptr[2] >> 4;  // 2-nalu type
}

static void hevc_vps_apply(struct mpeg4_hevc_t* hevc, const struct hevc_vps_info_t* info)
{
	hevc->numTemporalLayers = MAX(hevc->numTemporalLayers, info->numTemporalLayers);
	hevc->temporalIdNested = (hevc->temporalIdNested || info->temporalIdNested) ? 1 : 0;
	hevc_profile_tier_level_apply(hevc, &info->ptl);
}

/// MultiLayerExtSpsFlag: nuh_layer_id > 0 and sps_ext_or_max_sub_layers_minus1 == 7
static int hevc_sps_is_multilayer_ext(const uint8_t* nalu)
{
	return ((nalu[0] & 0x01) || (nalu[1] >> 3)) && 7 == ((nalu[2] >> 1) & 0x07);
}

/// @param[out] layer nuh_layer_id of the enhancement layer SPS, 0-other SPS or unknown id
/// @return 0xFF-unknown id
static uint8_t hevc_sps_id(const uint8_t* rbsp, size_t bytes, struct hevc_sps_info_t* info, uint8_t* vps, uint8_t* layer)
{
	int ptl_bytes;
	size_t n;
	size_t sodb;
	uint32_t sps;
	uint32_t chroma_format;
	uint32_t bit_depth_luma_minus8;
	uint32_t bit_depth_chroma_minus8;
	uint8_t ptr[MAX_RBSP_BYTES + 1];
	uint8_t sps_max_sub_layers_minus1;
	uint8_t conformance_window_flag;
	uint32_t value;

	*vps = 0xFF;
	*layer = 0;
	info->valid = 0;
	sodb = hevc_rbsp_decode(rbsp, bytes, ptr);
	if (sodb < 3)
		return 0xFF;

	// The enhancement layer SPS has no profile_tier_level, sps_seq_parameter_set_id is the next field.
	// It isn't the same SPS as the base layer, and hvcC describes the base layer only.
	// 增强层 SPS 不含 profile_tier_level，后面紧接 sps_seq_parameter_set_id；它不能替换基本层的 SPS，而 hvcC 的各字段只描述基本层。
	if (hevc_sps_is_multilayer_ext(ptr))
	{
		n = 2 * 8 + 4 + 3; // 2-nalu type
		if (mpeg4_h264_read_ue(ptr, sodb, &n, &sps) < 0 || sps >= 16)
			return 0xFF;
		*vps = ptr[2] >> 4;
		*layer = ((ptr[0] & 0x01) << 5) | (ptr[1] >> 3);
		return (uint8_t)sps;
	}

	sps_max_sub_layers_minus1 = (ptr[2] >> 1) & 0x07;  // 2-nalu type
	ptl_bytes = hevc_profile_tier_level(ptr + 3, sodb - 3, sps_max_sub_layers_minus1, info);
	if (ptl_bytes <= 0)
		return 0xFF;

	n = ((size_t)ptl_bytes + 3) * 8;
	if (mpeg4_h264_read_ue(ptr, sodb, &n, &sps) < 0 || sps >= 16)
		return 0xFF;

	*vps = ptr[2] >> 4;
	if (mpeg4_h264_read_ue(ptr, sodb, &n, &chroma_format) < 0 || chroma_format > 3)
		return (uint8_t)sps;
	info->chromaFormat = (uint8_t)chroma_format;
	if (3 == chroma_format)
		n++;
	if (mpeg4_h264_read_ue(ptr, sodb, &n, &value) < 0 // pic_width_in_luma_samples
		|| mpeg4_h264_read_ue(ptr, sodb, &n, &value) < 0 // pic_height_in_luma_samples
		|| n / 8 >= sodb)
		return (uint8_t)sps;
	conformance_window_flag = BIT(ptr, n); n++; // conformance_window_flag
	if (conformance_window_flag)
	{
		if (mpeg4_h264_read_ue(ptr, sodb, &n, &value) < 0 // conf_win_left_offset
			|| mpeg4_h264_read_ue(ptr, sodb, &n, &value) < 0 // conf_win_right_offset
			|| mpeg4_h264_read_ue(ptr, sodb, &n, &value) < 0 // conf_win_top_offset
			|| mpeg4_h264_read_ue(ptr, sodb, &n, &value) < 0) // conf_win_bottom_offset
			return (uint8_t)sps;
	}
	if (mpeg4_h264_read_ue(ptr, sodb, &n, &bit_depth_luma_minus8) < 0
		|| mpeg4_h264_read_ue(ptr, sodb, &n, &bit_depth_chroma_minus8) < 0
		|| bit_depth_luma_minus8 > 8 || bit_depth_chroma_minus8 > 8)
		return (uint8_t)sps;
	// hvcC has only 3 bits for them, so 8(16 bits per sample) is saved as 0
	info->bitDepthLumaMinus8 = (uint8_t)bit_depth_luma_minus8;
	info->bitDepthChromaMinus8 = (uint8_t)bit_depth_chroma_minus8;
	info->valid = 1;

	// TODO: vui_parameters
	//mp4->hevc->min_spatial_segmentation_idc; // min_spatial_segmentation_idc
	return (uint8_t)sps;
}

static void hevc_sps_apply(struct mpeg4_hevc_t* hevc, const struct hevc_sps_info_t* info)
{
	hevc_profile_tier_level_apply(hevc, info);
	hevc->chromaFormat = info->chromaFormat;
	hevc->bitDepthLumaMinus8 = info->bitDepthLumaMinus8;
	hevc->bitDepthChromaMinus8 = info->bitDepthChromaMinus8;
}

/// @return 0xFF-unknown id
static uint8_t hevc_pps_id(const uint8_t* rbsp, size_t bytes, uint8_t* sps)
{
	uint32_t pps;
	uint32_t spsid;
	size_t sodb;
	size_t offset = 2 * 8;  // 2-nalu type
	uint8_t ptr[MAX_RBSP_BYTES + 1];

	*sps = 0xFF;
	sodb = hevc_rbsp_decode(rbsp, bytes, ptr);
	if (mpeg4_h264_read_ue(ptr, sodb, &offset, &pps) < 0
		|| mpeg4_h264_read_ue(ptr, sodb, &offset, &spsid) < 0
		|| pps >= 64 || spsid >= 16)
		return 0xFF;
	*sps = (uint8_t)spsid;
	return (uint8_t)pps;
}

static void mpeg4_hevc_remove(struct mpeg4_hevc_t* hevc, uint8_t* ptr, size_t bytes, const uint8_t* end)
{
	uint8_t i;
	assert(ptr >= hevc->data && ptr + bytes <= end && end <= hevc->data + sizeof(hevc->data));
	memmove(ptr, ptr + bytes, end - ptr - bytes);

	for (i = 0; i < hevc->numOfArrays; i++)
	{
		if (hevc->nalu[i].data > ptr)
			hevc->nalu[i].data -= bytes;
	}
}

static int mpeg4_hevc_update2(struct mpeg4_hevc_t* hevc, int i, const uint8_t* nalu, size_t bytes)
{
	if (bytes == hevc->nalu[i].bytes && 0 == memcmp(nalu, hevc->nalu[i].data, bytes))
		return 0; // do nothing

	if (bytes > hevc->nalu[i].bytes && hevc->off + (bytes - hevc->nalu[i].bytes) > sizeof(hevc->data))
	{
		assert(0);
		return -1; // too big
	}

	mpeg4_hevc_remove(hevc, hevc->nalu[i].data, hevc->nalu[i].bytes, hevc->data + hevc->off);
	hevc->off -= hevc->nalu[i].bytes;

	hevc->nalu[i].data = hevc->data + hevc->off;
	hevc->nalu[i].bytes = (uint16_t)bytes;
	memcpy(hevc->nalu[i].data, nalu, bytes);
	hevc->off += bytes;
	return 1;
}

static int mpeg4_hevc_add(struct mpeg4_hevc_t* hevc, uint8_t type, const uint8_t* nalu, size_t bytes)
{
	// copy new
	assert(hevc->numOfArrays < sizeof(hevc->nalu) / sizeof(hevc->nalu[0]));
	if (hevc->numOfArrays >= sizeof(hevc->nalu) / sizeof(hevc->nalu[0])
		|| hevc->off + bytes > sizeof(hevc->data))
	{
		assert(0);
		return -1;
	}

	hevc->nalu[hevc->numOfArrays].type = type;
	hevc->nalu[hevc->numOfArrays].bytes = (uint16_t)bytes;
	hevc->nalu[hevc->numOfArrays].array_completeness = 1;
	hevc->nalu[hevc->numOfArrays].data = hevc->data + hevc->off;
	memcpy(hevc->nalu[hevc->numOfArrays].data, nalu, bytes);
	hevc->off += bytes;
	++hevc->numOfArrays;
	return 1;
}

static int h265_vps_copy(struct mpeg4_hevc_t* hevc, const uint8_t* nalu, size_t bytes)
{
	int i;
	uint8_t vpsid;
	struct hevc_vps_info_t info;
	struct hevc_vps_info_t info2;

	if (bytes < 3)
		return -1; // invalid length

	vpsid = hevc_vps_id(nalu, bytes, &info);
	if (info.ptl.valid)
		hevc_vps_apply(hevc, &info);

	for (i = 0; i < hevc->numOfArrays; i++)
	{
		if (H265_NAL_VPS == hevc->nalu[i].type && vpsid == hevc_vps_id(hevc->nalu[i].data, hevc->nalu[i].bytes, &info2))
			return mpeg4_hevc_update2(hevc, i, nalu, bytes);
	}

	return mpeg4_hevc_add(hevc, H265_NAL_VPS, nalu, bytes);
}

static int h265_sps_copy(struct mpeg4_hevc_t* hevc, const uint8_t* nalu, size_t bytes)
{
	int i;
	uint8_t spsid;
	uint8_t vpsid, vpsid2;
	uint8_t layer, layer2;
	struct hevc_sps_info_t info;
	struct hevc_sps_info_t info2;

	if (bytes < 3 || (bytes < 13 + 2 && !hevc_sps_is_multilayer_ext(nalu)))
		return -1; // invalid length

	spsid = hevc_sps_id(nalu, bytes, &info, &vpsid, &layer);
	if (info.valid)
		hevc_sps_apply(hevc, &info);

	for (i = 0; i < hevc->numOfArrays; i++)
	{
		if (H265_NAL_SPS == hevc->nalu[i].type && spsid == hevc_sps_id(hevc->nalu[i].data, hevc->nalu[i].bytes, &info2, &vpsid2, &layer2) && vpsid == vpsid2 && layer == layer2)
			return mpeg4_hevc_update2(hevc, i, nalu, bytes);
	}

	return mpeg4_hevc_add(hevc, H265_NAL_SPS, nalu, bytes);
}

static int h265_pps_copy(struct mpeg4_hevc_t* hevc, const uint8_t* nalu, size_t bytes)
{
	int i;
	uint8_t ppsid;
	uint8_t spsid, spsid2;

	if (bytes < 1 + 2)
		return -1; // invalid length

	ppsid = hevc_pps_id(nalu, bytes, &spsid);
	for (i = 0; i < hevc->numOfArrays; i++)
	{
		if (H265_NAL_PPS == hevc->nalu[i].type && ppsid == hevc_pps_id(hevc->nalu[i].data, hevc->nalu[i].bytes, &spsid2) && spsid == spsid2)
			return mpeg4_hevc_update2(hevc, i, nalu, bytes);
	}

	return mpeg4_hevc_add(hevc, H265_NAL_PPS, nalu, bytes);
}

static int h265_sei_clear(struct mpeg4_hevc_t* hevc)
{
	int i;
	for (i = 0; i < hevc->numOfArrays; i++)
	{
		if (H265_NAL_SEI_PREFIX == hevc->nalu[i].type || H265_NAL_SEI_SUFFIX == hevc->nalu[i].type)
		{
			mpeg4_hevc_remove(hevc, hevc->nalu[i].data, hevc->nalu[i].bytes, hevc->data + hevc->off);
			hevc->off -= hevc->nalu[i].bytes;
			if(i + 1 < hevc->numOfArrays)
				memmove(hevc->nalu + i, hevc->nalu + i + 1, sizeof(hevc->nalu[0]) * (hevc->numOfArrays - i - 1));
			--hevc->numOfArrays;
			--i;
		}
	}
	return 0;
}

int mpeg4_hevc_update(struct mpeg4_hevc_t* hevc, const uint8_t* nalu, size_t bytes)
{
	int r;

	switch ((nalu[0] >> 1) & 0x3f)
	{
	case H265_NAL_VPS:
		h265_sei_clear(hevc); // remove all prefix/suffix sei
		r = h265_vps_copy(hevc, nalu, bytes);
		break;

	case H265_NAL_SPS:
		r = h265_sps_copy(hevc, nalu, bytes);
		break;

	case H265_NAL_PPS:
		r = h265_pps_copy(hevc, nalu, bytes);
		break;

#if defined(H265_FILTER_SEI)
	case H265_NAL_SEI_PREFIX:
		r = mpeg4_hevc_add(hevc, H265_NAL_SEI_PREFIX, nalu, bytes);
		break;

	case H265_NAL_SEI_SUFFIX:
		r = mpeg4_hevc_add(hevc, H265_NAL_SEI_SUFFIX, nalu, bytes);
		break;
#endif
	
	default:
		r = 0;
		break;
	}

	return r;
}

static void hevc_handler(void* param, const uint8_t* nalu, size_t bytes)
{
	int r;
	uint8_t nalutype;
	struct h265_annexbtomp4_handle_t* mp4;
	mp4 = (struct h265_annexbtomp4_handle_t*)param;

	if (bytes < 2)
	{
		assert(0);
		return;
	}

	nalutype = (nalu[0] >> 1) & 0x3f;
#if defined(H2645_FILTER_AUD)
	if(H265_NAL_AUD == nalutype)
		return; // ignore AUD
#endif

	r = mpeg4_hevc_update(mp4->hevc, nalu, bytes);
	if (1 == r && mp4->update)
		*mp4->update = 1;
	else if (r < 0)
		mp4->errcode = r;

	// IRAP-1, B/P-2, other-0
	if (mp4->vcl && nalutype < H265_NAL_VPS)
		*mp4->vcl = H265_NAL_BLA_W_LP<=nalutype && nalutype<=H265_NAL_RSV_IRAP ? 1 : 2;

	if (mp4->capacity >= mp4->bytes + bytes + 4)
	{
		mp4->out[mp4->bytes + 0] = (uint8_t)((bytes >> 24) & 0xFF);
		mp4->out[mp4->bytes + 1] = (uint8_t)((bytes >> 16) & 0xFF);
		mp4->out[mp4->bytes + 2] = (uint8_t)((bytes >> 8) & 0xFF);
		mp4->out[mp4->bytes + 3] = (uint8_t)((bytes >> 0) & 0xFF);
		memmove(mp4->out + mp4->bytes + 4, nalu, bytes);
		mp4->bytes += bytes + 4;
	}
	else
	{
		mp4->errcode = -1;
	}
}

int h265_annexbtomp4(struct mpeg4_hevc_t* hevc, const void* data, size_t bytes, void* out, size_t size, int *vcl, int* update)
{
	struct h265_annexbtomp4_handle_t h;
	memset(&h, 0, sizeof(h));
	h.hevc = hevc;
	h.vcl = vcl;
	h.update = update;
	h.out = (uint8_t*)out;
	h.capacity = size;
	if (vcl) *vcl = 0;
	if (update) *update = 0;

//	hevc->numTemporalLayers = 0;
//	hevc->temporalIdNested = 0;
//	hevc->min_spatial_segmentation_idc = 0;
//	hevc->general_profile_compatibility_flags = 0xffffffff;
//	hevc->general_constraint_indicator_flags = 0xffffffffffULL;
//	hevc->chromaFormat = 1; // 4:2:0

	mpeg4_h264_annexb_nalu((const uint8_t*)data, bytes, hevc_handler, &h);
	hevc->configurationVersion = 1;
	hevc->lengthSizeMinusOne = 3; // 4 bytes
	return 0 == h.errcode ? (int)h.bytes : 0;
}

int h265_is_new_access_unit(const uint8_t* nalu, size_t bytes)
{
    enum { NAL_VPS = 32, NAL_SPS = 33, NAL_PPS = 34, NAL_AUD = 35, NAL_PREFIX_SEI = 39, };
    
    uint8_t nal_type;
    uint8_t nuh_layer_id;
    
    if(bytes < 3)
        return 0;
    
    nal_type = (nalu[0] >> 1) & 0x3f;
    nuh_layer_id = ((nalu[0] & 0x01) << 5) | ((nalu[1] >> 3) &0x1F);
    
    // 7.4.2.4.4 Order of NAL units and coded pictures and their association to access units
    if(NAL_VPS == nal_type || NAL_SPS == nal_type || NAL_PPS == nal_type ||
       (nuh_layer_id == 0 && (NAL_AUD == nal_type || NAL_PREFIX_SEI == nal_type || (41 <= nal_type && nal_type <= 44) || (48 <= nal_type && nal_type <= 55))))
        return 1;
        
    // 7.4.2.4.5 Order of VCL NAL units and association to coded pictures
    if (nal_type <= 31)
    {
        //first_slice_segment_in_pic_flag 0x80
        return (nalu[2] & 0x80) ? 1 : 0;
    }
    
    return 0;
}

#if defined(_DEBUG) || defined(DEBUG)
void hevc_annexbtomp4_test(void)
{
	const uint8_t vps[] = { 0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x80, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x78, 0x9d, 0xc0, 0x90 };
	const uint8_t sps[] = { 0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x80, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x78, 0xa0, 0x03, 0xc0, 0x80, 0x32, 0x16, 0x59, 0xde, 0x49, 0x1b, 0x6b, 0x80, 0x40, 0x00, 0x00, 0xfa, 0x00, 0x00, 0x17, 0x70, 0x02 };
	const uint8_t pps[] = { 0x44, 0x01, 0xc1, 0x73, 0xd1, 0x89 };
	const uint8_t annexb[] = { 0x00, 0x00, 0x00, 0x01, 0x4e, 0x01, 0x06, 0x01, 0xd0, 0x80, 0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x80, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x78, 0x9d, 0xc0, 0x90, 0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x80, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x78, 0xa0, 0x03, 0xc0, 0x80, 0x32, 0x16, 0x59, 0xde, 0x49, 0x1b, 0x6b, 0x80, 0x40, 0x00, 0x00, 0xfa, 0x00, 0x00, 0x17, 0x70, 0x02, 0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xc1, 0x73, 0xd1, 0x89 };
	uint8_t output[512];
	int vcl, update;

	struct mpeg4_hevc_t hevc;
	memset(&hevc, 0, sizeof(hevc));
	assert(h265_annexbtomp4(&hevc, annexb, sizeof(annexb), output, sizeof(output), &vcl, &update) > 0);
	assert(3 == hevc.numOfArrays && vcl == 0 && update == 1);
	assert(hevc.nalu[0].bytes == sizeof(vps) && 0 == memcmp(hevc.nalu[0].data, vps, sizeof(vps)));
	assert(hevc.nalu[1].bytes == sizeof(sps) && 0 == memcmp(hevc.nalu[1].data, sps, sizeof(sps)));
	assert(hevc.nalu[2].bytes == sizeof(pps) && 0 == memcmp(hevc.nalu[2].data, pps, sizeof(pps)));
}
#endif
