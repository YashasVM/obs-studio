#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <cmocka.h>
#include <X11/Xlib.h>

#include <obs.h>
#include <obs-nix-platform.h>
#include <util/platform.h>
#include <util/threading.h>

#ifdef HAVE_FFMPEG_AVUTIL
#include <libavutil/buffer.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include "../../plugins/obs-ffmpeg/obs-ffmpeg-vaapi-render.h"
#endif

struct fake_gpu_state {
	volatile long live_frames;
	volatile long materialize_calls;
	volatile long release_calls;
	uint8_t fill_y;
	uint8_t fill_uv;
	bool fail_materialize;
};

struct fake_gpu_frame {
	struct fake_gpu_state *state;
	uint8_t fill_y;
	uint8_t fill_uv;
};

static bool fake_acquire(void *data, gs_texture_t *tex[MAX_AV_PLANES], uint32_t tex_width[MAX_AV_PLANES],
			 uint32_t tex_height[MAX_AV_PLANES])
{
	UNUSED_PARAMETER(data);
	UNUSED_PARAMETER(tex);
	UNUSED_PARAMETER(tex_width);
	UNUSED_PARAMETER(tex_height);
	return false;
}

static void fake_finish(void *data)
{
	UNUSED_PARAMETER(data);
}

static bool fake_materialize(void *data, struct obs_source_frame *frame)
{
	struct fake_gpu_frame *f = data;
	os_atomic_inc_long(&f->state->materialize_calls);
	if (f->state->fail_materialize)
		return false;
	if (!frame || frame->format != VIDEO_FORMAT_NV12 || !frame->data[0] || !frame->data[1])
		return false;

	const uint32_t half_h = (frame->height + 1) / 2;
	const uint32_t uv_w = ((frame->width + 1) / 2) * 2;
	for (uint32_t y = 0; y < frame->height; y++)
		memset(frame->data[0] + (size_t)y * frame->linesize[0], f->fill_y, frame->width);
	for (uint32_t y = 0; y < half_h; y++)
		memset(frame->data[1] + (size_t)y * frame->linesize[1], f->fill_uv, uv_w);
	return true;
}

static void fake_release(void *data)
{
	struct fake_gpu_frame *f = data;
	if (!f)
		return;
	os_atomic_dec_long(&f->state->live_frames);
	os_atomic_inc_long(&f->state->release_calls);
	bfree(f);
}

static struct obs_async_gpu_frame make_gpu_frame(struct fake_gpu_state *state, uint8_t y, uint8_t uv)
{
	struct fake_gpu_frame *f = bzalloc(sizeof(*f));
	f->state = state;
	f->fill_y = y;
	f->fill_uv = uv;
	os_atomic_inc_long(&state->live_frames);

	struct obs_async_gpu_frame gpu = {
		.data = f,
		.acquire_textures = fake_acquire,
		.finish_textures = fake_finish,
		.materialize = fake_materialize,
		.release = fake_release,
	};
	return gpu;
}

static struct obs_source_frame make_nv12_meta(uint32_t w, uint32_t h, uint64_t ts)
{
	struct obs_source_frame frame = {0};
	frame.width = w;
	frame.height = h;
	frame.timestamp = ts;
	frame.format = VIDEO_FORMAT_NV12;
	frame.full_range = false;
	frame.trc = VIDEO_TRC_SRGB;
	video_format_get_parameters_for_format(VIDEO_CS_709, VIDEO_RANGE_PARTIAL, VIDEO_FORMAT_NV12,
					       frame.color_matrix, frame.color_range_min, frame.color_range_max);
	return frame;
}

static const char *dummy_input_get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return "test_async_input";
}

static void *dummy_input_create(obs_data_t *settings, obs_source_t *source)
{
	UNUSED_PARAMETER(settings);
	return source;
}

static void dummy_input_destroy(void *data)
{
	UNUSED_PARAMETER(data);
}

struct test_filter_ctx {
	int frames_seen;
	uint8_t first_y;
	uint8_t first_uv;
};

static const char *dummy_filter_get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return "test_async_cpu_filter";
}

static void *dummy_filter_create(obs_data_t *settings, obs_source_t *source)
{
	UNUSED_PARAMETER(settings);
	UNUSED_PARAMETER(source);
	return bzalloc(sizeof(struct test_filter_ctx));
}

static void dummy_filter_destroy(void *data)
{
	bfree(data);
}

static volatile long g_filter_frames_seen = 0;
static volatile long g_filter_null_pixels = 0;
static volatile long g_filter_last_y = -1;
static volatile long g_filter_last_uv = -1;

