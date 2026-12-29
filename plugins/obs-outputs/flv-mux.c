/******************************************************************************
    Copyright (C) 2023 by Lain Bailey <lain@obsproject.com>

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
******************************************************************************/

#include <obs.h>
#include <stdio.h>
#include <util/dstr.h>
#include <util/array-serializer.h>
#include "flv-mux.h"
#include "obs-output-ver.h"
#include "rtmp-helpers.h"

/* TODO: FIXME: this is currently hard-coded to h264 and aac!  ..not that we'll
 * use anything else for a long time. */

//#define DEBUG_TIMESTAMPS
//#define WRITE_FLV_HEADER

#define AUDIODATA_AAC 10.0

#define AUDIO_FRAMETYPE_OFFSET 4
#define VIDEO_FRAMETYPE_OFFSET 4

enum video_frametype_t {
	FT_KEY = 1 << VIDEO_FRAMETYPE_OFFSET,
	FT_INTER = 2 << VIDEO_FRAMETYPE_OFFSET,
};

// Y2023 spec
const uint8_t AUDIO_HEADER_EX = 9 << AUDIO_FRAMETYPE_OFFSET;
enum audio_packet_type_t {
	AUDIO_PACKETTYPE_SEQ_START = 0,
	AUDIO_PACKETTYPE_FRAMES = 1,
	AUDIO_PACKETTYPE_MULTICHANNEL_CONFIG = 4,
	AUDIO_PACKETTYPE_MULTITRACK = 5,
};

const uint8_t FRAME_HEADER_EX = 8 << VIDEO_FRAMETYPE_OFFSET;
enum packet_type_t {
	PACKETTYPE_SEQ_START = 0,
	PACKETTYPE_FRAMES = 1,
	PACKETTYPE_SEQ_END = 2,
	PACKETTYPE_FRAMESX = 3,
	PACKETTYPE_METADATA = 4,
	PACKETTYPE_MPEG2TS_SEQ_START = 5,
	PACKETTYPE_MULTITRACK = 6
};

enum multitrack_type_t {
	MULTITRACKTYPE_ONE_TRACK = 0x00,
	MULTITRACKTYPE_MANY_TRACKS = 0x10,
	MULTITRACKTYPE_MANY_TRACKS_MANY_CODECS = 0x20,
};

enum datatype_t {
	DATA_TYPE_NUMBER = 0,
	DATA_TYPE_STRING = 2,
	DATA_TYPE_OBJECT = 3,
	DATA_TYPE_OBJECT_END = 9,
};

static void s_w4cc(struct serializer *s, enum video_id_t id)
{
	switch (id) {
	case CODEC_NONE:
		assert(0 && "Tried to serialize CODEC_NONE");
		break;

	case CODEC_AV1:
		s_w8(s, 'a');
		s_w8(s, 'v');
		s_w8(s, '0');
		s_w8(s, '1');
		break;
	case CODEC_HEVC:
#ifdef ENABLE_HEVC
		s_w8(s, 'h');
		s_w8(s, 'v');
		s_w8(s, 'c');
		s_w8(s, '1');
		break;
#else
		assert(0);
#endif
	case CODEC_H264:
		s_w8(s, 'a');
		s_w8(s, 'v');
		s_w8(s, 'c');
		s_w8(s, '1');
		break;
	}
}

static void s_wstring(struct serializer *s, const char *str)
{
	size_t len = strlen(str);
	s_wb16(s, (uint16_t)len);
	s_write(s, str, len);
}

static inline void s_wtimestamp(struct serializer *s, int32_t i32)
{
	s_wb24(s, (uint32_t)(i32 & 0xFFFFFF));
	s_w8(s, (uint32_t)(i32 >> 24) & 0x7F);
}

static inline double encoder_bitrate(obs_encoder_t *encoder)
{
	obs_data_t *settings = obs_encoder_get_settings(encoder);
	double bitrate = obs_data_get_double(settings, "bitrate");

	obs_data_release(settings);
	return bitrate;
}

