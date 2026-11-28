#ifndef GAMEPAD_VIDEO_H
#define GAMEPAD_VIDEO_H

#include <stdint.h>
#include <stdlib.h>

void *listen_video(void *x);
void request_idr();
size_t generate_sps_params(void *data, size_t size);
size_t generate_pps_params(void *data, size_t size);
size_t generate_h264_header(void *data, size_t size);
void write_bits(void *data, size_t size, size_t *bit_index, uint8_t value, size_t bit_width);
void write_exp_golomb(void *data, size_t buffer_size, size_t *bit_index, uint64_t value);
void write_signed_exp_golomb(void *data, size_t buffer_size, size_t *bit_index, int64_t value);

// Pipeline statistics (see vanilla_get_video_stats)
int64_t stats_now_us();
void stats_record_event_wait(int64_t us, size_t backlog);
void stats_record_input_interval(int64_t us);

#endif // GAMEPAD_VIDEO_H