static struct obs_source_frame *dummy_filter_video(void *data, struct obs_source_frame *frame)
{
	struct test_filter_ctx *ctx = data;
	ctx->frames_seen++;
	os_atomic_inc_long(&g_filter_frames_seen);
	if (frame && frame->data[0] && frame->data[1]) {
		ctx->first_y = frame->data[0][0];
		ctx->first_uv = frame->data[1][0];
		os_atomic_set_long(&g_filter_last_y, frame->data[0][0]);
		os_atomic_set_long(&g_filter_last_uv, frame->data[1][0]);
	} else {
		os_atomic_inc_long(&g_filter_null_pixels);
	}
	return frame;
}

static const char *dummy_gpu_filter_get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return "test_gpu_filter";
}

static void *dummy_gpu_filter_create(obs_data_t *settings, obs_source_t *source)
{
	UNUSED_PARAMETER(settings);
	return source;
}

static void dummy_gpu_filter_destroy(void *data)
{
	UNUSED_PARAMETER(data);
}

static void dummy_gpu_filter_render(void *data, gs_effect_t *effect)
{
	UNUSED_PARAMETER(data);
	UNUSED_PARAMETER(effect);
}

static void register_test_sources(void)
{
	struct obs_source_info input = {
		.id = "test_async_gpu_input",
		.type = OBS_SOURCE_TYPE_INPUT,
		.output_flags = OBS_SOURCE_ASYNC_VIDEO,
		.get_name = dummy_input_get_name,
		.create = dummy_input_create,
		.destroy = dummy_input_destroy,
	};
	obs_register_source(&input);

	struct obs_source_info cpu_filter = {
		.id = "test_async_cpu_filter",
		.type = OBS_SOURCE_TYPE_FILTER,
		.output_flags = OBS_SOURCE_ASYNC_VIDEO,
		.get_name = dummy_filter_get_name,
		.create = dummy_filter_create,
		.destroy = dummy_filter_destroy,
		.filter_video = dummy_filter_video,
	};
	obs_register_source(&cpu_filter);

	struct obs_source_info gpu_filter = {
		.id = "test_gpu_filter",
		.type = OBS_SOURCE_TYPE_FILTER,
		.output_flags = OBS_SOURCE_VIDEO,
		.get_name = dummy_gpu_filter_get_name,
		.create = dummy_gpu_filter_create,
		.destroy = dummy_gpu_filter_destroy,
		.video_render = dummy_gpu_filter_render,
	};
	obs_register_source(&gpu_filter);
}

static Display *test_x11_display = NULL;

static int setup_obs(void **state)
{
	UNUSED_PARAMETER(state);
	const char *data_path = getenv("OBS_TEST_DATA_PATH");
	if (data_path && *data_path)
		obs_add_data_path(data_path);
	test_x11_display = XOpenDisplay(NULL);
	if (test_x11_display) {
		obs_set_nix_platform(OBS_NIX_PLATFORM_X11_EGL);
		obs_set_nix_platform_display(test_x11_display);
	}
	assert_true(obs_startup("en-US", NULL, NULL));
	register_test_sources();
	return 0;
}

static int teardown_obs(void **state)
{
	UNUSED_PARAMETER(state);
	obs_shutdown();
	if (test_x11_display) {
		XCloseDisplay(test_x11_display);
		test_x11_display = NULL;
	}
	return 0;
}