static const double VIDEODATA_AVCVIDEOPACKET = 7.0;
// Additional FLV onMetaData values for Enhanced RTMP/FLV
static const double VIDEODATA_AV1VIDEOPACKET = 1635135537.0; // FourCC "av01"
#ifdef ENABLE_HEVC
static const double VIDEODATA_HEVCVIDEOPACKET = 1752589105.0; // FourCC "hvc1"
#endif

static inline double encoder_video_codec(obs_encoder_t *encoder)
{
	const char *codec = obs_encoder_get_codec(encoder);

	if (strcmp(codec, "h264") == 0)
		return VIDEODATA_AVCVIDEOPACKET;
	if (strcmp(codec, "av1") == 0)
		return VIDEODATA_AV1VIDEOPACKET;
#ifdef ENABLE_HEVC
	if (strcmp(codec, "hevc") == 0)
		return VIDEODATA_HEVCVIDEOPACKET;
#endif

	return 0.0;
}

/*
 * This is based on the position of `duration` and `fileSize` in
 * `build_flv_meta_data` relative to the beginning of the file
 * to allow `write_file_info` to overwrite these two fields once
 * the file is finalized.
 */
#define FLV_INFO_SIZE_OFFSET 58

void write_file_info(FILE *file, int64_t duration_ms, int64_t size)
{
	char buf[64];
	char *enc = buf;
	char *end = enc + sizeof(buf);

	fseek(file, FLV_INFO_SIZE_OFFSET, SEEK_SET);

	enc_num_val(&enc, end, "duration", (double)duration_ms / 1000.0);
	enc_num_val(&enc, end, "fileSize", (double)size);

	fwrite(buf, 1, enc - buf, file);
}

static void build_flv_meta_data(obs_output_t *context, uint8_t **output, size_t *size)
{
	obs_encoder_t *vencoder = obs_output_get_video_encoder(context);
	obs_encoder_t *aencoder = obs_output_get_audio_encoder(context, 0);
	video_t *video = obs_encoder_video(vencoder);
	audio_t *audio = obs_encoder_audio(aencoder);
	const struct video_output_info *voi = video_output_get_info(video);
	char buf[4096];
	char *enc = buf;
	char *end = enc + sizeof(buf);
	struct dstr encoder_name = {0};

	enc_str(&enc, end, "@setDataFrame");
	enc_str(&enc, end, "onMetaData");

	*enc++ = AMF_ECMA_ARRAY;
	enc = AMF_EncodeInt32(enc, end, 20);

	enc_num_val(&enc, end, "duration", 0.0);
	enc_num_val(&enc, end, "fileSize", 0.0);

	enc_num_val(&enc, end, "width", (double)obs_encoder_get_width(vencoder));
	enc_num_val(&enc, end, "height", (double)obs_encoder_get_height(vencoder));

	enc_num_val(&enc, end, "videocodecid", encoder_video_codec(vencoder));
	enc_num_val(&enc, end, "videodatarate", encoder_bitrate(vencoder));
	enc_num_val(&enc, end, "framerate", (double)voi->fps_num / (double)voi->fps_den);

	enc_num_val(&enc, end, "audiocodecid", AUDIODATA_AAC);
	enc_num_val(&enc, end, "audiodatarate", encoder_bitrate(aencoder));
	enc_num_val(&enc, end, "audiosamplerate", (double)obs_encoder_get_sample_rate(aencoder));
	enc_num_val(&enc, end, "audiosamplesize", 16.0);
	enc_num_val(&enc, end, "audiochannels", (double)audio_output_get_channels(audio));

	enc_bool_val(&enc, end, "stereo", audio_output_get_channels(audio) == 2);
	enc_bool_val(&enc, end, "2.1", audio_output_get_channels(audio) == 3);
	enc_bool_val(&enc, end, "3.1", audio_output_get_channels(audio) == 4);
	enc_bool_val(&enc, end, "4.0", audio_output_get_channels(audio) == 4);
	enc_bool_val(&enc, end, "4.1", audio_output_get_channels(audio) == 5);
	enc_bool_val(&enc, end, "5.1", audio_output_get_channels(audio) == 6);
	enc_bool_val(&enc, end, "7.1", audio_output_get_channels(audio) == 8);

	dstr_printf(&encoder_name, "%s (libobs version ", MODULE_NAME);

	dstr_cat(&encoder_name, obs_get_version_string());

	dstr_cat(&encoder_name, ")");

	enc_str_val(&enc, end, "encoder", encoder_name.array);
	dstr_free(&encoder_name);

	*enc++ = 0;
	*enc++ = 0;
	*enc++ = AMF_OBJECT_END;

	*size = enc - buf;
	*output = bmemdup(buf, *size);
}

