#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <unistd.h>

#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
#include <util/platform.h>
#include <util/threading.h>

#include "v4l2-gpu-render.h"
#include "v4l2-decoder.h"
#include "v4l2-helpers.h"

#define blog(level, msg, ...) blog(level, "v4l2-gpu-input: " msg, ##__VA_ARGS__)

enum capture_event {
	CAPTURE_LOST = -1,
	CAPTURE_TIMEOUT = 0,
	CAPTURE_READY,
	CAPTURE_WAKE,
	CAPTURE_FORMAT_CHANGED,
};

struct capture_settings {
	char *device;
	char *render_node;
	int input;
	int format;
	int standard;
	int timing;
	int64_t resolution;
	int64_t framerate;
	int color_range;
	int timeout_frames;
	bool auto_reset;
	bool keep_active;
};

struct v4l2_gpu_input {
	obs_source_t *source;
	pthread_t thread;
	int wake_fd;
	char *default_node;

	/* The lock protects settings, worker control, and the one-frame mailbox. */
	pthread_mutex_t lock;
	struct capture_settings settings;
	uint64_t generation;
	bool showing;
	bool stopping;
	bool force_software;
	bool reset_pool;
	AVFrame *newest;

	/* OBS owns graphics state. Sizes can also be read by other OBS threads. */
	struct v4l2_gpu_render *render;
	bool clear_render;
	bool clear_pool;
	volatile long width;
	volatile long height;
};

static bool encoded_format(int format)
{
	return format == V4L2_PIX_FMT_MJPEG || format == V4L2_PIX_FMT_H264;
}

static bool capture_enabled(const struct v4l2_gpu_input *input)
{
	return !input->stopping && *input->settings.device && (input->showing || input->settings.keep_active);
}

static void wake_capture(const struct v4l2_gpu_input *input)
{
	while (eventfd_write(input->wake_fd, 1) < 0 && errno == EINTR) {
	}
}

static enum capture_event wait_capture(const struct v4l2_gpu_input *input, int device, int timeout)
{
	struct pollfd fds[] = {{.fd = input->wake_fd, .events = POLLIN}, {.fd = device, .events = POLLIN | POLLPRI}};
	int result;
	do {
		result = poll(fds, OBS_COUNTOF(fds), timeout);
	} while (result < 0 && errno == EINTR);

	if (fds[0].revents & POLLIN) {
		eventfd_t wake;
		eventfd_read(input->wake_fd, &wake);
		return CAPTURE_WAKE;
	}
	if (result < 0 || (fds[1].revents & (POLLERR | POLLHUP | POLLNVAL)))
		return CAPTURE_LOST;
	if (fds[1].revents & POLLPRI) {
		struct v4l2_event event = {0};
		if (v4l2_ioctl(device, VIDIOC_DQEVENT, &event) == 0 && event.type == V4L2_EVENT_SOURCE_CHANGE)
			return CAPTURE_FORMAT_CHANGED;
	}
	return fds[1].revents & POLLIN ? CAPTURE_READY : CAPTURE_TIMEOUT;
}

static bool stream_current(struct v4l2_gpu_input *input, uint64_t generation)
{
	pthread_mutex_lock(&input->lock);
	const bool current = !input->stopping && input->generation == generation;
	pthread_mutex_unlock(&input->lock);
	return current;
}

