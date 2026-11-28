#include "video.h"

#ifdef _WIN32
#include <winsock2.h>
#else
#include <sys/socket.h>
#endif // _WIN32

#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "gamepad.h"
#include "vanilla.h"
#include "util.h"

typedef struct
{
    unsigned magic : 4;
    unsigned packet_type : 2;
    unsigned seq_id : 10;
    unsigned init : 1;
    unsigned frame_begin : 1;
    unsigned chunk_end : 1;
    unsigned frame_end : 1;
    unsigned has_timestamp : 1;
    unsigned payload_size : 11;
    unsigned timestamp : 32;
    uint8_t extended_header[8];
    uint8_t payload[2048];
} VideoPacket;

// Statically initialized because vanilla_request_idr() can be called by the
// frontend outside of the video thread's lifetime
static pthread_mutex_t idr_mutex = PTHREAD_MUTEX_INITIALIZER;
static int idr_is_queued = 0;

#define VIDEO_PACKET_QUEUE_MAX 1024
static VideoPacket video_packet_queue[VIDEO_PACKET_QUEUE_MAX];
static size_t video_packet_min = 0;
static size_t video_packet_max = 0;
static pthread_mutex_t video_packet_mutex;
static pthread_cond_t video_packet_cond;

static const uint8_t VANILLA_PPS_PARAMS[] = {
    0x00, 0x00, 0x00, 0x01, 0x68, 0xee, 0x06, 0x0c, 0xe8
};

void request_idr()
{
    pthread_mutex_lock(&idr_mutex);
    idr_is_queued = 1;
    pthread_mutex_unlock(&idr_mutex);
}

void send_idr_request_to_console(int socket_msg)
{
    // Rate limit requests. After a lost packet, every frame until the IDR
    // arrives would otherwise send another request, and on a lossy link
    // flooding the console with them only makes things worse (each IDR is a
    // large frame that's likely to lose a packet itself).
    static size_t last_request = 0;
    static int have_last_request = 0;
    const size_t IDR_REQUEST_INTERVAL_MS = 100;
    size_t now = get_millis();
    if (have_last_request && now - last_request < IDR_REQUEST_INTERVAL_MS) {
        return;
    }
    last_request = now;
    have_last_request = 1;

    // Make an IDR request to the Wii U?
    unsigned char idr_request[] = {1, 0, 0, 0}; // Undocumented
    vanilla_log("SENDING IDR");
    send_to_console(socket_msg, idr_request, sizeof(idr_request), PORT_MSG);
}

static uint8_t *write_slice_nal(int is_idr, int frame_decode_num, uint8_t *out)
{
	uint32_t slice_header = is_idr ? 0x25b804ff : (0x21e003ff | ((frame_decode_num & 0xff) << 13));
    *((uint32_t *)out) = htobe32(slice_header);
    return out + sizeof(uint32_t);

    static uint8_t idr_num = 0;

    uint8_t slice_nal[200];
    size_t bit_index = 0;

    // forbidden_zero_bit
    write_bits(slice_nal, sizeof(slice_nal), &bit_index, 0, 1);

    // nal_ref_idc
    write_bits(slice_nal, sizeof(slice_nal), &bit_index, is_idr ? 3 : 1, 2);

    // nal_unit_type
    write_bits(slice_nal, sizeof(slice_nal), &bit_index, is_idr ? 5 : 1, 5);

    // first_mb_in_slice
    write_exp_golomb(slice_nal, sizeof(slice_nal), &bit_index, 0);

    // slice_type
    write_exp_golomb(slice_nal, sizeof(slice_nal), &bit_index, is_idr ? 2 : 0);

    // pic_parameter_set_id
    write_exp_golomb(slice_nal, sizeof(slice_nal), &bit_index, 0);

    // frame_num
    const int fn_bits = 8;
    write_bits(slice_nal, sizeof(slice_nal), &bit_index, frame_decode_num, fn_bits);

    if (is_idr) {
        // idr_pic_id
        write_exp_golomb(slice_nal, sizeof(slice_nal), &bit_index, idr_num);
        idr_num++;

        // dec_ref_pic_marking() for IDR:
        write_bits(slice_nal, sizeof(slice_nal), &bit_index, 0, 1);     // no_output_of_prior_pics_flag
        write_bits(slice_nal, sizeof(slice_nal), &bit_index, 0, 1);     // long_term_reference_flag
    } else {
        // num_ref_idx_active_override_flag
        write_bits(slice_nal, sizeof(slice_nal), &bit_index, 1, 1);

        // num_ref_idx_l0_active_minus1
        write_exp_golomb(slice_nal, sizeof(slice_nal), &bit_index, 0);

        // ref_pic_list_modification_flag_l0 = 0 (no modifications)
        write_bits(slice_nal, sizeof(slice_nal), &bit_index, 0, 1);

        // dec_ref_pic_marking() for non-IDR:
        write_bits(slice_nal, sizeof(slice_nal), &bit_index, 0, 1);     // adaptive_ref_pic_marking_mode_flag = 0

        // CABAC: entropy_coding_mode_flag==1 and P-slice → must write cabac_init_idc
        write_exp_golomb(slice_nal, sizeof(slice_nal), &bit_index, 0);          // cabac_init_idc = 0 (good default)
    }

    // slice_qp_delta
    write_signed_exp_golomb(slice_nal, sizeof(slice_nal), &bit_index, 0);

    // deblocking_filter_control_present_flag == 1 → must write
    write_exp_golomb(slice_nal, sizeof(slice_nal), &bit_index, 0);          // disable_deblocking_filter_idc = 0
    write_signed_exp_golomb(slice_nal, sizeof(slice_nal), &bit_index, 0);          // slice_alpha_c0_offset_div2
    write_signed_exp_golomb(slice_nal, sizeof(slice_nal), &bit_index, 0);          // slice_beta_offset_div2

    size_t bytes = (bit_index + 7) >> 3;
    memcpy(out, slice_nal, bytes);
    out += bytes;

    return out;
}

