
#include <assert.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>
#include <time.h>
#include <string.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#include "ags_output_mode.hpp"
#include "main.hpp"
#include "pipewire.hpp"
#include "steamcompmgr.hpp"
#include "log.hpp"

#include <spa/debug/format.h>

static LogScope pwr_log("pipewire");
// spa_meta_header DTS (PTS + dts_offset) is the game commit's CLOCK_MONOTONIC arrival.
#define AGS_PRESENT_ORIGIN "monotonic-commit-arrival-dts-v1"
static const char *ags_pts_origin() {
    const char *mode = getenv("AGS_CAPTURE_TIMESTAMP_MODE");
    return mode && strcmp(mode, "start") == 0
        ? "monotonic-snapshot-request-v1" : "monotonic-capture-complete-v1";
}


static struct pipewire_state pipewire_state = { .stream_node_id = SPA_ID_INVALID };
static int nudgePipe[2] = { -1, -1 };

// AGS_REMOTE: lets the compositor thread wait for the PipeWire thread to exit.
static std::mutex s_threadMutex;
static std::condition_variable s_threadExited;
static bool s_bThreadLive = false;
static std::atomic<bool> s_bStopRequested{false};
static std::atomic<bool> s_bLost{false};

// Pending buffer for PipeWire → steamcompmgr
static std::atomic<struct pipewire_buffer *> out_buffer;
// Pending buffer for steamcompmgr → PipeWire
static std::atomic<struct pipewire_buffer *> in_buffer;

// Requested capture size
static uint32_t s_nRequestedWidth;
static uint32_t s_nRequestedHeight;
static uint32_t s_nCaptureWidth;
static uint32_t s_nCaptureHeight;
static uint32_t s_nOutputWidth;
static uint32_t s_nOutputHeight;

static bool chroma_plane(uint32_t format) {
	return format == SPA_VIDEO_FORMAT_NV12 || format == SPA_VIDEO_FORMAT_P010_10LE;
}

static void destroy_buffer(struct pipewire_buffer *buffer) {
	assert(buffer->buffer == nullptr);

	switch (buffer->type) {
	case SPA_DATA_MemFd:
	{
		off_t size = buffer->shm.stride * buffer->video_info.size.height;
		if (chroma_plane(buffer->video_info.format)) {
			size += buffer->shm.stride * ((buffer->video_info.size.height + 1) / 2);
		}
		munmap(buffer->shm.data, size);
		close(buffer->shm.fd);
		break;
	}
	case SPA_DATA_DmaBuf:
		break; // nothing to do
	default:
		assert(false); // unreachable
	}	

	// If out_buffer == buffer, then set it to nullptr.
	// We don't care about the result.
	struct pipewire_buffer *buffer1 = buffer;
	out_buffer.compare_exchange_strong(buffer1, nullptr);
	struct pipewire_buffer *buffer2 = buffer;
	in_buffer.compare_exchange_strong(buffer2, nullptr);

	delete buffer;
}

void pipewire_destroy_buffer(struct pipewire_buffer *buffer)
{
	destroy_buffer(buffer);
}

static void calculate_capture_size()
{
	s_nCaptureWidth = s_nOutputWidth;
	s_nCaptureHeight = s_nOutputHeight;

	if (s_nRequestedWidth > 0 && s_nRequestedHeight > 0 &&
	    (s_nOutputWidth > s_nRequestedWidth || s_nOutputHeight > s_nRequestedHeight)) {
		// Need to clamp to the smallest dimension
		float flRatioW = static_cast<float>(s_nRequestedWidth) / s_nOutputWidth;
		float flRatioH = static_cast<float>(s_nRequestedHeight) / s_nOutputHeight;
		if (flRatioW <= flRatioH) {
			s_nCaptureWidth = s_nRequestedWidth;
			s_nCaptureHeight = static_cast<uint32_t>(ceilf(flRatioW * s_nOutputHeight));
		} else {
			s_nCaptureWidth = static_cast<uint32_t>(ceilf(flRatioH * s_nOutputWidth));
			s_nCaptureHeight = s_nRequestedHeight;
		}
	}

	// NV12 is 4:2:0 subsampled and only valid at even dimensions, but the ratio math can round odd.
	constexpr uint32_t kCaptureAlign = 2;
	s_nCaptureWidth = SPA_ROUND_UP_N(s_nCaptureWidth, kCaptureAlign);
	s_nCaptureHeight = SPA_ROUND_UP_N(s_nCaptureHeight, kCaptureAlign);
}

static void add_hdr10_color(struct spa_pod_builder *builder, spa_video_format format) {
    if (format != SPA_VIDEO_FORMAT_P010_10LE) return;
    spa_pod_builder_add(builder,
        SPA_FORMAT_VIDEO_colorRange, SPA_POD_Id(SPA_VIDEO_COLOR_RANGE_16_235),
        SPA_FORMAT_VIDEO_colorMatrix, SPA_POD_Id(SPA_VIDEO_COLOR_MATRIX_BT2020),
        SPA_FORMAT_VIDEO_transferFunction, SPA_POD_Id(SPA_VIDEO_TRANSFER_SMPTE2084),
        SPA_FORMAT_VIDEO_colorPrimaries, SPA_POD_Id(SPA_VIDEO_COLOR_PRIMARIES_BT2020), 0);
}

