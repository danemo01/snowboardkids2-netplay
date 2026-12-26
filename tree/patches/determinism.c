#include "common_bss.h"
#include "data/global_frame_counter.h"
#include "gamestate.h"
#include "math/rand.h"
#include "race/race_main.h"
#include "system/task_scheduler.h"
#include "system/memory_allocator.h"
#include "../include/sk2_determinism_events_schema.h"
#include "../include/sk2_determinism_schema.h"

/* Called at renderFrame entry: the main thread has finished runTaskSchedulers,
 * but neither the render skip nor RT64's interpolated frames has run. */
extern s32 recomp_determinism_enabled(void);
extern u32 recomp_determinism_rounding_mode(void);
extern void recomp_determinism_tick(const u32 *packet);
extern TaskScheduler gSchedulerPool[16];
extern s32 gFrameCounter;
extern s32 gBufferedFrameCounter;
extern Node *gDMAOverlay;
extern void recomp_determinism_bind(const u32 *context);

/* These task payload types are private to obstacle_sprites.c / race_hud.c in
 * the decomp. Keep their documented guest layout here, not host pointer layout. */
typedef struct {
    void *asset;
    Vec3i pos;
    u8 pad10[0x10];
    void *assetData;
    Vec3i vel;
    Vec3i extraVelocity;
    s32 unk3C;
    u16 sector;
    s16 ownerPlayerIdx;
    s16 unk44;
    u16 turnRate;
    s16 lifetime;
    s16 unk4A;
    s16 targetPlayerIdx;
    s8 hitCount;
} RacingProjectile;

typedef struct {
    u8 pad0[8];
    Vec3i pos;
    u8 pad14[0x10];
    u16 sector;
    s16 animation;
    s16 timer;
    u8 pad2A[2];
    Vec3i vel;
} CoinProjectile;

typedef struct {
    u8 pad0[8];
    Vec3i pos;
    u8 pad14[0x10];
    Vec3i vel;
    Player *player;
    u16 sector;
    s16 timer;
    s16 owner;
    s16 initFlag;
} PanelProjectile;

typedef struct {
    u8 pad0[8];
    Vec3i pos;
    u8 pad14[0x10];
    Vec3i vel;
    u16 sector;
    s16 animation;
    s16 timer;
    s16 target;
    s16 variant;
} ItemProjectile;

typedef struct {
    u8 pad0[8];
    Vec3i pos;
    u8 pad14[0x10];
    Player *boss;
    Vec3i vel;
    s16 sector;
    s16 timer;
    s16 owner;
} BossProjectile;

typedef struct {
    Vec3i pos;
    Vec3i vel;
    Vec3i extraVelocity;
    s32 sector;
    s32 ownerPlayerIdx;
    s32 targetPlayerIdx;
    s32 turnRate;
    s32 lifetime;
    s32 hitCount;
} CapturedProjectile;

/* Reject layout drift before it turns recordings into false evidence. */
typedef char racing_position_offset[__builtin_offsetof(RacingProjectile, pos) == 0x04 ? 1 : -1];
typedef char racing_velocity_offset[__builtin_offsetof(RacingProjectile, vel) == 0x24 ? 1 : -1];
typedef char racing_target_offset[__builtin_offsetof(RacingProjectile, targetPlayerIdx) == 0x4C ? 1 : -1];
typedef char coin_velocity_offset[__builtin_offsetof(CoinProjectile, vel) == 0x2C ? 1 : -1];
typedef char panel_sector_offset[__builtin_offsetof(PanelProjectile, sector) == 0x34 ? 1 : -1];
typedef char item_target_offset[__builtin_offsetof(ItemProjectile, target) == 0x36 ? 1 : -1];
typedef char boss_velocity_offset[__builtin_offsetof(BossProjectile, vel) == 0x28 ? 1 : -1];

#define PROJECTILE_CALLBACKS(X) \
    X(updateSlapstickProjectile, 1) \
    X(updateParachuteProjectile, 2) \
    X(updateFryingPanProjectile, 3) \
    X(updateSnowmanProjectile, 4) \
    X(updateStarProjectile, 5) \
    X(updateHomingPanelProjectile, 6) \
    X(updateFallingStarProjectile, 7) \
    X(updatePlayerGuidedStarProjectile, 8) \
    X(updateRandomEffectProjectile, 9) \
    X(updateGhostTargetProjectile, 10) \
    X(updateShrinkProjectile, 11) \
    X(updateHomingProjectileMovement, 12) \
    X(updateHomingProjectileImpact, 13) \
    X(updatePanelProjectileMovement, 14) \
    X(updatePanelProjectileImpact, 15) \
    X(updateItemHomingProjectileMovement, 16) \
    X(updateItemHomingProjectileImpact, 17) \
    X(updateBossHomingProjectile, 18) \
    X(bounceBossHomingProjectile, 19) \
    X(updateBossHomingProjectileVariant1, 20) \
    X(bounceBossHomingProjectileVariant1, 21) \
    X(updateBossHomingProjectileVariant2, 22) \
    X(bounceBossHomingProjectileVariant2, 23)

#define DECLARE_CALLBACK(name, kind) extern void name(void *);
PROJECTILE_CALLBACKS(DECLARE_CALLBACK)
#undef DECLARE_CALLBACK

static u32 projectileKind(Node *node) {
#define MATCH_CALLBACK(name, kind) if (node->callback == name) return kind;
    PROJECTILE_CALLBACKS(MATCH_CALLBACK)
#undef MATCH_CALLBACK
    return 0;
}

