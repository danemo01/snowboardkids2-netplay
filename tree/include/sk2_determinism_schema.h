#ifndef SK2_DETERMINISM_SCHEMA_H
#define SK2_DETERMINISM_SCHEMA_H

/* Named, initialized scalars only. Expressions are evaluated on the guest game thread;
 * native code uses the same list to describe the recording. No pointers or padding. */
#define SK2_DET_MAX_RACERS 16
#define SK2_DET_MAX_PROJECTILES 64

#define SK2_DET_RACE_FIELDS(X) \
    X(configuration, game_mode, session->gameMode) \
    X(configuration, course, session->currentLevel) \
    X(configuration, human_players, gs->humanPlayerCount) \
    X(configuration, racers, gs->numPlayers) \
    X(configuration, active_players, gs->playerCount) \
    X(configuration, race_type, gs->raceType) \
    X(configuration, final_lap, gs->finalLapNumber) \
    X(configuration, battle_time_limit, session->battleTimeLimit) \
    X(configuration, battle_score_limit, session->battleScoreLimit) \
    X(configuration, custom_laps_enabled, session->customLapEnabled) \
    X(configuration, custom_laps, session->customLapCount) \
    X(configuration, items_disabled, gs->itemBoxesDisabled) \
    X(inputs, controller_0, gControllerInputs[0]) \
    X(inputs, controller_1, gControllerInputs[1]) \
    X(inputs, controller_2, gControllerInputs[2]) \
    X(inputs, controller_3, gControllerInputs[3]) \
    X(rng, rand_index_a, gRandIndexA) \
    X(rng, rand_index_b, gRandIndexB) \
    X(progression, race_frame, gs->raceFrameCounter) \
    X(progression, elapsed_ticks, gs->raceTimerElapsedTicks) \
    X(progression, delay_timer, gs->stateDelayTimer) \
    X(progression, paused, gs->gamePaused) \
    X(progression, pause_selection, gs->pauseMenuSelection) \
    X(progression, intro_state, gs->raceIntroState) \
    X(progression, player_lost, gs->playerLost) \
    X(progression, lift_gate_state, gs->liftGateState) \
    X(progression, lift_entry_counter, gs->liftEntryOrderCounter) \
    X(progression, shoot_targets_hit, gs->shootCrossTargetsHit) \
    X(progression, battle_score_0, session->battleScores[0]) \
    X(progression, battle_score_1, session->battleScores[1]) \
    X(progression, battle_score_2, session->battleScores[2]) \
    X(progression, battle_score_3, session->battleScores[3]) \
    X(projectiles, active_count, projectileCount) \
    X(physics, fpu_rounding_mode, roundingMode) \
    X(projectiles, available_homing_slots, gs->availableHomingProjectileSlots)