// --- Network statistics (see vanilla_get_video_stats) ---

static pthread_mutex_t stats_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct {
    int have_seq;
    int last_seq;
    int have_ts;
    uint32_t last_ts;
    int64_t ts64;
    int64_t window_start_us;
    int64_t window_min_offset;
    int64_t prev_window_min_offset;
    int64_t interval_start_us;
    int64_t interval_first_ts;
    int64_t interval_first_local;
    int64_t interval_last_ts;
    int64_t interval_last_local;
    uint64_t delay_sum;
    uint32_t delay_count;
    uint32_t delay_max;
    uint32_t packets;
    uint32_t bytes;
    uint32_t lost;
    uint32_t late;
    uint64_t reorder_wait_sum_ms;
    uint32_t reorder_wait_count;
    uint32_t reorder_wait_max_ms;
    uint64_t assembly_sum;
    uint32_t assembly_count;
    uint32_t assembly_max;
    uint64_t event_wait_sum;
    uint32_t event_wait_count;
    uint32_t event_wait_max;
    uint32_t packet_backlog_max;
    uint32_t event_backlog_max;
    uint64_t input_interval_sum;
    uint32_t input_interval_count;
    uint32_t input_interval_max;
} vstats;

// When each packet in the receive ring was received
static int64_t packet_recv_us[1024];

static void stats_add(uint64_t *sum, uint32_t *count, uint32_t *max, int64_t us)
{
    if (us < 0) us = 0;
    pthread_mutex_lock(&stats_mutex);
    *sum += (uint64_t) us;
    (*count)++;
    if ((uint32_t) us > *max) *max = (uint32_t) us;
    pthread_mutex_unlock(&stats_mutex);
}

void stats_record_event_wait(int64_t us, size_t backlog)
{
    stats_add(&vstats.event_wait_sum, &vstats.event_wait_count, &vstats.event_wait_max, us);
    pthread_mutex_lock(&stats_mutex);
    if (backlog > vstats.event_backlog_max) vstats.event_backlog_max = (uint32_t) backlog;
    pthread_mutex_unlock(&stats_mutex);
}

void stats_record_input_interval(int64_t us)
{
    stats_add(&vstats.input_interval_sum, &vstats.input_interval_count, &vstats.input_interval_max, us);
}

static void stats_record_packet_backlog(size_t backlog)
{
    pthread_mutex_lock(&stats_mutex);
    if (backlog > vstats.packet_backlog_max) vstats.packet_backlog_max = (uint32_t) backlog;
    pthread_mutex_unlock(&stats_mutex);
}

int64_t stats_now_us()
{
    struct timespec spec;
    clock_gettime(CLOCK_REALTIME, &spec);
    return (int64_t) spec.tv_sec * 1000000 + spec.tv_nsec / 1000;
}

