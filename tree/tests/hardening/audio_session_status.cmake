# Goes with the audio hunks of src/game/frame_step.cpp (SK2_AUDIO_TRACE and the session.audio status object) and needs
# include/sk2_audio_reserve.hpp: sk2-audio-session-test then also runs a session through sk2::frame_step::start() and
# checks the trace file and the status file. Read after audio_session.cmake.
target_compile_definitions(sk2-audio-session-test PRIVATE SK2_AU_HOST_WIRING=1)