static inline void write_previous_tag_size_without_header(struct serializer *s, uint32_t header_size)
{
	assert(serializer_get_pos(s) >= header_size);
	assert(serializer_get_pos(s) >= 11);

	/*
	 * From FLV file format specification version 10:
	 * Size of previous [current] tag, including its header.
	 * For FLV version 1 this value is 11 plus the DataSize of
	 * the previous [current] tag.
	 */
	s_wb32(s, (uint32_t)serializer_get_pos(s) - header_size);
}

static inline void write_previous_tag_size(struct serializer *s)
{
	write_previous_tag_size_without_header(s, 0);
}

void flv_meta_data(obs_output_t *context, uint8_t **output, size_t *size, bool write_header)
{
	struct array_output_data data;
	struct serializer s;
	uint8_t *meta_data = NULL;
	size_t meta_data_size;
	uint32_t start_pos;

	array_output_serializer_init(&s, &data);
	build_flv_meta_data(context, &meta_data, &meta_data_size);

	if (write_header) {
		s_write(&s, "FLV", 3);
		s_w8(&s, 1);
		s_w8(&s, 5);
		s_wb32(&s, 9);
		s_wb32(&s, 0);
	}

	start_pos = serializer_get_pos(&s);

	s_w8(&s, RTMP_PACKET_TYPE_INFO);

	s_wb24(&s, (uint32_t)meta_data_size);
	s_wb32(&s, 0);
	s_wb24(&s, 0);

	s_write(&s, meta_data, meta_data_size);

	write_previous_tag_size_without_header(&s, start_pos);

	*output = data.bytes.array;
	*size = data.bytes.num;

	bfree(meta_data);
}

#ifdef DEBUG_TIMESTAMPS
static int32_t last_time = 0;
#endif

static inline void put_u8(uint8_t **p, uint8_t v)
{
	*(*p)++ = v;
}

static inline void put_be24(uint8_t **p, uint32_t v)
{
	uint8_t *dst = *p;
	dst[0] = (uint8_t)(v >> 16);
	dst[1] = (uint8_t)(v >> 8);
	dst[2] = (uint8_t)v;
	*p = dst + 3;
}

static inline void put_be32(uint8_t **p, uint32_t v)
{
	uint8_t *dst = *p;
	dst[0] = (uint8_t)(v >> 24);
	dst[1] = (uint8_t)(v >> 16);
	dst[2] = (uint8_t)(v >> 8);
	dst[3] = (uint8_t)v;
	*p = dst + 4;
}

static inline bool is_valid_audio_codec(enum audio_id_t id)
{
	return id == AUDIO_CODEC_AAC;
}

static inline bool is_valid_video_codec(enum video_id_t id)
{
	switch (id) {
	case CODEC_H264:
	case CODEC_AV1:
		return true;
#ifdef ENABLE_HEVC
	case CODEC_HEVC:
		return true;
#endif
	default:
		return false;
	}
}

static inline void put_a4cc(uint8_t **p, enum audio_id_t id)
{
	switch (id) {
	case AUDIO_CODEC_NONE:
		assert(0 && "Tried to serialize AUDIO_CODEC_NONE");
		break;

	case AUDIO_CODEC_AAC:
		put_u8(p, 'm');
		put_u8(p, 'p');
		put_u8(p, '4');
		put_u8(p, 'a');
		break;
	}
}