static void test_gpu_frame_release_on_clear_and_overflow(void **state)
{
	UNUSED_PARAMETER(state);
	struct fake_gpu_state st = {0};

	/* Passing NULL source or NULL frame must still release ownership. */
	struct obs_source_frame meta = make_nv12_meta(64, 64, 1000000);
	struct obs_async_gpu_frame g0 = make_gpu_frame(&st, 10, 20);
	obs_source_output_video_gpu(NULL, &meta, &g0);
	assert_int_equal(st.live_frames, 0);

	obs_source_t *src = obs_source_create_private("test_async_gpu_input", "src_clear", NULL);
	assert_non_null(src);

	struct obs_async_gpu_frame g1 = make_gpu_frame(&st, 11, 21);
	obs_source_output_video_gpu(src, NULL, &g1);
	assert_int_equal(st.live_frames, 0);

	/* Missing finish_textures must be rejected and still release ownership without crashing. */
	meta = make_nv12_meta(64, 64, 2000000);
	struct obs_async_gpu_frame g_nofin = make_gpu_frame(&st, 12, 22);
	g_nofin.finish_textures = NULL;
	obs_source_output_video_gpu(src, &meta, &g_nofin);
	assert_int_equal(st.live_frames, 0);

	/* Push 5 frames, then clear with NULL. */
	for (uint64_t i = 0; i < 5; i++) {
		meta = make_nv12_meta(64, 64, (i + 1) * 33000000ULL);
		struct obs_async_gpu_frame g = make_gpu_frame(&st, (uint8_t)(20 + i), (uint8_t)(128 + i));
		obs_source_output_video_gpu(src, &meta, &g);
	}
	assert_int_equal(st.live_frames, 5);

	obs_source_output_video(src, NULL);
	assert_int_equal(st.live_frames, 0);

	/* Overflow past MAX_ASYNC_FRAMES (30) must release all frames cleanly. */
	for (uint64_t i = 0; i < 35; i++) {
		meta = make_nv12_meta(64, 64, (i + 1) * 33000000ULL);
		struct obs_async_gpu_frame g = make_gpu_frame(&st, 42, 99);
		obs_source_output_video_gpu(src, &meta, &g);
	}
	obs_source_output_video(src, NULL);
	assert_int_equal(st.live_frames, 0);

	/* Resolution change must release prior cached GPU frames. */
	meta = make_nv12_meta(64, 64, 1000000ULL);
	struct obs_async_gpu_frame ga = make_gpu_frame(&st, 50, 60);
	obs_source_output_video_gpu(src, &meta, &ga);
	assert_int_equal(st.live_frames, 1);

	meta = make_nv12_meta(128, 72, 34000000ULL);
	struct obs_async_gpu_frame gb = make_gpu_frame(&st, 51, 61);
	obs_source_output_video_gpu(src, &meta, &gb);
	assert_int_equal(st.live_frames, 1);

	/* Destroying the source while a GPU frame is queued must release it. */
	obs_source_release(src);
	obs_shutdown();
	assert_int_equal(st.live_frames, 0);

	/* Re-startup for subsequent tests. */
	assert_true(obs_startup("en-US", NULL, NULL));
	register_test_sources();
}

static bool try_start_video(void)
{
	struct obs_video_info ovi = {
		.graphics_module = "libobs-opengl",
		.fps_num = 60,
		.fps_den = 1,
		.base_width = 64,
		.base_height = 64,
		.output_width = 64,
		.output_height = 64,
		.output_format = VIDEO_FORMAT_NV12,
		.adapter = 0,
		.gpu_conversion = true,
		.colorspace = VIDEO_CS_709,
		.range = VIDEO_RANGE_PARTIAL,
		.scale_type = OBS_SCALE_BILINEAR,
	};
	return obs_reset_video(&ovi) == OBS_VIDEO_SUCCESS;
}

static bool wait_for_long_at_least(volatile long *val, long target, int timeout_ms)
{
	for (int waited = 0; waited < timeout_ms; waited += 5) {
		if (os_atomic_load_long(val) >= target)
			return true;
		os_sleep_ms(5);
	}
	return os_atomic_load_long(val) >= target;
}

