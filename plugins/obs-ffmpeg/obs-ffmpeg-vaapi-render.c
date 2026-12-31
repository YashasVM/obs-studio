#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <drm_fourcc.h>
#include <inttypes.h>
#include <string.h>
#include <unistd.h>

#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <util/darray.h>
#include <util/threading.h>
#include <va/va_drmcommon.h>

#include "obs-ffmpeg-vaapi-render.h"

#define VAAPI_LOG(level, msg, ...) blog(level, "[ffmpeg_source vaapi-dmabuf]: " msg, ##__VA_ARGS__)

/* Bound surfaces held outside the decoder so extra_hw_frames (10) can never starve. */
#define VAAPI_MAX_IN_FLIGHT 6
#define VAAPI_RETIRED_CAP 6

struct vaapi_surface_cache {
	VASurfaceID id;
	gs_texture_t *y;
	gs_texture_t *uv;
	uint32_t y_width;
	uint32_t y_height;
	uint32_t uv_width;
	uint32_t uv_height;
};

struct vaapi_retired_frame {
	GLsync fence;
	AVFrame *frame;
};

struct obs_ffmpeg_vaapi_render {
	/* Cross-thread state. */
	volatile long refs;
	volatile long in_flight;
	volatile long pending_retired;
	volatile bool can_import;
	volatile bool fence_failed;
	volatile bool clear_pool_requested;
	volatile bool shut_down;

	/* Immutable after create(). */
	bool dmabuf_capable;
	char *render_node;

	/* Graphics-context-only state. */
	enum gs_dmabuf_flags dmabuf_flags;
	uint32_t *formats;
	size_t num_formats;
	AVBufferRef *pool;
	DARRAY(struct vaapi_surface_cache) surfaces;
	struct vaapi_retired_frame retired[VAAPI_RETIRED_CAP];
	bool logged_active;
	bool logged_sync_error;
};

struct vaapi_async_frame {
	AVFrame *av_frame;
	struct obs_ffmpeg_vaapi_render *render;
};

static void vaapi_render_addref(struct obs_ffmpeg_vaapi_render *render)
{
	os_atomic_inc_long(&render->refs);
}

void obs_ffmpeg_vaapi_render_release(struct obs_ffmpeg_vaapi_render *render)
{
	if (!render)
		return;
	if (os_atomic_dec_long(&render->refs) == 0) {
		bfree(render->render_node);
		bfree(render);
	}
}

static bool can_import_format(const struct obs_ffmpeg_vaapi_render *render, uint32_t format)
{
	if (!render->num_formats)
		return (render->dmabuf_flags & GS_DMABUF_FLAG_IMPLICIT_MODIFIERS_SUPPORTED) != 0;

	for (size_t i = 0; i < render->num_formats; i++)
		if (render->formats[i] == format)
			return true;
	return false;
}

static bool can_import_modifier(const struct obs_ffmpeg_vaapi_render *render, uint32_t format, uint64_t modifier)
{
	if (!can_import_format(render, format))
		return false;
	if (modifier == DRM_FORMAT_MOD_INVALID)
		return (render->dmabuf_flags & GS_DMABUF_FLAG_IMPLICIT_MODIFIERS_SUPPORTED) != 0;

	uint64_t *modifiers = NULL;
	size_t count = 0;
	bool supported = false;
	if (gs_query_dmabuf_modifiers_for_format(format, &modifiers, &count)) {
		for (size_t i = 0; i < count; i++) {
			if (modifiers[i] == modifier) {
				supported = true;
				break;
			}
		}
	}
	bfree(modifiers);
	return supported;
}

static gs_texture_t *import_layer(const struct obs_ffmpeg_vaapi_render *render, const VADRMPRIMESurfaceDescriptor *desc,
				  uint32_t layer, uint32_t width, uint32_t height, uint32_t format,
				  enum gs_color_format color_format)
{
	const uint32_t object = desc->layers[layer].object_index[0];
	if (desc->layers[layer].num_planes != 1 || object >= desc->num_objects)
		return NULL;