static void build_format_params(struct spa_pod_builder *builder, spa_video_format format, std::vector<const struct spa_pod *> &params) {
	struct spa_rectangle size = SPA_RECTANGLE(s_nCaptureWidth, s_nCaptureHeight);
	struct spa_rectangle min_requested_size = { 0, 0 };
	struct spa_rectangle max_requested_size = { UINT32_MAX, UINT32_MAX };
	struct spa_fraction framerate = SPA_FRACTION(0, 1);
	uint64_t modifier = DRM_FORMAT_MOD_LINEAR;

	struct spa_pod_frame obj_frame, choice_frame;
	spa_pod_builder_push_object(builder, &obj_frame, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
	spa_pod_builder_add(builder,
		SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
		SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
		SPA_FORMAT_VIDEO_format, SPA_POD_Id(format),
		SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&size),
		SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&framerate),
		SPA_FORMAT_VIDEO_requested_size, SPA_POD_CHOICE_RANGE_Rectangle( &min_requested_size, &min_requested_size, &max_requested_size ),
		SPA_FORMAT_VIDEO_gamescope_focus_appid, SPA_POD_CHOICE_RANGE_Long( 0ll, INT64_MIN, INT64_MAX ),
		0);
	add_hdr10_color(builder, format);
	if (format == SPA_VIDEO_FORMAT_NV12) {
		spa_pod_builder_add(builder,
			SPA_FORMAT_VIDEO_colorMatrix, SPA_POD_CHOICE_ENUM_Id(3,
							SPA_VIDEO_COLOR_MATRIX_BT601,
							SPA_VIDEO_COLOR_MATRIX_BT601,
							SPA_VIDEO_COLOR_MATRIX_BT709),
			SPA_FORMAT_VIDEO_colorRange, SPA_POD_CHOICE_ENUM_Id(3,
							SPA_VIDEO_COLOR_RANGE_16_235,
							SPA_VIDEO_COLOR_RANGE_16_235,
							SPA_VIDEO_COLOR_RANGE_0_255),
			0);
	}
	spa_pod_builder_prop(builder, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY);
	spa_pod_builder_push_choice(builder, &choice_frame, SPA_CHOICE_Enum, 0);
	spa_pod_builder_long(builder, modifier); // default
	spa_pod_builder_long(builder, modifier);
	spa_pod_builder_pop(builder, &choice_frame);
	params.push_back((const struct spa_pod *) spa_pod_builder_pop(builder, &obj_frame));

	spa_pod_builder_push_object(builder, &obj_frame, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
	spa_pod_builder_add(builder,
		SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
		SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
		SPA_FORMAT_VIDEO_format, SPA_POD_Id(format),
		SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&size),
		SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&framerate),
		SPA_FORMAT_VIDEO_requested_size, SPA_POD_CHOICE_RANGE_Rectangle( &min_requested_size, &min_requested_size, &max_requested_size ),
		SPA_FORMAT_VIDEO_gamescope_focus_appid, SPA_POD_CHOICE_RANGE_Long( 0ll, INT64_MIN, INT64_MAX ),
		0);
	add_hdr10_color(builder, format);
	if (format == SPA_VIDEO_FORMAT_NV12) {
		spa_pod_builder_add(builder,
			SPA_FORMAT_VIDEO_colorMatrix, SPA_POD_CHOICE_ENUM_Id(3,
							SPA_VIDEO_COLOR_MATRIX_BT601,
							SPA_VIDEO_COLOR_MATRIX_BT601,
							SPA_VIDEO_COLOR_MATRIX_BT709),
			SPA_FORMAT_VIDEO_colorRange, SPA_POD_CHOICE_ENUM_Id(3,
							SPA_VIDEO_COLOR_RANGE_16_235,
							SPA_VIDEO_COLOR_RANGE_16_235,
							SPA_VIDEO_COLOR_RANGE_0_255),
			0);
	}
	params.push_back((const struct spa_pod *) spa_pod_builder_pop(builder, &obj_frame));

//	for (auto& param : params)
//		spa_debug_format(2, nullptr, param);
}


static std::vector<const struct spa_pod *> build_format_params(struct spa_pod_builder *builder)
{
	std::vector<const struct spa_pod *> params;

	const char *hdr = getenv("AGS_CAPTURE_HDR10");
	if (hdr && strcmp(hdr, "1") == 0) {
		build_format_params(builder, SPA_VIDEO_FORMAT_P010_10LE, params);
		return params;
	}
	build_format_params(builder, SPA_VIDEO_FORMAT_BGRx, params);
	build_format_params(builder, SPA_VIDEO_FORMAT_NV12, params);

	return params;
}

// PipeWire thread only. pw_stream_dequeue_buffer on the compositor thread raced this thread
// freeing the buffers when a consumer left or the format changed: the compositor then painted
// into a destroyed capture image (a crash in the Vulkan driver).
static void request_buffer(struct pipewire_state *state)
{
	if (!state->streaming || out_buffer.load() != nullptr)
		return;

	struct pw_buffer *pw_buffer = pw_stream_dequeue_buffer(state->stream);
	if (!pw_buffer) {
		pwr_log.errorf("warning: out of buffers");
		return;
	}

	struct pipewire_buffer *buffer = (struct pipewire_buffer *) pw_buffer->user_data;
	buffer->copying = true;

	// Past this store, the PipeWire thread shares the buffer with the
	// steamcompmgr thread
	out_buffer.store(buffer);
}

