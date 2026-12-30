#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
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

#define V4L2_GPU_QUEUE_CAP 3
#define V4L2_PACING_JITTER_NS 8000000LL

enum capture_event {
	CAPTURE_LOST = -1,
	CAPTURE_TIMEOUT = 0,
	CAPTURE_READY,
	CAPTURE_WAKE,
	CAPTURE_FORMAT_CHANGED,
};

enum stream_exit {
	STREAM_EXIT_RETRY = 0,
	STREAM_EXIT_RESTART_NOW,
	STREAM_EXIT_RESTART_BACKOFF,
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

struct capture_format_state {
	int format;
	int64_t resolution;
	int64_t framerate;
	bool has_std;
	v4l2_std_id std_id;
	bool has_dv_timings;
	struct v4l2_dv_timings dv_timings;
};

struct software_conversion {
	SwsContext *scaler;
	int properties[9];
	uint64_t retry_setup_at;
	unsigned int setup_failures;
	unsigned int failures;
};

struct v4l2_paced_frame {
	AVFrame *frame;
	int64_t capture_ns;
	int64_t enqueue_ns;
	int64_t capture_period_ns;
	uint64_t seq;
};

/* Capture worker only. Keep hardware timestamp faults out of the render clock. */
struct v4l2_capture_clock {
	int64_t nominal_period_ns;
	int64_t period_ns;
	int64_t last_raw_ns;
	int64_t last_capture_ns;
	int64_t last_dequeue_ns;
	int64_t offset_ns;
	int64_t dequeue_delay_ns;
	uint32_t last_sequence;
	unsigned int fallback_frames;
	bool calibrated;
};

static int64_t capture_cadence(const struct v4l2_capture_clock *clock)
{
	/* Trust the negotiated rate through timestamp jitter, but recognize
	 * cameras whose observed cadence is substantially different. */
	if (clock->nominal_period_ns && llabs(clock->period_ns - clock->nominal_period_ns) < clock->nominal_period_ns / 25)
		return clock->nominal_period_ns;
	return clock->period_ns;
}

struct v4l2_frame_pacer {
	bool anchored;
	bool has_delay;
	int64_t delay_ns;
	int64_t last_tick_ns;
	int64_t last_enqueue_ns;
	int64_t last_selected_capture_ns;
	uint64_t last_observed_seq;
};

struct v4l2_gpu_input {
	obs_source_t *source;
	pthread_t thread;
	int wake_fd;
	char *default_node;

	/* The lock protects settings, worker control, and the pacing queue. */
	pthread_mutex_t lock;
	struct capture_settings settings;
	uint64_t generation;
	bool showing;
	bool stopping;
	bool force_software;
	bool hardware_worked;
	unsigned int decode_failures;
	uint64_t retry_hardware_ns; /* 0 when software decoding is permanent. */
	bool reset_pool;
	struct v4l2_paced_frame queue[V4L2_GPU_QUEUE_CAP];
	size_t queue_count;
	uint64_t next_seq;