static void record_video_packet_stats(const VideoPacket *raw, size_t size)
{
    // Decode the header from a copy, the consumer thread decodes the original
    VideoPacket hdr;
    memcpy(&hdr, raw, 8);
    uint8_t *b = (uint8_t *) &hdr;
    for (size_t i = 0; i < 4; i++) {
        b[i] = reverse_bits(b[i], 8);
    }
    int seq = reverse_bits(hdr.seq_id, 10);
    int64_t local = stats_now_us();

    pthread_mutex_lock(&stats_mutex);

    if (!vstats.interval_start_us) {
        vstats.interval_start_us = local;
    }

    vstats.packets++;
    vstats.bytes += size;

    // Packet loss from gaps in the 10-bit sequence number
    if (!vstats.have_seq) {
        vstats.have_seq = 1;
        vstats.last_seq = seq;
    } else {
        int gap = (seq - vstats.last_seq - 1) & (VIDEO_PACKET_QUEUE_MAX - 1);
        if (gap < VIDEO_PACKET_QUEUE_MAX / 2) {
            vstats.lost += gap;
            vstats.last_seq = seq;
        } else {
            // Arrived after a later packet: it was late, not lost
            vstats.late++;
            if (vstats.lost) vstats.lost--;
        }
    }

    // Queueing delay from the console's timestamps. Unlike the bit fields
    // before it, the timestamp is a plain big-endian 32-bit value.
    if (hdr.has_timestamp) {
        const uint8_t *raw_bytes = (const uint8_t *) raw;
        uint32_t ts = ((uint32_t) raw_bytes[4] << 24) | ((uint32_t) raw_bytes[5] << 16)
                    | ((uint32_t) raw_bytes[6] << 8) | (uint32_t) raw_bytes[7];
        if (!vstats.have_ts) {
            vstats.have_ts = 1;
            vstats.ts64 = ts;
            vstats.window_start_us = local;
            vstats.window_min_offset = INT64_MAX;
            vstats.prev_window_min_offset = INT64_MAX;
        } else {
            vstats.ts64 += (int32_t) (ts - vstats.last_ts);
        }
        vstats.last_ts = ts;

        // Offset between our clock and the console's. Its minimum over the
        // last 10-20 s is the "no queueing" baseline (windowed, so slow
        // drift between the two clocks doesn't accumulate).
        int64_t offset = local - vstats.ts64;
        if (local - vstats.window_start_us > 10000000) {
            vstats.prev_window_min_offset = vstats.window_min_offset;
            vstats.window_min_offset = INT64_MAX;
            vstats.window_start_us = local;
        }
        if (offset < vstats.window_min_offset) {
            vstats.window_min_offset = offset;
        }
        int64_t base = vstats.window_min_offset < vstats.prev_window_min_offset
            ? vstats.window_min_offset : vstats.prev_window_min_offset;
        uint32_t delay = (uint32_t) (offset - base);
        vstats.delay_sum += delay;
        vstats.delay_count++;
        if (delay > vstats.delay_max) {
            vstats.delay_max = delay;
        }

        // Track the span of timestamps and of local time over the interval.
        // Using min/max instead of first/last keeps reordered packets from
        // skewing the ratio.
        if (!vstats.interval_first_local) {
            vstats.interval_first_ts = vstats.ts64;
            vstats.interval_last_ts = vstats.ts64;
            vstats.interval_first_local = local;
        }
        if (vstats.ts64 < vstats.interval_first_ts) vstats.interval_first_ts = vstats.ts64;
        if (vstats.ts64 > vstats.interval_last_ts) vstats.interval_last_ts = vstats.ts64;
        vstats.interval_last_local = local;
    }

    pthread_mutex_unlock(&stats_mutex);
}

static void record_reorder_wait(size_t wait_ms)
{
    pthread_mutex_lock(&stats_mutex);
    vstats.reorder_wait_sum_ms += wait_ms;
    vstats.reorder_wait_count++;
    if (wait_ms > vstats.reorder_wait_max_ms) {
        vstats.reorder_wait_max_ms = (uint32_t) wait_ms;
    }
    pthread_mutex_unlock(&stats_mutex);
}

void vanilla_get_video_stats(vanilla_video_stats_t *stats)
{
    int64_t local = stats_now_us();

    pthread_mutex_lock(&stats_mutex);

    memset(stats, 0, sizeof(*stats));
    stats->packets = vstats.packets;
    stats->bytes = vstats.bytes;
    stats->lost = vstats.lost;
    stats->late = vstats.late;
    if (vstats.delay_count) {
        stats->delay_avg_us = (uint32_t) (vstats.delay_sum / vstats.delay_count);
    }
    stats->delay_max_us = vstats.delay_max;
    if (vstats.reorder_wait_count) {
        stats->reorder_wait_avg_us = (uint32_t) (vstats.reorder_wait_sum_ms * 1000 / vstats.reorder_wait_count);
    }
    stats->reorder_wait_max_us = vstats.reorder_wait_max_ms * 1000;
    if (vstats.assembly_count) stats->assembly_avg_us = (uint32_t) (vstats.assembly_sum / vstats.assembly_count);
    stats->assembly_max_us = vstats.assembly_max;
    if (vstats.event_wait_count) stats->event_wait_avg_us = (uint32_t) (vstats.event_wait_sum / vstats.event_wait_count);
    stats->event_wait_max_us = vstats.event_wait_max;
    stats->packet_backlog_max = vstats.packet_backlog_max;
    stats->event_backlog_max = vstats.event_backlog_max;
    if (vstats.input_interval_count) stats->input_interval_avg_us = (uint32_t) (vstats.input_interval_sum / vstats.input_interval_count);
    stats->input_interval_max_us = vstats.input_interval_max;
    int64_t local_span = vstats.interval_last_local - vstats.interval_first_local;
    if (local_span > 0) {
        stats->clock_permille = (uint32_t) ((vstats.interval_last_ts - vstats.interval_first_ts) * 1000 / local_span);
    }
    if (vstats.interval_start_us) {
        stats->elapsed_ms = (uint32_t) ((local - vstats.interval_start_us) / 1000);
    }

    // Start a new interval
    vstats.packets = vstats.bytes = vstats.lost = vstats.late = 0;
    vstats.delay_sum = 0;
    vstats.delay_count = 0;
    vstats.delay_max = 0;
    vstats.reorder_wait_sum_ms = 0;
    vstats.reorder_wait_count = 0;
    vstats.reorder_wait_max_ms = 0;
    vstats.assembly_sum = vstats.assembly_count = vstats.assembly_max = 0;
    vstats.event_wait_sum = vstats.event_wait_count = vstats.event_wait_max = 0;
    vstats.packet_backlog_max = vstats.event_backlog_max = 0;
    vstats.input_interval_sum = vstats.input_interval_count = vstats.input_interval_max = 0;
    vstats.interval_start_us = local;
    vstats.interval_first_local = 0;

    pthread_mutex_unlock(&stats_mutex);
}