static inline void put_4cc(uint8_t **p, enum video_id_t id)
{
	switch (id) {
	case CODEC_NONE:
		assert(0 && "Tried to serialize CODEC_NONE");
		break;

	case CODEC_AV1:
		put_u8(p, 'a');
		put_u8(p, 'v');
		put_u8(p, '0');
		put_u8(p, '1');
		break;
	case CODEC_HEVC:
#ifdef ENABLE_HEVC
		put_u8(p, 'h');
		put_u8(p, 'v');
		put_u8(p, 'c');
		put_u8(p, '1');
		break;
#else
		assert(0);
		break;
#endif
	case CODEC_H264:
		put_u8(p, 'a');
		put_u8(p, 'v');
		put_u8(p, 'c');
		put_u8(p, '1');
		break;
	}
}

static inline void write_flv_tag_envelope(uint8_t *buf, const struct flv_packet_info *info)
{
	uint8_t *p = buf;
	put_u8(&p, info->packet_type);
	put_be24(&p, (uint32_t)info->body_size);
	put_be24(&p, info->timestamp);
	put_u8(&p, (uint8_t)(info->timestamp >> 24));
	put_be24(&p, 0);

	p = buf + 11 + info->body_size;
	put_be32(&p, (uint32_t)(11 + info->body_size));
}

size_t flv_packet_mux_body_size(const struct encoder_packet *packet)
{
	if (!packet->data || !packet->size)
		return 0;

	return packet->size + (packet->type == OBS_ENCODER_VIDEO ? 5 : 2);
}

void flv_packet_mux_write_body(struct encoder_packet *packet, int32_t dts_offset, bool is_header, uint8_t *dst,
			       struct flv_packet_info *info)
{
	uint8_t *p = dst;
	int32_t time_ms = get_ms_time(packet, packet->dts) - dts_offset;

	if (packet->type == OBS_ENCODER_VIDEO) {
		int32_t ct_offset_ms = get_ms_time(packet, packet->pts) - get_ms_time(packet, packet->dts);

#ifdef DEBUG_TIMESTAMPS
		blog(LOG_DEBUG, "Video: %lu", time_ms);
		if (last_time > time_ms)
			blog(LOG_DEBUG, "Non-monotonic");
		last_time = time_ms;
#endif

		/* 5 extra bytes for AVC header */
		put_u8(&p, packet->keyframe ? 0x17 : 0x27);
		put_u8(&p, is_header ? 0 : 1);
		put_be24(&p, (uint32_t)ct_offset_ms);
		memcpy(p, packet->data, packet->size);

		info->packet_type = RTMP_PACKET_TYPE_VIDEO;
		info->timestamp = (uint32_t)time_ms & 0x7FFFFFFFu;
		info->body_size = packet->size + 5;
	} else {
#ifdef DEBUG_TIMESTAMPS
		blog(LOG_DEBUG, "Audio: %lu", time_ms);
		if (last_time > time_ms)
			blog(LOG_DEBUG, "Non-monotonic");
		last_time = time_ms;
#endif

		/* 2 extra bytes for AAC header */
		put_u8(&p, 0xaf);
		put_u8(&p, is_header ? 0 : 1);
		memcpy(p, packet->data, packet->size);

		info->packet_type = RTMP_PACKET_TYPE_AUDIO;
		info->timestamp = (uint32_t)time_ms & 0x7FFFFFFFu;
		info->body_size = packet->size + 2;
	}
}

void flv_packet_mux(struct encoder_packet *packet, int32_t dts_offset, uint8_t **output, size_t *size, bool is_header)
{
	size_t body_size = flv_packet_mux_body_size(packet);
	if (!body_size) {
		*output = NULL;
		*size = 0;
		return;
	}

	size_t total_size = 11 + body_size + 4;
	uint8_t *buf = bmalloc(total_size);
	struct flv_packet_info info;

	flv_packet_mux_write_body(packet, dts_offset, is_header, buf + 11, &info);
	write_flv_tag_envelope(buf, &info);

	*output = buf;
	*size = total_size;
}

static inline int resolve_audio_ex_type(enum flv_audio_ex_kind kind)
{
	return (kind == FLV_AUDIO_EX_START) ? AUDIO_PACKETTYPE_SEQ_START : AUDIO_PACKETTYPE_FRAMES;
}

