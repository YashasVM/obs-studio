#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <drm_fourcc.h>
#include <inttypes.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <va/va_drmcommon.h>
#include <unistd.h>

#include <graphics/vec2.h>
#include <graphics/vec4.h>
#include <util/darray.h>

#include "v4l2-gpu-render.h"

#define blog(level, msg, ...) blog(level, "v4l2-gpu-input: " msg, ##__VA_ARGS__)

enum surface_layout {
	SURFACE_NV12 = 1,
	SURFACE_YUYV,
};

struct surface_texture {
	VASurfaceID id;
	enum surface_layout layout;
	gs_texture_t *image;
	gs_texture_t *chroma;
};

struct retired_surface {
	GLsync fence;
	AVFrame *frame;
};

struct v4l2_gpu_render {
	gs_effect_t *effect;
	gs_eparam_t *image;
	gs_eparam_t *chroma;
	gs_eparam_t *luma_scale;
	gs_eparam_t *chroma_scale;
	gs_eparam_t *visible_width;
	gs_eparam_t *packed_width;
	gs_eparam_t *linear_srgb;
	gs_eparam_t *color_rows[3];

	enum gs_dmabuf_flags dmabuf_flags;
	uint32_t *formats;
	size_t num_formats;
	bool can_import;

	AVBufferRef *pool;
	DARRAY(struct surface_texture) surfaces;
	struct retired_surface retired[3];
	AVFrame *current;
	size_t current_index;
	bool sampled;
	bool ready;
	gs_texture_t *software;
};

static bool can_import_format(const struct v4l2_gpu_render *render, uint32_t format)
{
	/* Older EGL can advertise implicit import without a format query. */
	if (!render->num_formats)
		return render->dmabuf_flags & GS_DMABUF_FLAG_IMPLICIT_MODIFIERS_SUPPORTED;

	for (size_t i = 0; i < render->num_formats; i++)
		if (render->formats[i] == format)
			return true;
	return false;
}

static bool can_import_modifier(const struct v4l2_gpu_render *render, uint32_t format, uint64_t modifier)
{
	if (!can_import_format(render, format))
		return false;
	if (modifier == DRM_FORMAT_MOD_INVALID)
		return render->dmabuf_flags & GS_DMABUF_FLAG_IMPLICIT_MODIFIERS_SUPPORTED;

	uint64_t *modifiers = NULL;
	size_t count = 0;
	bool supported = false;
	if (gs_query_dmabuf_modifiers_for_format(format, &modifiers, &count)) {
		/* The graphics backend filters out external-only modifiers. */
		for (size_t i = 0; i < count; i++)
			if (modifiers[i] == modifier)
				supported = true;
	}
	bfree(modifiers);
	return supported;
}

static gs_texture_t *import_layer(const struct v4l2_gpu_render *render, const VADRMPRIMESurfaceDescriptor *desc,
				  uint32_t layer, uint32_t width, uint32_t height, uint32_t format,
				  enum gs_color_format color_format)
{
	const uint32_t object = desc->layers[layer].object_index[0];
	if (desc->layers[layer].num_planes != 1 || object >= desc->num_objects)
		return NULL;

	const uint64_t modifier = desc->objects[object].drm_format_modifier;
	if (!can_import_modifier(render, format, modifier)) {
		blog(LOG_WARNING, "EGL cannot sample %.4s with modifier 0x%" PRIx64, (const char *)&format, modifier);
		return NULL;
	}

	return gs_texture_create_from_dmabuf(width, height, format, color_format, 1, &desc->objects[object].fd,
					     &desc->layers[layer].pitch[0], &desc->layers[layer].offset[0],
					     modifier == DRM_FORMAT_MOD_INVALID ? NULL : &modifier);
}

static bool import_surface(const struct v4l2_gpu_render *render, const AVFrame *frame, struct surface_texture *surface)
{
	const AVHWFramesContext *pool = (const AVHWFramesContext *)frame->hw_frames_ctx->data;
	const AVVAAPIDeviceContext *device = pool->device_ctx->hwctx;
	VADRMPRIMESurfaceDescriptor desc = {0};
	const VAStatus status =
		vaExportSurfaceHandle(device->display, surface->id, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
				      VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS, &desc);
	if (status != VA_STATUS_SUCCESS) {
		blog(LOG_WARNING, "VAAPI surface export failed (%s)", vaErrorStr(status));
		return false;
	}

	if (desc.width >= (uint32_t)frame->width && desc.height >= (uint32_t)frame->height) {
		if (desc.fourcc == VA_FOURCC_NV12 && desc.num_layers == 2 &&
		    desc.layers[0].drm_format == DRM_FORMAT_R8 && desc.layers[1].drm_format == DRM_FORMAT_GR88) {
			surface->layout = SURFACE_NV12;
			surface->image = import_layer(render, &desc, 0, desc.width, desc.height, DRM_FORMAT_R8, GS_R8);
			if (surface->image)
				surface->chroma = import_layer(render, &desc, 1, (desc.width + 1) / 2,
							       (desc.height + 1) / 2, DRM_FORMAT_GR88, GS_R8G8);
		} else if (desc.fourcc == VA_FOURCC_YUY2 && desc.num_layers == 1 &&
			   desc.layers[0].drm_format == DRM_FORMAT_YUYV && !(desc.width & 1)) {
			surface->layout = SURFACE_YUYV;
			/* Four bytes per texel, in memory order Y0 U Y1 V. A
			 * native YUYV import may require GL_TEXTURE_EXTERNAL_OES. */
			surface->image = import_layer(render, &desc, 0, desc.width / 2, desc.height,
						      DRM_FORMAT_ABGR8888, GS_RGBA);
		}
	}

	for (uint32_t i = 0; i < desc.num_objects; i++)
		close(desc.objects[i].fd);

	if (!surface->image || (surface->layout == SURFACE_NV12 && !surface->chroma)) {
		blog(LOG_WARNING, "Unsupported DMA-BUF export %.4s (%u layers)", (const char *)&desc.fourcc,
		     desc.num_layers);
		gs_texture_destroy(surface->image);
		gs_texture_destroy(surface->chroma);
		return false;
	}

	return true;
}