static void copy_buffer(struct pipewire_state *state, struct pipewire_buffer *buffer)
{
	gamescope::OwningRc<CVulkanTexture> &tex = buffer->texture;
	assert(tex != nullptr);
	auto &output = buffer->p010 ? buffer->p010 : tex;

	struct pw_buffer *pw_buffer = buffer->buffer;
	struct spa_buffer *spa_buffer = pw_buffer->buffer;

	bool needs_reneg = buffer->video_info.size.width != tex->width() || buffer->video_info.size.height != tex->height();

	struct spa_meta_header *header = (struct spa_meta_header *) spa_buffer_find_meta_data(spa_buffer, SPA_META_Header, sizeof(*header));
	if (header != nullptr) {
		// AGS: completed GPU capture time, never later publication/receive time.
		const bool snapshot_time = strcmp(ags_pts_origin(), "monotonic-snapshot-request-v1") == 0;
		const uint64_t capture_time = snapshot_time ? buffer->capture_started_ns : buffer->capture_completed_ns;
		header->pts = capture_time ? int64_t(capture_time) : -1;
		header->flags = (needs_reneg ? SPA_META_HEADER_FLAG_CORRUPTED : 0) | (buffer->source_hdr ? AGS_META_HEADER_FLAG_SOURCE_HDR : 0);
		// GStreamer's pipewiresrc keeps seq (buffer offset) and drops unknown flag bits.
		header->seq = state->seq++ | (buffer->source_hdr ? AGS_SEQ_SOURCE_HDR : 0);
		// AGS present time: pipewiresrc sets DTS = PTS + dts_offset when the sum is non-zero,
		// so DTS becomes the commit arrival, or stays unset (sum 0) when this frame has none.
		const uint64_t present = buffer->content_arrival_ns;
		header->dts_offset = !capture_time ? 0
			: present && present <= capture_time ? int64_t(present - capture_time) : -int64_t(capture_time);
	}

	float *requested_size_scale = (float *) spa_buffer_find_meta_data(spa_buffer, SPA_META_requested_size_scale, sizeof(*requested_size_scale));
	if (requested_size_scale != nullptr) {
		*requested_size_scale = ((float)tex->width() / g_nOutputWidth);
	}

	struct spa_chunk *chunk = spa_buffer->datas[0].chunk;
	chunk->flags = needs_reneg ? SPA_CHUNK_FLAG_CORRUPTED : 0;

	struct wlr_dmabuf_attributes dmabuf;
	switch (buffer->type) {
	case SPA_DATA_MemFd:
		chunk->offset = 0;
		chunk->size = state->video_info.size.height * buffer->shm.stride;
		if (chroma_plane(state->video_info.format)) {
			chunk->size += ((state->video_info.size.height + 1)/2 * buffer->shm.stride);
		}
		chunk->stride = buffer->shm.stride;

		if (!needs_reneg) {
			uint8_t *pMappedData = output->mappedData();

			if (state->video_info.format == SPA_VIDEO_FORMAT_NV12) {
				for (uint32_t i = 0; i < tex->height(); i++) {
					const uint32_t lumaPwOffset = 0;
					memcpy(
						&buffer->shm.data[lumaPwOffset      + i * buffer->shm.stride],
						&pMappedData     [tex->lumaOffset() + i * tex->lumaRowPitch()],
						std::min<size_t>(buffer->shm.stride, tex->lumaRowPitch()));
				}

				for (uint32_t i = 0; i < (tex->height() + 1) / 2; i++) {
					const uint32_t chromaPwOffset = tex->height() * buffer->shm.stride;
					memcpy(
						&buffer->shm.data[chromaPwOffset      + i * buffer->shm.stride],
						&pMappedData     [tex->chromaOffset() + i * tex->chromaRowPitch()],
						std::min<size_t>(buffer->shm.stride, tex->chromaRowPitch()));
				}
			}
			else
			{
				for (uint32_t i = 0; i < output->height(); i++) {
					memcpy(
						&buffer->shm.data[i * buffer->shm.stride],
						&pMappedData     [i * output->rowPitch()],
						std::min<size_t>(buffer->shm.stride, output->rowPitch()));
				}
			}
		}
		break;
	case SPA_DATA_DmaBuf:
		dmabuf = output->dmabuf();
		assert(dmabuf.n_planes == 1);
		chunk->offset = dmabuf.offset[0];
		chunk->stride = dmabuf.stride[0];
		chunk->size = dmabuf.height * chunk->stride;
		if (state->video_info.format == SPA_VIDEO_FORMAT_NV12) {
			chunk->size += ((dmabuf.height + 1)/2 * chunk->stride);
		}
		break;
	default:
		assert(false); // unreachable
	}
}