// Set by the reorder stage when it gave up waiting for missing packets
static int video_gap_detected = 0;

void handle_video_packet(gamepad_context_t *ctx, VideoPacket *vp)
{
    //
    // === IMPORTANT NOTE! ===
    //
    // This for loop skips vp->magic, vp->packet_type, and vp->timestamp to save processing.
    // If you want those, you'll have to adjust this loop.
    //
    uint8_t *data = (uint8_t *) vp;
    for (size_t i = 0; i < 4; i++) {
        data[i] = reverse_bits(data[i], 8);
    }

    // vp->magic = reverse_bits(vp->magic, 4);
    // vp->packet_type = reverse_bits(vp->packet_type, 2);
    // vp->timestamp = reverse_bits(vp->timestamp, 32);
    vp->seq_id = reverse_bits(vp->seq_id, 10);
    vp->payload_size = reverse_bits(vp->payload_size, 11);

    // Check if packet is IDR (instantaneous decoder refresh)
    int is_idr = 0;
    for (int i = 0; i < sizeof(vp->extended_header); i++) {
        if (vp->extended_header[i] == 0x80) {
            is_idr = 1;
            break;
        }
    }

    // Check if this is the beginning of the packet
    static VideoPacket *video_segments[VIDEO_PACKET_QUEUE_MAX];
    static int video_packet_seq = -1;
    static int video_packet_seq_end = -1;
    static int video_complete_frame = 0;

	static uint8_t frame_decode_num = 0;

    if (video_gap_detected) {
        // Packets were lost. They may have been an entire frame (begin and
        // end included), which nothing below would notice, so make sure the
        // next frame asks for an IDR instead of being decoded on top of a
        // frame the decoder never saw.
        video_gap_detected = 0;
        video_complete_frame = 0;
    }

    if (vp->frame_begin) {
        video_packet_seq = vp->seq_id;
        video_packet_seq_end = -1;

        memset(video_segments, 0, sizeof(video_segments));

        if (is_idr) {
            frame_decode_num = 0;
        } else {
            frame_decode_num++;
        }

        if (!video_complete_frame && !is_idr) {
            send_idr_request_to_console(ctx->socket_msg);
            return;
        }

        video_complete_frame = 0;
    }

    pthread_mutex_lock(&idr_mutex);
    if (idr_is_queued) {
        send_idr_request_to_console(ctx->socket_msg);
        idr_is_queued = 0;
    }
    pthread_mutex_unlock(&idr_mutex);

    // vanilla_log("set seq_id %i = %p", vp->seq_id, vp);
    video_segments[vp->seq_id] = vp;

	if (vp->frame_end) {
        if (video_packet_seq_end != -1 || video_packet_seq == -1) {
            // Either we never saw this frame's first packet, or the previous
            // frame never completed and this end belongs to a newer frame
            // whose first packet was lost. Either way this frame can't be
            // assembled (and must not be stitched together from two frames),
            // so make sure the next frame asks for an IDR.
            video_packet_seq = -1;
            video_complete_frame = 0;
        }
        video_packet_seq_end = vp->seq_id;
    }

    if (video_packet_seq != -1 && video_packet_seq_end != -1) {
        int complete_frame = 1;
        {
            int current_index = video_packet_seq;
            while (1) {
                if (!video_segments[current_index]) {
                    complete_frame = 0;
                    vanilla_log("damn, incomplete frame (missing %i)", current_index);
                    break;
                }

                if (current_index == video_packet_seq_end) {
                    break;
                }

                current_index = (current_index + 1) % VIDEO_PACKET_QUEUE_MAX;
            }
        }

        if (complete_frame) {
            video_complete_frame = 1;

			// Encapsulate packet data into NAL unit
			vanilla_event_t *event;
			int ret = acquire_event(ctx->event_loop, &event);

			event->type = VANILLA_EVENT_VIDEO;

			uint8_t *video_packet = event->data;

			const int OLD_CODE = 1;
			if (OLD_CODE) {
				uint8_t *nals_current = video_packet;
                static const char *frame_start_word = "\x00\x00\x00\x01";

				if (is_idr) {
					uint8_t sps[200], pps[200];
					size_t sps_size = generate_sps_params(sps, sizeof(sps));
					size_t pps_size = generate_pps_params(pps, sizeof(pps));

					memcpy(nals_current, frame_start_word, 4);
					nals_current += 4;

					memcpy(nals_current, sps, sps_size);
					nals_current += sps_size;

					memcpy(nals_current, pps, pps_size);
					nals_current += pps_size;
				}

                memcpy(nals_current, frame_start_word, 4);
                nals_current += 4;

                nals_current = write_slice_nal(is_idr, frame_decode_num, nals_current);

				// Get pointer to first packet's payload
				int current_index = video_packet_seq;
				uint8_t *from = video_segments[current_index]->payload;

				memcpy(nals_current, from, 2);
				nals_current += 2;

				// Escape codes
				int byte = 2;
				while (1) {
					uint8_t *data = video_segments[current_index]->payload;
					size_t pkt_size = video_segments[current_index]->payload_size;
					while (byte < pkt_size) {
						if (data[byte] <= 3 && *(nals_current - 2) == 0 && *(nals_current - 1) == 0) {
							*nals_current = 3;
							nals_current++;
						}
						*nals_current = data[byte];
						nals_current++;
						byte++;
					}

					if (current_index == video_packet_seq_end) {
						break;
					}

					byte = 0;
					current_index = (current_index + 1) % VIDEO_PACKET_QUEUE_MAX;
				}

				event->size = (nals_current - video_packet);
			} else {
				uint8_t *out = video_packet;
				out += 4; // Make room for size

                out = write_slice_nal(is_idr, frame_decode_num, out);

				// vanilla_log_no_newline("generated slice NAL header:");
				// for (size_t i = 0; i < bytes; i++) {
				// 	vanilla_log_no_newline(" %02x", slice_nal[i] & 0xFF);
				// }
				// vanilla_log_no_newline("\n");

				// uint32_t slice_header = is_idr ? 0x25b804ff : (0x21e003ff | ((0 & 0xff) << 13));
				// *(uint32_t*)out = htobe32(slice_header);
				// out += sizeof(uint32_t);

				int i = video_packet_seq;

				size_t offset = 0;
				while (1) {
					uint8_t *data = video_segments[i]->payload;
					size_t sz = video_segments[i]->payload_size - offset;

					memcpy(out, data + offset, sz);
					out += sz;

					offset = 0;

					if (i == video_packet_seq_end) {
						break;
					}

					i = (i + 1) % VIDEO_PACKET_QUEUE_MAX;
				}

				// Go back and write size
				*((uint32_t *)video_packet) = htobe32(out - (video_packet + 4));

				event->size = (out - video_packet);
			}

			// vanilla_log_no_newline("a few bytes from the packet:");
			// for (size_t i = 0; i < 64; i++) {
			// 	// vanilla_log_no_newline(" %02x", video_segments[video_packet_seq]->payload[i] & 0xFF);
			// 	vanilla_log_no_newline(" %02x", video_packet[i] & 0xFF);
			// }
			// vanilla_log_no_newline("\n");

			release_event(ctx->event_loop);

            if (vp >= video_packet_queue && vp < video_packet_queue + VIDEO_PACKET_QUEUE_MAX) {
                stats_add(&vstats.assembly_sum, &vstats.assembly_count, &vstats.assembly_max,
                          stats_now_us() - packet_recv_us[vp - video_packet_queue]);
            }

            // Done with this frame. Don't let later stray packets (e.g.
            // reordered ones) trigger it being emitted a second time.
            video_packet_seq = -1;
            video_packet_seq_end = -1;
        } else {
            // We didn't receive the complete frame so we'll skip it here
        }
    }
}

