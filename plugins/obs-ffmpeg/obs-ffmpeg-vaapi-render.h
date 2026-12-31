#pragma once

#include <obs-module.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>

struct obs_ffmpeg_vaapi_render;

/* Pure check on decoded AVFrame eligibility (8-bit SDR NV12 VAAPI, no top/left crop). */
static inline bool obs_ffmpeg_vaapi_frame_supported(const AVFrame *frame)
{
	if (!frame || frame->format != AV_PIX_FMT_VAAPI)
		return false;
	if (frame->width <= 0 || frame->height <= 0 || (frame->width & 1) || (frame->height & 1))
		return false;
	if (frame->crop_left != 0 || frame->crop_top != 0)
		return false;
	if (!frame->hw_frames_ctx || !frame->hw_frames_ctx->data)
		return false;

	const AVHWFramesContext *ctx = (const AVHWFramesContext *)frame->hw_frames_ctx->data;
	if (ctx->sw_format != AV_PIX_FMT_NV12)
		return false;
	if (!ctx->device_ctx || !ctx->device_ctx->hwctx)
		return false;

	/* Reject HDR / BT.2020 so those keep using the full-featured CPU/HDR path. */
	if (frame->color_trc == AVCOL_TRC_SMPTE2084 || frame->color_trc == AVCOL_TRC_ARIB_STD_B67)
		return false;
	if (frame->colorspace == AVCOL_SPC_BT2020_NCL || frame->colorspace == AVCOL_SPC_BT2020_CL ||
	    frame->color_primaries == AVCOL_PRI_BT2020)
		return false;

	return true;
}

/* Graphics-context lifecycle (call inside obs_enter_graphics / obs_leave_graphics). */
struct obs_ffmpeg_vaapi_render *obs_ffmpeg_vaapi_render_create(void);
void obs_ffmpeg_vaapi_render_shutdown_gl(struct obs_ffmpeg_vaapi_render *render);
void obs_ffmpeg_vaapi_render_release(struct obs_ffmpeg_vaapi_render *render);

/* Thread-safe queries / controls. */
const char *obs_ffmpeg_vaapi_render_node(const struct obs_ffmpeg_vaapi_render *render);
bool obs_ffmpeg_vaapi_render_can_import(const struct obs_ffmpeg_vaapi_render *render);
bool obs_ffmpeg_vaapi_render_accepts(const struct obs_ffmpeg_vaapi_render *render, const obs_source_t *source,
				     const AVFrame *hw_frame);
bool obs_ffmpeg_vaapi_render_wrap_frame(struct obs_ffmpeg_vaapi_render *render, const AVFrame *hw_frame,
					struct obs_async_gpu_frame *out_gpu);

/* Safe from any thread; actual GL teardown happens on the graphics thread in tick(). */
void obs_ffmpeg_vaapi_render_request_clear(struct obs_ffmpeg_vaapi_render *render);
void obs_ffmpeg_vaapi_render_reset(struct obs_ffmpeg_vaapi_render *render);

/* Called from ffmpeg_source_tick (on the graphics thread, outside obs_enter_graphics). */
void obs_ffmpeg_vaapi_render_tick(struct obs_ffmpeg_vaapi_render *render);
