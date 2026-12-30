/* Build as in pacing.c with -L<build>/libobs -lobs -pthread and
 * $(pkg-config --cflags --libs libavcodec libavutil libswscale libva libv4l2).
 */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <libv4l2.h>
#include <libswscale/swscale.h>
#include <linux/videodev2.h>

static int test_ioctl(int dev, unsigned long request, ...);
static int test_setup(SwsContext *context, const AVFrame *output, const AVFrame *input);
#define v4l2_ioctl test_ioctl
#define sws_frame_setup test_setup
#include "../v4l2-helpers.c"
#undef blog
#include "../v4l2-gpu-input.c"
#undef v4l2_ioctl
#undef sws_frame_setup

static v4l2_std_id current_std;
static v4l2_std_id detected_std;
static struct v4l2_dv_timings current_timings;
static struct v4l2_dv_timings detected_timings;
static int sets;
static int queries;
static bool reject_timings;
static int setup_calls;
static bool reject_setup;

static int test_ioctl(int dev, unsigned long request, ...)
{
	UNUSED_PARAMETER(dev);
	va_list args;
	va_start(args, request);
	void *arg = va_arg(args, void *);
	va_end(args);
	switch (request) {
	case VIDIOC_G_STD:
		*(v4l2_std_id *)arg = current_std;
		return 0;
	case VIDIOC_QUERYSTD:
		queries++;
		*(v4l2_std_id *)arg = detected_std;
		return 0;
	case VIDIOC_S_STD:
		sets++;
		current_std = *(v4l2_std_id *)arg;
		return 0;
	case VIDIOC_G_DV_TIMINGS:
		*(struct v4l2_dv_timings *)arg = current_timings;
		return 0;
	case VIDIOC_QUERY_DV_TIMINGS:
		queries++;
		*(struct v4l2_dv_timings *)arg = detected_timings;
		return 0;
	case VIDIOC_ENUM_DV_TIMINGS:
		((struct v4l2_enum_dv_timings *)arg)->timings = current_timings;
		return 0;
	case VIDIOC_S_DV_TIMINGS:
		sets++;
		if (reject_timings)
			return -1;
		current_timings = *(struct v4l2_dv_timings *)arg;
		return 0;
	default:
		return -1;
	}
}

static int test_setup(SwsContext *context, const AVFrame *output, const AVFrame *input)
{
	setup_calls++;
	if (reject_setup)
		return AVERROR(ENOMEM);
	return sws_frame_setup(context, output, input);
}

static void test_modes(void)
{
	struct capture_settings settings = {.standard = -1, .timing = -1};
	struct capture_format_state active = {.has_std = true, .std_id = V4L2_STD_NTSC_M};
	current_std = active.std_id;
	detected_std = V4L2_STD_NTSC;
	assert(!device_format_changed(1, &active, &settings));
	assert(configure_standard(1, -1) == 0 && sets == 0);
	detected_std = V4L2_STD_PAL;
	assert(device_format_changed(1, &active, &settings));
	assert(configure_standard(1, -1) == 0 && current_std == detected_std && sets == 1);
	active.std_id = current_std;
	assert(!device_format_changed(1, &active, &settings));
	const int previous_queries = queries;
	settings.standard = V4L2_STD_NTSC_M;
	assert(configure_standard(1, settings.standard) == 0 && current_std == V4L2_STD_NTSC_M);
	active.std_id = current_std;
	assert(!device_format_changed(1, &active, &settings) && queries == previous_queries);

	active.has_std = false;
	active.has_dv_timings = true;
	current_timings.bt.width = active.dv_timings.bt.width = 1280;
	detected_timings.bt.width = 1920;
	assert(device_format_changed(1, &active, &settings));
	reject_timings = true;
	assert(configure_dv_timings(1, -1) < 0 && current_timings.bt.width == 1280);
	detected_timings.bt.width = 3840;
	reject_timings = false;
	assert(configure_dv_timings(1, -1) == 0 && current_timings.bt.width == 3840);
	active.dv_timings = current_timings;
	assert(!device_format_changed(1, &active, &settings));
	detected_timings.bt.width = 1920;
	settings.timing = 0;
	assert(configure_dv_timings(1, settings.timing) == 0 && current_timings.bt.width == 3840);
	assert(!device_format_changed(1, &active, &settings));
	puts("PASS automatic standards, explicit modes, and fresh DV detection after a rejected setting");
}