	/* OBS owns graphics and pacer state. Sizes can also be read by other OBS threads. */
	struct v4l2_frame_pacer pacer;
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

static int restart_backoff_ms(unsigned int failures)
{
	const unsigned int shift = failures > 4 ? 4 : failures;
	const int delay = 250 << shift;
	return delay > 2000 ? 2000 : delay;
}

/* VAAPI decoding in the current stream. */
struct hardware_health {
	unsigned int errors; /* Consecutive. */
	uint64_t first_frame_ns;
	bool stable;
};

/* Remember a VAAPI frame. Earlier failures no longer count after 30 seconds. */
static void hardware_decoded(struct v4l2_gpu_input *input, uint64_t generation, struct hardware_health *health,
			     uint64_t now_ns)
{
	const bool first = !health->first_frame_ns;
	const bool stable = !first && !health->stable && now_ns - health->first_frame_ns >= 30000000000ULL;
	health->errors = 0;
	if (!first && !stable)
		return;

	if (first)
		health->first_frame_ns = now_ns;
	health->stable = stable;
	pthread_mutex_lock(&input->lock);
	if (input->generation == generation) {
		input->hardware_worked = true;
		if (stable)
			input->decode_failures = 0;
	}
	pthread_mutex_unlock(&input->lock);
}

/* A capture stick can send damaged frames while its HDMI signal changes. VAAPI itself still works then, so restart it
 * at once and use software decoding only while the damage continues. Stop retrying if VAAPI has never decoded a frame. */
static bool hardware_failed(struct v4l2_gpu_input *input, uint64_t now_ns)
{
	const unsigned int failures = input->decode_failures++;
	if (failures < 2)
		return false;

	const unsigned int shift = failures > 6 ? 4 : failures - 2;
	input->force_software = true;
	const bool retry = input->hardware_worked || failures < 6;
	input->retry_hardware_ns = retry ? now_ns + (10000000000ULL << shift) : 0;
	return true;
}

static bool hardware_retry_due(struct v4l2_gpu_input *input, uint64_t now_ns)
{
	if (!input->force_software || !input->retry_hardware_ns || now_ns < input->retry_hardware_ns)
		return false;
	input->force_software = false;
	input->retry_hardware_ns = 0;
	return true;
}

static int64_t v4l2_buffer_timestamp_ns(const struct v4l2_buffer *buffer)
{
	if (buffer->timestamp.tv_sec < 0 || buffer->timestamp.tv_sec >= INT64_MAX / 1000000000LL ||
	    buffer->timestamp.tv_usec < 0 || buffer->timestamp.tv_usec >= 1000000)
		return 0;
	return (int64_t)buffer->timestamp.tv_sec * 1000000000LL + (int64_t)buffer->timestamp.tv_usec * 1000LL;
}

static int64_t capture_timestamp(struct v4l2_capture_clock *clock, int64_t raw_ns, int64_t dequeue_ns,
				 uint32_t sequence)
{
	if (clock->last_dequeue_ns && dequeue_ns - clock->last_dequeue_ns > 8 * clock->period_ns) {
		/* A stream stall needs a fresh phase, even if the driver's
		 * sequence counter advances by only one buffer. */
		clock->last_capture_ns = 0;
		clock->calibrated = false;
		clock->fallback_frames = 0;
	}
	clock->last_dequeue_ns = dequeue_ns;
	const uint32_t elapsed = sequence - clock->last_sequence;
	const int64_t delta = raw_ns - clock->last_raw_ns;
	const int64_t tolerance = clock->period_ns / 2 > 18000000LL ? clock->period_ns / 2 : 18000000LL;
	const bool continuous = raw_ns > 0 && clock->last_raw_ns > 0 && delta > 0 && elapsed > 0 && elapsed <= 8 &&
				llabs(delta - elapsed * clock->period_ns) <= tolerance;
	if (!clock->calibrated && raw_ns > 0) {
		const int64_t lag = dequeue_ns - raw_ns;
		clock->offset_ns = llabs(lag) > 500000000LL ? lag : 0;
		clock->dequeue_delay_ns = lag - clock->offset_ns;
		clock->calibrated = true;
	} else if (!continuous) {
		clock->fallback_frames = 8;
	}

	int64_t capture_ns = raw_ns + clock->offset_ns;
	const int64_t lag_error = dequeue_ns - capture_ns - clock->dequeue_delay_ns;
	if (!clock->fallback_frames && llabs(lag_error) > 2 * tolerance)
		clock->fallback_frames = 8;

	if (clock->fallback_frames) {
		capture_ns = dequeue_ns - clock->dequeue_delay_ns;
		if (continuous && --clock->fallback_frames == 0 && llabs(lag_error) > tolerance)
			clock->offset_ns = capture_ns - raw_ns;
	} else {
		clock->dequeue_delay_ns += lag_error / 32;
	}

	if (continuous) {
		const int64_t sample = delta / elapsed;
		if (sample >= 1000000LL && sample <= 250000000LL)
			clock->period_ns += (sample - clock->period_ns) / 64;
	}
	clock->last_raw_ns = raw_ns;
	clock->last_sequence = sequence;
	if (clock->last_capture_ns && elapsed > 0 && elapsed <= 8) {
		const int64_t predicted = clock->last_capture_ns + elapsed * clock->period_ns;
		capture_ns = predicted + (capture_ns - predicted) / 16;
	}
	if (capture_ns <= clock->last_capture_ns)
		capture_ns = clock->last_capture_ns + 1;
	clock->last_capture_ns = capture_ns;
	return capture_ns;
}

static void v4l2_pacer_reset(struct v4l2_frame_pacer *pacer)
{
	memset(pacer, 0, sizeof(*pacer));
}

static AVFrame *v4l2_queue_push(struct v4l2_paced_frame queue[V4L2_GPU_QUEUE_CAP], size_t *count, uint64_t *next_seq,
				AVFrame *frame, int64_t capture_ns, int64_t enqueue_ns, int64_t capture_period_ns)
{
	AVFrame *dropped = NULL;
	if (*count >= V4L2_GPU_QUEUE_CAP) {
		dropped = queue[0].frame;
		memmove(&queue[0], &queue[1], sizeof(queue[0]) * (V4L2_GPU_QUEUE_CAP - 1));
		*count = V4L2_GPU_QUEUE_CAP - 1;
	}
	queue[*count] = (struct v4l2_paced_frame){
		.frame = frame,
		.capture_ns = capture_ns,
		.enqueue_ns = enqueue_ns,
		.capture_period_ns = capture_period_ns,
		.seq = ++(*next_seq),
	};
	(*count)++;
	return dropped;
}

static size_t v4l2_queue_drain(struct v4l2_paced_frame queue[V4L2_GPU_QUEUE_CAP], size_t *count,
			       AVFrame *out[V4L2_GPU_QUEUE_CAP])
{
	const size_t n = *count;
	for (size_t i = 0; i < n; i++)
		out[i] = queue[i].frame;
	*count = 0;
	return n;
}

static void free_frame_batch(AVFrame *frames[V4L2_GPU_QUEUE_CAP], size_t count)
{
	for (size_t i = 0; i < count; i++)
		av_frame_free(&frames[i]);
}

static void v4l2_pacer_observe(struct v4l2_frame_pacer *pacer, const struct v4l2_paced_frame *queue, size_t count)
{
	for (size_t i = 0; i < count; i++) {
		if (pacer->has_delay && queue[i].seq <= pacer->last_observed_seq)
			continue;
		const int64_t sample = queue[i].enqueue_ns - queue[i].capture_ns;
		if (!pacer->has_delay || llabs(sample - pacer->delay_ns) > 500000000LL) {
			pacer->delay_ns = sample;
			pacer->has_delay = true;
			pacer->anchored = false;
		} else {
			pacer->delay_ns += (sample - pacer->delay_ns) / 32;
		}
		pacer->last_observed_seq = queue[i].seq;
		pacer->last_enqueue_ns = queue[i].enqueue_ns;
	}
}

static AVFrame *take_paced_frame(struct v4l2_paced_frame *queue, size_t *count, size_t index,
				AVFrame **dropped, size_t *dropped_count)
{
	for (size_t i = 0; i < index; i++)
		dropped[(*dropped_count)++] = queue[i].frame;
	AVFrame *selected = queue[index].frame;
	*count -= index + 1;
	memmove(queue, queue + index + 1, sizeof(queue[0]) * *count);
	return selected;
}

static AVFrame *v4l2_pacer_select(struct v4l2_frame_pacer *pacer, struct v4l2_paced_frame queue[V4L2_GPU_QUEUE_CAP],
				  size_t *count, int64_t now_ns, int64_t nominal_period_ns,
				  AVFrame *dropped[V4L2_GPU_QUEUE_CAP], size_t *dropped_count)
{
	*dropped_count = 0;
	int64_t period = nominal_period_ns;
	if (period < 1000000LL || period > 250000000LL)
		period = 33333333LL;
	const int64_t frame_period = period;

	if (pacer->last_tick_ns > 0) {
		const int64_t dt = now_ns - pacer->last_tick_ns;
		if (dt < 0 || dt > 250000000LL)
			pacer->anchored = false;
	}
	pacer->last_tick_ns = now_ns;
	if (!*count) {
		if (now_ns - pacer->last_enqueue_ns > 4 * frame_period)
			pacer->anchored = false;
		return NULL;
	}

	v4l2_pacer_observe(pacer, queue, *count);

	const int64_t capture_period = queue[*count - 1].capture_period_ns;
	const int64_t deadline = now_ns - pacer->delay_ns - V4L2_PACING_JITTER_NS;
	size_t selected = 0;
	if (capture_period < frame_period - frame_period / 20) {
		const int64_t downsample_deadline = deadline - 1000000LL;
		if (queue[0].capture_ns > downsample_deadline && !pacer->anchored)
			return NULL;
		while (selected + 1 < *count && queue[selected + 1].capture_ns <= downsample_deadline)
			selected++;

		const int64_t stride = (frame_period + capture_period / 2) / capture_period;
		if (pacer->anchored && llabs(frame_period - stride * capture_period) < capture_period / 20) {
			/* For near-integer decimation, keep the current capture phase
			 * until it moves half a capture period past the deadline band.
			 * Small variations in decode time then cannot change parity. */
			const int64_t next_capture = pacer->last_selected_capture_ns + stride * capture_period;
			for (size_t i = 0; i < *count; i++) {
				const int64_t ts = queue[i].capture_ns;
				if (llabs(ts - next_capture) < capture_period / 2 &&
				    ts <= downsample_deadline + capture_period / 2 &&
				    ts > downsample_deadline - 3 * capture_period / 2) {
					selected = i;
					break;
				}
			}
		}
	} else if (capture_period <= frame_period + frame_period / 20) {
		/* Near one-to-one, prime a small reserve. A slow camera only
		 * repeats on underrun. Advance over a frame only once its
		 * replacement has enough lead to absorb arrival jitter. */
		if (!pacer->anchored && *count == 1 && queue[0].capture_ns > deadline + V4L2_PACING_JITTER_NS / 2)
			return NULL;
		/* A near-rate correction needs more headroom than the steady
		 * downsample deadline so it can't immediately cause an underrun. */
		if (*count > 1 && queue[1].capture_ns <= deadline - V4L2_PACING_JITTER_NS / 2 &&
		    (capture_period < frame_period - frame_period / 5000 || *count == V4L2_GPU_QUEUE_CAP))
			selected = 1;
	}
	pacer->last_selected_capture_ns = queue[selected].capture_ns;
	pacer->anchored = true;
	return take_paced_frame(queue, count, selected, dropped, dropped_count);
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
		struct v4l2_event event;
		bool source_changed = false;
		for (int i = 0; i < 64; i++) {
			memset(&event, 0, sizeof(event));
			if (v4l2_ioctl(device, VIDIOC_DQEVENT, &event) < 0)
				break;
			if (event.type == V4L2_EVENT_SOURCE_CHANGE)
				source_changed = true;
		}
		if (source_changed)
			return CAPTURE_FORMAT_CHANGED;
	}
	return fds[1].revents & POLLIN ? CAPTURE_READY : CAPTURE_TIMEOUT;
}

static bool dv_timings_differ(const struct v4l2_dv_timings *a, const struct v4l2_dv_timings *b)
{
	if (a->type != b->type)
		return true;
	if (a->type != V4L2_DV_BT_656_1120)
		return memcmp(a, b, sizeof(*a)) != 0;
	const struct v4l2_bt_timings *x = &a->bt;
	const struct v4l2_bt_timings *y = &b->bt;
	return x->width != y->width || x->height != y->height || x->interlaced != y->interlaced ||
	       x->pixelclock != y->pixelclock || x->polarities != y->polarities ||
	       x->hfrontporch != y->hfrontporch || x->hsync != y->hsync || x->hbackporch != y->hbackporch ||
	       x->vfrontporch != y->vfrontporch || x->vsync != y->vsync || x->vbackporch != y->vbackporch ||
	       x->il_vfrontporch != y->il_vfrontporch || x->il_vsync != y->il_vsync ||
	       x->il_vbackporch != y->il_vbackporch;
}

static bool device_format_changed(int dev, const struct capture_format_state *active,
				  const struct capture_settings *settings)
{
	if (active->has_dv_timings && settings->timing == -1) {
		struct v4l2_dv_timings queried = {0};
		if (v4l2_ioctl(dev, VIDIOC_QUERY_DV_TIMINGS, &queried) == 0 &&
		    dv_timings_differ(&queried, &active->dv_timings))
			return true;
	}

	struct v4l2_format fmt = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
	if (v4l2_ioctl(dev, VIDIOC_G_FMT, &fmt) == 0) {
		const int64_t res = v4l2_pack_tuple(fmt.fmt.pix.width, fmt.fmt.pix.height);
		if ((int)fmt.fmt.pix.pixelformat != active->format || res != active->resolution)
			return true;
	}

	struct v4l2_streamparm parm = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
	if (v4l2_ioctl(dev, VIDIOC_G_PARM, &parm) == 0) {
		const int64_t fps = v4l2_pack_tuple(parm.parm.capture.timeperframe.numerator,
						    parm.parm.capture.timeperframe.denominator);
		if (fps && fps != active->framerate)
			return true;
	}

	if (active->has_std && settings->standard == -1) {
		v4l2_std_id queried = 0;
		if (v4l2_ioctl(dev, VIDIOC_QUERYSTD, &queried) == 0 && queried && !(queried & active->std_id))
			return true;
	}

	return false;
}

/* Honor explicitly selected modes. Auto mode follows the live signal
 * and queries it again on each open, including after a rejected mode. */
static int configure_standard(int dev, int configured)
{
	if (configured != -1)
		return v4l2_set_standard(dev, &configured);

	v4l2_std_id detected = 0;
	v4l2_std_id current = 0;
	const int status = v4l2_ioctl(dev, VIDIOC_G_STD, &current);
	if (v4l2_ioctl(dev, VIDIOC_QUERYSTD, &detected) == 0 && detected && !(detected & current))
		return v4l2_ioctl(dev, VIDIOC_S_STD, &detected);
	return status;
}

static int configure_dv_timings(int dev, int configured)
{
	if (configured != -1)
		return v4l2_set_dv_timing(dev, &configured);

	struct v4l2_dv_timings detected = {0};
	if (v4l2_ioctl(dev, VIDIOC_QUERY_DV_TIMINGS, &detected) < 0)
		return 0;

	struct v4l2_dv_timings current = {0};
	if (v4l2_ioctl(dev, VIDIOC_G_DV_TIMINGS, &current) == 0 && !dv_timings_differ(&detected, &current))
		return 0;
	return v4l2_ioctl(dev, VIDIOC_S_DV_TIMINGS, &detected);
}

static bool stream_current(struct v4l2_gpu_input *input, uint64_t generation)
{
	pthread_mutex_lock(&input->lock);
	const bool current = !input->stopping && input->generation == generation;
	pthread_mutex_unlock(&input->lock);
	return current;
}

static int open_capture(struct capture_settings *settings, struct v4l2_buffer_data *buffers,
			struct capture_format_state *active_fmt)
{
	memset(active_fmt, 0, sizeof(*active_fmt));
	const int dev = v4l2_open(settings->device, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (dev < 0)
		return -1;

	uint32_t caps = 0;
	if (v4l2_set_input(dev, &settings->input) < 0 || v4l2_get_input_caps(dev, settings->input, &caps) < 0)
		goto fail;
	if (caps & V4L2_IN_CAP_STD) {
		if (configure_standard(dev, settings->standard) < 0)
			goto fail;
		settings->resolution = settings->framerate = -1;
	}
	if (caps & V4L2_IN_CAP_DV_TIMINGS) {
		if (configure_dv_timings(dev, settings->timing) < 0)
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

	active_fmt->format = settings->format;
	active_fmt->resolution = settings->resolution;
	active_fmt->framerate = settings->framerate;
	if (caps & V4L2_IN_CAP_STD)
		active_fmt->has_std = v4l2_ioctl(dev, VIDIOC_G_STD, &active_fmt->std_id) == 0;
	if (caps & V4L2_IN_CAP_DV_TIMINGS)
		active_fmt->has_dv_timings = v4l2_ioctl(dev, VIDIOC_G_DV_TIMINGS, &active_fmt->dv_timings) == 0;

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
	/* Room for the 3-slot pacing queue, displayed frame, 3 retired GL frames and decode in flight. */
	decoder->context->extra_hw_frames = 10;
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
	const int original_format = frame->format;
	if (frame->colorspace == AVCOL_SPC_UNSPECIFIED)
		frame->colorspace = jpeg ? AVCOL_SPC_BT470BG : AVCOL_SPC_BT709;

	/* swscale interprets YUVJ as full range regardless of color_range. */
	switch (frame->format) {
	case AV_PIX_FMT_YUVJ420P:
		frame->format = AV_PIX_FMT_YUV420P;
		break;
	case AV_PIX_FMT_YUVJ422P:
		frame->format = AV_PIX_FMT_YUV422P;
		break;
	case AV_PIX_FMT_YUVJ444P:
		frame->format = AV_PIX_FMT_YUV444P;
		break;
	case AV_PIX_FMT_YUVJ440P:
		frame->format = AV_PIX_FMT_YUV440P;
		break;
	case AV_PIX_FMT_YUVJ411P:
		frame->format = AV_PIX_FMT_YUV411P;
		break;
	}

	if (settings->color_range == VIDEO_RANGE_FULL)
		frame->color_range = AVCOL_RANGE_JPEG;
	else if (settings->color_range == VIDEO_RANGE_PARTIAL)
		frame->color_range = AVCOL_RANGE_MPEG;
	else if (frame->color_range == AVCOL_RANGE_UNSPECIFIED)
		frame->color_range = jpeg || frame->format != original_format ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
}

static void publish_frame(struct v4l2_gpu_input *input, uint64_t generation, AVFrame *frame, int64_t capture_ns,
			  int64_t enqueue_ns, int64_t capture_period_ns)
{
	AVFrame *to_free[V4L2_GPU_QUEUE_CAP];
	size_t free_count = 0;

	pthread_mutex_lock(&input->lock);
	if (!input->stopping && input->generation == generation) {
		if (frame) {
			AVFrame *dropped = v4l2_queue_push(input->queue, &input->queue_count, &input->next_seq, frame,
							   capture_ns, enqueue_ns, capture_period_ns);
			frame = NULL;
			if (dropped)
				to_free[free_count++] = dropped;
		} else {
			free_count = v4l2_queue_drain(input->queue, &input->queue_count, to_free);
			input->reset_pool = true;
		}
	}
	pthread_mutex_unlock(&input->lock);

	av_frame_free(&frame);
	free_frame_batch(to_free, free_count);
}

static bool sync_surface(const AVFrame *frame)
{
	const AVHWFramesContext *pool = (const AVHWFramesContext *)frame->hw_frames_ctx->data;
	const AVVAAPIDeviceContext *device = pool->device_ctx->hwctx;
	return vaSyncSurface(device->display, (uintptr_t)frame->data[3]) == VA_STATUS_SUCCESS;
}

static AVFrame *software_frame(struct software_conversion *conversion, const AVFrame *frame, uint64_t now_ns)
{
	const int field_flags = frame->flags & (AV_FRAME_FLAG_INTERLACED | AV_FRAME_FLAG_TOP_FIELD_FIRST);
	const int properties[] = {frame->format, frame->width, frame->height, frame->colorspace,
				  frame->color_range, frame->color_primaries, frame->color_trc,
				  frame->chroma_location, field_flags};
	const AVFrame target = {
		.format = AV_PIX_FMT_BGRA,
		.width = frame->width,
		.height = frame->height,
		.colorspace = AVCOL_SPC_RGB,
		.color_range = AVCOL_RANGE_JPEG,
		.color_primaries = frame->color_primaries,
		.color_trc = frame->color_trc,
		.flags = field_flags,
		.pts = frame->pts,
	};

	const bool changed = memcmp(conversion->properties, properties, sizeof(properties)) != 0;
	if (changed) {
		memcpy(conversion->properties, properties, sizeof(properties));
		conversion->failures = 0;
		conversion->setup_failures = 0;
		conversion->retry_setup_at = 0;
	}

	if (changed || !conversion->scaler) {
		if (now_ns < conversion->retry_setup_at)
			return NULL;
		if (!conversion->scaler)
			conversion->scaler = sws_alloc_context();
		int setup_status = AVERROR(ENOMEM);
		if (conversion->scaler) {
			conversion->scaler->threads = 1;
			setup_status = sws_frame_setup(conversion->scaler, &target, frame);
		}
		if (setup_status < 0) {
			if (!conversion->setup_failures)
				blog(LOG_ERROR, "Software video conversion unavailable for %s / %s (%s), retrying",
				     av_get_pix_fmt_name(frame->format), av_color_space_name(frame->colorspace),
				     av_err2str(setup_status));
			const int delay_ms = restart_backoff_ms(conversion->setup_failures);
			if (conversion->setup_failures < 4)
				conversion->setup_failures++;
			conversion->retry_setup_at = now_ns + (uint64_t)delay_ms * 1000000ULL;
			sws_free_context(&conversion->scaler);
			return NULL;
		}
		conversion->setup_failures = 0;
		conversion->retry_setup_at = 0;
	}

	AVFrame *output = av_frame_alloc();
	int status = AVERROR(ENOMEM);
	if (output) {
		output->format = target.format;
		output->width = target.width;
		output->height = target.height;
		output->colorspace = target.colorspace;
		output->color_range = target.color_range;
		output->color_primaries = target.color_primaries;
		output->color_trc = target.color_trc;
		output->flags = target.flags;
		output->pts = target.pts;
		status = sws_scale_frame(conversion->scaler, output, frame);
	}
	if (status < 0) {
		if (++conversion->failures == 5)
			blog(LOG_ERROR, "Software video conversion is repeatedly failing (%s)", av_err2str(status));
		av_frame_free(&output);
	} else {
		conversion->failures = 0;
	}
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
			 struct v4l2_decoder *decoder, struct software_conversion *conversion, struct hardware_health *hardware,
			 bool *software_logged, bool *got_good_frame, bool *force_software_now,
			 struct v4l2_capture_clock *clock)
{
	struct v4l2_buffer buffer = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
	if (v4l2_ioctl(dev, VIDIOC_DQBUF, &buffer) < 0)
		return errno == EAGAIN || errno == EINTR;

	const int64_t dq_ns = (int64_t)os_gettime_ns();
	const int64_t capture_ns = capture_timestamp(clock, v4l2_buffer_timestamp_ns(&buffer), dq_ns, buffer.sequence);

	AVFrame *newest = NULL;
	int sent = AVERROR(EAGAIN);
	if (!(buffer.flags & V4L2_BUF_FLAG_ERROR) && buffer.index < buffers->count && buffer.bytesused &&
	    buffer.bytesused <= buffers->info[buffer.index].length && buffer.bytesused <= INT_MAX) {
		/* FFmpeg takes its own reference to the compressed packet. */
		decoder->packet->data = buffers->info[buffer.index].start;
		decoder->packet->size = buffer.bytesused;
		decoder->packet->pts = capture_ns;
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
			return ++hardware->errors < 5;
		return true;
	}

	set_frame_color(newest, settings);
	if (newest->format == AV_PIX_FMT_VAAPI && !v4l2_gpu_render_supports_color(newest)) {
		const char *spc_name = av_color_space_name(newest->colorspace);
		const char *trc_name = av_color_transfer_name(newest->color_trc);
		blog(LOG_WARNING,
		     "VAAPI GPU path does not support colorimetry (%s / %s), restarting with software decoding",
		     spc_name ? spc_name : "unknown", trc_name ? trc_name : "unknown");
		av_frame_free(&newest);
		*force_software_now = true;
		return false;
	}

	if (newest->format == AV_PIX_FMT_VAAPI && !sync_surface(newest)) {
		av_frame_free(&newest);
		return ++hardware->errors < 5;
	}
	if (newest->format == AV_PIX_FMT_VAAPI)
		hardware_decoded(input, generation, hardware, (uint64_t)dq_ns);
	else
		hardware->errors = 0;

	const int64_t frame_capture_ns = newest->pts != AV_NOPTS_VALUE ? newest->pts : capture_ns;
	if (newest->format != AV_PIX_FMT_VAAPI) {
		if (decoder->context->hw_device_ctx && !*software_logged) {
			blog(LOG_WARNING, "VAAPI cannot decode the selected stream format, using software decoding");
			*software_logged = true;
		}
		AVFrame *rgb = software_frame(conversion, newest, dq_ns);
		av_frame_free(&newest);
		newest = rgb;
	}
	if (newest) {
		*got_good_frame = true;
		publish_frame(input, generation, newest, frame_capture_ns, (int64_t)os_gettime_ns(), capture_cadence(clock));
	}
	return true;
}

static enum stream_exit capture_stream(struct v4l2_gpu_input *input, struct capture_settings *settings,
				       uint64_t generation, bool force_software, bool *waiting_for_device,
				       bool *got_good_frame)
{
	struct v4l2_buffer_data buffers = {0};
	struct v4l2_decoder decoder = {0};
	struct capture_format_state active_fmt = {0};
	struct software_conversion conversion = {0};
	*got_good_frame = false;

	const int dev = open_capture(settings, &buffers, &active_fmt);
	if (dev < 0) {
		if (!*waiting_for_device)
			blog(LOG_WARNING, "Waiting for %s with a supported capture format", settings->device);
		*waiting_for_device = true;
		return STREAM_EXIT_RETRY;
	}

	enum stream_exit exit_reason = STREAM_EXIT_RETRY;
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
	struct v4l2_capture_clock clock = {
		.period_ns = numerator > 0 && denominator > 0
				     ? (int64_t)fmin(fmax(1e9 * numerator / denominator, 1e6), 250e6)
				     : 33333333LL,
	};
	if (numerator > 0 && denominator > 0)
		clock.nominal_period_ns = clock.period_ns;
	struct hardware_health hardware = {0};
	bool software_logged = false;
	bool force_software_now = false;

	while (stream_current(input, generation)) {
		const enum capture_event result = wait_capture(input, dev, timeout);
		if (!stream_current(input, generation))
			break;
		if (result == CAPTURE_FORMAT_CHANGED) {
			if (!device_format_changed(dev, &active_fmt, settings)) {
				blog(LOG_DEBUG, "Ignoring unchanged source-change event on %s", settings->device);
				continue;
			}
			exit_reason = *got_good_frame ? STREAM_EXIT_RESTART_NOW : STREAM_EXIT_RESTART_BACKOFF;
			break;
		}
		if (result == CAPTURE_LOST || (result == CAPTURE_TIMEOUT && settings->auto_reset))
			break;
		if (result == CAPTURE_READY &&
		    !read_capture(input, generation, dev, &buffers, settings, &decoder, &conversion, &hardware,
				  &software_logged, got_good_frame, &force_software_now, &clock))
			break;
		if (force_software) {
			pthread_mutex_lock(&input->lock);
			const bool retry_hardware = input->generation == generation && hardware_retry_due(input, os_gettime_ns());
			pthread_mutex_unlock(&input->lock);
			if (retry_hardware) {
				blog(LOG_INFO, "Trying VAAPI decoding again");
				exit_reason = STREAM_EXIT_RESTART_NOW;
				break;
			}
		}
	}
	v4l2_stop_capture(dev);

	if (force_software_now || hardware.errors >= 5) {
		bool software = true;
		pthread_mutex_lock(&input->lock);
		if (input->generation == generation) {
			if (force_software_now) {
				input->force_software = true;
				input->retry_hardware_ns = 0;
			} else {
				software = hardware_failed(input, os_gettime_ns());
			}
		}
		pthread_mutex_unlock(&input->lock);
		if (hardware.errors >= 5)
			blog(LOG_WARNING, "VAAPI repeatedly failed to decode or synchronize frames, %s",
			     software ? "using software decoding for now" : "restarting it");
		exit_reason = STREAM_EXIT_RESTART_NOW;
	}
	publish_frame(input, generation, NULL, 0, 0, 0);

close:
	sws_free_context(&conversion.scaler);
	v4l2_destroy_decoder(&decoder);
	v4l2_destroy_mmap(&buffers);
	v4l2_close(dev);
	return exit_reason;
}

static void *capture_thread(void *opaque)
{
	struct v4l2_gpu_input *input = opaque;
	os_set_thread_name("v4l2: gpu capture");
	bool waiting_for_device = false;
	char *selected_device = NULL;
	unsigned int no_frame_restarts = 0;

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
			no_frame_restarts = 0;
			wait_capture(input, -1, -1);
			continue;
		}

		if (!selected_device || strcmp(selected_device, settings.device) != 0) {
			bfree(selected_device);
			selected_device = bstrdup(settings.device);
			waiting_for_device = false;
			no_frame_restarts = 0;
		}

		bool got_good_frame = false;
		const enum stream_exit exit_reason = capture_stream(input, &settings, generation, force_software,
								    &waiting_for_device, &got_good_frame);
		bfree(settings.device);
		bfree(settings.render_node);

		if (got_good_frame)
			no_frame_restarts = 0;

		if (!stream_current(input, generation))
			continue;

		if (exit_reason == STREAM_EXIT_RESTART_BACKOFF) {
			const int delay = restart_backoff_ms(no_frame_restarts++);
			wait_capture(input, -1, delay);
		} else if (exit_reason == STREAM_EXIT_RETRY) {
			wait_capture(input, -1, 1000);
		}
	}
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