static void test_gpu_frame_materialize_with_video_thread(void **state)
{
	UNUSED_PARAMETER(state);
	if (!try_start_video()) {
		skip();
		return;
	}

	struct fake_gpu_state st = {0};

	obs_source_t *src = obs_source_create_private("test_async_gpu_input", "src_mat", NULL);
	assert_non_null(src);
	obs_source_set_async_unbuffered(src, true);

	/* Attach CPU async filter disabled first: must NOT materialize while disabled. */
	os_atomic_set_long(&g_filter_frames_seen, 0);
	os_atomic_set_long(&g_filter_null_pixels, 0);
	os_atomic_set_long(&g_filter_last_y, -1);
	os_atomic_set_long(&g_filter_last_uv, -1);

	obs_source_t *cpu_f = obs_source_create_private("test_async_cpu_filter", "cf_live", NULL);
	assert_non_null(cpu_f);
	obs_source_set_enabled(cpu_f, false);
	obs_source_filter_add(src, cpu_f);

	struct obs_source_frame meta = make_nv12_meta(32, 16, os_gettime_ns());
	struct obs_async_gpu_frame g_dis = make_gpu_frame(&st, 0x11, 0x22);
	obs_source_output_video_gpu(src, &meta, &g_dis);
	os_sleep_ms(60);
	assert_int_equal(os_atomic_load_long(&st.materialize_calls), 0);
	assert_int_equal(os_atomic_load_long(&g_filter_frames_seen), 0);

	/* Enable filter and verify dispatch materializes right before filter_video under filter_mutex. */
	obs_source_set_enabled(cpu_f, true);
	meta = make_nv12_meta(32, 16, os_gettime_ns() + 1000000ULL);
	struct obs_async_gpu_frame g = make_gpu_frame(&st, 0x5A, 0xA5);
	obs_source_output_video_gpu(src, &meta, &g);

	/* Wait for video thread to materialize g (0x5A) and deliver valid pixels to filter_video. */
	assert_true(wait_for_long_at_least(&g_filter_frames_seen, 1, 2000));
	assert_true(wait_for_long_at_least(&st.materialize_calls, 1, 2000));
	assert_true(wait_for_long_at_least(&st.release_calls, 2, 2000));
	assert_int_equal(os_atomic_load_long(&g_filter_null_pixels), 0);
	assert_int_equal(os_atomic_load_long(&g_filter_last_y), 0x5A);
	assert_int_equal(os_atomic_load_long(&g_filter_last_uv), 0xA5);
	assert_int_equal(st.live_frames, 0);

	struct obs_source_frame *got = obs_source_get_frame(src);
	if (got) {
		assert_int_equal(got->data[0][0], 0x5A);
		assert_int_equal(got->data[1][0], 0xA5);
		obs_source_release_frame(src, got);
	}

	/* If materialize fails inside filter_async_video, filter_video must NOT see NULL/stale pixels. */
	const long seen_before_fail = os_atomic_load_long(&g_filter_frames_seen);
	const long mat_before_fail = os_atomic_load_long(&st.materialize_calls);
	st.fail_materialize = true;
	meta = make_nv12_meta(32, 16, os_gettime_ns() + 2000000ULL);
	struct obs_async_gpu_frame g_fail = make_gpu_frame(&st, 0x99, 0x88);
	obs_source_output_video_gpu(src, &meta, &g_fail);
	assert_true(wait_for_long_at_least(&st.materialize_calls, mat_before_fail + 1, 2000));
	os_sleep_ms(50);
	assert_int_equal(os_atomic_load_long(&g_filter_frames_seen), seen_before_fail);
	assert_int_equal(os_atomic_load_long(&g_filter_null_pixels), 0);
	assert_int_equal(st.live_frames, 0);
	st.fail_materialize = false;

	/* Remove filter, send a regular CPU frame that reuses the cached slot (which started as GPU). */
	obs_source_filter_remove(src, cpu_f);
	obs_source_release(cpu_f);

	const uint64_t cpu_ts = os_gettime_ns() + 1000000ULL;
	struct obs_source_frame cpu_in;
	obs_source_frame_init(&cpu_in, VIDEO_FORMAT_NV12, 32, 16);
	cpu_in.timestamp = cpu_ts;
	memset(cpu_in.data[0], 0x33, cpu_in.linesize[0] * 16);
	memset(cpu_in.data[1], 0x77, cpu_in.linesize[1] * 8);
	obs_source_output_video(src, &cpu_in);
	obs_source_frame_free(&cpu_in);

	got = NULL;
	for (int waited = 0; waited < 2000; waited += 5) {
		struct obs_source_frame *cand = obs_source_get_frame(src);
		if (cand) {
			if (cand->timestamp == cpu_ts) {
				got = cand;
				break;
			}
			obs_source_release_frame(src, cand);
		}
		os_sleep_ms(5);
	}
	assert_non_null(got);
	assert_int_equal(got->data[0][0], 0x33);
	assert_int_equal(got->data[1][0], 0x77);
	obs_source_release_frame(src, got);

	/* Queue another GPU frame without filters, verify obs_source_get_frame() materializes it for external callers. */
	const uint64_t g2_ts = cpu_ts + 33000000ULL;
	meta = make_nv12_meta(32, 16, g2_ts);
	struct obs_async_gpu_frame g2 = make_gpu_frame(&st, 0x6B, 0xB6);
	obs_source_output_video_gpu(src, &meta, &g2);

	got = NULL;
	for (int waited = 0; waited < 2000; waited += 5) {
		struct obs_source_frame *cand = obs_source_get_frame(src);
		if (cand) {
			if (cand->timestamp == g2_ts) {
				got = cand;
				break;
			}
			obs_source_release_frame(src, cand);
		}
		os_sleep_ms(5);
	}
	assert_non_null(got);
	assert_int_equal(st.materialize_calls, mat_before_fail + 2);
	assert_int_equal(st.live_frames, 0);
	assert_non_null(got->data[0]);
	assert_non_null(got->data[1]);
	assert_int_equal(got->data[0][0], 0x6B);
	assert_int_equal(got->data[1][0], 0xB6);
	obs_source_release_frame(src, got);

	obs_source_release(src);
}

struct padded_gpu_frame {
	gs_texture_t *tex_y;
	gs_texture_t *tex_uv;
	uint32_t y_w, y_h, uv_w, uv_h;
	const uint8_t *src_y;
	const uint8_t *src_uv;
	uint32_t vis_w, vis_h;
	bool fail_acquire;
	volatile long acquire_calls;
	volatile long finish_calls;
	volatile long materialize_calls;
	volatile long release_calls;
};