// AGS: output changes the PipeWire thread has taken up. The host's output-mode acknowledgement
// waits for them, so a consumer started after it never links to the old size (a consumer that
// cannot take the node's format fails the link, and with it this stream).
static std::atomic<uint64_t> s_outputRequested{0};
static std::atomic<uint64_t> s_outputSettled{0};
// PipeWire thread only: the change a core roundtrip is confirming, and that roundtrip's sequence.
static uint64_t s_outputSyncTicket = 0;
static int s_outputSyncSeq = -1;

static void core_handle_done(void *data, uint32_t id, int seq)
{
	if (id == PW_ID_CORE && s_outputSyncSeq >= 0 && seq == s_outputSyncSeq) {
		s_outputSyncSeq = -1;
		s_outputSettled.store(s_outputSyncTicket);
		// The compositor may be idle: it sends the waiting acknowledgement now.
		nudge_steamcompmgr();
	}
}

static const struct pw_core_events core_events = {
	.version = PW_VERSION_CORE_EVENTS,
	.done = core_handle_done,
};

static void dispatch_nudge(struct pipewire_state *state, int fd)
{
	while (true) {
		static char buf[1024];
		if (read(fd, buf, sizeof(buf)) < 0) {
			if (errno != EAGAIN)
				pwr_log.errorf_errno("dispatch_nudge: read failed");
			break;
		}
	}

	// Drain first. A request arriving during the drain may have its wakeup
	// consumed here, so its ticket must be included in this roundtrip.
	const uint64_t output_ticket = s_outputRequested.load();
	bool formats_updated = true;
	if (g_nOutputWidth != s_nOutputWidth || g_nOutputHeight != s_nOutputHeight) {
		s_nOutputWidth = g_nOutputWidth;
		s_nOutputHeight = g_nOutputHeight;
		calculate_capture_size();
	}
	if (s_nCaptureWidth != state->video_info.size.width || s_nCaptureHeight != state->video_info.size.height) {
		pwr_log.debugf("renegotiating stream params (size: %dx%d)", s_nCaptureWidth, s_nCaptureHeight);

		uint8_t buf[4096];
		struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
		std::vector<const struct spa_pod *> format_params = build_format_params(&builder);
		int ret = pw_stream_update_params(state->stream, format_params.data(), format_params.size());
		if (ret < 0) {
			formats_updated = false;
			pwr_log.errorf("pw_stream_update_params failed");
		}
		// AGS: a static picture must still be exported once at the new size.
		state->capture_generation.fetch_add(1);
	}
	if (formats_updated && output_ticket > s_outputSettled.load() && output_ticket != s_outputSyncTicket) {
		// The server has the new formats once this roundtrip returns: they reach it before any later link.
		s_outputSyncSeq = pw_core_sync(state->core, PW_ID_CORE, 0);
		if (s_outputSyncSeq >= 0)
			s_outputSyncTicket = output_ticket;
		else
			pwr_log.errorf("output mode sync failed");
	}

	struct pipewire_buffer *buffer = in_buffer.exchange(nullptr);
	if (buffer != nullptr) {
		// We now completely own the buffer, it's no longer shared with the
		// steamcompmgr thread.

		buffer->copying = false;

		if (buffer->buffer != nullptr) {
			copy_buffer(state, buffer);

			// Optional diagnostic file is owner-selected and disabled in normal runs.
			if (const char *trace_path = getenv("AGS_CAPTURE_TIMING_FILE")) {
				struct timespec published, raw;
				clock_gettime(CLOCK_MONOTONIC, &published);
				clock_gettime(CLOCK_MONOTONIC_RAW, &raw);
				if (FILE *trace = fopen(trace_path, "a")) {
					fprintf(trace, "{\"commit_id\":%llu,\"content_arrival_ns\":%llu,\"content_ready_ns\":%llu,\"content_latched_ns\":%llu,\"desired_present_ns\":%llu,\"capture_started_ns\":%llu,\"capture_completed_ns\":%llu,\"publish_ns\":%llu,\"raw_ns\":%llu}\n",
                        (unsigned long long)buffer->content_commit_id, (unsigned long long)buffer->content_arrival_ns, (unsigned long long)buffer->content_ready_ns,
                        (unsigned long long)buffer->content_latched_ns, (unsigned long long)buffer->content_desired_present_ns,
						(unsigned long long)buffer->capture_started_ns, (unsigned long long)buffer->capture_completed_ns,
						(unsigned long long)(uint64_t(published.tv_sec) * 1000000000ULL + published.tv_nsec),
						(unsigned long long)(uint64_t(raw.tv_sec) * 1000000000ULL + raw.tv_nsec));
					fclose(trace);
				}
			}

			int ret = pw_stream_queue_buffer(state->stream, buffer->buffer);
			if (ret < 0) {
				pwr_log.errorf("pw_stream_queue_buffer failed");
			}
		} else {
			destroy_buffer(buffer);
		}
	}

	// The next frame's buffer waits for the compositor.
	request_buffer(state);
}