static int open_capture(struct capture_settings *settings, struct v4l2_buffer_data *buffers)
{
	const int dev = v4l2_open(settings->device, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (dev < 0)
		return -1;

	uint32_t caps = 0;
	if (v4l2_set_input(dev, &settings->input) < 0 || v4l2_get_input_caps(dev, settings->input, &caps) < 0)
		goto fail;
	if (caps & V4L2_IN_CAP_STD) {
		if (v4l2_set_standard(dev, &settings->standard) < 0)
			goto fail;
		settings->resolution = settings->framerate = -1;
	}
	if (caps & V4L2_IN_CAP_DV_TIMINGS) {
		if (v4l2_set_dv_timing(dev, &settings->timing) < 0)
			goto fail;
		settings->resolution = settings->framerate = -1;
	}

	if (settings->format == -1) {
		struct v4l2_fmtdesc desc = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
		while (v4l2_ioctl(dev, VIDIOC_ENUM_FMT, &desc) == 0) {
			if (encoded_format(desc.pixelformat)) {
				settings->format = desc.pixelformat;
				if (settings->format == V4L2_PIX_FMT_MJPEG)
					break;
			}
			desc.index++;
		}
	}
	int stride = 0;
	if (!encoded_format(settings->format) ||
	    v4l2_set_format(dev, &settings->resolution, &settings->format, &stride) < 0 ||
	    !encoded_format(settings->format) || v4l2_set_framerate(dev, &settings->framerate) < 0 ||
	    v4l2_create_mmap(dev, buffers) < 0)
		goto fail;

	struct v4l2_event_subscription subscription = {.type = V4L2_EVENT_SOURCE_CHANGE};
	v4l2_ioctl(dev, VIDIOC_SUBSCRIBE_EVENT, &subscription);
	return dev;

fail:
	v4l2_destroy_mmap(buffers);
	v4l2_close(dev);
	return -1;
}

static enum AVPixelFormat select_format(AVCodecContext *context, const enum AVPixelFormat *formats)
{
	if (context->hw_device_ctx) {
		for (const enum AVPixelFormat *format = formats; *format != AV_PIX_FMT_NONE; format++)
			if (*format == AV_PIX_FMT_VAAPI)
				return *format;
	}

	for (const enum AVPixelFormat *format = formats; *format != AV_PIX_FMT_NONE; format++) {
		const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(*format);
		if (desc && !(desc->flags & AV_PIX_FMT_FLAG_HWACCEL))
			return *format;
	}
	return AV_PIX_FMT_NONE;
}

static bool open_decoder(struct v4l2_decoder *decoder, int format, const char *render_node)
{
	decoder->codec = avcodec_find_decoder(format == V4L2_PIX_FMT_MJPEG ? AV_CODEC_ID_MJPEG : AV_CODEC_ID_H264);
	if (!decoder->codec)
		return false;

	decoder->context = avcodec_alloc_context3(decoder->codec);
	decoder->packet = av_packet_alloc();
	decoder->frame = av_frame_alloc();
	if (!decoder->context || !decoder->packet || !decoder->frame)
		return false;

	decoder->context->get_format = select_format;
	decoder->context->flags2 |= AV_CODEC_FLAG2_FAST;
	/* Make room for the mailbox, the displayed frame and outstanding GL reads. */
	decoder->context->extra_hw_frames = 6;
	if (render_node && *render_node) {
		const int result = av_hwdevice_ctx_create(&decoder->context->hw_device_ctx, AV_HWDEVICE_TYPE_VAAPI,
							  render_node, NULL, 0);
		if (result < 0)
			blog(LOG_WARNING, "VAAPI initialization on %s failed (%s), using software decoding", render_node,
			     av_err2str(result));
		else
			blog(LOG_INFO, "Using VAAPI decode device %s", render_node);
	} else {
		blog(LOG_INFO, "VAAPI/DMA-BUF path unavailable, using software decoding");
	}

	if (avcodec_open2(decoder->context, decoder->codec, NULL) >= 0)
		return true;
	if (!decoder->context->hw_device_ctx)
		return false;

	blog(LOG_WARNING, "Opening VAAPI decoder failed, using software decoding");
	v4l2_destroy_decoder(decoder);
	return open_decoder(decoder, format, NULL);
}

static void set_frame_color(AVFrame *frame, const struct capture_settings *settings)
{
	const bool jpeg = settings->format == V4L2_PIX_FMT_MJPEG;
	if (frame->colorspace == AVCOL_SPC_UNSPECIFIED)
		frame->colorspace = jpeg ? AVCOL_SPC_BT470BG : AVCOL_SPC_BT709;

	if (settings->color_range == VIDEO_RANGE_FULL)
		frame->color_range = AVCOL_RANGE_JPEG;
	else if (settings->color_range == VIDEO_RANGE_PARTIAL)
		frame->color_range = AVCOL_RANGE_MPEG;
	else if (frame->color_range == AVCOL_RANGE_UNSPECIFIED)
		frame->color_range = jpeg ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
}

static void publish_frame(struct v4l2_gpu_input *input, uint64_t generation, AVFrame *frame)
{
	pthread_mutex_lock(&input->lock);
	if (!input->stopping && input->generation == generation) {
		AVFrame *old = input->newest;
		input->newest = frame;
		frame = old;
		if (!input->newest)
			input->reset_pool = true;
	}
	pthread_mutex_unlock(&input->lock);
	av_frame_free(&frame);
}

static bool sync_surface(const AVFrame *frame)
{
	const AVHWFramesContext *pool = (const AVHWFramesContext *)frame->hw_frames_ctx->data;
	const AVVAAPIDeviceContext *device = pool->device_ctx->hwctx;
	return vaSyncSurface(device->display, (uintptr_t)frame->data[3]) == VA_STATUS_SUCCESS;
}

static AVFrame *software_frame(SwsContext **scaler, const AVFrame *frame)
{
	if (!*scaler) {
		*scaler = sws_alloc_context();
		if (!*scaler)
			return NULL;
		(*scaler)->threads = 1;
	}

	AVFrame *output = av_frame_alloc();
	if (!output)
		return NULL;
	output->format = AV_PIX_FMT_BGRA;
	output->width = frame->width;
	output->height = frame->height;
	output->colorspace = AVCOL_SPC_RGB;
	output->color_range = AVCOL_RANGE_JPEG;
	output->color_primaries = frame->color_primaries;
	output->color_trc = frame->color_trc;
	if (sws_scale_frame(*scaler, output, frame) < 0)
		av_frame_free(&output);
	return output;
}

static int receive_latest(struct v4l2_decoder *decoder, AVFrame **newest)
{
	int status;
	while ((status = avcodec_receive_frame(decoder->context, decoder->frame)) == 0) {
		AVFrame *frame = decoder->frame;
		if (!(frame->flags & AV_FRAME_FLAG_CORRUPT) && !frame->decode_error_flags) {
			if (!*newest)
				*newest = av_frame_alloc();
			if (*newest) {
				av_frame_unref(*newest);
				av_frame_move_ref(*newest, frame);
			}
		}
		av_frame_unref(frame);
	}
	return status;
}

static bool read_capture(struct v4l2_gpu_input *input, uint64_t generation, int dev,
			 const struct v4l2_buffer_data *buffers, const struct capture_settings *settings,
			 struct v4l2_decoder *decoder, SwsContext **scaler, unsigned int *hardware_errors,
			 bool *software_logged)
{
	struct v4l2_buffer buffer = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
	if (v4l2_ioctl(dev, VIDIOC_DQBUF, &buffer) < 0)
		return errno == EAGAIN || errno == EINTR;

	AVFrame *newest = NULL;
	int sent = AVERROR(EAGAIN);
	if (!(buffer.flags & V4L2_BUF_FLAG_ERROR) && buffer.index < buffers->count && buffer.bytesused &&
	    buffer.bytesused <= buffers->info[buffer.index].length && buffer.bytesused <= INT_MAX) {
		/* FFmpeg takes its own reference to the compressed packet. */
		decoder->packet->data = buffers->info[buffer.index].start;
		decoder->packet->size = buffer.bytesused;
		sent = avcodec_send_packet(decoder->context, decoder->packet);
		if (sent == AVERROR(EAGAIN)) {
			receive_latest(decoder, &newest);
			sent = avcodec_send_packet(decoder->context, decoder->packet);
		}
	}
	if (v4l2_ioctl(dev, VIDIOC_QBUF, &buffer) < 0) {
		av_frame_free(&newest);
		return false;
	}

	const int decoded = sent < 0 ? sent : receive_latest(decoder, &newest);
	if (!newest) {
		if (decoded != AVERROR(EAGAIN) && decoder->context->hw_device_ctx)
			return ++*hardware_errors < 5;
		return true;
	}

	set_frame_color(newest, settings);
	if (newest->format == AV_PIX_FMT_VAAPI && !sync_surface(newest)) {
		av_frame_free(&newest);
		return ++*hardware_errors < 5;
	}
	*hardware_errors = 0;
	if (newest->format != AV_PIX_FMT_VAAPI) {
		if (decoder->context->hw_device_ctx && !*software_logged) {
			blog(LOG_WARNING, "VAAPI cannot decode the selected stream format, using software decoding");
			*software_logged = true;
		}
		AVFrame *rgb = software_frame(scaler, newest);
		av_frame_free(&newest);
		newest = rgb;
	}
	if (newest)
		publish_frame(input, generation, newest);
	return true;
}

static char *find_device_link(int dev)
{
	struct stat device;
	if (fstat(dev, &device) < 0)
		return NULL;

	glob_t links = {0};
	char *path = NULL;
	if (glob("/dev/v4l/by-*/*", 0, NULL, &links) == 0) {
		for (size_t i = 0; i < links.gl_pathc; i++) {
			struct stat candidate;
			if (stat(links.gl_pathv[i], &candidate) == 0 && candidate.st_rdev == device.st_rdev) {
				path = bstrdup(links.gl_pathv[i]);
				break;
			}
		}
	}
	globfree(&links);
	return path;
}

static bool capture_stream(struct v4l2_gpu_input *input, struct capture_settings *settings, uint64_t generation,
			   bool force_software, bool *waiting_for_device, char **device_link)
{
	struct v4l2_buffer_data buffers = {0};
	struct v4l2_decoder decoder = {0};
	SwsContext *scaler = NULL;
	const int dev = open_capture(settings, &buffers);
	if (dev < 0) {
		if (!*waiting_for_device)
			blog(LOG_WARNING, "Waiting for %s with a supported capture format", settings->device);
		*waiting_for_device = true;
		return false;
	}

	if (!*device_link)
		*device_link = find_device_link(dev);
	bool restart_now = false;
	const char *render_node = *settings->render_node ? settings->render_node : input->default_node;
	if (!open_decoder(&decoder, settings->format, force_software ? NULL : render_node) ||
	    v4l2_start_capture(dev, &buffers) < 0) {
		blog(LOG_WARNING, "Could not start decoding capture from %s", settings->device);
		goto close;
	}
	blog(LOG_INFO, "Capturing from %s", settings->device);
	*waiting_for_device = false;

	int numerator;
	int denominator;
	v4l2_unpack_tuple(&numerator, &denominator, settings->framerate);
	const double timeout_ms = numerator > 0 && denominator > 0
					  ? 1000.0 * settings->timeout_frames * numerator / denominator
					  : 1000.0 * settings->timeout_frames / 30;
	const int timeout = (int)fmin(fmax(timeout_ms, 1.0), 4000.0);
	unsigned int hardware_errors = 0;
	bool software_logged = false;
	while (stream_current(input, generation)) {
		const enum capture_event result = wait_capture(input, dev, timeout);
		if (!stream_current(input, generation))
			break;
		if (result == CAPTURE_FORMAT_CHANGED) {
			restart_now = true;
			break;
		}
		if (result == CAPTURE_LOST || (result == CAPTURE_TIMEOUT && settings->auto_reset))
			break;
		if (result == CAPTURE_READY &&
		    !read_capture(input, generation, dev, &buffers, settings, &decoder, &scaler, &hardware_errors,
				  &software_logged))
			break;
	}
	v4l2_stop_capture(dev);

	if (hardware_errors >= 5) {
		pthread_mutex_lock(&input->lock);
		if (input->generation == generation)
			input->force_software = true;
		pthread_mutex_unlock(&input->lock);
		blog(LOG_WARNING, "VAAPI repeatedly failed to decode or synchronize frames, using software decoding");
		restart_now = true;
	}
	publish_frame(input, generation, NULL);

close:
	sws_free_context(&scaler);
	v4l2_destroy_decoder(&decoder);
	v4l2_destroy_mmap(&buffers);
	v4l2_close(dev);
	return restart_now;
}

static void *capture_thread(void *opaque)
{
	struct v4l2_gpu_input *input = opaque;
	os_set_thread_name("v4l2: gpu capture");
	bool waiting_for_device = false;
	char *selected_device = NULL;
	char *device_link = NULL;

	for (;;) {
		pthread_mutex_lock(&input->lock);
		const bool stopping = input->stopping;
		const bool enabled = capture_enabled(input);
		const bool force_software = input->force_software;
		const uint64_t generation = input->generation;
		struct capture_settings settings = input->settings;
		if (enabled) {
			settings.device = bstrdup(settings.device);
			settings.render_node = bstrdup(settings.render_node);
		}
		pthread_mutex_unlock(&input->lock);

		if (stopping)
			break;
		if (!enabled) {
			wait_capture(input, -1, -1);
			continue;
		}

		if (!selected_device || strcmp(selected_device, settings.device) != 0) {
			bfree(selected_device);
			bfree(device_link);
			selected_device = bstrdup(settings.device);
			device_link = NULL;
			waiting_for_device = false;
		} else if (device_link) {
			bfree(settings.device);
			settings.device = bstrdup(device_link);
		}
		const bool restart_now =
			capture_stream(input, &settings, generation, force_software, &waiting_for_device, &device_link);
		bfree(settings.device);
		bfree(settings.render_node);
		if (!restart_now && stream_current(input, generation))
			wait_capture(input, -1, 1000);
	}
	bfree(device_link);
	bfree(selected_device);
	return NULL;
}

static const char *get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("V4L2GPUInput");
}

