#include "../game/CallbackNames.hpp"
#include "World.hpp"
#include "GameplayData.hpp"
#include "../game/ProjectileSystems.hpp"
#include <cstdlib>
#if (defined(TH10_RENDER_FAST_BULLETS) && TH10_RENDER_FAST_BULLETS) || (defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR)
#include <optional>
#include "../game/AnmRenderer.hpp"
#endif
#if defined(TH10_STAGE_VERTICES) && TH10_STAGE_VERTICES
extern "C" void* th10_stage_vertices(unsigned bytes);   // GraphicsHost.cpp
#endif
namespace th10::browser {
namespace {
struct Resources final:ProjectileSystemsEnvironment {
    World& w;explicit Resources(World& world):w(world){chain=&w.engine.chain_value;callbacks=&w.engine.callback_environment;animations=&w.engine;active_bullets=&w.actors.bullets;active_lasers=&w.actors.lasers;bullet_update=callback_id::BulletsUpdate;bullet_draw=callback_id::BulletsDraw;laser_update=callback_id::LasersUpdate;laser_draw=callback_id::LasersDraw;}
    AnmFile* load_bullet_animations() override{return w.engine.manager.load(7,"bullet.anm",w.engine.resources);}
    void discard_file_animations(AnmFile* file) override{w.engine.manager.registry.discard_file(file);}
    void missing_bullet_animations() override{w.fail();}
    void* allocate_manager(u32 size) override{return std::malloc(size);}
    void release_manager(void* p) override{std::free(p);}
    void destroy_laser(EnemyLaser& laser) override{w.destroy_laser(laser);}
};
struct Bullets final:BulletBehaviorEnvironment {
    World& w;explicit Bullets(World& world):w(world){
        default_rate=&w.engine.speed;manager=&w.engine.manager;effect_file=w.actors.bullets->animation_file;animations=&w.engine;allocation=&w.engine;controller_flags=w.actors.session?&w.actors.session->session_flags:nullptr;player_position=&w.actors.player->position;rng=&w.engine.script_random;
        sprite_scripts=gameplay_data::sprite_scripts;cancel_types=gameplay_data::cancel_types;cancel_scripts=gameplay_data::cancel_scripts;draw_layers=gameplay_data::draw_layers;hitbox_sizes=gameplay_data::hitbox_sizes;
#if TH10_BULLET_GATE
        player_collision_bounds=&w.actors.player->collision_bounds;   // what World::collide_player tests (BulletFrame.cpp player_far)
#endif
    }
    void spawn_faith(const Vec3& p) override{w.spawn_item(p,8,0xffffffff,-1.5707964f,.6f);}
    void play_turn_sound(i32 id) override{w.sound(id);}
    void run_commands(EnemyBullet& bullet) override{bullet.process_commands(*this);}
    void emit(const BulletEmitter& emitter) override{emitter.fire(*w.actors.bullets,*this);}
    void update_feature(EnemyBullet& bullet,BulletFeature feature) override{bullet.update_feature(feature,*this);}
    i32 collide_player(const Vec3& p,const Vec2& size) override{return w.collide_player(p,size);}
    void play_sound(i32 id,float x) override{w.sound(id,x);}
#if defined(TH10_RENDER_FAST_BULLETS) && TH10_RENDER_FAST_BULLETS
    // th10_port: one GraphicsRenderer for the whole bullet lists (its
    // constructor only stores pointers that stay fixed while they draw), and
    // AnmRenderer::draw_fast, which gives draw()'s results.
    std::optional<GraphicsRenderer> renderer;
    void submit(AnmVm& vm) override{if(!renderer)renderer.emplace(w.engine.renderer());AnmRenderer{w.engine.manager,*renderer}.draw_fast(vm);}
#else
    void submit(AnmVm& vm) override{w.engine.draw(vm);}
#endif
#if defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR
    // One GraphicsRenderer for the list (its constructor only stores pointers that stay fixed
    // while the bullets draw, as the comment above says); the lanes read its viewport only.
    std::optional<GraphicsRenderer> pair_renderer;
    AnmVertex* pair_begin(QuadInputs& inputs) override{if(!pair_renderer)pair_renderer.emplace(w.engine.renderer());if(!pair_renderer->viewport)return nullptr;inputs=AnmRenderer::quad_inputs(w.engine.manager,*pair_renderer->viewport);return pair_renderer->quad;}
#if defined(TH10_STAGE_VERTICES) && TH10_STAGE_VERTICES
    AnmVertex* pair_stage(u32 quads) override{return static_cast<AnmVertex*>(th10_stage_vertices(quads*6u*static_cast<u32>(sizeof(AnmVertex))));}
#endif
    bool pair_draw_run(void* texture,u32 flags,const AnmVertex* vertices,u32 quads) override{AnmRenderer{w.engine.manager,*pair_renderer}.draw_run(texture,flags,vertices,quads);return true;}
    bool pair_emit_keyed(void* texture,u32 flags,const AnmVertex* quad) override{AnmRenderer{w.engine.manager,*pair_renderer}.emit_keyed(texture,flags,quad);return true;}
    void pair_emit(AnmVm& vm,const AnmVertex* quad,u32 kind) override{if(kind==1)AnmRenderer{w.engine.manager,*pair_renderer}.emit(vm,quad);else if(kind==2)w.engine.draw(vm);}
#endif
};
}
#if defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR
#define TH10_BULLETS_GUARD {bullet_guard_tag=__func__;bullet_draw_frame_abandon();}
#else
#define TH10_BULLETS_GUARD
#endif
bool World::create_bullets(){TH10_BULLETS_GUARD Resources env(*this);return EnemyBulletManager::create(env)!=nullptr;}
void World::destroy_bullets(EnemyBulletManager* p){TH10_BULLETS_GUARD Resources env(*this);p->shutdown(env);std::free(p);}
void World::clear_bullets(){TH10_BULLETS_GUARD Resources env(*this);actors.bullets->clear(env);}
i32 World::update_bullets(){Bullets env(*this);return actors.bullets->tick(env);}
i32 World::draw_bullets(){Bullets env(*this);return actors.bullets->render(env);}
void World::fire(const BulletEmitter& emitter){TH10_BULLETS_GUARD Bullets env(*this);emitter.fire(*actors.bullets,env);}
void World::cancel_bullets(bool protection){TH10_BULLETS_GUARD Bullets env(*this);actors.bullets->cancel_all(protection,env);}
void World::cancel_bullet(EnemyBullet& bullet){TH10_BULLETS_GUARD Bullets env(*this);bullet.cancel(env);}
void World::cancel_bullet_circle(const Vec3& p,float radius,bool convert,bool protection){TH10_BULLETS_GUARD Bullets env(*this);th10::cancel_bullet_circle(actors.bullets->pool,p,radius,convert,protection,env);}
i32 World::cancel_bullet_rectangle(i32 convert){TH10_BULLETS_GUARD Bullets env(*this);return actors.bullets->cancel_rectangle(convert,gameplay_data::small_colors,gameplay_data::medium_colors,gameplay_data::large_colors,env);}
bool World::create_lasers(){Resources env(*this);return LaserManager::create(env)!=nullptr;}
void World::destroy_lasers(LaserManager* p){Resources env(*this);p->shutdown(env);std::free(p);}
}