	AVFrame *stale[V4L2_GPU_QUEUE_CAP];
	size_t stale_count = 0;

	pthread_mutex_lock(&input->lock);
	const struct capture_settings old = input->settings;
	const bool changed = !old.device || strcmp(old.device, next.device) ||
			     strcmp(old.render_node, next.render_node) || old.input != next.input ||
			     old.format != next.format || old.standard != next.standard || old.timing != next.timing ||
			     old.resolution != next.resolution || old.framerate != next.framerate ||
			     old.color_range != next.color_range || old.timeout_frames != next.timeout_frames ||
			     old.auto_reset != next.auto_reset || old.keep_active != next.keep_active;
	if (changed) {
		input->settings = next;
		input->force_software = !v4l2_gpu_render_can_import(input->render);
		input->hardware_worked = false;
		input->decode_failures = 0;
		input->retry_hardware_ns = 0;
		input->generation++;
		input->reset_pool = true;
		stale_count = v4l2_queue_drain(input->queue, &input->queue_count, stale);
	}
	pthread_mutex_unlock(&input->lock);

	if (changed) {
		bfree(old.device);
		bfree(old.render_node);
		free_frame_batch(stale, stale_count);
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

	AVFrame *stale[V4L2_GPU_QUEUE_CAP];
	const size_t stale_count = v4l2_queue_drain(input->queue, &input->queue_count, stale);
	free_frame_batch(stale, stale_count);

	bfree(input->settings.device);
	bfree(input->settings.render_node);
	bfree(input->default_node);
	pthread_mutex_destroy(&input->lock);
	close(input->wake_fd);
	bfree(input);
}

static void trigger_software_fallback(struct v4l2_gpu_input *input, uint64_t generation, const char *reason)
{
	if (reason)
		blog(LOG_WARNING, "%s", reason);

	AVFrame *stale[V4L2_GPU_QUEUE_CAP];
	size_t stale_count = 0;

	pthread_mutex_lock(&input->lock);
	input->force_software = true;
	input->retry_hardware_ns = 0;
	if (input->generation == generation) {
		input->generation++;
		input->reset_pool = true;
		stale_count = v4l2_queue_drain(input->queue, &input->queue_count, stale);
	}
	pthread_mutex_unlock(&input->lock);

	v4l2_pacer_reset(&input->pacer);
	free_frame_batch(stale, stale_count);
	wake_capture(input);
}

static void tick(void *opaque, float seconds)
{
	struct v4l2_gpu_input *input = opaque;
	const bool showing = obs_source_showing(input->source);
	const int64_t now_ns = (int64_t)os_gettime_ns();
	struct obs_video_info video;
	const int64_t nominal_period_ns = obs_get_video_info(&video) && video.fps_num
						  ? (int64_t)video.fps_den * 1000000000LL / video.fps_num
						  : llround((double)seconds * 1e9);

	AVFrame *frame = NULL;
	AVFrame *dropped[V4L2_GPU_QUEUE_CAP];
	size_t dropped_count = 0;

	pthread_mutex_lock(&input->lock);
	const bool was_enabled = capture_enabled(input);
	const bool was_showing = input->showing;
	input->showing = showing;
	const bool enabled_changed = was_enabled != capture_enabled(input);
	if (enabled_changed) {
		input->generation++;
		input->reset_pool = true;
	}
	if (input->reset_pool) {
		input->clear_pool = true;
		input->reset_pool = false;
		v4l2_pacer_reset(&input->pacer);
	}
	if (!showing || !capture_enabled(input)) {
		dropped_count = v4l2_queue_drain(input->queue, &input->queue_count, dropped);
		v4l2_pacer_reset(&input->pacer);
	} else {
		frame = v4l2_pacer_select(&input->pacer, input->queue, &input->queue_count, now_ns, nominal_period_ns,
					  dropped, &dropped_count);
	}
	const uint64_t generation = input->generation;
	pthread_mutex_unlock(&input->lock);

	free_frame_batch(dropped, dropped_count);
	if (enabled_changed)
		wake_capture(input);

	input->clear_render |= input->clear_pool || (was_showing && !showing);
	if (!frame && !input->clear_render && !v4l2_gpu_render_pending(input->render))
		return;

	const int width = frame ? frame->width : 0;
	const int height = frame ? frame->height : 0;
	enum v4l2_present_result result = V4L2_RENDER_BUSY;
	bool sync_ok = true;

	obs_enter_graphics();
	sync_ok = v4l2_gpu_render_collect(input->render);
	if (input->clear_render) {
		const bool could_import = v4l2_gpu_render_can_import(input->render);
		if (v4l2_gpu_render_clear(input->render, input->clear_pool)) {
			input->clear_render = false;
			input->clear_pool = false;
		}
		sync_ok &= !could_import || v4l2_gpu_render_can_import(input->render);
	}
	if (frame && !input->clear_render && sync_ok)
		result = v4l2_gpu_render_present(input->render, &frame);
	if (result == V4L2_PRESENTED) {
		os_atomic_set_long(&input->width, width);
		os_atomic_set_long(&input->height, height);
	}
	obs_leave_graphics();
	av_frame_free(&frame);

	if (!sync_ok || result == V4L2_SYNC_FAILED) {
		trigger_software_fallback(input, generation, NULL);
	} else if (result == V4L2_IMPORT_FAILED) {
		trigger_software_fallback(input, generation,
					  "VAAPI surface import failed, restarting capture with software decoding");
	} else if (result == V4L2_UNSUPPORTED_COLOR) {
		trigger_software_fallback(input, generation,
					  "Unsupported VAAPI colorimetry, restarting capture with software decoding");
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