	const uint64_t modifier = desc->objects[object].drm_format_modifier;
	if (!can_import_modifier(render, format, modifier)) {
		VAAPI_LOG(LOG_WARNING, "EGL cannot sample %.4s with modifier 0x%" PRIx64, (const char *)&format,
			  modifier);
		return NULL;
	}

	return gs_texture_create_from_dmabuf(width, height, format, color_format, 1, &desc->objects[object].fd,
					     &desc->layers[layer].pitch[0], &desc->layers[layer].offset[0],
					     modifier == DRM_FORMAT_MOD_INVALID ? NULL : &modifier);
}

static bool import_nv12_surface(const struct obs_ffmpeg_vaapi_render *render, const AVFrame *frame,
				struct vaapi_surface_cache *surface)
{
	const AVHWFramesContext *pool = (const AVHWFramesContext *)frame->hw_frames_ctx->data;
	const AVVAAPIDeviceContext *device = pool->device_ctx->hwctx;
	VADRMPRIMESurfaceDescriptor desc = {0};

	const VAStatus status =
		vaExportSurfaceHandle(device->display, surface->id, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
				      VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS, &desc);
	if (status != VA_STATUS_SUCCESS) {
		VAAPI_LOG(LOG_WARNING, "VAAPI surface export failed (%s), falling back to CPU transfer",
			  vaErrorStr(status));
		return false;
	}

	if (desc.width >= (uint32_t)frame->width && desc.height >= (uint32_t)frame->height &&
	    desc.fourcc == VA_FOURCC_NV12 && desc.num_layers == 2 && desc.layers[0].drm_format == DRM_FORMAT_R8 &&
	    desc.layers[1].drm_format == DRM_FORMAT_GR88) {
		const uint32_t uv_w = (desc.width + 1) / 2;
		const uint32_t uv_h = (desc.height + 1) / 2;
		surface->y = import_layer(render, &desc, 0, desc.width, desc.height, DRM_FORMAT_R8, GS_R8);
		if (surface->y)
			surface->uv = import_layer(render, &desc, 1, uv_w, uv_h, DRM_FORMAT_GR88, GS_R8G8);
		surface->y_width = desc.width;
		surface->y_height = desc.height;
		surface->uv_width = uv_w;
		surface->uv_height = uv_h;
	}

	for (uint32_t i = 0; i < desc.num_objects; i++) {
		if (desc.objects[i].fd >= 0)
			close(desc.objects[i].fd);
	}

	if (!surface->y || !surface->uv) {
		VAAPI_LOG(LOG_WARNING, "Unsupported DMA-BUF export %.4s (%u layers, %ux%u), falling back to CPU",
			  (const char *)&desc.fourcc, desc.num_layers, desc.width, desc.height);
		gs_texture_destroy(surface->y);
		gs_texture_destroy(surface->uv);
		surface->y = NULL;
		surface->uv = NULL;
		return false;
	}

	return true;
}

static void clear_pool(struct obs_ffmpeg_vaapi_render *render)
{
	for (size_t i = 0; i < render->surfaces.num; i++) {
		gs_texture_destroy(render->surfaces.array[i].y);
		gs_texture_destroy(render->surfaces.array[i].uv);
	}
	da_clear(render->surfaces);
	av_buffer_unref(&render->pool);
}

static void free_retired_slot(struct obs_ffmpeg_vaapi_render *render, struct vaapi_retired_frame *slot)
{
	if (slot->fence) {
		glDeleteSync(slot->fence);
		slot->fence = NULL;
	}
	if (slot->frame) {
		av_frame_free(&slot->frame);
		os_atomic_dec_long(&render->in_flight);
		if (os_atomic_load_long(&render->pending_retired) > 0)
			os_atomic_dec_long(&render->pending_retired);
	}
}

static void recover_fence_failure(struct obs_ffmpeg_vaapi_render *render)
{
	glFinish();
	for (size_t i = 0; i < OBS_COUNTOF(render->retired); i++)
		free_retired_slot(render, &render->retired[i]);
	clear_pool(render);
	os_atomic_set_bool(&render->fence_failed, true);
	os_atomic_set_bool(&render->can_import, false);
}

