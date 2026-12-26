#ifndef __ULTRAMODERN_AUDIO_TRACE_HPP__
#define __ULTRAMODERN_AUDIO_TRACE_HPP__

// Audio trace: one line per guest audio buffer, written where the game hands the buffer over (queue_audio_buffer), whether
// or not the buffer is given to the host device. It answers "which samples did frame f produce, and were they heard",
// for a rollback session and for a straight replay alike (scripts/compare-audio-trace.py compares the two).
//
//   {"format":"sk2-audio-trace","version":1}
//   {"pass":0,"from":0,"completed":12,"vis":25,"rate":22050,"bytes":1472,"fnv":"0123456789abcdef","muted":false}
//
// completed, vis: the frame-step counters when the buffer was queued; the buffer belongs to the frame that starts at
//                 frontier `completed`.
// pass, from:     the number of restores so far and the frontier the last one went back to (frame_step::restore_mark):
//                 a re-simulated frame repeats `completed` in a later pass.
// rate, bytes:    the guest sample rate and the buffer size.
// fnv:            64-bit FNV-1a of the buffer's bytes as the host holds them.
// muted:          the buffer was not given to the device (frame_step::hidden::muted()).
// The trace reads guest memory and counters only; it changes nothing the guest can see. Meant for frame-step mode: without
// it the counters are all zero.

#include <filesystem>
#include <string>

namespace ultramodern::audio_trace {
// Starts the trace in a file that must not exist yet. Call it before the game queues audio. False with a reason.
bool open(const std::filesystem::path& path, std::string& error);
void close() noexcept; // flushes and closes; later buffers are not traced
bool enabled() noexcept;
}

#endif