static void stream_handle_state_changed(void *data, enum pw_stream_state old_stream_state, enum pw_stream_state stream_state, const char *error)
{
	struct pipewire_state *state = (struct pipewire_state *) data;

	pwr_log.infof("stream state changed: %s", pw_stream_state_as_string(stream_state));

	switch (stream_state) {
	case PW_STREAM_STATE_PAUSED:
		if (state->stream_node_id == SPA_ID_INVALID) {
			state->stream_node_id = pw_stream_get_node_id(state->stream);
		}
		state->streaming = false;
		state->seq = 0;
		break;
	case PW_STREAM_STATE_STREAMING:
		// A stop that timed out keeps capture off until the thread exits.
		if (s_bStopRequested)
			break;
		state->capture_generation.fetch_add(1);
		state->streaming = true;
		request_buffer(state);
		break;
	case PW_STREAM_STATE_ERROR:
	case PW_STREAM_STATE_UNCONNECTED:
		state->running = false;
		break;
	default:
		break;
	}
}

static void stream_handle_param_changed(void *data, uint32_t id, const struct spa_pod *param)
{
	struct pipewire_state *state = (struct pipewire_state *) data;

	if (param == nullptr || id != SPA_PARAM_Format)
		return;

	struct spa_gamescope gamescope_info{};

	int ret = spa_format_video_raw_parse_with_gamescope(param, &state->video_info, &gamescope_info);
	if (ret < 0) {
		pwr_log.errorf("spa_format_video_raw_parse failed");
		return;
	}
	s_nRequestedWidth = gamescope_info.requested_size.width;
	s_nRequestedHeight = gamescope_info.requested_size.height;
	calculate_capture_size();

	state->gamescope_info = gamescope_info;

	int bpp = 4;
	if (state->video_info.format == SPA_VIDEO_FORMAT_NV12) {
		bpp = 1;
	} else if (state->video_info.format == SPA_VIDEO_FORMAT_P010_10LE) {
		bpp = 2;
	}

	state->shm_stride = SPA_ROUND_UP_N(state->video_info.size.width * bpp, 4);

	const struct spa_pod_prop *modifier_prop = spa_pod_find_prop(param, nullptr, SPA_FORMAT_VIDEO_modifier);
	state->dmabuf = modifier_prop != nullptr;

	uint8_t buf[1024];
	struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(buf, sizeof(buf));

	int buffers = 4;
	int shm_size = state->shm_stride * state->video_info.size.height;
	if (chroma_plane(state->video_info.format)) {
		shm_size += ((state->video_info.size.height + 1) / 2) * state->shm_stride;
	}
	int data_type = state->dmabuf ? (1 << SPA_DATA_DmaBuf) : (1 << SPA_DATA_MemFd);

	const struct spa_pod *buffers_param =
		(const struct spa_pod *) spa_pod_builder_add_object(&builder,
		SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
		SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(buffers, 1, 8),
		SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
		SPA_PARAM_BUFFERS_size, SPA_POD_Int(shm_size),
		SPA_PARAM_BUFFERS_stride, SPA_POD_Int(state->shm_stride),
		SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(data_type));
	const struct spa_pod *meta_param =
		(const struct spa_pod *) spa_pod_builder_add_object(&builder,
		SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
		SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
		SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_header)));
	const struct spa_pod *scale_param =
		(const struct spa_pod *) spa_pod_builder_add_object(&builder,
		SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
		SPA_PARAM_META_type, SPA_POD_Id(SPA_META_requested_size_scale),
		SPA_PARAM_META_size, SPA_POD_Int(sizeof(float)));
	const struct spa_pod *params[] = { buffers_param, meta_param, scale_param };

	ret = pw_stream_update_params(state->stream, params, sizeof(params) / sizeof(params[0]));
	if (ret != 0) {
		pwr_log.errorf("pw_stream_update_params failed");
	}

	pwr_log.debugf("format changed (size: %dx%d, requested %dx%d, format %d, stride %d, size: %d, dmabuf: %d)",
		state->video_info.size.width, state->video_info.size.height,
		s_nRequestedWidth, s_nRequestedHeight,
		state->video_info.format, state->shm_stride, shm_size, state->dmabuf);
}

static void randname(char *buf)
{
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	long r = ts.tv_nsec;
	for (int i = 0; i < 6; ++i) {
		buf[i] = 'A'+(r&15)+(r&16)*2;
		r >>= 5;
	}
}

static int anonymous_shm_open(void)
{
	char name[] = "/gamescope-pw-XXXXXX";
	int retries = 100;

	do {
		randname(name + strlen(name) - 6);

		--retries;
		// shm_open guarantees that O_CLOEXEC is set
		int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
		if (fd >= 0) {
			shm_unlink(name);
			return fd;
		}
	} while (retries > 0 && errno == EEXIST);

	return -1;
}

uint32_t spa_format_to_drm(uint32_t spa_format)
{
	switch (spa_format)
	{
		case SPA_VIDEO_FORMAT_P010_10LE: return DRM_FORMAT_ABGR2101010;
		case SPA_VIDEO_FORMAT_NV12: return DRM_FORMAT_NV12;
		default:
		case SPA_VIDEO_FORMAT_BGR: return DRM_FORMAT_XRGB8888;
	}
}