// --- Reordering ---
//
// UDP packets can arrive out of order, e.g. when relayed through a PC
// running vanilla-pipe and then over Wi-Fi (users have seen most packets
// arrive out of order on such a path). Frame assembly below assumes packets
// arrive in order and would drop or mis-assemble frames otherwise, so put
// them back in sequence-number order first, waiting briefly for stragglers.

// Packets further ahead than this are treated as stale (already given up on)
#define REORDER_WINDOW       (VIDEO_PACKET_QUEUE_MAX / 2)
// Give up waiting for a missing packet once this many later ones are held...
#define REORDER_MAX_HELD     256
// ...or once the oldest held packet has waited this long
#define REORDER_MAX_WAIT_MS  40

static VideoPacket *reorder_slots[VIDEO_PACKET_QUEUE_MAX];
static size_t reorder_arrival[VIDEO_PACKET_QUEUE_MAX];
static int reorder_expected = -1;
static int reorder_held = 0;

static void record_reorder_wait(size_t wait_ms);

static void reorder_reset()
{
    memset(reorder_slots, 0, sizeof(reorder_slots));
    reorder_expected = -1;
    reorder_held = 0;
}

static int peek_video_seq(const VideoPacket *vp)
{
    // Decode the sequence number from a copy, handle_video_packet decodes the
    // header in place later
    VideoPacket hdr;
    memcpy(&hdr, vp, 4);
    uint8_t *b = (uint8_t *) &hdr;
    for (size_t i = 0; i < 4; i++) {
        b[i] = reverse_bits(b[i], 8);
    }
    return reverse_bits(hdr.seq_id, 10);
}

