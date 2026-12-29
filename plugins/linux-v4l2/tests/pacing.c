/* Build from the OBS source tree with libobs and FFmpeg headers available:
 * cc -O2 -ffunction-sections -fdata-sections -Ilibobs -I<build>/config \
 *    plugins/linux-v4l2/tests/pacing.c -Wl,--gc-sections -lm -o pacing-test
 */
#include <assert.h>
#include <stdio.h>

#include "../v4l2-gpu-input.c"

struct stats {
	int distinct;
	int repeats;
	int skips;
	int longest_gap;
	int uneven_steps;
	int64_t latency_ns;
};

static int64_t jitter(uint32_t *seed)
{
	*seed ^= *seed << 13;
	*seed ^= *seed >> 17;
	*seed ^= *seed << 5;
	return (int64_t)(*seed % 16000001U) - 8000000LL;
}

static struct stats simulate(double capture_fps, int output_fps, int phase, int mode)
{
	const int64_t render_period = llround(1e9 / output_fps);
	const int64_t capture_period = llround(1e9 / capture_fps);
	const int64_t origin = 1000000000LL + render_period * phase / 16;
	const int min_step = (int)fmax(1, floor(capture_fps / output_fps));
	const int max_step = (int)fmax(1, ceil(capture_fps / output_fps));
	const bool faults = mode >= 3;
	const bool arrival_jitter = mode % 3 != 0;
	const bool timestamp_jitter = mode % 3 == 2;
	const struct v4l2_capture_clock initial_clock = {
		.nominal_period_ns = capture_period,
		.period_ns = capture_period,
	};
	struct v4l2_capture_clock clock = initial_clock;
	struct v4l2_frame_pacer pacer = {0};
	struct v4l2_paced_frame queue[V4L2_GPU_QUEUE_CAP];
	struct stats result = {0};
	size_t count = 0;
	uint64_t seq = 0;
	uint32_t seed = 10007U + phase;
	int index = 0;
	int last = -1;
	int gap = 0;
	bool was_hidden = false;
	int raw_phase = 0;
	int64_t previous_raw = 0;
	int64_t capture_ns = origin;
	int64_t arrive_ns = origin + 5000000LL;

	for (int tick = 1; tick <= 600 * output_fps; tick++) {
		const int64_t now = 1000000000LL + tick * render_period;
		const bool hidden = faults && (tick / output_fps == 150 || tick / output_fps == 450);
		if (hidden != was_hidden) {
			count = 0;
			last = -1;
			gap = 0;
			v4l2_pacer_reset(&pacer);
			clock = initial_clock;
		}
		was_hidden = hidden;

		while (arrive_ns <= now) {
			if (!hidden) {
				int64_t raw = capture_ns + raw_phase + (timestamp_jitter ? jitter(&seed) : 0);
				if (faults && index % 1200 == 300) {
					raw_phase = raw_phase ? 0 : 55000000;
					raw = capture_ns + raw_phase;
				} else if (faults && index % 1200 == 600) {
					raw = previous_raw;
				} else if (faults && index % 1200 == 601) {
					raw = previous_raw - capture_period;
				} else if (faults && index % 1200 == 602) {
					raw = 0;
				}
				previous_raw = raw;
				const int64_t timestamp = capture_timestamp(&clock, raw, arrive_ns - 2000000LL, index);
				AVFrame *tag = (AVFrame *)(uintptr_t)(index + 1);
				v4l2_queue_push(queue, &count, &seq, tag, timestamp, arrive_ns, capture_cadence(&clock));
			}
			capture_ns = origin + llround(++index * (1e9 / capture_fps));
			arrive_ns = capture_ns + 5000000LL + (arrival_jitter ? jitter(&seed) : 0);
		}

		if (hidden)
			continue;
		AVFrame *dropped[V4L2_GPU_QUEUE_CAP];
		size_t dropped_count;
		AVFrame *frame = v4l2_pacer_select(&pacer, queue, &count, now, render_period, dropped, &dropped_count);
		if (last >= 0)
			gap++;
		if (!frame) {
			if (last >= 0)
				result.repeats++;
			continue;
		}

		const int picked = (int)(uintptr_t)frame - 1;
		assert(picked > last);
		if (last >= 0) {
			const int step = picked - last;
			result.skips += step - 1;
			if (step < min_step || step > max_step)
				result.uneven_steps++;
			if (gap > result.longest_gap)
				result.longest_gap = gap;
		}
		result.distinct++;
		const int64_t latency = now - (origin + llround(picked * (1e9 / capture_fps)));
		if (latency > result.latency_ns)
			result.latency_ns = latency;
		last = picked;
		gap = 0;
	}
	return result;
}