static void stream_handle_add_buffer(void *user_data, struct pw_buffer *pw_buffer)
{
	struct pipewire_state *state = (struct pipewire_state *) user_data;

	struct spa_buffer *spa_buffer = pw_buffer->buffer;
	struct spa_data *spa_data = &spa_buffer->datas[0];

	struct pipewire_buffer *buffer = new pipewire_buffer();
	buffer->buffer = pw_buffer;
	buffer->video_info = state->video_info;
	buffer->gamescope_info = state->gamescope_info;

	bool is_dmabuf = (spa_data->type & (1 << SPA_DATA_DmaBuf)) != 0;
	bool is_memfd = (spa_data->type & (1 << SPA_DATA_MemFd)) != 0;

	EStreamColorspace colorspace = k_EStreamColorspace_Unknown;
	switch (state->video_info.color_matrix) {
	case SPA_VIDEO_COLOR_MATRIX_BT601:
		switch (state->video_info.color_range) {
		case SPA_VIDEO_COLOR_RANGE_16_235:
			colorspace = k_EStreamColorspace_BT601;
			break;
		case SPA_VIDEO_COLOR_RANGE_0_255:
			colorspace = k_EStreamColorspace_BT601_Full;
			break;
		default:
			break;
		}
		break;
	case SPA_VIDEO_COLOR_MATRIX_BT709:
		switch (state->video_info.color_range) {
		case SPA_VIDEO_COLOR_RANGE_16_235:
			colorspace = k_EStreamColorspace_BT709;
			break;
		case SPA_VIDEO_COLOR_RANGE_0_255:
			colorspace = k_EStreamColorspace_BT709_Full;
			break;
		default:
			break;
		}
		break;
	default:
		break;
	}

	uint32_t drmFormat = spa_format_to_drm(state->video_info.format);

	buffer->texture = new CVulkanTexture();
	CVulkanTexture::createFlags screenshotImageFlags;
	const bool hdr = state->video_info.format == SPA_VIDEO_FORMAT_P010_10LE;
	// HDR RGB is only a GPU intermediate. Keep it device-local and tiled.
	screenshotImageFlags.bMappable = !hdr;
	screenshotImageFlags.bSampled = hdr;
	screenshotImageFlags.bTransferDst = true;
	screenshotImageFlags.bStorage = true;
	if ((is_dmabuf && !hdr) || drmFormat == DRM_FORMAT_NV12)
	{
		screenshotImageFlags.bExportable = true;
		screenshotImageFlags.bLinear = true; // TODO: support multi-planar DMA-BUF export via PipeWire
	}
	bool bImageInitSuccess = buffer->texture->BInit( s_nCaptureWidth, s_nCaptureHeight, 1u, drmFormat, screenshotImageFlags );
	if ( !bImageInitSuccess )
	{
		pwr_log.errorf("Failed to initialize pipewire texture");
		goto error;
	}
	buffer->texture->setStreamColorspace(colorspace);

	if (hdr) {
		// Both P010 planes share one linear pitch and allocation. Each RGBA8
		// storage texel holds two packed little-endian 16-bit components.
		buffer->p010 = new CVulkanTexture();
		CVulkanTexture::createFlags packed;
		packed.bMappable = packed.bStorage = packed.bLinear = true;
		packed.bExportable = is_dmabuf;
		if (!buffer->p010->BInit(s_nCaptureWidth / 2, s_nCaptureHeight * 3 / 2, 1u, DRM_FORMAT_ABGR8888, packed))
			goto error;
	}
	if (is_dmabuf) {
		const auto &output = hdr ? buffer->p010 : buffer->texture;
		const struct wlr_dmabuf_attributes dmabuf = output->dmabuf();
		if (dmabuf.n_planes != 1)
		{
			pwr_log.errorf("dmabuf.n_planes != 1");
			goto error;
		}

		off_t size = lseek(dmabuf.fd[0], 0, SEEK_END);
		if (size < 0) {
			pwr_log.errorf_errno("lseek failed");
			goto error;
		}

		buffer->type = SPA_DATA_DmaBuf;

		spa_data->type = SPA_DATA_DmaBuf;
		spa_data->flags = SPA_DATA_FLAG_READABLE;
		spa_data->fd = dmabuf.fd[0];
		spa_data->mapoffset = dmabuf.offset[0];
		spa_data->maxsize = size;
		spa_data->data = nullptr;
	} else if (is_memfd) {
		int fd = anonymous_shm_open();
		if (fd < 0) {
			pwr_log.errorf("failed to create shm file");
			goto error;
		}

		off_t size = state->shm_stride * state->video_info.size.height;
		if (chroma_plane(state->video_info.format)) {
			size += state->shm_stride * ((state->video_info.size.height + 1) / 2);
		}
		if (ftruncate(fd, size) != 0) {
			pwr_log.errorf_errno("ftruncate failed");
			close(fd);
			goto error;
		}

		void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		if (data == MAP_FAILED) {
			pwr_log.errorf_errno("mmap failed");
			close(fd);
			goto error;
		}

		buffer->type = SPA_DATA_MemFd;
		buffer->shm.stride = state->shm_stride;
		buffer->shm.data = (uint8_t *) data;
		buffer->shm.fd = fd;

		spa_data->type = SPA_DATA_MemFd;
		spa_data->flags = SPA_DATA_FLAG_READABLE;
		spa_data->fd = fd;
		spa_data->mapoffset = 0;
		spa_data->maxsize = size;
		spa_data->data = data;
	} else {
		pwr_log.errorf("unsupported data type");
		spa_data->type = SPA_DATA_Invalid;
		goto error;
	}

	pw_buffer->user_data = buffer;

	return;

error:
	delete buffer;
}

