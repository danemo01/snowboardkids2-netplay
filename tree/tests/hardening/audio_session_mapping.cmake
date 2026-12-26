# Goes with the session's call site `step::session::step(!event.visible, event.rolling_back)` in
# src/game/rollback_session.cpp: sk2-audio-session-test then checks that every frame is heard once, at its first
# simulation (T1b), instead of the previous rule "a hidden frame is a muted frame". Read after audio_session.cmake.
target_compile_definitions(sk2-audio-session-test PRIVATE SK2_AU_SESSION_MAPPING=1)