static void test_paired_delay(void)
{
	const int64_t capture_period = 16666667LL;
	const int64_t render_period = 33333333LL;
	const int64_t start = 1000000000LL;
	struct v4l2_frame_pacer pacer = {0};
	struct v4l2_paced_frame queue[V4L2_GPU_QUEUE_CAP];
	size_t count = 0;
	uint64_t seq = 0;
	int index = 0;
	int previous = 0;
	int64_t ts = start + render_period - 14000000LL;

	for (int tick = 1; tick <= 1800; tick++) {
		const int64_t now = start + tick * render_period;
		int64_t enqueue = ts + ((index / 2) % 2 ? 7000000LL : 3000000LL);
		while (enqueue <= now) {
			v4l2_queue_push(queue, &count, &seq, (AVFrame *)(uintptr_t)(index + 1), ts, enqueue,
					capture_period);
			ts += capture_period;
			index++;
			enqueue = ts + ((index / 2) % 2 ? 7000000LL : 3000000LL);
		}
		AVFrame *dropped[V4L2_GPU_QUEUE_CAP];
		size_t dropped_count;
		AVFrame *frame = v4l2_pacer_select(&pacer, queue, &count, now, render_period, dropped, &dropped_count);
		const int selected = (int)(uintptr_t)frame;
		assert(selected && (!previous || selected - previous == 2));
		previous = selected;
	}
	puts("60 -> 30 fps, 14 ms phase and paired 3/7 ms delay: all 1,799 steps advance by two frames");
}

int main(void)
{
	const double inputs[] = {24, 25, 30000.0 / 1001, 30, 30.03, 50, 60000.0 / 1001, 60};
	const int outputs[] = {30, 50, 60};
	bool passed = true;
	test_paired_delay();
	for (size_t i = 2; i <= 4; i++) {
		const struct stats steady = simulate(inputs[i], 30, 14, 1);
		printf("Near-phase %.3f -> 30 fps: %d repeats, %d skips, %d-tick gap\n",
		       inputs[i], steady.repeats, steady.skips, steady.longest_gap);
		passed &= (i == 2 ? steady.repeats <= 19 : steady.repeats == 0) &&
			  (i == 4 ? steady.skips >= 17 && steady.skips <= 19 : steady.skips == 0);
	}
	for (size_t j = 0; j < OBS_COUNTOF(outputs); j++) {
		const int output = outputs[j];
		for (size_t i = 0; i < OBS_COUNTOF(inputs); i++) {
			int worst_loss = 0;
			int worst_gap = 0;
			int worst_uneven = 0;
			int64_t worst_latency = 0;
			for (int mode = 0; mode < 6; mode++) {
				for (int phase = 0; phase < 16; phase++) {
					const struct stats s = simulate(inputs[i], output, phase, mode);
					const int ideal = (int)llround((mode >= 3 ? 598 : 600) * fmin(inputs[i], output));
					const int loss = ideal - s.distinct;
					if (loss > worst_loss)
						worst_loss = loss;
					if (s.longest_gap > worst_gap)
						worst_gap = s.longest_gap;
					if (s.latency_ns > worst_latency)
						worst_latency = s.latency_ns;
					if (mode < 3 && s.uneven_steps > worst_uneven)
						worst_uneven = s.uneven_steps;
					if (loss > (mode >= 3 ? 4 : 2) || s.latency_ns > 2e9 / output ||
					    s.longest_gap > ceil(output / inputs[i]) + 1 || (mode < 3 && s.uneven_steps)) {
						fprintf(stderr, "FAILED %.3f -> %d phase %d mode %d: %d repeats, %d skips, "
								"%d missing, %.2f ms latency, %d uneven steps\n",
							inputs[i], output, phase, mode, s.repeats, s.skips, loss,
							s.latency_ns / 1e6, s.uneven_steps);
						passed = false;
					}
				}
			}
			printf("%6.2f -> %d fps: up to %d missing, %d-tick gap, %.2f ms latency, %d uneven steps without faults\n",
			       inputs[i], output, worst_loss, worst_gap, worst_latency / 1e6, worst_uneven);
		}
	}
	return passed ? 0 : 1;
}