static void stream_handle_remove_buffer(void *data, struct pw_buffer *pw_buffer)
{
	struct pipewire_buffer *buffer = (struct pipewire_buffer *) pw_buffer->user_data;

	buffer->buffer = nullptr;

	if (!buffer->copying) {
		destroy_buffer(buffer);
	}
}

static const struct pw_stream_events stream_events = {
	.version = PW_VERSION_STREAM_EVENTS,
	.state_changed = stream_handle_state_changed,
	.param_changed = stream_handle_param_changed,
	.add_buffer = stream_handle_add_buffer,
	.remove_buffer = stream_handle_remove_buffer,
	.process = nullptr,
};

enum pipewire_event_type {
	EVENT_PIPEWIRE,
	EVENT_NUDGE,
	EVENT_COUNT // keep last
};

static void destroy_pipewire_objects(struct pipewire_state *state)
{
	if (state->stream)
		pw_stream_destroy(state->stream);
	if (state->core)
		pw_core_disconnect(state->core);
	if (state->context)
		pw_context_destroy(state->context);
	if (state->loop)
		pw_loop_destroy(state->loop);
	state->stream = nullptr;
	state->core = nullptr;
	state->context = nullptr;
	state->loop = nullptr;
}

static void run_pipewire(struct pipewire_state *state)
{
	pthread_setname_np( pthread_self(), "gamescope-pw" );

	struct pollfd pollfds[] = {
		[EVENT_PIPEWIRE] = {
			.fd = pw_loop_get_fd(state->loop),
			.events = POLLIN,
		},
		[EVENT_NUDGE] = {
			.fd = nudgePipe[0],
			.events = POLLIN,
		},
	};

	while (state->running) {
		int ret = poll(pollfds, EVENT_COUNT, -1);
		if (ret < 0) {
			pwr_log.errorf_errno("poll failed");
			break;
		}

		if (pollfds[EVENT_PIPEWIRE].revents & POLLHUP) {
			pwr_log.errorf("lost connection to server");
			break;
		}

		assert(!(pollfds[EVENT_NUDGE].revents & POLLHUP));

		if (pollfds[EVENT_PIPEWIRE].revents & POLLIN) {
			pw_loop_enter(state->loop);
			ret = pw_loop_iterate(state->loop, -1);
			pw_loop_leave(state->loop);
			if (ret < 0) {
				pwr_log.errorf("pw_loop_iterate failed");
				break;
			}
		}

		if (pollfds[EVENT_NUDGE].revents & POLLIN) {
			dispatch_nudge(state, nudgePipe[0]);
		}
	}

	pwr_log.infof("exiting");
	// Nothing hands out buffers any more.
	state->streaming = false;
	if (state->owner_destroys) {
		if (!s_bStopRequested)
			s_bLost = true;
	} else {
		destroy_pipewire_objects(state);
	}
	{
		std::lock_guard lock(s_threadMutex);
		s_bThreadLive = false;
	}
	s_threadExited.notify_all();
}