static void reorder_video_packet(gamepad_context_t *ctx, VideoPacket *vp)
{
    const int mask = VIDEO_PACKET_QUEUE_MAX - 1;
    int seq = peek_video_seq(vp);
    size_t now = get_millis();

    if (reorder_expected < 0) {
        reorder_expected = seq;
    }

    int distance = (seq - reorder_expected) & mask;
    if (distance >= REORDER_WINDOW) {
        // Older than what we've already passed on: arrived too late
        return;
    }
    if (reorder_slots[seq]) {
        // Duplicate
        return;
    }

    reorder_slots[seq] = vp;
    reorder_arrival[seq] = now;
    reorder_held++;

    while (reorder_held > 0) {
        VideoPacket *next = reorder_slots[reorder_expected];
        if (next) {
            // Next packet in sequence is here, pass it on
            reorder_slots[reorder_expected] = NULL;
            reorder_held--;
            record_reorder_wait(get_millis() - reorder_arrival[reorder_expected]);
            reorder_expected = (reorder_expected + 1) & mask;
            handle_video_packet(ctx, next);
            continue;
        }

        // Missing a packet. Find the next one we do have and how long the
        // oldest held packet has been waiting.
        int next_available = -1;
        size_t oldest = now;
        for (int i = 1; i < REORDER_WINDOW; i++) {
            int s = (reorder_expected + i) & mask;
            if (reorder_slots[s]) {
                if (next_available < 0) {
                    next_available = s;
                }
                if (reorder_arrival[s] < oldest) {
                    oldest = reorder_arrival[s];
                }
            }
        }

        if (next_available >= 0
            && (reorder_held >= REORDER_MAX_HELD || now - oldest >= REORDER_MAX_WAIT_MS)) {
            // Waited long enough, the missing packets are lost
            reorder_expected = next_available;
            video_gap_detected = 1;
            continue;
        }

        break;
    }
}

void *consume_video_packets(void *data)
{
    gamepad_context_t *ctx = (gamepad_context_t *) data;

    boost_thread_priority();

    pthread_mutex_lock(&video_packet_mutex);

    while (!is_interrupted()) {
        while (video_packet_min < video_packet_max) {
            VideoPacket *vp = &video_packet_queue[video_packet_min % VIDEO_PACKET_QUEUE_MAX];
            stats_record_packet_backlog(video_packet_max - video_packet_min);

            pthread_mutex_unlock(&video_packet_mutex);
            reorder_video_packet(ctx, vp);
            pthread_mutex_lock(&video_packet_mutex);

            video_packet_min++;
        }
        pthread_cond_wait(&video_packet_cond, &video_packet_mutex);
    }

    pthread_mutex_unlock(&video_packet_mutex);
}

size_t generate_h264_header(void *data, size_t size)
{
    uint8_t *output = (uint8_t *) data;

    static const char *frame_start_word = "\x00\x00\x00\x01";
    memcpy(output, frame_start_word, 4);
    output += 4;

    size_t sps = generate_sps_params(output, size - 4);
    output += sps;

    size_t pps = generate_pps_params(output, size - 4 - sps);
    output += pps;

    return (uintptr_t) output - (uintptr_t) data;
}

void *listen_video(void *x)
{
    // Receive video
    gamepad_context_t *info = (gamepad_context_t *) x;
    ssize_t size;

    boost_thread_priority();

    reorder_reset();

    pthread_mutex_init(&video_packet_mutex, NULL);
    pthread_cond_init(&video_packet_cond, NULL);

    pthread_t video_consumer_thread;
    pthread_create(&video_consumer_thread, 0, consume_video_packets, info);

    do {
        VideoPacket *vp = &video_packet_queue[video_packet_max % VIDEO_PACKET_QUEUE_MAX];
        size = recv(info->socket_vid, (void *) vp, sizeof(VideoPacket), 0);
        if (size > 0) {
            packet_recv_us[video_packet_max % VIDEO_PACKET_QUEUE_MAX] = stats_now_us();
            record_video_packet_stats(vp, size);

            pthread_mutex_lock(&video_packet_mutex);
            video_packet_max++;
            if (video_packet_max == video_packet_min + VIDEO_PACKET_QUEUE_MAX) {
                vanilla_log("WARNING: ROLLED OVER VIDEO PACKET QUEUE");
            }
            pthread_cond_broadcast(&video_packet_cond);
            pthread_mutex_unlock(&video_packet_mutex);
            // (info, vp, size, info->socket_msg);
        }
    } while (!is_interrupted());

    // Wake up consumer thread so it can check the is_interrupted signal
    pthread_mutex_lock(&video_packet_mutex);
    pthread_cond_broadcast(&video_packet_cond);
    pthread_mutex_unlock(&video_packet_mutex);
    pthread_join(video_consumer_thread, 0);

    pthread_cond_destroy(&video_packet_cond);
    pthread_mutex_destroy(&video_packet_mutex);

    pthread_exit(NULL);

    return NULL;
}