size_t flv_packet_audio_ex_body_size(const struct encoder_packet *packet, enum audio_id_t codec_id, size_t idx)
{
	if (!packet->data || !packet->size)
		return 0;

	if (!is_valid_audio_codec(codec_id)) {
		assert(0 && "Tried to serialize unsupported audio codec");
		return 0;
	}

	size_t header_metadata_size = 5; // w8+wa4cc
	if (idx > 0)
		header_metadata_size += 2; // w8+w8

	return packet->size + header_metadata_size;
}

void flv_packet_audio_ex_write_body(struct encoder_packet *packet, enum audio_id_t codec_id, int32_t dts_offset,
				    enum flv_audio_ex_kind kind, size_t idx, uint8_t *dst, struct flv_packet_info *info)
{
	assert(packet->type == OBS_ENCODER_AUDIO);

	int type = resolve_audio_ex_type(kind);
	int32_t time_ms = get_ms_time(packet, packet->dts) - dts_offset;
	bool is_multitrack = idx > 0;
	uint8_t *p = dst;

#ifdef DEBUG_TIMESTAMPS
	blog(LOG_DEBUG, "Audio: %lu", time_ms);
	if (last_time > time_ms)
		blog(LOG_DEBUG, "Non-monotonic");
	last_time = time_ms;
#endif

	put_u8(&p, (uint8_t)(AUDIO_HEADER_EX | (is_multitrack ? AUDIO_PACKETTYPE_MULTITRACK : type)));
	if (is_multitrack) {
		put_u8(&p, (uint8_t)(MULTITRACKTYPE_ONE_TRACK | type));
		put_a4cc(&p, codec_id);
		put_u8(&p, (uint8_t)idx);
	} else {
		put_a4cc(&p, codec_id);
	}

	memcpy(p, packet->data, packet->size);
	p += packet->size;

	info->packet_type = RTMP_PACKET_TYPE_AUDIO;
	info->timestamp = (uint32_t)time_ms & 0x7FFFFFFFu;
	info->body_size = (size_t)(p - dst);
}

static void flv_packet_audio_ex(struct encoder_packet *packet, enum audio_id_t codec_id, int32_t dts_offset,
				uint8_t **output, size_t *size, enum flv_audio_ex_kind kind, size_t idx)
{
	assert(packet->type == OBS_ENCODER_AUDIO);

	size_t body_size = flv_packet_audio_ex_body_size(packet, codec_id, idx);
	if (!body_size) {
		*output = NULL;
		*size = 0;
		return;
	}

	size_t total_size = 11 + body_size + 4;
	uint8_t *buf = bmalloc(total_size);
	struct flv_packet_info info;

	flv_packet_audio_ex_write_body(packet, codec_id, dts_offset, kind, idx, buf + 11, &info);
	assert(info.body_size == body_size);
	write_flv_tag_envelope(buf, &info);

	*output = buf;
	*size = 11 + info.body_size + 4;
}

static inline int resolve_video_ex_type(const struct encoder_packet *packet, enum video_id_t codec_id,
					enum flv_video_ex_kind kind)
{
	switch (kind) {
	case FLV_VIDEO_EX_START:
		return PACKETTYPE_SEQ_START;
	case FLV_VIDEO_EX_END:
		return PACKETTYPE_SEQ_END;
	case FLV_VIDEO_EX_FRAMES:
		// PACKETTYPE_FRAMESX is an optimization to avoid sending composition
		// time offsets of 0. See Enhanced RTMP spec.
		if ((codec_id == CODEC_H264 || codec_id == CODEC_HEVC) && packet->dts == packet->pts)
			return PACKETTYPE_FRAMESX;
		return PACKETTYPE_FRAMES;
	}

	return PACKETTYPE_FRAMES;
}

size_t flv_packet_ex_body_size(const struct encoder_packet *packet, enum video_id_t codec_id,
			       enum flv_video_ex_kind kind, size_t idx)
{
	if (!is_valid_video_codec(codec_id)) {
		assert(0 && "Tried to serialize unsupported video codec");
		return 0;
	}

	int type = resolve_video_ex_type(packet, codec_id, kind);
	size_t header_metadata_size = 5; // w8+w4cc