bool init_pipewire(const char *remote)
{
	struct pipewire_state *state = &pipewire_state;
	state->owner_destroys = remote != nullptr;
	s_bStopRequested = false;
	s_bLost = false;

	pw_init(nullptr, nullptr);

	if (pipe2(nudgePipe, O_CLOEXEC | O_NONBLOCK) != 0) {
		pwr_log.errorf_errno("pipe2 failed");
		return false;
	}

	state->loop = pw_loop_new(nullptr);
	if (!state->loop) {
		pwr_log.errorf("pw_loop_new failed");
		return false;
	}

	state->context = pw_context_new(state->loop, nullptr, 0);
	if (!state->context) {
		pwr_log.errorf("pw_context_new failed");
		return false;
	}

	state->core = pw_context_connect(state->context,
		remote ? pw_properties_new(PW_KEY_REMOTE_NAME, remote, nullptr) : nullptr, 0);
	if (!state->core) {
		pwr_log.errorf("pw_context_connect failed");
		return false;
	}

	static struct spa_hook core_hook;
	s_outputSyncSeq = -1;
	// A fresh node cannot confirm a ticket left by the previous node.
	s_outputSyncTicket = s_outputRequested.load();
	s_outputSettled.store(0);
	pw_core_add_listener(state->core, &core_hook, &core_events, state);

	state->stream = pw_stream_new(state->core, "gamescope",
		pw_properties_new(
			PW_KEY_MEDIA_CLASS, "Video/Source",
			"ags.capture.pts-origin", ags_pts_origin(),
			"ags.capture.present-origin", AGS_PRESENT_ORIGIN,
			nullptr));
	if (!state->stream) {
		pwr_log.errorf("pw_stream_new failed");
		return false;
	}

	static struct spa_hook stream_hook;
	pw_stream_add_listener(state->stream, &stream_hook, &stream_events, state);

	s_nRequestedWidth = 0;
	s_nRequestedHeight = 0;
	s_nOutputWidth = g_nOutputWidth;
	s_nOutputHeight = g_nOutputHeight;
	calculate_capture_size();

	uint8_t buf[4096];
	struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
	std::vector<const struct spa_pod *> format_params = build_format_params(&builder);

	enum pw_stream_flags flags = (enum pw_stream_flags)(PW_STREAM_FLAG_DRIVER | PW_STREAM_FLAG_ALLOC_BUFFERS);
	int ret = pw_stream_connect(state->stream, PW_DIRECTION_OUTPUT, PW_ID_ANY, flags, format_params.data(), format_params.size());
	if (ret != 0) {
		pwr_log.errorf("pw_stream_connect failed");
		return false;
	}

	state->running = true;
	ret = 0;
	pw_loop_enter(state->loop);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
	while (state->stream_node_id == SPA_ID_INVALID) {
		ret = pw_loop_iterate(state->loop, remote ? 100 : -1);
		if (ret < 0)
			break;
		// A remote graph must not hold the compositor thread.
		if (remote && (!state->running || std::chrono::steady_clock::now() > deadline)) {
			ret = -ETIMEDOUT;
			break;
		}
	}
	pw_loop_leave(state->loop);

	if (ret == -ETIMEDOUT) {
		pwr_log.errorf("remote node not ready within 2 s");
		return false;
	}
	if (ret < 0) {
		pwr_log.errorf("pw_loop_iterate failed");
		return false;
	}

	pwr_log.infof("AGS_CAPTURE_PTS_ORIGIN=%s", ags_pts_origin());
	pwr_log.infof("AGS_CAPTURE_PRESENT_ORIGIN=%s", AGS_PRESENT_ORIGIN);
	pwr_log.infof("stream available on node ID: %u", state->stream_node_id);

	{
		std::lock_guard lock(s_threadMutex);
		s_bThreadLive = true;
	}
	std::thread thread(run_pipewire, state);
	thread.detach();

	return true;
}

bool stop_pipewire(void)
{
	struct pipewire_state *state = &pipewire_state;
	state->streaming = false;

	bool live;
	{
		std::lock_guard lock(s_threadMutex);
		live = s_bThreadLive;
	}
	if (live) {
		s_bStopRequested = true;
		state->running = false;
		nudge_pipewire();
		std::unique_lock lock(s_threadMutex);
		if (!s_threadExited.wait_for(lock, std::chrono::seconds(2), [] { return !s_bThreadLive; })) {
			pwr_log.errorf("stop: the PipeWire thread did not exit");
			return false;
		}
	}

	destroy_pipewire_objects(state);
	// Buffers the compositor had taken are stale now; the one paint_pipewire holds is freed on its next call.
	for (std::atomic<struct pipewire_buffer *> *slot : { &out_buffer, &in_buffer }) {
		struct pipewire_buffer *buffer = slot->exchange(nullptr);
		if (buffer && buffer->IsStale())
			destroy_buffer(buffer);
	}
	for (int &fd : nudgePipe) {
		if (fd >= 0)
			close(fd);
		fd = -1;
	}
	state->running = false;
	state->stream_node_id = SPA_ID_INVALID;
	state->seq = 0;
	state->video_info = {};
	state->gamescope_info = {};
	s_bLost = false;
	return true;
}

uint64_t pipewire_output_changed(void)
{
	{
		std::lock_guard lock(s_threadMutex);
		if (!s_bThreadLive)
			return 0; // A local-only output has no capture node to renegotiate.
	}
	const uint64_t ticket = s_outputRequested.fetch_add(1) + 1;
	nudge_pipewire();
	return ticket;
}

bool pipewire_output_settled(uint64_t ticket)
{
	std::lock_guard lock(s_threadMutex);
	return ags_output::confirmed(s_bThreadLive, s_outputSettled.load(), ticket);
}

bool pipewire_lost(void)
{
	return s_bLost;
}

uint32_t get_pipewire_stream_node_id(void)
{
	return pipewire_state.stream_node_id;
}

uint64_t pipewire_capture_generation()
{
	return pipewire_state.capture_generation.load();
}

bool pipewire_is_streaming()
{
	struct pipewire_state *state = &pipewire_state;
	return state->streaming;
}

// Compositor thread: takes what the PipeWire thread dequeued, never touches the stream.
struct pipewire_buffer *dequeue_pipewire_buffer(void)
{
	struct pipewire_buffer *buffer = out_buffer.exchange(nullptr);
	if (buffer == nullptr && pipewire_is_streaming())
		nudge_pipewire();
	return buffer;
}

void push_pipewire_buffer(struct pipewire_buffer *buffer)
{
	struct pipewire_buffer *old = in_buffer.exchange(buffer);
	if ( old != nullptr )
	{
		pwr_log.errorf_errno("push_pipewire_buffer: Already had a buffer?!");
	}
	nudge_pipewire();
}

void nudge_pipewire(void)
{
	if (nudgePipe[1] < 0)
		return;
	if (write(nudgePipe[1], "\n", 1) < 0)
		pwr_log.errorf_errno("nudge_pipewire: write failed");
}