static obs_properties_t *get_properties(void *opaque)
{
	struct v4l2_gpu_input *input = opaque;
	return v4l2_input_properties(input ? input->source : NULL, true);
}

static void update(void *opaque, obs_data_t *settings)
{
	struct v4l2_gpu_input *input = opaque;
	const int64_t timeout_frames = obs_data_get_int(settings, "timeout_frames");
	struct capture_settings next = {
		.device = bstrdup(obs_data_get_string(settings, "device_id")),
		.render_node = bstrdup(obs_data_get_string(settings, "vaapi_render_node")),
		.input = obs_data_get_int(settings, "input"),
		.format = obs_data_get_int(settings, "pixelformat"),
		.standard = obs_data_get_int(settings, "standard"),
		.timing = obs_data_get_int(settings, "dv_timing"),
		.resolution = obs_data_get_int(settings, "resolution"),
		.framerate = obs_data_get_int(settings, "framerate"),
		.color_range = obs_data_get_int(settings, "color_range"),
		.timeout_frames = timeout_frames < 2 ? 2 : (timeout_frames > 120 ? 120 : (int)timeout_frames),
		.auto_reset = obs_data_get_bool(settings, "auto_reset"),
		.keep_active = obs_data_get_bool(settings, "keep_active"),
	};

	pthread_mutex_lock(&input->lock);
	const struct capture_settings old = input->settings;
	const bool changed = !old.device || strcmp(old.device, next.device) ||
			     strcmp(old.render_node, next.render_node) || old.input != next.input ||
			     old.format != next.format || old.standard != next.standard || old.timing != next.timing ||
			     old.resolution != next.resolution || old.framerate != next.framerate ||
			     old.color_range != next.color_range || old.timeout_frames != next.timeout_frames ||
			     old.auto_reset != next.auto_reset || old.keep_active != next.keep_active;
	AVFrame *stale = NULL;
	if (changed) {
		input->settings = next;
		input->force_software = !v4l2_gpu_render_can_import(input->render);
		input->generation++;
		input->reset_pool = true;
		stale = input->newest;
		input->newest = NULL;
	}
	pthread_mutex_unlock(&input->lock);

	if (changed) {
		bfree(old.device);
		bfree(old.render_node);
		av_frame_free(&stale);
		wake_capture(input);
	} else {
		bfree(next.device);
		bfree(next.render_node);
	}
}