	// 3 extra bytes for composition time offset
	if ((codec_id == CODEC_H264 || codec_id == CODEC_HEVC) && type == PACKETTYPE_FRAMES)
		header_metadata_size += 3; // w24
	if (idx > 0)
		header_metadata_size += 2; // w8+w8

	return packet->size + header_metadata_size;
}

void flv_packet_ex_write_body(struct encoder_packet *packet, enum video_id_t codec_id, int32_t dts_offset,
			      enum flv_video_ex_kind kind, size_t idx, uint8_t *dst, struct flv_packet_info *info)
{
	assert(packet->type == OBS_ENCODER_VIDEO);

	int type = resolve_video_ex_type(packet, codec_id, kind);
	int32_t time_ms = get_ms_time(packet, packet->dts) - dts_offset;
	bool is_multitrack = idx > 0;
	uint8_t frame_type = packet->keyframe ? FT_KEY : FT_INTER;
	uint8_t *p = dst;

	/*
	 * We only explicitly emit trackIds iff idx > 0.
	 * The default trackId is 0.
	 */
	if (is_multitrack) {
		put_u8(&p, (uint8_t)(FRAME_HEADER_EX | PACKETTYPE_MULTITRACK | frame_type));
		put_u8(&p, (uint8_t)(MULTITRACKTYPE_ONE_TRACK | type));
		put_4cc(&p, codec_id);
		// trackId
		put_u8(&p, (uint8_t)idx);
	} else {
		put_u8(&p, (uint8_t)(FRAME_HEADER_EX | type | frame_type));
		put_4cc(&p, codec_id);
	}

	// H.264/HEVC composition time offset
	if ((codec_id == CODEC_H264 || codec_id == CODEC_HEVC) && type == PACKETTYPE_FRAMES) {
		int32_t ct_offset_ms = get_ms_time(packet, packet->pts) - get_ms_time(packet, packet->dts);
		put_be24(&p, (uint32_t)ct_offset_ms);
	}

	// packet data
	if (packet->size) {
		memcpy(p, packet->data, packet->size);
		p += packet->size;
	}

	info->packet_type = RTMP_PACKET_TYPE_VIDEO;
	info->timestamp = (uint32_t)time_ms & 0x7FFFFFFFu;
	info->body_size = (size_t)(p - dst);
}

// Y2023 spec
static void flv_packet_ex(struct encoder_packet *packet, enum video_id_t codec_id, int32_t dts_offset, uint8_t **output,
			  size_t *size, enum flv_video_ex_kind kind, size_t idx)
{
	assert(packet->type == OBS_ENCODER_VIDEO);

	size_t body_size = flv_packet_ex_body_size(packet, codec_id, kind, idx);
	if (!body_size) {
		*output = NULL;
		*size = 0;
		return;
	}

	size_t total_size = 11 + body_size + 4;
	uint8_t *buf = bmalloc(total_size);
	struct flv_packet_info info;

	flv_packet_ex_write_body(packet, codec_id, dts_offset, kind, idx, buf + 11, &info);
	assert(info.body_size == body_size);
	write_flv_tag_envelope(buf, &info);

	*output = buf;
	*size = 11 + info.body_size + 4;
}

void flv_packet_start(struct encoder_packet *packet, enum video_id_t codec, uint8_t **output, size_t *size, size_t idx)
{
	flv_packet_ex(packet, codec, 0, output, size, FLV_VIDEO_EX_START, idx);
}

void flv_packet_frames(struct encoder_packet *packet, enum video_id_t codec, int32_t dts_offset, uint8_t **output,
		       size_t *size, size_t idx)
{
	flv_packet_ex(packet, codec, dts_offset, output, size, FLV_VIDEO_EX_FRAMES, idx);
}

void flv_packet_end(struct encoder_packet *packet, enum video_id_t codec, uint8_t **output, size_t *size, size_t idx)
{
	flv_packet_ex(packet, codec, 0, output, size, FLV_VIDEO_EX_END, idx);
}

void flv_packet_audio_start(struct encoder_packet *packet, enum audio_id_t codec, uint8_t **output, size_t *size,
			    size_t idx)
{
	flv_packet_audio_ex(packet, codec, 0, output, size, FLV_AUDIO_EX_START, idx);
}