static bool padded_acquire(void *data, gs_texture_t *tex[MAX_AV_PLANES], uint32_t tex_width[MAX_AV_PLANES],
			   uint32_t tex_height[MAX_AV_PLANES])
{
	struct padded_gpu_frame *p = data;
	os_atomic_inc_long(&p->acquire_calls);
	if (p->fail_acquire)
		return false;
	tex[0] = p->tex_y;
	tex[1] = p->tex_uv;
	tex_width[0] = p->y_w;
	tex_height[0] = p->y_h;
	tex_width[1] = p->uv_w;
	tex_height[1] = p->uv_h;
	return true;
}

static void padded_finish(void *data)
{
	struct padded_gpu_frame *p = data;
	os_atomic_inc_long(&p->finish_calls);
}

static bool padded_materialize(void *data, struct obs_source_frame *frame)
{
	struct padded_gpu_frame *p = data;
	os_atomic_inc_long(&p->materialize_calls);
	for (uint32_t y = 0; y < p->vis_h; y++)
		memcpy(frame->data[0] + (size_t)y * frame->linesize[0], p->src_y + (size_t)y * p->vis_w, p->vis_w);
	for (uint32_t y = 0; y < p->vis_h / 2; y++)
		memcpy(frame->data[1] + (size_t)y * frame->linesize[1], p->src_uv + (size_t)y * p->vis_w, p->vis_w);
	return true;
}

static void padded_release(void *data)
{
	struct padded_gpu_frame *p = data;
	os_atomic_inc_long(&p->release_calls);
}

struct render_capture_ctx {
	obs_source_t *src;
	uint32_t w;
	uint32_t h;
	uint8_t *out_rgba;
	volatile long want_capture;
	volatile long done;
};

static void capture_render_cb(void *param, uint32_t cx, uint32_t cy)
{
	UNUSED_PARAMETER(cx);
	UNUSED_PARAMETER(cy);
	struct render_capture_ctx *ctx = param;
	if (!os_atomic_load_long(&ctx->want_capture) || os_atomic_load_long(&ctx->done))
		return;
	if (!obs_source_get_width(ctx->src))
		return;

	gs_texrender_t *tr = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
	gs_stagesurf_t *surf = gs_stagesurface_create(ctx->w, ctx->h, GS_RGBA);
	if (tr && surf) {
		gs_texrender_reset(tr);
		if (gs_texrender_begin(tr, ctx->w, ctx->h)) {
			struct vec4 zero;
			vec4_zero(&zero);
			gs_clear(GS_CLEAR_COLOR, &zero, 0.0f, 0);
			gs_ortho(0.0f, (float)ctx->w, 0.0f, (float)ctx->h, -100.0f, 100.0f);
			obs_source_video_render(ctx->src);
			gs_texrender_end(tr);

			gs_stage_texture(surf, gs_texrender_get_texture(tr));
			uint8_t *mapped = NULL;
			uint32_t linesize = 0;
			if (gs_stagesurface_map(surf, &mapped, &linesize)) {
				for (uint32_t y = 0; y < ctx->h; y++)
					memcpy(ctx->out_rgba + (size_t)y * ctx->w * 4, mapped + (size_t)y * linesize,
					       ctx->w * 4);
				gs_stagesurface_unmap(surf);
				os_atomic_set_long(&ctx->done, 1);
			}
		}
	}
	gs_stagesurface_destroy(surf);
	gs_texrender_destroy(tr);
}

static void render_source_after_output(obs_source_t *src, uint32_t w, uint32_t h, uint8_t *out_rgba,
				       void (*push_fn)(obs_source_t *, void *), void *push_arg)
{
	struct render_capture_ctx ctx = {
		.src = src,
		.w = w,
		.h = h,
		.out_rgba = out_rgba,
		.want_capture = 1,
		.done = 0,
	};
	obs_add_main_render_callback(capture_render_cb, &ctx);
	push_fn(src, push_arg);
	assert_true(wait_for_long_at_least(&ctx.done, 1, 2000));
	obs_remove_main_render_callback(capture_render_cb, &ctx);
}

struct push_cpu_arg {
	const struct obs_source_frame *frame;
};

static void push_cpu_cb(obs_source_t *src, void *arg)
{
	struct push_cpu_arg *a = arg;
	obs_source_output_video(src, a->frame);
}

struct push_gpu_arg {
	const struct obs_source_frame *frame;
	const struct obs_async_gpu_frame *gpu;
};

static void push_gpu_cb(obs_source_t *src, void *arg)
{
	struct push_gpu_arg *a = arg;
	obs_source_output_video_gpu(src, a->frame, a->gpu);
}