static void captureProjectile(Node *node, u32 kind, CapturedProjectile *out) {
    void *payload = &node->payload;
    out->extraVelocity.x = out->extraVelocity.y = out->extraVelocity.z = 0;
    out->ownerPlayerIdx = out->targetPlayerIdx = -1;
    out->turnRate = out->lifetime = out->hitCount = 0;
    if (kind <= 11) {
        RacingProjectile *source = payload;
        out->pos = source->pos;
        out->vel = source->vel;
        out->sector = source->sector;
        out->ownerPlayerIdx = source->ownerPlayerIdx;
        out->hitCount = source->hitCount;
        /* Some variants never initialize the unused timers/target/turn fields. */
        if (kind != 7 && kind != 8) out->turnRate = source->turnRate;
        if (kind != 7 && kind != 11) out->targetPlayerIdx = source->targetPlayerIdx;
        if (kind <= 6 || kind == 9 || kind == 11) out->lifetime = source->lifetime;
        if (kind == 8) out->extraVelocity = source->extraVelocity;
    } else if (kind <= 13) {
        CoinProjectile *source = payload;
        out->pos = source->pos;
        out->vel = source->vel;
        out->sector = source->sector;
        if (kind == 13) out->lifetime = source->timer;
    } else if (kind <= 15) {
        PanelProjectile *source = payload;
        out->pos = source->pos;
        out->vel = source->vel;
        out->sector = source->sector;
        out->ownerPlayerIdx = source->owner;
        if (kind == 15) out->lifetime = source->timer;
    } else if (kind <= 17) {
        ItemProjectile *source = payload;
        out->pos = source->pos;
        out->vel = source->vel;
        out->sector = source->sector;
        out->targetPlayerIdx = source->target;
        out->hitCount = source->variant;
        if (kind == 17) out->lifetime = source->timer;
    } else {
        BossProjectile *source = payload;
        out->pos = source->pos;
        out->vel = source->vel;
        out->sector = source->sector;
        out->ownerPlayerIdx = source->owner;
        if (kind & 1) out->lifetime = source->timer;
    }
}

/* The imported packet is reused, never allocated per tick. Only its valid
 * prefix is read by native code. Header: global tick, active, racers, objects, error. */
static u32 packet[SK2_DET_PACKET_WORDS];
static u8 eventContextBound;

void recordDeterminismTick(void) {
    TaskScheduler *raceScheduler = NULL;
    GameState *gs;
    GameSessionContext *session;
    Player *p;
    Node *node;
    CapturedProjectile captured;
    CapturedProjectile *obj = &captured;
    u32 *values;
    u32 projectileCount = 0;
    u32 roundingMode;
    u32 kind;
    s32 i;
    s32 visited;

    if (!recomp_determinism_enabled()) return;
    if (!eventContextBound) {
        static const u32 context[SK2_DET_EVENT_CONTEXT_WORDS] = {
            (u32)&gGlobalFrameCounter, (u32)&gFrameCounter, (u32)&gBufferedFrameCounter,
            (u32)&gRandIndexA, (u32)&gRandIndexB, (u32)&gActiveScheduler,
            (u32)&gDMAOverlay, (u32)&gMemoryAllocatorHead
        };
        recomp_determinism_bind(context);
        eventContextBound = 1;
    }
    packet[0] = gGlobalFrameCounter;
    packet[1] = packet[2] = packet[3] = packet[4] = 0;

    for (i = 0; i < 16; i++) {
        TaskScheduler *scheduler = &gSchedulerPool[i];
        if ((scheduler->schedulerState != 1 && scheduler->schedulerState != 3) ||
            scheduler->allocatedState == NULL) continue;
        visited = 0;
        for (node = scheduler->activeList; node != NULL && visited < scheduler->total;
             node = node->next, visited++) {
            if (node->state == TASK_STATE_ACTIVE &&
                node->callback == (void (*)(void *))updateAndRenderRaceCharacters) {
                if (raceScheduler != NULL) {
                    packet[4] = 1; /* Ambiguous race ownership; never pick one silently. */
                    recomp_determinism_tick(packet);
                    return;
                }
                raceScheduler = scheduler;
            }
        }
        if (node != NULL) {
            packet[4] = 2; /* Invalid/cyclic task list. */
            recomp_determinism_tick(packet);
            return;
        }
    }
    if (raceScheduler == NULL) {
        recomp_determinism_tick(packet);
        return;
    }
    gs = raceScheduler->allocatedState;
    session = gGameSessionContext;
    if (session == NULL || gs->players == NULL || gs->numPlayers == 0 ||
        gs->numPlayers > SK2_DET_MAX_RACERS) {
        packet[4] = 3;
        recomp_determinism_tick(packet);
        return;
    }
    packet[1] = 1;
    packet[2] = gs->numPlayers;
    values = packet + SK2_DET_PACKET_HEADER_WORDS + SK2_DET_RACE_WORDS;
#define WRITE_FIELD(group, name, expression) *values++ = (u32)(expression);
    for (i = 0; i < gs->numPlayers; i++) {
        p = &gs->players[i];
        SK2_DET_PLAYER_FIELDS(WRITE_FIELD)
    }
    for (node = raceScheduler->activeList; node != NULL; node = node->next) {
        if (node->state != TASK_STATE_ACTIVE) continue;
        kind = projectileKind(node);
        if (kind == 0) continue;
        if (projectileCount == SK2_DET_MAX_PROJECTILES) {
            packet[4] = 4;
            recomp_determinism_tick(packet);
            return;
        }
        captureProjectile(node, kind, obj);
        SK2_DET_PROJECTILE_FIELDS(WRITE_FIELD)
        projectileCount++;
    }
    packet[3] = projectileCount;
    roundingMode = recomp_determinism_rounding_mode();
    values = packet + SK2_DET_PACKET_HEADER_WORDS;
    SK2_DET_RACE_FIELDS(WRITE_FIELD)
#undef WRITE_FIELD
    recomp_determinism_tick(packet);
}