void write_bits(void *data, size_t buffer_size, size_t *bit_index, uint8_t value, size_t bit_width)
{
    const size_t size_of_byte = 8;

    assert(bit_width <= size_of_byte);

    // Calculate offsets
    size_t offset = *bit_index;
    uint8_t *bytes = (uint8_t *) data;
    size_t byte_offset = offset / size_of_byte;

    // NOTE: If this was big endian, the value would need to be shifted to the upper most 8 bits manually

    // Shift to the right for placing into buffer
    size_t local_bit_offset = offset - (byte_offset * size_of_byte);
    size_t remainder = size_of_byte - local_bit_offset;

    // Put bits into the right place in the uint16
    // Promote value to a 16-bit buffer (in case it crosses an 8-bit alignment boundary)
    uint16_t shifted = value << (size_of_byte - bit_width) >> local_bit_offset;

    // Clear any non-zero bits if necessary
    bytes[byte_offset] = (bytes[byte_offset] >> remainder) << remainder;

    // Put bits into buffer
    if (buffer_size - byte_offset > 1) {
        bytes[byte_offset + 1] = 0;
        uint16_t *words = (uint16_t *) (&bytes[byte_offset]);
        *words |= shifted;
    } else {
        uint8_t shifted_byte = shifted;
        // NOTE: If this was big endian, we'd need to get the upper 8 bits manually
        bytes[byte_offset] |= shifted_byte;
    }

    // Increment bit counter by bits
    offset += bit_width;
    *bit_index = offset;
}

void write_exp_golomb(void *data, size_t buffer_size, size_t *bit_index, uint64_t value)
{
    const size_t size_of_byte = 8;

    // x + 1
    uint64_t exp_golomb_value = value + 1;

    // Count how many bits are in this byte
    int leading_zeros = 0;
    const size_t num_bits = sizeof(value)*size_of_byte;
    for (size_t i = 0; i < num_bits; i++) {
        if (exp_golomb_value & (1ULL << (num_bits - i - 1))) {
            break;
        } else {
            leading_zeros++;
        }
    }

    int bit_width = ((sizeof(value) * size_of_byte) - leading_zeros);

    int exp_golomb_leading_zeros = bit_width - 1;

    for (int i = 0; i < exp_golomb_leading_zeros; i += size_of_byte) {
        write_bits(data, buffer_size, bit_index, 0, MIN(size_of_byte, exp_golomb_leading_zeros - i));
    }

    int total_bytes = (bit_width / size_of_byte);
    if (bit_width % size_of_byte != 0) {
        total_bytes++;
    }
    for (int i = 0; i < total_bytes; i++) {
        int write_count;
        if (i == 0 && bit_width % size_of_byte != 0) {
            write_count = bit_width % size_of_byte;
        } else {
            write_count = MIN(bit_width, size_of_byte);
        }

        uint8_t byte = exp_golomb_value >> ((total_bytes - 1 - i) * size_of_byte);

        write_bits(data, buffer_size, bit_index, byte, write_count);
    }
}

// void write_signed_exp_golomb(void *data, size_t buffer_size, size_t *bit_index, int64_t value)
// {
//     uint64_t codeNum = (value <= 0) ? (uint64_t)(-value*2) : (uint64_t)(value*2-1);
//     write_exp_golomb(data, buffer_size, bit_index, codeNum-1);
// }

void write_signed_exp_golomb(void *data, size_t buffer_size, size_t *bit_index, int64_t value)
{
    uint64_t codeNum;

    if (value > 0) {
        codeNum = ((uint64_t)value << 1) - 1;  // 2*v - 1
    } else {
        // value <= 0
        codeNum = (uint64_t)(-value) << 1;     // -2*v
    }

    write_exp_golomb(data, buffer_size, bit_index, codeNum);
}