static bool collect_retired(struct obs_ffmpeg_vaapi_render *render)
{
	if (os_atomic_load_long(&render->pending_retired) <= 0)
		return true;

	for (size_t i = 0; i < OBS_COUNTOF(render->retired); i++) {
		struct vaapi_retired_frame *slot = &render->retired[i];
		if (!slot->frame)
			continue;

		const GLenum status = glClientWaitSync(slot->fence, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
		if (status == GL_ALREADY_SIGNALED || status == GL_CONDITION_SATISFIED) {
			free_retired_slot(render, slot);
		} else if (status == GL_WAIT_FAILED) {
			VAAPI_LOG(LOG_WARNING, "GL sync wait failed, falling back to CPU transfer");
			recover_fence_failure(render);
			return false;
		}
	}
	return true;
}

static bool find_render_node_cb(void *opaque, const char *name, uint32_t id)
{
	struct obs_ffmpeg_vaapi_render *render = opaque;
	if (id == 0 && name && strncmp(name, "/dev/dri/renderD", 16) == 0)
		render->render_node = bstrdup(name);
	return false;
}

struct obs_ffmpeg_vaapi_render *obs_ffmpeg_vaapi_render_create(void)
{
	struct obs_ffmpeg_vaapi_render *render = bzalloc(sizeof(*render));
	render->refs = 1;

	if (gs_get_device_type() != GS_DEVICE_OPENGL)
		return render;

	if (!gs_query_dmabuf_capabilities(&render->dmabuf_flags, &render->formats, &render->num_formats))
		return render;

	if (!can_import_format(render, DRM_FORMAT_R8) || !can_import_format(render, DRM_FORMAT_GR88))
		return render;

	gs_enum_adapters(find_render_node_cb, render);
	render->dmabuf_capable = true;
	os_atomic_set_bool(&render->can_import, true);
	return render;
}

void obs_ffmpeg_vaapi_render_shutdown_gl(struct obs_ffmpeg_vaapi_render *render)
{
	if (!render)
		return;

	os_atomic_set_bool(&render->shut_down, true);
	os_atomic_set_bool(&render->can_import, false);

	if (os_atomic_load_long(&render->pending_retired) > 0)
		glFinish();

	for (size_t i = 0; i < OBS_COUNTOF(render->retired); i++)
		free_retired_slot(render, &render->retired[i]);

	clear_pool(render);
	da_free(render->surfaces);
	bfree(render->formats);
	render->formats = NULL;
	render->num_formats = 0;
}

const char *obs_ffmpeg_vaapi_render_node(const struct obs_ffmpeg_vaapi_render *render)
{
	return render ? render->render_node : NULL;
}

bool obs_ffmpeg_vaapi_render_can_import(const struct obs_ffmpeg_vaapi_render *render)
{
	return render && os_atomic_load_bool(&render->can_import) && !os_atomic_load_bool(&render->shut_down);
}

bool obs_ffmpeg_vaapi_render_accepts(const struct obs_ffmpeg_vaapi_render *render, const obs_source_t *source,
				     const AVFrame *hw_frame)
{
	if (!obs_ffmpeg_vaapi_render_can_import(render))
		return false;
	if (!obs_ffmpeg_vaapi_frame_supported(hw_frame))
		return false;
	if (os_atomic_load_long(&render->in_flight) >= VAAPI_MAX_IN_FLIGHT)
		return false;
	if (obs_source_async_needs_cpu_frames(source))
		return false;
	return true;
}

static bool vaapi_acquire_textures(void *data, gs_texture_t *tex[MAX_AV_PLANES], uint32_t tex_width[MAX_AV_PLANES],
				   uint32_t tex_height[MAX_AV_PLANES])
{
	struct vaapi_async_frame *vf = data;
	if (!vf || !vf->av_frame || !vf->render)
		return false;

	struct obs_ffmpeg_vaapi_render *render = vf->render;
	if (os_atomic_load_bool(&render->shut_down) || !os_atomic_load_bool(&render->can_import))
		return false;

	if (!collect_retired(render))
		return false;

	const AVFrame *frame = vf->av_frame;
	if (!frame->hw_frames_ctx || !frame->hw_frames_ctx->data)
		return false;

	if (!render->pool || render->pool->data != frame->hw_frames_ctx->data) {
		clear_pool(render);
		render->pool = av_buffer_ref(frame->hw_frames_ctx);
		if (!render->pool) {
			os_atomic_set_bool(&render->can_import, false);
			return false;
		}
	}

	const VASurfaceID id = (uintptr_t)frame->data[3];
	size_t index = 0;
	for (; index < render->surfaces.num; index++) {
		if (render->surfaces.array[index].id == id)
			break;
	}

	if (index == render->surfaces.num) {
		struct vaapi_surface_cache surface = {.id = id};
		if (!import_nv12_surface(render, frame, &surface)) {
			os_atomic_set_bool(&render->can_import, false);
			return false;
		}
		da_push_back(render->surfaces, &surface);
		if (!render->logged_active) {
			VAAPI_LOG(LOG_INFO, "Zero-copy VAAPI DMA-BUF active (%dx%d visible, %ux%u surface)",
				  frame->width, frame->height, surface.y_width, surface.y_height);
			render->logged_active = true;
		}
	}

	const struct vaapi_surface_cache *cached = &render->surfaces.array[index];
	tex[0] = cached->y;
	tex[1] = cached->uv;
	tex[2] = NULL;
	tex[3] = NULL;
	tex_width[0] = cached->y_width;
	tex_height[0] = cached->y_height;
	tex_width[1] = cached->uv_width;
	tex_height[1] = cached->uv_height;
	return true;
}

static void vaapi_finish_textures(void *data)
{
	struct vaapi_async_frame *vf = data;
	if (!vf || !vf->av_frame || !vf->render)
		return;

	struct obs_ffmpeg_vaapi_render *render = vf->render;
	GLsync fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	if (!fence) {
		VAAPI_LOG(LOG_WARNING, "GL fence creation failed, falling back to CPU transfer");
		recover_fence_failure(render);
		return;
	}

	struct vaapi_retired_frame *free_slot = NULL;
	for (size_t i = 0; i < OBS_COUNTOF(render->retired); i++) {
		if (!render->retired[i].frame) {
			free_slot = &render->retired[i];
			break;
		}
	}

	if (!free_slot) {
		/* Retire one slot synchronously if all slots are busy. */
		struct vaapi_retired_frame *oldest = &render->retired[0];
		const GLenum status = glClientWaitSync(oldest->fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ULL);
		if (status != GL_ALREADY_SIGNALED && status != GL_CONDITION_SATISFIED)
			glFinish();
		free_retired_slot(render, oldest);
		free_slot = oldest;
	}

	free_slot->fence = fence;
	free_slot->frame = vf->av_frame;
	vf->av_frame = NULL;
	os_atomic_inc_long(&render->pending_retired);
}

static bool vaapi_materialize(void *data, struct obs_source_frame *frame)
{
	struct vaapi_async_frame *vf = data;
	if (!vf || !vf->av_frame || !frame || frame->format != VIDEO_FORMAT_NV12 || !frame->data[0] || !frame->data[1])
		return false;

	AVFrame *sw = av_frame_alloc();
	if (!sw)
		return false;

	sw->format = AV_PIX_FMT_NV12;
	const int err = av_hwframe_transfer_data(sw, vf->av_frame, 0);
	if (err < 0 || sw->format != AV_PIX_FMT_NV12 || !sw->data[0] || !sw->data[1]) {
		av_frame_free(&sw);
		return false;
	}

	const uint32_t height = frame->height;
	const uint32_t half_height = (height + 1) / 2;
	const uint32_t y_bytes = frame->width;
	const uint32_t uv_bytes = ((frame->width + 1) / 2) * 2;

	if (frame->linesize[0] < y_bytes || frame->linesize[1] < uv_bytes || sw->linesize[0] < (int)y_bytes ||
	    sw->linesize[1] < (int)uv_bytes) {
		av_frame_free(&sw);
		return false;
	}

	for (uint32_t y = 0; y < height; y++)
		memcpy(frame->data[0] + (size_t)y * frame->linesize[0],
		       sw->data[0] + (size_t)y * (size_t)sw->linesize[0], y_bytes);
	for (uint32_t y = 0; y < half_height; y++)
		memcpy(frame->data[1] + (size_t)y * frame->linesize[1],
		       sw->data[1] + (size_t)y * (size_t)sw->linesize[1], uv_bytes);

	av_frame_free(&sw);
	return true;
}

static void vaapi_release(void *data)
{
	struct vaapi_async_frame *vf = data;
	if (!vf)
		return;

	struct obs_ffmpeg_vaapi_render *render = vf->render;
	if (vf->av_frame) {
		av_frame_free(&vf->av_frame);
		if (render)
			os_atomic_dec_long(&render->in_flight);
	}
	obs_ffmpeg_vaapi_render_release(render);
	bfree(vf);
}

bool obs_ffmpeg_vaapi_render_wrap_frame(struct obs_ffmpeg_vaapi_render *render, const AVFrame *hw_frame,
					struct obs_async_gpu_frame *out_gpu)
{
	if (!render || !hw_frame || !out_gpu)
		return false;
	if (!obs_ffmpeg_vaapi_render_can_import(render) || !obs_ffmpeg_vaapi_frame_supported(hw_frame))
		return false;
	if (os_atomic_load_long(&render->in_flight) >= VAAPI_MAX_IN_FLIGHT)
		return false;

	const AVHWFramesContext *pool = (const AVHWFramesContext *)hw_frame->hw_frames_ctx->data;
	const AVVAAPIDeviceContext *device = pool->device_ctx->hwctx;
	const VAStatus status = vaSyncSurface(device->display, (uintptr_t)hw_frame->data[3]);
	if (status != VA_STATUS_SUCCESS) {
		if (!render->logged_sync_error) {
			VAAPI_LOG(LOG_WARNING, "vaSyncSurface failed (%s), falling back to CPU transfer",
				  vaErrorStr(status));
			render->logged_sync_error = true;
		}
		return false;
	}

	AVFrame *cloned = av_frame_clone(hw_frame);
	if (!cloned)
		return false;

	struct vaapi_async_frame *vf = bzalloc(sizeof(*vf));
	vf->av_frame = cloned;
	vf->render = render;
	vaapi_render_addref(render);
	os_atomic_inc_long(&render->in_flight);

	out_gpu->data = vf;
	out_gpu->acquire_textures = vaapi_acquire_textures;
	out_gpu->finish_textures = vaapi_finish_textures;
	out_gpu->materialize = vaapi_materialize;
	out_gpu->release = vaapi_release;
	return true;
}

void obs_ffmpeg_vaapi_render_request_clear(struct obs_ffmpeg_vaapi_render *render)
{
	if (render)
		os_atomic_set_bool(&render->clear_pool_requested, true);
}

void obs_ffmpeg_vaapi_render_reset(struct obs_ffmpeg_vaapi_render *render)
{
	if (!render)
		return;

	os_atomic_set_bool(&render->clear_pool_requested, true);
	if (render->dmabuf_capable && !os_atomic_load_bool(&render->fence_failed) &&
	    !os_atomic_load_bool(&render->shut_down)) {
		os_atomic_set_bool(&render->can_import, true);
	}
}

void obs_ffmpeg_vaapi_render_tick(struct obs_ffmpeg_vaapi_render *render)
{
	if (!render || os_atomic_load_bool(&render->shut_down))
		return;

	const bool ready_clear = os_atomic_load_bool(&render->clear_pool_requested) &&
				 os_atomic_load_long(&render->in_flight) <= 0;
	if (os_atomic_load_long(&render->pending_retired) <= 0 && !ready_clear)
		return;

	obs_enter_graphics();
	collect_retired(render);
	if (os_atomic_load_bool(&render->clear_pool_requested) && os_atomic_load_long(&render->in_flight) <= 0 &&
	    os_atomic_load_long(&render->pending_retired) <= 0) {
		clear_pool(render);
		os_atomic_set_bool(&render->clear_pool_requested, false);
	}
	obs_leave_graphics();
}
