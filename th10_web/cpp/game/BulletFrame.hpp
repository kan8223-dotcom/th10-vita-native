#pragma once
#include "BulletCancellation.hpp"
#include "AnmEnvironment.hpp"
#if defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR
#include "AnmRenderer.hpp"
#endif
namespace th10 {
struct BulletEmitter;
struct ProjectileSystemsEnvironment;
struct UpdateChainEntry;
#if TH10_BULLET_GATE
struct PlayerBounds;
#endif
enum class BulletFeature : u32 {SpawnAcceleration,VectorAcceleration,AngularAcceleration,Turn,TurnToAngle,TurnAimed,Reflect,Homing,HorizontalWrap,VerticalWrap};
struct BulletFrameEnvironment : BulletEffectEnvironment {
    const u32* controller_flags;
    const Vec3* player_position;
    virtual void run_commands(EnemyBullet& bullet)=0;
    virtual void update_feature(EnemyBullet& bullet,BulletFeature feature)=0;
    virtual i32 collide_player(const Vec3& point,const Vec2& size)=0;
    virtual void play_sound(i32 sound,float x)=0;
    virtual void play_turn_sound(i32 sound)=0;
    virtual void submit(AnmVm& animation)=0;
#if defined(TH10_UPDATE_PAIR) && TH10_UPDATE_PAIR
    // Vita lane: bullets whose sprite update is animate-only this tick (AnmVm::update_is_animate_only),
    // collected by EnemyBullet::update while the manager's loop runs and animated after it.
    EnemyBullet** deferred_animations=nullptr;u32 deferred_count=0;
#endif
#if defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR
    // Vita lane: the bullets' quads are computed off the serial path (AnmRenderer::prepare) and
    // emitted in list order. pair_begin gives the renderer's scratch quad and what submit() would
    // read now (null when unavailable); pair_emit runs on the calling thread, in order.
    virtual AnmVertex* pair_begin(QuadInputs&){return nullptr;}
    virtual void pair_emit(AnmVm& animation,const AnmVertex*,u32){submit(animation);}
    // pair_emit for a prepared quad (kind 1) from the texture and flags taken when it was prepared; false: not available.
    virtual bool pair_emit_keyed(void*,u32,const AnmVertex*){return false;}
    // A run of prepared quads as triangle-list vertices (AnmRenderer::draw_run); false: not available.
    virtual bool pair_draw_run(void*,u32,const AnmVertex*,u32){return false;}
    // Memory for quads*6 vertices that pair_draw_run can take without copying (the renderer's frame memory); null: none.
    virtual AnmVertex* pair_stage(u32 quads){(void)quads;return nullptr;}
#endif
#if TH10_BULLET_GATE
    // th10_port: the player's collision bounds for EnemyBullet::update's exact
    // early out (BulletFrame.cpp); null keeps every collide_player call.
    const PlayerBounds* player_collision_bounds=nullptr;
#endif
};
#if defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR
// Ends the quad computation started by the last EnemyBulletManager::update, if it is still open,
// and puts back what it wrote to the sprite VMs. Called before anything else touches the bullets.
void bullet_draw_frame_abandon() noexcept;
extern const char* bullet_guard_tag;   // the entry point that reached the bullets (diagnostics)
#endif
struct EnemyBulletManager {
    u32 manager_fields[2];
    UpdateChainEntry* update_handle;
    UpdateChainEntry* draw_handle;
    EnemyBullet* cursor;
    EnemyBullet* draw_heads[6];
    EnemyBullet* draw_tails[6];
    Vec3 last_cancel_position,last_cancel_size;
    i32 active_count;
    EnemyBullet pool[2001];
    AnmFile* animation_file;
    // th10_port (appended after the original layout): slots that may hold a
    // live bullet, a superset set by spawn() and cleared by update() when it
    // finds the slot empty. update() visits only these, still in slot order,
    // instead of reading state across 2000 slots 2 KiB apart (a cache miss
    // each on PSP).
    u32 live_slots[63];
    void initialize(ProjectileSystemsEnvironment& environment) noexcept;
    i32 start(ProjectileSystemsEnvironment& environment);
    void clear(ProjectileSystemsEnvironment& environment);
    void shutdown(ProjectileSystemsEnvironment& environment);
    static EnemyBulletManager* create(ProjectileSystemsEnvironment& environment);
    i32 spawn(const BulletEmitter& emitter,i32 index,i32 layer,float aim,BulletBehaviorEnvironment& environment);
    i32 cancel_rectangle(i32 convert_items,const u32* small_colors,const u32* medium_colors,const u32* large_colors,BulletEffectEnvironment& environment);
    void cancel_all(bool respect_protection,BulletEffectEnvironment& environment);
    i32 count_in_circle(const Vec3& center,float radius) const noexcept;
    i32 update(BulletFrameEnvironment& environment);
    i32 draw_layer(i32 layer,BulletFrameEnvironment& environment);
    i32 draw(BulletFrameEnvironment& environment);
    i32 tick(BulletFrameEnvironment& environment);
    i32 render(BulletFrameEnvironment& environment);
};
static_assert(offsetof(EnemyBulletManager,pool)==0x60);
static_assert(offsetof(EnemyBulletManager,animation_file)==0x3e0b50);
bool bullet_outside_playfield(const Vec3& point,float width,float height,bool extended_top) noexcept;
}