static bool find_render_node(void *opaque, const char *name, uint32_t id)
{
	struct v4l2_gpu_input *input = opaque;
	if (id == 0 && strncmp(name, "/dev/dri/renderD", 16) == 0)
		input->default_node = bstrdup(name);
	return false;
}

static void *create(obs_data_t *settings, obs_source_t *source)
{
	struct v4l2_gpu_input *input = bzalloc(sizeof(*input));
	input->source = source;
	input->wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (input->wake_fd < 0)
		goto free_input;
	if (pthread_mutex_init(&input->lock, NULL) != 0)
		goto close_fd;

	obs_enter_graphics();
	input->render = v4l2_gpu_render_create();
	if (v4l2_gpu_render_can_import(input->render))
		gs_enum_adapters(find_render_node, input);
	obs_leave_graphics();

	update(input, settings);
	if (pthread_create(&input->thread, NULL, capture_thread, input) == 0)
		return input;

	obs_enter_graphics();
	v4l2_gpu_render_destroy(input->render);
	obs_leave_graphics();
	bfree(input->default_node);
	bfree(input->settings.device);
	bfree(input->settings.render_node);
	pthread_mutex_destroy(&input->lock);
close_fd:
	close(input->wake_fd);
free_input:
	blog(LOG_ERROR, "Could not initialize the capture worker");
	bfree(input);
	return NULL;
}