static void clear_pool(struct v4l2_gpu_render *render)
{
	for (size_t i = 0; i < render->surfaces.num; i++) {
		gs_texture_destroy(render->surfaces.array[i].image);
		gs_texture_destroy(render->surfaces.array[i].chroma);
	}
	da_clear(render->surfaces);
	av_buffer_unref(&render->pool);
}

struct v4l2_gpu_render *v4l2_gpu_render_create(void)
{
	struct v4l2_gpu_render *render = bzalloc(sizeof(*render));
	if (gs_get_device_type() != GS_DEVICE_OPENGL)
		return render;

	/* GL sync objects are core in OpenGL 3.2, which OBS requires. */
	if (!gs_query_dmabuf_capabilities(&render->dmabuf_flags, &render->formats, &render->num_formats))
		return render;
	if (!can_import_format(render, DRM_FORMAT_ABGR8888) &&
	    !(can_import_format(render, DRM_FORMAT_R8) && can_import_format(render, DRM_FORMAT_GR88)))
		return render;

	char *path = obs_module_file("v4l2-gpu.effect");
	if (path)
		render->effect = gs_effect_create_from_file(path, NULL);
	bfree(path);
	if (!render->effect)
		return render;

	render->image = gs_effect_get_param_by_name(render->effect, "image");
	render->chroma = gs_effect_get_param_by_name(render->effect, "chroma");
	render->luma_scale = gs_effect_get_param_by_name(render->effect, "luma_scale");
	render->chroma_scale = gs_effect_get_param_by_name(render->effect, "chroma_scale");
	render->visible_width = gs_effect_get_param_by_name(render->effect, "visible_width");
	render->packed_width = gs_effect_get_param_by_name(render->effect, "packed_width");
	render->linear_srgb = gs_effect_get_param_by_name(render->effect, "linear_srgb");
	render->color_rows[0] = gs_effect_get_param_by_name(render->effect, "color_row0");
	render->color_rows[1] = gs_effect_get_param_by_name(render->effect, "color_row1");
	render->color_rows[2] = gs_effect_get_param_by_name(render->effect, "color_row2");
	render->can_import = true;
	return render;
}

bool v4l2_gpu_render_can_import(const struct v4l2_gpu_render *render)
{
	return render->can_import;
}

bool v4l2_gpu_render_pending(const struct v4l2_gpu_render *render)
{
	for (size_t i = 0; i < OBS_COUNTOF(render->retired); i++)
		if (render->retired[i].frame)
			return true;
	return false;
}