static void test_software(void)
{
	struct software_conversion conversion = {0};
	struct capture_settings settings = {.format = V4L2_PIX_FMT_MJPEG};
	AVFrame *input = av_frame_alloc();
	assert(input);
	input->width = 64;
	input->height = 64;
	input->format = AV_PIX_FMT_YUVJ420P;
	assert(av_frame_get_buffer(input, 0) == 0);
	for (int y = 0; y < 64; y++)
		memset(input->data[0] + y * input->linesize[0], 16, 64);
	for (int y = 0; y < 32; y++) {
		memset(input->data[1] + y * input->linesize[1], 128, 32);
		memset(input->data[2] + y * input->linesize[2], 128, 32);
	}

	uint64_t now = 1000000000;
	set_frame_color(input, &settings);
	assert(input->color_range == AVCOL_RANGE_JPEG && input->colorspace == AVCOL_SPC_BT470BG);
	reject_setup = true;
	assert(!software_frame(&conversion, input, now) && setup_calls == 1);
	assert(!software_frame(&conversion, input, now + 200000000) && setup_calls == 1);
	now += 250000000;
	assert(!software_frame(&conversion, input, now) && setup_calls == 2);
	reject_setup = false;
	assert(!software_frame(&conversion, input, now + 490000000) && setup_calls == 2);
	now += 500000000;
	AVFrame *output = software_frame(&conversion, input, now);
	assert(output && setup_calls == 3 && output->data[0][0] >= 14 && output->data[0][0] <= 18);
	av_frame_free(&output);

	input->format = AV_PIX_FMT_YUVJ420P;
	settings.color_range = VIDEO_RANGE_PARTIAL;
	set_frame_color(input, &settings);
	assert(input->format == AV_PIX_FMT_YUV420P && input->color_range == AVCOL_RANGE_MPEG);
	input->flags = AV_FRAME_FLAG_INTERLACED | AV_FRAME_FLAG_TOP_FIELD_FIRST;
	output = software_frame(&conversion, input, now);
	assert(output && output->flags == input->flags && output->data[0][0] <= 2);
	av_frame_free(&output);

	input->colorspace = AVCOL_SPC_BT2020_CL;
	assert(!software_frame(&conversion, input, now));
	assert(!software_frame(&conversion, input, now + 100000000));
	assert(setup_calls == 5);
	input->colorspace = AVCOL_SPC_BT709;
	output = software_frame(&conversion, input, now + 100000000);
	assert(output && setup_calls == 6);
	av_frame_free(&output);
	av_frame_free(&input);
	sws_free_context(&conversion.scaler);
	puts("PASS setup backoff and recovery, range overrides, and interlaced software conversion");
}

static void test_hardware(void)
{
	const uint64_t second = 1000000000ULL;
	struct v4l2_gpu_input input = {.lock = PTHREAD_MUTEX_INITIALIZER};
	struct hardware_health health = {.errors = 4};
	uint64_t now = 100 * second;

	hardware_decoded(&input, 0, &health, now);
	assert(input.hardware_worked && !health.errors);
	assert(!hardware_failed(&input, now));
	assert(!hardware_failed(&input, now) && !input.force_software);
	assert(hardware_failed(&input, now) && input.force_software);
	assert(!hardware_retry_due(&input, now + 9 * second) && input.force_software);
	now += 10 * second;
	assert(hardware_retry_due(&input, now) && !input.force_software);
	assert(hardware_failed(&input, now));
	assert(!hardware_retry_due(&input, now + 19 * second) && hardware_retry_due(&input, now + 20 * second));
	for (int i = 0; i < 20; i++)
		assert(hardware_failed(&input, now));
	assert(!hardware_retry_due(&input, now + 159 * second) && hardware_retry_due(&input, now + 160 * second));

	health = (struct hardware_health){0};
	hardware_decoded(&input, 0, &health, now);
	hardware_decoded(&input, 0, &health, now + 29 * second);
	assert(input.decode_failures);
	hardware_decoded(&input, 0, &health, now + 30 * second);
	assert(!hardware_failed(&input, now) && !input.force_software);

	/* Settings changed while the frame was decoded. */
	input = (struct v4l2_gpu_input){.lock = PTHREAD_MUTEX_INITIALIZER, .generation = 1};
	health = (struct hardware_health){0};
	hardware_decoded(&input, 0, &health, now);
	assert(!input.hardware_worked);

	for (int i = 0; i < 7; i++)
		hardware_failed(&input, now);
	assert(input.force_software && !hardware_retry_due(&input, UINT64_MAX));
	puts("PASS VAAPI restart, timed retry, and permanent fallback when it never worked");
}

int main(void)
{
	test_hardware();
	test_modes();
	test_software();
	return 0;
}