void flv_packet_audio_frames(struct encoder_packet *packet, enum audio_id_t codec, int32_t dts_offset, uint8_t **output,
			     size_t *size, size_t idx)
{
	flv_packet_audio_ex(packet, codec, dts_offset, output, size, FLV_AUDIO_EX_FRAMES, idx);
}

void flv_packet_metadata(enum video_id_t codec_id, uint8_t **output, size_t *size, int bits_per_raw_sample,
			 uint8_t color_primaries, int color_trc, int color_space, int min_luminance, int max_luminance,
			 size_t idx)
{
	// metadata array
	struct array_output_data data;
	struct array_output_data metadata;
	struct serializer s;
	array_output_serializer_init(&s, &data);

	// metadata data array
	{
		struct serializer s;
		array_output_serializer_init(&s, &metadata);

		s_w8(&s, DATA_TYPE_STRING);
		s_wstring(&s, "colorInfo");
		s_w8(&s, DATA_TYPE_OBJECT);
		{
			// colorConfig:
			s_wstring(&s, "colorConfig");
			s_w8(&s, DATA_TYPE_OBJECT);
			{
				s_wstring(&s, "bitDepth");
				s_w8(&s, DATA_TYPE_NUMBER);
				s_wbd(&s, bits_per_raw_sample);

				s_wstring(&s, "colorPrimaries");
				s_w8(&s, DATA_TYPE_NUMBER);
				s_wbd(&s, color_primaries);

				s_wstring(&s, "transferCharacteristics");
				s_w8(&s, DATA_TYPE_NUMBER);
				s_wbd(&s, color_trc);

				s_wstring(&s, "matrixCoefficients");
				s_w8(&s, DATA_TYPE_NUMBER);
				s_wbd(&s, color_space);
			}
			s_w8(&s, 0);
			s_w8(&s, 0);
			s_w8(&s, DATA_TYPE_OBJECT_END);

			if (max_luminance != 0) {
				// hdrMdcv
				s_wstring(&s, "hdrMdcv");
				s_w8(&s, DATA_TYPE_OBJECT);
				{
					s_wstring(&s, "maxLuminance");
					s_w8(&s, DATA_TYPE_NUMBER);
					s_wbd(&s, max_luminance);

					s_wstring(&s, "minLuminance");
					s_w8(&s, DATA_TYPE_NUMBER);
					s_wbd(&s, min_luminance);
				}
				s_w8(&s, 0);
				s_w8(&s, 0);
				s_w8(&s, DATA_TYPE_OBJECT_END);
			}
		}
		s_w8(&s, 0);
		s_w8(&s, 0);
		s_w8(&s, DATA_TYPE_OBJECT_END);
	}

	bool is_multitrack = idx > 0;

	// packet head
	// w8+w4cc
	int header_metadata_size = 5;
	if (is_multitrack) {
		// w8+w8
		header_metadata_size += 2;
	}

	s_w8(&s, RTMP_PACKET_TYPE_VIDEO);
	s_wb24(&s, (uint32_t)metadata.bytes.num + header_metadata_size);
	s_wtimestamp(&s, 0);
	s_wb24(&s, 0); // always 0

	// packet ext header
	// these are the 5 extra bytes mentioned above
	s_w8(&s, FRAME_HEADER_EX | (is_multitrack ? PACKETTYPE_MULTITRACK : PACKETTYPE_METADATA));

	/*
	 * We only add explicitly emit trackIds iff idx > 0.
	 * The default trackId is 0.
	 */
	if (is_multitrack) {
		s_w8(&s, (uint8_t)MULTITRACKTYPE_ONE_TRACK | (uint8_t)PACKETTYPE_METADATA);
		s_w4cc(&s, codec_id);
		// trackId
		s_w8(&s, (uint8_t)idx);
	} else {
		s_w4cc(&s, codec_id);
	}

	// packet data
	s_write(&s, metadata.bytes.array, metadata.bytes.num);
	array_output_serializer_free(&metadata); // must be freed

	// packet tail
	write_previous_tag_size(&s);

	*output = data.bytes.array;
	*size = data.bytes.num;
}