static void test_nv12_cropped_shader_pixel_match_and_import_fallback(void **state)
{
	UNUSED_PARAMETER(state);
	/* Video thread is already running from previous test (or start it if skipped). */
	if (!obs_get_video()) {
		if (!try_start_video()) {
			skip();
			return;
		}
	}

	const uint32_t vis_w = 64, vis_h = 48;
	const uint32_t pad_w = 80, pad_h = 64; /* +16 right, +16 bottom coded padding like 1088 vs 1080 */

	uint8_t vis_y[64 * 48];
	uint8_t vis_uv[64 * 24];
	for (uint32_t y = 0; y < vis_h; y++) {
		for (uint32_t x = 0; x < vis_w; x++)
			vis_y[y * vis_w + x] = (uint8_t)(16 + ((x * 3 + y * 4) % 219));
	}
	for (uint32_t y = 0; y < vis_h / 2; y++) {
		for (uint32_t x = 0; x < vis_w / 2; x++) {
			vis_uv[y * vis_w + x * 2 + 0] = (uint8_t)(32 + ((x * 5 + y * 3) % 192));
			vis_uv[y * vis_w + x * 2 + 1] = (uint8_t)(40 + ((x * 2 + y * 7) % 180));
		}
	}

	/* Fill padded buffers with bright sentinel garbage outside visible region. */
	uint8_t pad_y[80 * 64];
	uint8_t pad_uv[80 * 32];
	memset(pad_y, 255, sizeof(pad_y));
	memset(pad_uv, 0, sizeof(pad_uv));
	for (uint32_t y = 0; y < vis_h; y++)
		memcpy(pad_y + y * pad_w, vis_y + y * vis_w, vis_w);
	for (uint32_t y = 0; y < vis_h / 2; y++)
		memcpy(pad_uv + y * pad_w, vis_uv + y * vis_w, vis_w);

	obs_enter_graphics();
	const uint8_t *y_ptr = pad_y;
	const uint8_t *uv_ptr = pad_uv;
	gs_texture_t *tex_y = gs_texture_create(pad_w, pad_h, GS_R8, 1, &y_ptr, 0);
	gs_texture_t *tex_uv = gs_texture_create(pad_w / 2, pad_h / 2, GS_R8G8, 1, &uv_ptr, 0);
	obs_leave_graphics();
	assert_non_null(tex_y);
	assert_non_null(tex_uv);

	const enum video_colorspace spaces[2] = {VIDEO_CS_709, VIDEO_CS_601};
	const enum video_range_type ranges[2] = {VIDEO_RANGE_PARTIAL, VIDEO_RANGE_FULL};

	for (int c = 0; c < 2; c++) {
		obs_source_t *cpu_src = obs_source_create_private("test_async_gpu_input", "cpu_ref", NULL);
		obs_source_t *gpu_src = obs_source_create_private("test_async_gpu_input", "gpu_cmp", NULL);
		obs_source_set_async_unbuffered(cpu_src, true);
		obs_source_set_async_unbuffered(gpu_src, true);

		struct obs_source_frame frame = {0};
		frame.width = vis_w;
		frame.height = vis_h;
		frame.timestamp = os_gettime_ns();
		frame.format = VIDEO_FORMAT_NV12;
		frame.full_range = (ranges[c] == VIDEO_RANGE_FULL);
		frame.trc = VIDEO_TRC_SRGB;
		video_format_get_parameters_for_format(spaces[c], ranges[c], VIDEO_FORMAT_NV12, frame.color_matrix,
						       frame.color_range_min, frame.color_range_max);

		/* 1. Render reference CPU NV12 frame. */
		frame.data[0] = vis_y;
		frame.data[1] = vis_uv;
		frame.linesize[0] = vis_w;
		frame.linesize[1] = vis_w;
		uint8_t ref_rgba[64 * 48 * 4];
		struct push_cpu_arg cpu_arg = {.frame = &frame};
		render_source_after_output(cpu_src, vis_w, vis_h, ref_rgba, push_cpu_cb, &cpu_arg);

		/* 2. Render padded GPU NV12 frame via NV12_Cropped_Reverse. */
		struct padded_gpu_frame pg = {
			.tex_y = tex_y,
			.tex_uv = tex_uv,
			.y_w = pad_w,
			.y_h = pad_h,
			.uv_w = pad_w / 2,
			.uv_h = pad_h / 2,
			.src_y = vis_y,
			.src_uv = vis_uv,
			.vis_w = vis_w,
			.vis_h = vis_h,
			.fail_acquire = false,
		};
		struct obs_async_gpu_frame gpu = {
			.data = &pg,
			.acquire_textures = padded_acquire,
			.finish_textures = padded_finish,
			.materialize = padded_materialize,
			.release = padded_release,
		};
		frame.data[0] = NULL;
		frame.data[1] = NULL;
		uint8_t gpu_rgba[64 * 48 * 4];
		struct push_gpu_arg gpu_arg = {.frame = &frame, .gpu = &gpu};
		render_source_after_output(gpu_src, vis_w, vis_h, gpu_rgba, push_gpu_cb, &gpu_arg);

		assert_int_equal(pg.acquire_calls, 1);
		assert_int_equal(pg.finish_calls, 1);
		assert_int_equal(pg.materialize_calls, 0);
		assert_int_equal(pg.release_calls, 1);

		int max_diff = 0;
		for (size_t i = 0; i < sizeof(ref_rgba); i++) {
			int d = abs((int)ref_rgba[i] - (int)gpu_rgba[i]);
			if (d > max_diff)
				max_diff = d;
		}
		assert_true(max_diff <= 1);

		/* 3. Now simulate acquire_textures failure and verify seamless materialize fallback! */
		obs_source_output_video(gpu_src, NULL);
		struct padded_gpu_frame pg_fail = pg;
		pg_fail.fail_acquire = true;
		pg_fail.acquire_calls = 0;
		pg_fail.finish_calls = 0;
		pg_fail.materialize_calls = 0;
		pg_fail.release_calls = 0;
		gpu.data = &pg_fail;
		frame.timestamp = os_gettime_ns() + 33000000ULL;

		uint8_t fb_rgba[64 * 48 * 4];
		render_source_after_output(gpu_src, vis_w, vis_h, fb_rgba, push_gpu_cb, &gpu_arg);
		assert_int_equal(pg_fail.acquire_calls, 1);
		assert_int_equal(pg_fail.finish_calls, 0);
		assert_int_equal(pg_fail.materialize_calls, 1);
		assert_int_equal(pg_fail.release_calls, 1);
		assert_memory_equal(ref_rgba, fb_rgba, sizeof(ref_rgba));

		obs_source_release(cpu_src);
		obs_source_release(gpu_src);
	}

	obs_enter_graphics();
	gs_texture_destroy(tex_y);
	gs_texture_destroy(tex_uv);
	obs_leave_graphics();
}