static void destroy(void *opaque)
{
	struct v4l2_gpu_input *input = opaque;
	pthread_mutex_lock(&input->lock);
	input->stopping = true;
	pthread_mutex_unlock(&input->lock);
	wake_capture(input);
	pthread_join(input->thread, NULL);

	obs_enter_graphics();
	v4l2_gpu_render_destroy(input->render);
	obs_leave_graphics();
	av_frame_free(&input->newest);
	bfree(input->settings.device);
	bfree(input->settings.render_node);
	bfree(input->default_node);
	pthread_mutex_destroy(&input->lock);
	close(input->wake_fd);
	bfree(input);
}

static void tick(void *opaque, float seconds)
{
	UNUSED_PARAMETER(seconds);
	struct v4l2_gpu_input *input = opaque;
	const bool showing = obs_source_showing(input->source);

	pthread_mutex_lock(&input->lock);
	const bool was_enabled = capture_enabled(input);
	const bool was_showing = input->showing;
	input->showing = showing;
	const bool enabled_changed = was_enabled != capture_enabled(input);
	if (enabled_changed) {
		input->generation++;
		input->reset_pool = true;
	}
	AVFrame *frame = NULL;
	if (showing || !capture_enabled(input)) {
		frame = input->newest;
		input->newest = NULL;
	}
	input->clear_pool |= input->reset_pool;
	input->reset_pool = false;
	const uint64_t generation = input->generation;
	pthread_mutex_unlock(&input->lock);

	if (enabled_changed)
		wake_capture(input);
	if (!showing)
		av_frame_free(&frame);

	/* Keep the last picture if capture and render clocks are between
	 * frames. An overrun replaces the waiting frame, never the one in use. */
	input->clear_render |= input->clear_pool || (was_showing && !showing);
	if (!frame && !input->clear_render && !v4l2_gpu_render_pending(input->render))
		return;

	const int width = frame ? frame->width : 0;
	const int height = frame ? frame->height : 0;
	enum v4l2_present_result result = V4L2_RENDER_BUSY;
	obs_enter_graphics();
	v4l2_gpu_render_collect(input->render);
	if (input->clear_render && v4l2_gpu_render_clear(input->render, input->clear_pool)) {
		input->clear_render = false;
		input->clear_pool = false;
	}
	if (frame && !input->clear_render)
		result = v4l2_gpu_render_present(input->render, &frame);
	if (result == V4L2_PRESENTED) {
		os_atomic_set_long(&input->width, width);
		os_atomic_set_long(&input->height, height);
	}
	obs_leave_graphics();
	av_frame_free(&frame);

	if (result == V4L2_IMPORT_FAILED) {
		blog(LOG_WARNING, "VAAPI surface import failed, restarting capture with software decoding");
		pthread_mutex_lock(&input->lock);
		input->force_software = true;
		if (input->generation == generation) {
			input->generation++;
			input->reset_pool = true;
		}
		AVFrame *stale = input->newest;
		input->newest = NULL;
		pthread_mutex_unlock(&input->lock);
		av_frame_free(&stale);
		wake_capture(input);
	}
}

static uint32_t get_width(void *opaque)
{
	struct v4l2_gpu_input *input = opaque;
	return os_atomic_load_long(&input->width);
}

static uint32_t get_height(void *opaque)
{
	struct v4l2_gpu_input *input = opaque;
	return os_atomic_load_long(&input->height);
}

static void render(void *opaque, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);
	struct v4l2_gpu_input *input = opaque;
	v4l2_gpu_render_draw(input->render, get_width(input), get_height(input));
}

struct obs_source_info v4l2_gpu_input = {
	.id = "v4l2_gpu_input",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_DO_NOT_DUPLICATE,
	.get_name = get_name,
	.create = create,
	.destroy = destroy,
	.update = update,
	.get_defaults = v4l2_defaults,
	.get_properties = get_properties,
	.get_width = get_width,
	.get_height = get_height,
	.video_tick = tick,
	.video_render = render,
	.icon_type = OBS_ICON_TYPE_CAMERA,
};