size_t generate_sps_params(void *data, size_t size)
{
    // memcpy(data, VANILLA_SPS_PARAMS, MIN(sizeof(VANILLA_SPS_PARAMS), size));
    // return sizeof(VANILLA_SPS_PARAMS);

    //
    // Reference: https://www.cardinalpeak.com/blog/the-h-264-sequence-parameter-set
    //

    size_t bit_index = 0;

    // forbidden_zero_bit
    write_bits(data, size, &bit_index, 0, 1);

    // nal_ref_idc = 3 (important/SPS)
    write_bits(data, size, &bit_index, 3, 2);

    // nal_unit_type = 7 (SPS)
    write_bits(data, size, &bit_index, 7, 5);

    // profile_idc = 100 (not sure if this is correct, seems to work)
    write_bits(data, size, &bit_index, 100, 8);

    // constraint_set0_flag
    write_bits(data, size, &bit_index, 0, 1);

    // constraint_set1_flag
    write_bits(data, size, &bit_index, 0, 1);

    // constraint_set2_flag
    write_bits(data, size, &bit_index, 0, 1);

    // constraint_set3_flag
    write_bits(data, size, &bit_index, 0, 1);

    // constraint_set4_flag
    write_bits(data, size, &bit_index, 0, 1);

    // constraint_set5_flag
    write_bits(data, size, &bit_index, 0, 1);

    // reserved_zero_2bits
    write_bits(data, size, &bit_index, 0, 2);

    // level_idc (not sure if this is correct, seems to work)
    write_bits(data, size, &bit_index, 0x20, 8);

    // seq_parameter_set_id
    write_exp_golomb(data, size, &bit_index, 0);

    // chroma_format_idc
    write_exp_golomb(data, size, &bit_index, 1);

    // bit_depth_luma_minus8
    write_exp_golomb(data, size, &bit_index, 0);

    // bit_depth_chroma_minus8
    write_exp_golomb(data, size, &bit_index, 0);

    // qpprime_y_zero_transform_bypass_flag
    write_bits(data, size, &bit_index, 0, 1);

    // seq_scaling_matrix_present_flag
    write_bits(data, size, &bit_index, 0, 1);

    // log2_max_frame_num_minus4
    write_exp_golomb(data, size, &bit_index, 4);

    // pic_order_cnt_type
    write_exp_golomb(data, size, &bit_index, 2);

    // max_num_ref_frames
    write_exp_golomb(data, size, &bit_index, 1);

    // gaps_in_frame_num_value_allowed_flag
    write_bits(data, size, &bit_index, 1, 1);

    // pic_width_in_mbs_minus1
    write_exp_golomb(data, size, &bit_index, 53);

    // pic_height_in_map_units_minus1
    write_exp_golomb(data, size, &bit_index, 29);

    // frame_mbs_only_flag
    write_bits(data, size, &bit_index, 1, 1);

    // direct_8x8_inference_flag
    write_bits(data, size, &bit_index, 1, 1);

    // frame_cropping_flag
    write_bits(data, size, &bit_index, 1, 1);

    // frame_crop_left_offset
    write_exp_golomb(data, size, &bit_index, 0);

    // frame_crop_right_offset
    write_exp_golomb(data, size, &bit_index, 5);

    // frame_crop_top_offset
    write_exp_golomb(data, size, &bit_index, 0);

    // frame_crop_bottom_offset
    write_exp_golomb(data, size, &bit_index, 0);

    // vui_parameters_present_flag
    int enable_vui = 1;
    write_bits(data, size, &bit_index, enable_vui, 1);

    if (enable_vui) {
        // aspect_ratio_info_present_flag
        write_bits(data, size, &bit_index, 0, 1);

        // overscan_info_present_flag
        write_bits(data, size, &bit_index, 0, 1);

        // video_signal_type_present_flag
        write_bits(data, size, &bit_index, 0, 1);

        // chroma_loc_info_present_flag
        write_bits(data, size, &bit_index, 0, 1);

        // timing_info_present_flag
        write_bits(data, size, &bit_index, 0, 1);

        // nal_hrd_parameters_present_flag
        write_bits(data, size, &bit_index, 0, 1);

        // vcl_hrd_parameters_present_flag
        write_bits(data, size, &bit_index, 0, 1);

        // pic_struct_present_flag
        write_bits(data, size, &bit_index, 0, 1);

        // bitstream_restriction_flag
        write_bits(data, size, &bit_index, 1, 1);

        // bitstream_restriction:
        {
            // motion_vectors_over_pic_boundaries_flag
            write_bits(data, size, &bit_index, 1, 1);

            // max_bytes_per_pic_denom
            write_exp_golomb(data, size, &bit_index, 2);

            // max_bits_per_mb_denom
            write_exp_golomb(data, size, &bit_index, 1);

            // log2_max_mv_length_horizontal
            write_exp_golomb(data, size, &bit_index, 16);

            // log2_max_mv_length_vertical
            write_exp_golomb(data, size, &bit_index, 16);

            // max_num_reorder_frames
            write_exp_golomb(data, size, &bit_index, 0);

            // max_dec_frame_buffering
            write_exp_golomb(data, size, &bit_index, 1);
        }
    }

    // RBSP trailing stop bit
    write_bits(data, size, &bit_index, 1, 1);

    // Alignment
    const int align = 8;
    if (bit_index % align != 0) {
        write_bits(data, size, &bit_index, 0, align - (bit_index % align));
    }

    return bit_index / align;
}

size_t generate_pps_params(void *data, size_t size)
{
    memcpy(data, VANILLA_PPS_PARAMS, MIN(sizeof(VANILLA_PPS_PARAMS), size));
    return sizeof(VANILLA_PPS_PARAMS);

	// size_t bit_index = 0;

    // // forbidden_zero_bit
    // write_bits(data, size, &bit_index, 0, 1);

    // // nal_ref_idc = 3 (important)
    // write_bits(data, size, &bit_index, 3, 2);

    // // nal_unit_type = 8 (PPS)
    // write_bits(data, size, &bit_index, 7, 5);

	// // pic_parameter_set_id
	// write_exp_golomb(data, size, &bit_index, 0);

	// // seq_parameter_set_id
	// write_exp_golomb(data, size, &bit_index, 0);

	// // entropy_coding_mode_flag
	// write_exp_golomb(data, size, &bit_index, 0);
}