static void test_needs_cpu_filters_and_deinterlace(void **state)
{
	UNUSED_PARAMETER(state);

	obs_source_t *src = obs_source_create_private("test_async_gpu_input", "src_filt", NULL);
	assert_non_null(src);
	assert_false(obs_source_async_needs_cpu_frames(src));

	/* GPU-only filter must NOT force CPU fallback. */
	obs_source_t *gpu_f = obs_source_create_private("test_gpu_filter", "gf", NULL);
	assert_non_null(gpu_f);
	obs_source_filter_add(src, gpu_f);
	assert_false(obs_source_async_needs_cpu_frames(src));

	/* Enabling deinterlace MUST require CPU frames; disabling returns to false. */
	obs_source_set_deinterlace_mode(src, OBS_DEINTERLACE_MODE_BLEND);
	assert_true(obs_source_async_needs_cpu_frames(src));
	obs_source_set_deinterlace_mode(src, OBS_DEINTERLACE_MODE_DISABLE);
	assert_false(obs_source_async_needs_cpu_frames(src));

	/* Attaching CPU async filter must require CPU frames; disabling/removing restores GPU eligibility. */
	obs_source_t *cpu_f = obs_source_create_private("test_async_cpu_filter", "cf", NULL);
	assert_non_null(cpu_f);
	obs_source_filter_add(src, cpu_f);
	assert_true(obs_source_async_needs_cpu_frames(src));

	obs_source_set_enabled(cpu_f, false);
	assert_false(obs_source_async_needs_cpu_frames(src));
	obs_source_set_enabled(cpu_f, true);
	assert_true(obs_source_async_needs_cpu_frames(src));

	obs_source_filter_remove(src, cpu_f);
	obs_source_filter_remove(src, gpu_f);
	assert_false(obs_source_async_needs_cpu_frames(src));

	obs_source_release(cpu_f);
	obs_source_release(gpu_f);
	obs_source_release(src);
}

