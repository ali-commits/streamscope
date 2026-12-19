#pragma once

#include <memory>
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>

#include "rendervulkan.hpp"
#include "pipewire_gamescope.hpp"

struct pipewire_state {
	struct pw_loop *loop;
	struct pw_context *context;
	struct pw_core *core;
	std::atomic<bool> running;
	// AGS_REMOTE: the compositor thread, not the PipeWire thread, destroys the objects.
	bool owner_destroys;

	struct pw_stream *stream;
	uint32_t stream_node_id;
	std::atomic<bool> streaming;
	std::atomic<uint64_t> capture_generation;
	struct spa_video_info_raw video_info;
	struct spa_gamescope gamescope_info;
	uint64_t focus_appid;
	bool dmabuf;
	int shm_stride;
	uint64_t seq;
};

/**
 * PipeWire buffers are allocated by the PipeWire thread, and are temporarily
 * shared with the steamcompmgr thread (via dequeue_pipewire_buffer and
 * push_pipewire_buffer) for copying.
 */
struct pipewire_buffer {
	enum spa_data_type type; // SPA_DATA_MemFd or SPA_DATA_DmaBuf
	struct spa_video_info_raw video_info;
	struct spa_gamescope gamescope_info;
	gamescope::OwningRc<CVulkanTexture> texture;
	gamescope::OwningRc<CVulkanTexture> p010;

	// Only used for SPA_DATA_MemFd
	struct {
		int stride;
		uint8_t *data;
		int fd;
	} shm;

	// The following fields are not thread-safe

	// The PipeWire buffer, or nullptr if it's been destroyed.
	std::atomic<struct pw_buffer *> buffer;
	bool IsStale() const 
	{
		return buffer == nullptr;
	}
	// We pass the buffer to the steamcompmgr thread for copying. This is set
	// to true if the buffer is currently owned by the steamcompmgr thread.
	bool copying;
	// AGS: CLOCK_MONOTONIC boundaries, carried unchanged across thread handoff.
	uint64_t capture_started_ns = 0;
	uint64_t capture_completed_ns = 0;
	uint64_t content_commit_id = 0;
	// AGS: arrival of the game commit first exported in this frame, else 0 (never stale).
	uint64_t content_arrival_ns = 0;
	uint64_t content_ready_ns = 0;
	uint64_t content_latched_ns = 0;
	uint64_t content_desired_present_ns = 0;
	// AGS: the focused game layer of a P010 capture is HDR, not SDR mapped to PQ.
	bool source_hdr = false;

};

// AGS: spa_meta_header.flags bit on P010 buffers. Set: HDR game. Clear: SDR game.
#define AGS_META_HEADER_FLAG_SOURCE_HDR (1u << 16)
#define AGS_SEQ_SOURCE_HDR (1ull << 62)

// remote: an AGS_REMOTE PipeWire socket; connecting waits at most 2 s and stop_pipewire tears it down.
bool init_pipewire(const char *remote = nullptr);
// From the compositor thread: stop the PipeWire thread and release every object and buffer.
bool stop_pipewire(void);
// A remote connection ended without stop_pipewire (graph gone or stream error).
bool pipewire_lost(void);
uint32_t get_pipewire_stream_node_id(void);
struct pipewire_buffer *dequeue_pipewire_buffer(void);
bool pipewire_is_streaming();
uint64_t pipewire_capture_generation();
void pipewire_destroy_buffer(struct pipewire_buffer *buffer);
void push_pipewire_buffer(struct pipewire_buffer *buffer);
void nudge_pipewire(void);
// AGS: the compositor changed the output size: the PipeWire thread renegotiates at once.
// The returned ticket is settled once the server holds the new formats (or no stream runs).
uint64_t pipewire_output_changed(void);
bool pipewire_output_settled(uint64_t ticket);