#define SK2_DET_PLAYER_FIELDS(X) \
    X(configuration, player_index, p->playerIndex) \
    X(configuration, character, p->characterId) \
    X(configuration, board, p->snowboardId) \
    X(configuration, board_model, p->boardModelId) \
    X(configuration, cpu_controlled, p->isCpuControlled) \
    X(configuration, ai_difficulty, p->aiDifficultyIndex) \
    X(inputs, stick_x, p->inputStickX) \
    X(inputs, stick_y, p->inputStickY) \
    X(inputs, buttons_held, (unsigned short)p->inputButtonsHeld) \
    X(inputs, buttons_pressed, p->inputButtonsPressed) \
    X(inputs, previous_stick_x, p->prevInputStickX) \
    X(inputs, previous_stick_y, p->prevInputStickY) \
    X(inputs, previous_buttons, p->prevInputButtonsHeld) \
    X(inputs, playback_mode, p->inputPlaybackMode) \
    X(inputs, playback_frame, p->inputRecordFrameIndex) \
    X(physics, position_x, p->worldPos.x) \
    X(physics, position_y, p->worldPos.y) \
    X(physics, position_z, p->worldPos.z) \
    X(physics, previous_position_x, p->prevWorldPos.x) \
    X(physics, previous_position_y, p->prevWorldPos.y) \
    X(physics, previous_position_z, p->prevWorldPos.z) \
    X(physics, velocity_x, p->velocity.x) \
    X(physics, velocity_y, p->velocity.y) \
    X(physics, velocity_z, p->velocity.z) \
    X(physics, surface_normal_x, p->surfaceNormal.x) \
    X(physics, surface_normal_y, p->surfaceNormal.y) \
    X(physics, surface_normal_z, p->surfaceNormal.z) \
    X(physics, pitch, p->pitchAngle) \
    X(physics, steering, p->steeringAngle) \
    X(physics, roll, p->rollAngle) \
    X(physics, rotation_y, p->rotY) \
    X(physics, max_speed, p->baseMaxSpeed) \
    X(physics, speed_cap, p->maxSpeedCap) \
    X(physics, smoothed_speed_cap, p->smoothedSpeedCap) \
    X(physics, catch_up_adjustment, p->catchUpSpeedAdjustment) \
    X(physics, gravity, p->gravity) \
    X(physics, acceleration, p->baseAcceleration) \
    X(physics, behavior_mode, p->behaviorMode) \
    X(physics, behavior_phase, p->behaviorPhase) \
    X(physics, behavior_step, p->behaviorStep) \
    X(physics, behavior_counter, p->behaviorCounter) \
    X(physics, behavior_flags, p->behaviorFlags) \
    X(physics, animation_flags, p->animationFlags) \
    X(physics, hit_reaction, p->hitReactionState) \
    X(physics, knockback_x, p->knockbackVelocity.x) \
    X(physics, knockback_y, p->knockbackVelocity.y) \
    X(physics, knockback_z, p->knockbackVelocity.z) \
    X(progression, sector, p->sectorIndex) \
    X(progression, segment_progress, p->segmentProgress) \
    X(progression, lap_remaining, p->lapProgressRemaining) \
    X(progression, lap, p->currentLap) \
    X(progression, finish_position, p->finishPosition) \
    X(progression, lift_entry_order, p->liftEntryOrder) \
    X(progression, race_gold, p->raceGold) \
    X(progression, skill_points, p->skillPoints) \
    X(progression, trick_points, p->trickPoints) \
    X(progression, trick_score, p->trickScore) \
    X(items, primary_item, p->primaryItemId) \
    X(items, primary_ammo, p->primaryItemAmmo) \
    X(items, secondary_item, p->secondaryItemId) \
    X(items, boost_state, p->boostState) \
    X(items, boost_timer, p->boostTimer) \
    X(items, invincibility_timer, p->invincibilityTimer) \
    X(items, wings_timer, p->wingsTimer) \
    X(items, slowdown, p->slowdownLevel) \
    X(items, flying_attack, p->flyingAttackState) \
    X(items, boss_health, p->bossHealth)

#define SK2_DET_PROJECTILE_FIELDS(X) \
    X(projectiles, kind, kind) \
    X(projectiles, state, node->state) \
    X(projectiles, owner, obj->ownerPlayerIdx) \
    X(projectiles, position_x, obj->pos.x) \
    X(projectiles, position_y, obj->pos.y) \
    X(projectiles, position_z, obj->pos.z) \
    X(projectiles, velocity_x, obj->vel.x) \
    X(projectiles, velocity_y, obj->vel.y) \
    X(projectiles, velocity_z, obj->vel.z) \
    X(projectiles, sector, obj->sector) \
    X(projectiles, turn_rate, obj->turnRate) \
    X(projectiles, target, obj->targetPlayerIdx) \
    X(projectiles, lifetime, obj->lifetime) \
    X(projectiles, extra_velocity_x, obj->extraVelocity.x) \
    X(projectiles, extra_velocity_y, obj->extraVelocity.y) \
    X(projectiles, extra_velocity_z, obj->extraVelocity.z) \
    X(projectiles, hit_count, obj->hitCount)

#define SK2_DET_COUNT(group, name, expression) + 1
enum {
    SK2_DET_RACE_WORDS = 0 SK2_DET_RACE_FIELDS(SK2_DET_COUNT),
    SK2_DET_PLAYER_WORDS = 0 SK2_DET_PLAYER_FIELDS(SK2_DET_COUNT),
    SK2_DET_PROJECTILE_WORDS = 0 SK2_DET_PROJECTILE_FIELDS(SK2_DET_COUNT),
    SK2_DET_MAX_WORDS = SK2_DET_RACE_WORDS + SK2_DET_MAX_RACERS * SK2_DET_PLAYER_WORDS +
                       SK2_DET_MAX_PROJECTILES * SK2_DET_PROJECTILE_WORDS
};
#undef SK2_DET_COUNT

/* Imported guest packet: five header words, followed by the schema's values. */
#define SK2_DET_PACKET_HEADER_WORDS 5
#define SK2_DET_PACKET_WORDS (SK2_DET_PACKET_HEADER_WORDS + SK2_DET_MAX_WORDS)

#endif