#ifdef HAVE_FFMPEG_AVUTIL
static void test_vaapi_frame_eligibility(void **state)
{
	UNUSED_PARAMETER(state);

	AVHWDeviceContext dev_ctx = {0};
	int dummy_hwctx = 1;
	dev_ctx.hwctx = &dummy_hwctx;

	AVHWFramesContext frames_ctx = {0};
	frames_ctx.sw_format = AV_PIX_FMT_NV12;
	frames_ctx.device_ctx = &dev_ctx;

	AVBufferRef buf_ref = {0};
	buf_ref.data = (uint8_t *)&frames_ctx;

	AVFrame f = {0};
	f.format = AV_PIX_FMT_VAAPI;
	f.width = 1920;
	f.height = 1080;
	f.hw_frames_ctx = &buf_ref;
	f.colorspace = AVCOL_SPC_BT709;
	f.color_trc = AVCOL_TRC_BT709;
	f.color_primaries = AVCOL_PRI_BT709;
	f.color_range = AVCOL_RANGE_MPEG;

	/* Standard 8-bit SDR NV12 (BT.709, BT.601, unspecified, full range) must be accepted. */
	assert_true(obs_ffmpeg_vaapi_frame_supported(&f));
	f.color_range = AVCOL_RANGE_JPEG;
	assert_true(obs_ffmpeg_vaapi_frame_supported(&f));
	f.colorspace = AVCOL_SPC_BT470BG;
	f.color_trc = AVCOL_TRC_UNSPECIFIED;
	assert_true(obs_ffmpeg_vaapi_frame_supported(&f));

	/* Reset to baseline valid frame. */
	f.colorspace = AVCOL_SPC_BT709;
	f.color_trc = AVCOL_TRC_BT709;
	f.color_primaries = AVCOL_PRI_BT709;

	/* Software decode must be rejected. */
	f.format = AV_PIX_FMT_NV12;
	assert_false(obs_ffmpeg_vaapi_frame_supported(&f));
	f.format = AV_PIX_FMT_VAAPI;

	/* 10-bit (P010) and alpha (YUVA/BGRA) must be rejected. */
	frames_ctx.sw_format = AV_PIX_FMT_P010LE;
	assert_false(obs_ffmpeg_vaapi_frame_supported(&f));
	frames_ctx.sw_format = AV_PIX_FMT_BGRA;
	assert_false(obs_ffmpeg_vaapi_frame_supported(&f));
	frames_ctx.sw_format = AV_PIX_FMT_YUVA420P;
	assert_false(obs_ffmpeg_vaapi_frame_supported(&f));
	frames_ctx.sw_format = AV_PIX_FMT_NV12;

	/* HDR (PQ / HLG / BT.2020) must be rejected. */
	f.color_trc = AVCOL_TRC_SMPTE2084;
	assert_false(obs_ffmpeg_vaapi_frame_supported(&f));
	f.color_trc = AVCOL_TRC_ARIB_STD_B67;
	assert_false(obs_ffmpeg_vaapi_frame_supported(&f));
	f.color_trc = AVCOL_TRC_BT709;
	f.colorspace = AVCOL_SPC_BT2020_NCL;
	assert_false(obs_ffmpeg_vaapi_frame_supported(&f));
	f.colorspace = AVCOL_SPC_BT709;
	f.color_primaries = AVCOL_PRI_BT2020;
	assert_false(obs_ffmpeg_vaapi_frame_supported(&f));
	f.color_primaries = AVCOL_PRI_BT709;

	/* Non-zero crop_left / crop_top must be rejected (bottom/right padding is allowed). */
	f.crop_bottom = 8;
	assert_true(obs_ffmpeg_vaapi_frame_supported(&f));
	f.crop_left = 2;
	assert_false(obs_ffmpeg_vaapi_frame_supported(&f));
	f.crop_left = 0;
	f.crop_top = 2;
	assert_false(obs_ffmpeg_vaapi_frame_supported(&f));
	f.crop_top = 0;

	/* Missing hw_frames_ctx, zero dims, or odd width/height must be rejected. */
	f.hw_frames_ctx = NULL;
	assert_false(obs_ffmpeg_vaapi_frame_supported(&f));
	f.hw_frames_ctx = &buf_ref;
	f.width = 0;
	assert_false(obs_ffmpeg_vaapi_frame_supported(&f));
	f.width = 1919;
	f.height = 1080;
	assert_false(obs_ffmpeg_vaapi_frame_supported(&f));
	f.width = 1920;
	f.height = 1079;
	assert_false(obs_ffmpeg_vaapi_frame_supported(&f));
	f.width = 63;
	f.height = 63;
	assert_false(obs_ffmpeg_vaapi_frame_supported(&f));
	f.width = 1920;
	f.height = 1080;
	assert_true(obs_ffmpeg_vaapi_frame_supported(&f));
}
#endif

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_gpu_frame_release_on_clear_and_overflow),
		cmocka_unit_test(test_needs_cpu_filters_and_deinterlace),
#ifdef HAVE_FFMPEG_AVUTIL
		cmocka_unit_test(test_vaapi_frame_eligibility),
#endif
		cmocka_unit_test(test_gpu_frame_materialize_with_video_thread),
		cmocka_unit_test(test_nv12_cropped_shader_pixel_match_and_import_fallback),
	};

	return cmocka_run_group_tests(tests, setup_obs, teardown_obs);
}