void v4l2_gpu_render_collect(struct v4l2_gpu_render *render)
{
	for (size_t i = 0; i < OBS_COUNTOF(render->retired); i++) {
		struct retired_surface *surface = &render->retired[i];
		if (!surface->frame)
			continue;

		const GLenum status = glClientWaitSync(surface->fence, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
		if (status == GL_ALREADY_SIGNALED || status == GL_CONDITION_SATISFIED) {
			glDeleteSync(surface->fence);
			av_frame_free(&surface->frame);
		}
	}
}

static bool retire_current(struct v4l2_gpu_render *render)
{
	if (!render->sampled) {
		av_frame_free(&render->current);
		return true;
	}

	for (size_t i = 0; i < OBS_COUNTOF(render->retired); i++) {
		struct retired_surface *surface = &render->retired[i];
		if (surface->frame)
			continue;

		/* All OBS draws use this context. Fence the last possible
		 * read before returning the surface to the decoder pool. */
		surface->fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
		if (!surface->fence)
			return false;
		surface->frame = render->current;
		render->current = NULL;
		render->sampled = false;
		return true;
	}
	return false;
}

bool v4l2_gpu_render_clear(struct v4l2_gpu_render *render, bool reset_pool)
{
	render->ready = false;
	if (!retire_current(render))
		return false;

	if (reset_pool)
		clear_pool(render);
	return true;
}

void v4l2_gpu_render_destroy(struct v4l2_gpu_render *render)
{
	if (render->sampled || v4l2_gpu_render_pending(render))
		glFinish();

	for (size_t i = 0; i < OBS_COUNTOF(render->retired); i++) {
		struct retired_surface *surface = &render->retired[i];
		if (surface->frame) {
			glDeleteSync(surface->fence);
			av_frame_free(&surface->frame);
		}
	}
	av_frame_free(&render->current);
	clear_pool(render);
	da_free(render->surfaces);
	gs_texture_destroy(render->software);
	gs_effect_destroy(render->effect);
	bfree(render->formats);
	bfree(render);
}

enum v4l2_present_result v4l2_gpu_render_present(struct v4l2_gpu_render *render, AVFrame **frame)
{
	const AVFrame *next = *frame;
	if (!retire_current(render))
		return V4L2_RENDER_BUSY;

	render->ready = false;
	if (next->format == AV_PIX_FMT_BGRA) {
		if (render->pool)
			clear_pool(render);
		if (!render->software || gs_texture_get_width(render->software) != (uint32_t)next->width ||
		    gs_texture_get_height(render->software) != (uint32_t)next->height) {
			gs_texture_destroy(render->software);
			render->software = gs_texture_create(next->width, next->height, GS_BGRA, 1, NULL, GS_DYNAMIC);
		}
		if (!render->software)
			return V4L2_UPLOAD_FAILED;

		gs_texture_set_image(render->software, next->data[0], next->linesize[0], false);
	} else {
		if (!render->pool || render->pool->data != next->hw_frames_ctx->data) {
			clear_pool(render);
			render->pool = av_buffer_ref(next->hw_frames_ctx);
			if (!render->pool)
				return V4L2_IMPORT_FAILED;
		}
		const VASurfaceID id = (uintptr_t)next->data[3];
		size_t index = 0;
		for (; index < render->surfaces.num; index++)
			if (render->surfaces.array[index].id == id)
				break;

		if (index == render->surfaces.num) {
			struct surface_texture surface = {.id = id};
			if (!import_surface(render, next, &surface))
				return V4L2_IMPORT_FAILED;
			da_push_back(render->surfaces, &surface);
		}
		render->current = *frame;
		*frame = NULL;
		render->current_index = index;
	}
	render->ready = true;
	return V4L2_PRESENTED;
}

void v4l2_gpu_render_draw(struct v4l2_gpu_render *render, uint32_t width, uint32_t height)
{
	if (!render->ready)
		return;

	const bool linear = gs_get_linear_srgb();
	const bool framebuffer_srgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(linear);

	if (render->current) {
		const struct surface_texture *surface = &render->surfaces.array[render->current_index];
		const bool packed = surface->layout == SURFACE_YUYV;
		gs_effect_set_texture(render->image, surface->image);
		gs_effect_set_texture(render->chroma, surface->chroma);
		gs_effect_set_bool(render->linear_srgb, linear);

		const float texture_width = gs_texture_get_width(surface->image);
		const float texture_height = gs_texture_get_height(surface->image);
		struct vec2 scale;
		vec2_set(&scale, width / texture_width, height / texture_height);
		gs_effect_set_vec2(render->luma_scale, &scale);
		if (packed) {
			gs_effect_set_float(render->visible_width, width);
			gs_effect_set_float(render->packed_width, texture_width);
		} else {
			vec2_set(&scale, width / (2.0f * gs_texture_get_width(surface->chroma)),
				 height / (2.0f * gs_texture_get_height(surface->chroma)));
			gs_effect_set_vec2(render->chroma_scale, &scale);
		}

		float matrix[16];
		const enum video_colorspace space = render->current->colorspace == AVCOL_SPC_BT709 ? VIDEO_CS_709
													: VIDEO_CS_601;
		const enum video_range_type range = render->current->color_range == AVCOL_RANGE_JPEG ? VIDEO_RANGE_FULL
												    : VIDEO_RANGE_PARTIAL;
		video_format_get_parameters(space, range, matrix, NULL, NULL);
		for (size_t i = 0; i < OBS_COUNTOF(render->color_rows); i++) {
			struct vec4 row;
			vec4_set(&row, matrix[i * 4], matrix[i * 4 + 1], matrix[i * 4 + 2], matrix[i * 4 + 3]);
			gs_effect_set_vec4(render->color_rows[i], &row);
		}

		while (gs_effect_loop(render->effect, packed ? "DrawYUYV" : "DrawNV12"))
			gs_draw_sprite(surface->image, 0, width, height);
		render->sampled = true;
	} else {
		gs_effect_t *effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
		gs_eparam_t *image = gs_effect_get_param_by_name(effect, "image");
		if (linear)
			gs_effect_set_texture_srgb(image, render->software);
		else
			gs_effect_set_texture(image, render->software);
		while (gs_effect_loop(effect, "Draw"))
			gs_draw_sprite(render->software, 0, width, height);
	}

	gs_enable_framebuffer_srgb(framebuffer_srgb);
}
