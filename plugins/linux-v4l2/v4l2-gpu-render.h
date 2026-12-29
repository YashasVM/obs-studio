#pragma once

#include <libavutil/frame.h>
#include <obs-module.h>

struct v4l2_gpu_render;

enum v4l2_present_result {
	V4L2_PRESENTED = 1,
	V4L2_RENDER_BUSY,
	V4L2_IMPORT_FAILED,
	V4L2_SYNC_FAILED,
	V4L2_UNSUPPORTED_COLOR,
	V4L2_UPLOAD_FAILED,
};

/* Thread-safe pure check for GPU shader colorimetry support. */
bool v4l2_gpu_render_supports_color(const AVFrame *frame);

/* All calls below run with the OBS graphics context current. */
struct v4l2_gpu_render *v4l2_gpu_render_create(void);
void v4l2_gpu_render_destroy(struct v4l2_gpu_render *render);
bool v4l2_gpu_render_can_import(const struct v4l2_gpu_render *render);
bool v4l2_gpu_render_pending(const struct v4l2_gpu_render *render);
bool v4l2_gpu_render_collect(struct v4l2_gpu_render *render);
bool v4l2_gpu_render_clear(struct v4l2_gpu_render *render, bool reset_pool);
enum v4l2_present_result v4l2_gpu_render_present(struct v4l2_gpu_render *render, AVFrame **frame);
void v4l2_gpu_render_draw(struct v4l2_gpu_render *render, uint32_t width, uint32_t height);
