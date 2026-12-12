extern "C" unsigned th10_current_tick(void);
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include "BulletFrame.hpp"
#include "BulletStream.hpp"
#ifdef TH10_ANM_INDEX_CHECK
#include <cstdio>
#include <cstdlib>
#endif
#include "GameMath.hpp"
#include <cmath>
#if TH10_BULLET_GATE
#include "Player.hpp"
#ifdef TH10_CHAIN_TIMING
extern "C" { extern unsigned th10_draw_ceiling,th10_touch_test; }
extern "C" unsigned th10_current_tick(void);
extern "C" { extern unsigned th10_draw_phase[4]; }
#endif
#endif
static void (*th10_rate_guard_fn)() noexcept=nullptr;
extern "C" void th10_rate_guard(){if(th10_rate_guard_fn)th10_rate_guard_fn();}   // AnmInterpreter.cpp
namespace th10 {
namespace {
#if TH10_BULLET_GATE
// th10_port: the two per-bullet virtual calls that almost never do anything,
// decided here first. The only BulletFrameEnvironment (platform/WorldBullets.cpp
// Bullets, final) forwards run_commands to EnemyBullet::process_commands and
// collide_player to World::collide_player -> Player::collide_rectangle (its
// Damage environment only stores pointers). process_commands returns at once
// unless this test holds (its loop condition and first exit, same order);
// collide_rectangle returns 0 without side effects when player_far holds (its
// first block verbatim, size = {cancel_size, hitbox_height}). A collision
// result of 0 changes nothing in update(), so skipping either call is exact.
inline bool commands_pending(const EnemyBullet& b){return b.command_index<18&&b.commands[b.command_index].type&&(b.commands[b.command_index].concurrent||!b.active_features);}
inline bool player_far(const Vec3& center,const Vec2& size,const PlayerBounds* bounds){
    if(!bounds)return false;
    const float hx=std::fabs(size.x)*.5f,hy=std::fabs(size.y)*.5f,rx=(hx>24.f?hx:24.f)+1.f,ry=(hy>24.f?hy:24.f)+1.f;
    return center.x+rx<bounds->minimum.x||bounds->maximum.x<center.x-rx||center.y+ry<bounds->minimum.y||bounds->maximum.y<center.y-ry;
}
#endif
void reset_timer(Timer& timer,u32& flags,const float* rate){if(!(flags&1)){flags|=1;timer.rate=rate;}timer.initialize(-1);}
#if TH10_HOT_MOVE
// The original operations for move() below when its float path declines, kept
// out of the per-bullet code (cold, not inlined).
__attribute__((noinline,cold)) void move_general(EnemyBulletMotion& motion,float rate,bool half,float zmul){
    auto x=number(rate)*number(motion.velocity.x),y=number(rate)*number(motion.velocity.y);
    auto z=number(zmul);
    if(half){x=number((x*number(.5f)).to_float());y=y*number(.5f);z=z*number(.5f);}
    motion.position.x=(x+number(motion.position.x)).to_float();motion.position.y=(y+number(motion.position.y)).to_float();motion.position.z=(z+number(motion.position.z)).to_float();
}
#endif
void move(EnemyBulletMotion& motion,float rate,bool half){
#if TH10_HOT_MOVE
    // th10_port: the per-bullet path in plain floats. Every operation is
    // accepted by the same test as its Extended fast path (Arithmetic.hpp:
    // single precision nearest, tagged operands, a result with biased exponent
    // 2..254 or an exact zero) and then gives that float; if any test fails,
    // move_general runs the original operations from the unchanged inputs.
    // Scalar::mul is evaluated once either way (it may count a SoftFloat call).
    const float zmul=Scalar::mul(rate,motion.velocity.z);
    if(single_precision_nearest()){
        using namespace arithmetic;
        const float vx=motion.velocity.x,vy=motion.velocity.y,px=motion.position.x,py=motion.position.y,pz=motion.position.z;
        const auto mul_ok=[](float a,float b,float r){const u32 bits=bits_of(r);return (bits&0x7fffffffu)?nonzero_accepted(bits):(a==0||b==0);};
        const auto add_ok=[](float a,float b,float r){const u32 bits=bits_of(r);return (bits&0x7fffffffu)?nonzero_accepted(bits):a==-b;};
        if(representable(bits_of(rate))&&representable(bits_of(vx))&&representable(bits_of(vy))&&representable(bits_of(zmul))&&representable(bits_of(px))&&representable(bits_of(py))&&representable(bits_of(pz))){
            float x=rate*vx,y=rate*vy,z=zmul;bool ok=mul_ok(rate,vx,x)&&mul_ok(rate,vy,y);
            if(half){const float hx=x*.5f,hy=y*.5f,hz=z*.5f;ok=ok&&mul_ok(x,.5f,hx)&&mul_ok(y,.5f,hy)&&mul_ok(z,.5f,hz);x=hx;y=hy;z=hz;}
            const float nx=x+px,ny=y+py,nz=z+pz;
            if(ok&&add_ok(x,px,nx)&&add_ok(y,py,ny)&&add_ok(z,pz,nz)){motion.position.x=nx;motion.position.y=ny;motion.position.z=nz;return;}
        }
    }
    move_general(motion,rate,half,zmul);
#else
    auto x=number(rate)*number(motion.velocity.x),y=number(rate)*number(motion.velocity.y);
    auto z=number(Scalar::mul(rate,motion.velocity.z));
    if(half){x=number((x*number(.5f)).to_float());y=y*number(.5f);z=z*number(.5f);}
    motion.position.x=(x+number(motion.position.x)).to_float();motion.position.y=(y+number(motion.position.y)).to_float();motion.position.z=(z+number(motion.position.z)).to_float();
#endif
}
void effect(EnemyBullet& bullet,i32 script,BulletFrameEnvironment& env){env.manager->create_at(*env.effect_file,script,bullet.motion.position,true,AnimationPlacement::WorldBack,*env.animations,*env.allocation);}
}
// 0x405d00 / 0x405de0. Construction preserves non-animation storage.
void EnemyBullet::initialize() noexcept {
    animation.clear();cancel_timer_flags&=~1u;secondary_timer_flags&=~1u;for(auto& modifier:modifiers)modifier.timer_flags&=~1u;
}
void EnemyBullet::release(AnmAllocationEnvironment& env){if(animation.geometry)env.release_memory(animation.geometry);animation.geometry=nullptr;}
// 0x405be0. Recycling only resets state and the two phase counters.
void EnemyBullet::reset(const float* rate) noexcept {state=0;reset_timer(cancel_timer,cancel_timer_flags,rate);reset_timer(secondary_timer,secondary_timer_flags,rate);}
// 0x406160 / 0x4061d0, with/without the extra 64 pixels above the playfield.
bool bullet_outside_playfield(const Vec3& point,float width,float height,bool extended_top) noexcept {
    // th10_port: exact early out. With a margin of 1 (float rounding here is
    // below 1e-4), a point this far inside cannot meet any test below.
    {   const float hx=std::fabs(width)*.5f,hy=std::fabs(height)*.5f;
        if(point.x-hx-1.f>-192.f&&point.x+hx+1.f<192.f&&point.y-hy-1.f>(extended_top?-64.f:0.f)&&point.y+hy+1.f<448.f)return false;}
#if TH10_FAST_OUTSIDE
    // th10_port: the general test in plain floats. With precision 32 nearest
    // and width, height, x, y in {0}u[2^-20,2^20], the halves are exact and the
    // sums and differences are 0 (exact cancellations) or multiples of 2^-44
    // below 2^21, all accepted by the Extended fast paths; "<||==" is "<=" on
    // non-NaN floats.
    {   const auto in_range=[](float v){u32 b;__builtin_memcpy(&b,&v,4);b&=0x7fffffffu;return b==0||b-0x35800000u<=0x49800000u-0x35800000u;};   // |v| is 0 or in [2^-20,2^20], on the bits
        if(single_precision_nearest()&&in_range(width)&&in_range(height)&&in_range(point.x)&&in_range(point.y)){
            const float half_x=width*.5f,half_y=height*.5f,left=half_x+point.x,right=point.x-half_x,top=half_y+point.y,bottom=point.y-half_y,top_edge=extended_top?-64.f:0.f;
            return left<=-192.f||192.f<=right||top<=top_edge||448.f<=bottom;
        }
    }
#endif
    const auto half_x=number(width)*number(.5f),half_y=number(height)*number(.5f);
    const auto left=half_x+number(point.x),right=number(point.x)-half_x,top=half_y+number(point.y),bottom=number(point.y)-half_y;
    const auto top_edge=number(extended_top?-64.f:0.f);
    return left<number(-192.f)||left==number(-192.f)||number(192.f)<right||right==number(192.f)||top<top_edge||top==top_edge||number(448.f)<bottom||bottom==number(448.f);
}
// 0x406240. Spawn animations move at half speed; finishing that animation
// switches to the normal path during the same frame, including its movement.
namespace {
// The end of update(): wraps, leaving the playfield, the two counters and the sprite.
inline i32 update_tail(EnemyBullet& b,BulletFrameEnvironment& env){
    if(b.animation.sprite){
        if(b.active_features&0x100000)env.update_feature(b,BulletFeature::HorizontalWrap);
        if(b.active_features&0x200000)env.update_feature(b,BulletFeature::VerticalWrap);
        if(b.outside_delay<=0&&bullet_outside_playfield(b.motion.position,b.animation.sprite->width,b.animation.sprite->height,true)){b.reset(env.default_rate);return -1;}
    }
    if(b.cancel_protection)--b.cancel_protection;if(b.outside_delay>0)--b.outside_delay;
#if defined(TH10_UPDATE_PAIR) && TH10_UPDATE_PAIR
    if(env.deferred_animations&&b.animation.update_is_animate_only()){env.deferred_animations[env.deferred_count++]=&b;return 0;}
#endif
    if(b.animation.update(*env.animations)){b.reset(env.default_rate);return -1;}return 0;
}
// An active bullet after its move: the player, then the end.
inline i32 update_collide_tail(EnemyBullet& b,BulletFrameEnvironment& env){
    if(b.flags&2
#if TH10_BULLET_GATE
       &&!player_far(b.motion.position,{b.cancel_size,b.hitbox_height},env.player_collision_bounds)
#endif
      ){
        const i32 collision=env.collide_player(b.motion.position,{b.cancel_size,b.hitbox_height});
        if(collision==1){b.state=3;b.animation.pending_interrupt=1;if(b.cancel_script>=0)effect(b,b.cancel_script,env);}
        else if(collision==2&&!(b.flags&4)){b.flags|=4;effect(b,0x1b2,env);env.play_sound(28,b.motion.position.x);}
    }
    return update_tail(b,env);
}
}
i32 EnemyBullet::update(BulletFrameEnvironment& env){
    if(flags&8){reset(env.default_rate);return -1;}
    bool active=state==1;
    if(state==2){move(motion,*env.default_rate,true);if(animation.integer_variables[0]){state=1;active=true;}}
    else if(state==3)move(motion,*env.default_rate,true);
    if(active){
#if TH10_BULLET_GATE
        if(commands_pending(*this))
#endif
        env.run_commands(*this);
        if(active_features){
            constexpr u32 masks[]={1,0x10,0x20,0x40,0x100,0x80,0x8000c00,0x4000000};
            for(u32 i=0;i<8;i++)if(active_features&masks[i])env.update_feature(*this,static_cast<BulletFeature>(i));
            if(active_features&0x8000){if(modifiers[5].timer.current<=0)active_features^=0x8000;else TH10_TIMER_ADVANCE(modifiers[5].timer,-1.f);}
        }
        move(motion,*env.default_rate,false);
        return update_collide_tail(*this,env);
    }
    return update_tail(*this,env);
}
#if defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR && defined(TH10_UPDATE_PAIR) && TH10_UPDATE_PAIR && TH10_BULLET_GATE
extern "C" void th10_pair_start_n(void(*fn)(void*,unsigned),void* context,unsigned helpers);
extern "C" void th10_pair_wait();
// ---- Two lanes for the serial part (Vita, 2026-12) ----
// A bullet whose update this tick touches nothing but itself is updated on either thread: no
// commands to run (random numbers, sounds), no feature that can play the turn sound, and when the
// move brings it near the player the lane stops there and the calling thread goes on from the
// collision. What reaches shared state stays on the calling thread, in pool order, after the
// lanes: every reset (slots free in the order the serial loop frees them), the bullets left
// whole (LaneSerial), the collisions, full sprite updates, the draw lists and the counters.
extern "C" void th10_pair_run(void(*fn)(void*,unsigned),void* context);
namespace {
enum : u8 {LaneNone=0,LaneAlive,LaneAliveVm,LaneDie,LaneSerial,LaneCollide};
alignas(64) u8 lane_status[2016];   // a lane takes 32 slots at a time: whole cache lines
struct LaneJob {EnemyBulletManager* manager;BulletFrameEnvironment* env;u32 next;};
// update() for a bullet that passes the tests at the top; the returns say what is left.
inline u8 lane_update(EnemyBullet& b,BulletFrameEnvironment& env){
    if(b.flags&8)return LaneDie;
#if !defined(__vita__)&&!defined(__PSP__)
    {static const bool debug=std::getenv("TH10_LANE_WHY")!=nullptr;if(debug){static unsigned why[4],n;   // not thread safe: a rough count
        const bool act=b.state==1||(b.state==2&&b.animation.integer_variables[0]);
        if((b.active_features&0x300000u)&&b.turn_sound>=0)++why[0];else if(act&&commands_pending(b))++why[1];else if(act&&(b.active_features&0x1c0u)&&b.turn_sound>=0)++why[2];else if(act&&(b.active_features&0x8000c00u)&&b.turn_sound>=0)++why[3];
        if(++n%200000==0){std::fprintf(stderr,"why serial per 200000 bullets: wrap=%u commands=%u turn=%u reflect=%u\n",why[0],why[1],why[2],why[3]);why[0]=why[1]=why[2]=why[3]=0;}}}
#endif
    if((b.active_features&0x300000u)&&b.turn_sound>=0)return LaneSerial;
    if(b.state==1||(b.state==2&&b.animation.integer_variables[0])){
        if(commands_pending(b))return LaneSerial;
        if(b.turn_sound>=0){
            if(b.active_features&0x8000c00u)return LaneSerial;   // a reflection plays the sound
            // A turn plays it only on the tick its timer has run out (update_feature: m.timer.current>=m.duration,
            // the timer of modifiers[3], which nothing else moves before that test when one turn feature is active).
            if(const u32 turns=b.active_features&0x1c0u){if((turns&(turns-1))||b.modifiers[3].timer.current>=b.modifiers[3].duration)return LaneSerial;}
        }
    }
    bool active=b.state==1;
    if(b.state==2){move(b.motion,*env.default_rate,true);if(b.animation.integer_variables[0]){b.state=1;active=true;}}
    else if(b.state==3)move(b.motion,*env.default_rate,true);
    if(active){
        if(b.active_features){
            constexpr u32 masks[]={1,0x10,0x20,0x40,0x100,0x80,0x8000c00,0x4000000};
            for(u32 i=0;i<8;i++)if(b.active_features&masks[i])b.update_feature(static_cast<BulletFeature>(i),env);
            if(b.active_features&0x8000){if(b.modifiers[5].timer.current<=0)b.active_features^=0x8000;else TH10_TIMER_ADVANCE(b.modifiers[5].timer,-1.f);}
        }
        move(b.motion,*env.default_rate,false);
        if((b.flags&2)&&!player_far(b.motion.position,{b.cancel_size,b.hitbox_height},env.player_collision_bounds))return LaneCollide;
    }
    if(b.animation.sprite){
        if(b.active_features&0x100000)b.update_feature(BulletFeature::HorizontalWrap,env);
        if(b.active_features&0x200000)b.update_feature(BulletFeature::VerticalWrap,env);
        if(b.outside_delay<=0&&bullet_outside_playfield(b.motion.position,b.animation.sprite->width,b.animation.sprite->height,true))return LaneDie;
    }
    if(b.cancel_protection)--b.cancel_protection;if(b.outside_delay>0)--b.outside_delay;
    if(!b.animation.update_is_animate_only())return LaneAliveVm;
    TH10_TIMER_TICK(b.cancel_timer);return LaneAlive;
}
void serial_lane(void* context,unsigned){
    auto& job=*static_cast<LaneJob*>(context);auto& manager=*job.manager;
    for(;;){
        const u32 first=__atomic_fetch_add(&job.next,2u,__ATOMIC_SEQ_CST);if(first>=63)return;
        for(u32 word=first;word<first+2&&word<63;++word)for(u32 bits=manager.live_slots[word];bits;bits&=bits-1){
            const u32 slot=word*32+static_cast<u32>(__builtin_ctz(bits));auto& bullet=manager.pool[slot];
            if(bullet.state)lane_status[slot]=lane_update(bullet,*job.env);
        }
    }
}
}
#endif
#if defined(TH10_UPDATE_PAIR) && TH10_UPDATE_PAIR
#ifdef TH10_CHAIN_TIMING
extern "C" { unsigned th10_pair_stats[4]={0,0,0,0}; }
extern "C" { unsigned th10_update_phase[4]; unsigned long long th10_chain_clock(); }   // this tick: deferred pass us (caller), deferred count   // deferred sprite updates, manager updates, active bullets, -
#endif
extern "C" void th10_pair_run(void(*fn)(void*,unsigned),void* context);
namespace {
struct AnimateJob {EnemyBullet** list;u32 count;AnmEnvironment* animations;};
EnemyBullet* deferred_list[2000];
void animate_lane(void* context,unsigned lane){
    auto& job=*static_cast<AnimateJob*>(context);const u32 half=job.count/2,begin=lane?half:0,end=lane?job.count:half;
    for(u32 i=begin;i<end;++i)job.list[i]->animation.update_animate_only(*job.animations);
}
}
#endif
// 0x4065c0. Rebuild six drawing lists in pool order and advance surviving
// bullets' phase timers, including the special update-suppression mode.
#if defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR
namespace {void stream_start() noexcept;bool stream_open(EnemyBulletManager& manager,BulletFrameEnvironment& env) noexcept;void stream_push(EnemyBulletManager& manager,EnemyBullet& bullet,bool animate) noexcept;void stream_close(EnemyBulletManager& manager) noexcept;}
#endif
i32 EnemyBulletManager::update(BulletFrameEnvironment& env){
#if defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR
    bullet_draw_frame_abandon();
    // The stream (below): each surviving bullet goes to the second thread as soon as its serial
    // part is done; closing waits for the sprite updates only.
    const bool streaming=stream_open(*this,env);
    struct StreamScope {EnemyBulletManager& manager;bool on;~StreamScope(){if(on)stream_close(manager);}} stream_scope{*this,streaming};   // runs after deferred_scope below
#else
    const bool streaming=false;
#endif
    active_count=0;for(auto& head:draw_heads)head=nullptr;for(auto& tail:draw_tails)tail=nullptr;
#if defined(TH10_UPDATE_PAIR) && TH10_UPDATE_PAIR
    // A deferred sprite update touches that bullet's VM only, and nothing in the rest of this loop
    // reads another bullet's VM, so running them after the loop gives the same state.
    env.deferred_animations=deferred_list;env.deferred_count=0;
    struct DeferredScope {BulletFrameEnvironment& env;bool streaming;~DeferredScope(){
        AnimateJob job{env.deferred_animations,env.deferred_count,env.animations};env.deferred_animations=nullptr;
#ifdef TH10_CHAIN_TIMING
        th10_pair_stats[0]+=job.count;++th10_pair_stats[1];
#endif
#ifdef TH10_CHAIN_TIMING
        const unsigned long long t0=th10_chain_clock();
#endif
        if(streaming){}   // the stream ran (or will run, at its close) every one of them
        else if(job.count>=96)th10_pair_run(animate_lane,&job);else for(u32 i=0;i<job.count;++i)job.list[i]->animation.update_animate_only(*job.animations);
#ifdef TH10_CHAIN_TIMING
        th10_update_phase[0]+=unsigned(th10_chain_clock()-t0);th10_update_phase[1]+=job.count;
#endif
    }} deferred_scope{env,streaming};
#endif
#ifdef TH10_ANM_INDEX_CHECK
    for(u32 i=0;i<2000;++i)if(pool[i].state&&!(live_slots[i>>5]&(1u<<(i&31)))){std::fprintf(stderr,"live_slots misses bullet %u (state %u)\n",i,unsigned(pool[i].state));std::abort();}
#endif
    bool lanes=false,lane_ticked=false;
#if defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR && defined(TH10_UPDATE_PAIR) && TH10_UPDATE_PAIR && TH10_BULLET_GATE
    // The lanes first (see serial_lane); the loop below then finishes each bullet in pool order.
    if(streaming&&env.player_collision_bounds&&!(env.controller_flags&&(*env.controller_flags&0x402)==0x402)){
#ifdef TH10_CHAIN_TIMING
        const unsigned long long lanes_t0=th10_chain_clock();
#endif
        std::memset(lane_status,0,sizeof(lane_status));LaneJob job{this,&env,0};th10_pair_start_n(serial_lane,&job,2);serial_lane(&job,0);th10_pair_wait();lanes=true;
#ifdef TH10_CHAIN_TIMING
        th10_update_phase[0]+=unsigned(th10_chain_clock()-lanes_t0);
#endif
#if !defined(__vita__)&&!defined(__PSP__)
        {static const bool debug=std::getenv("TH10_LANE_DEBUG")!=nullptr;static u32 calls=0,sum[6];if(debug){for(u32 i=0;i<2000;++i)++sum[lane_status[i]<6?lane_status[i]:0];if(++calls%100==0){std::fprintf(stderr,"lanes/100: none=%u alive=%u alive_vm=%u die=%u serial=%u collide=%u\n",sum[0],sum[1],sum[2],sum[3],sum[4],sum[5]);for(auto& v:sum)v=0;}}}
#endif
    }
    if(streaming)stream_start();
    // What the lanes left of one bullet. LaneAlive: nothing but the lists (its sprite update goes to the stream).
    const auto lane_finish=[&](EnemyBullet& bullet,u8 status,BulletFrameEnvironment& e)->i32{
        switch(status){
        case LaneAlive:e.deferred_animations[e.deferred_count++]=&bullet;lane_ticked=true;return 0;
        case LaneAliveVm:if(bullet.animation.update(*e.animations)){bullet.reset(e.default_rate);return -1;}return 0;
        case LaneDie:bullet.reset(e.default_rate);return -1;
        case LaneCollide:return update_collide_tail(bullet,e);
        default:return bullet.update(e);   // LaneSerial, or a slot filled after the lanes
        }
    };
#endif
    // th10_port: slot order over live_slots (see BulletFrame.hpp). The word is
    // read again after each bullet, so a slot activated during an update is
    // still visited this tick when it lies ahead, as in the full scan.
    for(u32 word=0;word<63;++word)for(u32 bits=live_slots[word];bits;){
        const u32 bit=static_cast<u32>(__builtin_ctz(bits));auto& bullet=pool[word*32+bit];
        // The next live bullet of this word: its parts this walk reads and writes (a bullet is far over a
        // cache line, and a lane on another core has just written it).
        if(const u32 rest=bits&~((2u<<bit)-1u)){const auto& ahead=pool[word*32+static_cast<u32>(__builtin_ctz(rest))];
            __builtin_prefetch(&ahead.state);__builtin_prefetch(&ahead.draw_layer);__builtin_prefetch(&ahead.draw_next,1);__builtin_prefetch(&ahead.cancel_timer,1);__builtin_prefetch(&ahead.animation.flags);__builtin_prefetch(&ahead.animation.instruction);}
        if(!bullet.state)live_slots[word]&=~(1u<<bit);
        else if(const u32 deferred_before=
#if defined(TH10_UPDATE_PAIR) && TH10_UPDATE_PAIR
            env.deferred_count
#else
            0
#endif
            ;(env.controller_flags&&(*env.controller_flags&0x402)==0x402)||
#if defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR && defined(TH10_UPDATE_PAIR) && TH10_UPDATE_PAIR && TH10_BULLET_GATE
            (!lanes?bullet.update(env):lane_finish(bullet,lane_status[word*32+bit],env))==0
#else
            bullet.update(env)==0
#endif
            ){
#if defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR && defined(TH10_UPDATE_PAIR) && TH10_UPDATE_PAIR
            if(streaming)stream_push(*this,bullet,env.deferred_count!=deferred_before);
#endif
            auto*& head=draw_heads[bullet.draw_layer];auto*& tail=draw_tails[bullet.draw_layer];
            if(head)tail->draw_next=&bullet;else head=&bullet;tail=&bullet;bullet.draw_next=nullptr;++active_count;
            if(!lane_ticked)TH10_TIMER_TICK(bullet.cancel_timer);lane_ticked=false;
        }
        bits=live_slots[word]&~((2u<<bit)-1u);
    }
#if defined(TH10_CHAIN_TIMING) && defined(TH10_UPDATE_PAIR) && TH10_UPDATE_PAIR
    th10_pair_stats[2]+=active_count;
#endif
    return 1;
}
// 0x4066e0 / 0x4066c0.
#if defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR
#ifndef TH10_DRAW_PAIR_MIN
#define TH10_DRAW_PAIR_MIN 96   // fewer bullets are not worth the hand-off
#endif
// Vita lane (2026-12). The host runs fn(context,1) on a second thread: th10_pair_start returns at
// once, th10_pair_wait when that call has returned; th10_pair_run also runs fn(context,0) on the caller.
extern "C" void th10_pair_run(void(*fn)(void*,unsigned),void* context);
extern "C" void th10_pair_start(void(*fn)(void*,unsigned),void* context);
extern "C" void th10_pair_wait();
extern "C" { extern int th10_draw_hint; }
// Up to `helpers` more threads (lanes 1..helpers) run fn; th10_pair_wait returns when all have.
// th10_pair_idle: a helper with nothing to take yet (lane 2 shares its core with the renderer: it sleeps).
extern "C" void th10_pair_start_n(void(*fn)(void*,unsigned),void* context,unsigned helpers);
extern "C" void th10_pair_idle(unsigned lane);
extern "C" { unsigned th10_merge_blend=0; }   // vita-merge-blend.txt (diagnostic)
extern "C" { unsigned th10_lane2_quota=640; }   // bullets per tick for lane 2
namespace {
// What draw_layer does to a bullet before its submit, as values: the lanes do not write the bullet
// (a line written on the other core has to come back before the next update can use it); the
// calling thread stores the values when it emits (pose_apply), where the serial draw stored them.
struct Posed {Vec3 script_position;float rotation_z;u32 flags;};
inline Posed pose_of(const EnemyBullet& bullet) noexcept {
    const auto& vm=bullet.animation;const auto& point=bullet.motion.position;
    Posed posed{{Scalar::add(point.x,224.f),Scalar::add(point.y,16.f),point.z},vm.rotation.z,vm.flags};
    if(vm.flags&0x8000000){posed.rotation_z=TH10_ADD_ANGLE_FLOAT(bullet.motion.angle,1.57079637050628662109375f);posed.flags|=4;}
    return posed;
}
inline void pose_apply(EnemyBullet& bullet,const Posed& posed) noexcept {
    auto& vm=bullet.animation;vm.script_position=posed.script_position;
    if(vm.flags&0x8000000){vm.rotation.z=posed.rotation_z;vm.flags|=4;}
}
// prepare() on a private copy of the fields the quad arithmetic reads (0x020-0x05b rotation to
// uv_offset, 0x2fc-0x30b colours and file, 0x334-0x35f positions and flags, 0x380-0x397 sprite),
// with the pose in it. Everything else in the copy stays zero.
AnmVm lane_vm[3];
inline u32 prepare_posed(const QuadInputs& inputs,const EnemyBullet& bullet,const Posed& posed,AnmVertex* quad,u32 lane) noexcept {
    auto& copy=lane_vm[lane%3u];const auto* from=reinterpret_cast<const u8*>(&bullet.animation);auto* to=reinterpret_cast<u8*>(&copy);
    std::memcpy(to+0x20,from+0x20,0x5c-0x20);std::memcpy(to+0x2fc,from+0x2fc,0x30c-0x2fc);std::memcpy(to+0x334,from+0x334,0x360-0x334);std::memcpy(to+0x380,from+0x380,0x398-0x380);
    copy.script_position=posed.script_position;copy.rotation.z=posed.rotation_z;copy.flags=posed.flags;
    return AnmRenderer::prepare(inputs,copy,quad,lane);
}
// The draw frame: after the manager's update the six draw lists are fixed until the bullets draw,
// so their quads are computed meanwhile on the second thread (and by this thread from the moment it
// needs them), with the values submit() read at the previous bullet draw. The draw uses the quads
// only if those values are the ones it finds; otherwise, or when anything else reaches the bullets
// first (bullet_draw_frame_abandon), they are dropped and the lists draw as before.
}
#ifdef TH10_CHAIN_TIMING
extern "C" { unsigned th10_frame_stats[4]={0,0,0,0}; }   // started, used, inputs differed, abandoned
#define FRAME_STAT(n) ++th10_frame_stats[n]
#else
#define FRAME_STAT(n)
#endif
namespace {
// The stream. The manager's update pushes each surviving bullet when its serial part is done. The
// second thread takes them in that order: the sprite update the bullet deferred (it touches that
// bullet's VM only), then its quad. The update does not wait: until the bullets draw, the only
// other ways to the bullets are the guarded entry points (bullet_draw_frame_abandon: the calling
// thread takes what is left, sprite updates only, and returns when all are done) and a change of
// the animation rate (bullet_rate_write, the same). The draw joins the same way, with the quads.
struct DrawFrame {
    bool open=false,ready=false,expected_valid=false,quads=false,streaming=false,helpers=false;
    u32 count=0;AnmEnvironment* animations=nullptr;
    u32 produced=0,closed=0,claim=0,q_stop=0,release=0,a_done=0,q_claim=0,ordered=0,total=0;   // shared: atomic access only
    bool direct=false;   // quads go out as runs of triangle-list vertices in draw order (TH10_BULLET_DIRECT)
    QuadInputs inputs,expected;AnmVertex scratch[4],expected_scratch[4];
    u16 order[2000];u32 layer_begin[7]{};
} frame;
void* frame_texture[2000];u32 frame_flags[2000];
#if defined(TH10_BULLET_DIRECT) && TH10_BULLET_DIRECT
// Direct mode: a bullet's place in its draw list is known when it is pushed (the lists are in push
// order), so its quad goes straight to that place: per list, q0 q1 q2 q1 q2 q3; a quad that is not
// drawn is six equal vertices (no area).
// A bullet's kind, texture and flags together, 16 bytes (see SpriteRuns.cpp: bytes side by side made the
// lanes' cores take the same cache line from each other at every bullet).
struct alignas(16) DirectInfo {void* texture;u32 flags;u8 kind;};
alignas(64) AnmVertex direct_six[6][2000*6];alignas(64) DirectInfo direct_info[6][2000];
// Where this tick's quads of each list go: the renderer's frame memory when it gave room at the stream's
// opening (the draws then take them without a copy), else direct_six.
AnmVertex* direct_base[6]{direct_six[0],direct_six[1],direct_six[2],direct_six[3],direct_six[4],direct_six[5]};u32 direct_last[6];
u8 frame_layer[2000];u16 frame_place[2000];u32 direct_count[6];
#endif
EnemyBullet* frame_list[2000];AnmVertex frame_quads[2000*4];u8 frame_kinds[2000],frame_animate[2000];u16 frame_slot[2000];Posed frame_posed[2000];
inline u32 load(const u32& v) noexcept {return __atomic_load_n(&v,__ATOMIC_SEQ_CST);}
inline void store(u32& v,u32 x) noexcept {__atomic_store_n(&v,x,__ATOMIC_SEQ_CST);}
inline void relax() noexcept {
#if defined(__arm__)
    __asm__ __volatile__("yield");
#elif defined(__i386__)||defined(__x86_64__)
    __builtin_ia32_pause();
#endif
}
// The stream runs in two parts. Sprite updates are taken in stream order as the bullets arrive.
// When the update has closed the stream (the draw lists are known then) and every sprite update
// is done, the quads are taken: by stream position, or in direct mode by draw position, where each
// becomes six triangle-list vertices that the draw hands to the renderer as they lie.
inline void frame_quad(u32 j,unsigned lane) noexcept {
    const u32 i=j;auto& bullet=*frame_list[i];
    const Posed posed=pose_of(bullet);
    // Each quad starts as the renderer's scratch quad: the serial draw builds every sprite
    // in that one quad and leaves the fields it does not write (reciprocal_w) as they were.
    AnmVertex q[4];std::memcpy(q,frame.scratch,sizeof q);
    const u32 kind=prepare_posed(frame.inputs,bullet,posed,q,lane);
    // What the draw would store in the bullet before its submit, and what emit() reads of its VM:
    // taken here, so the calling thread's emit touches the stream's arrays only. (When these quads
    // end up unused, the draw that follows stores the same pose again.)
    pose_apply(bullet,posed);
#if defined(TH10_BULLET_DIRECT) && TH10_BULLET_DIRECT
    if(frame.direct){
        const u32 layer=frame_layer[i],place=frame_place[i];auto* six=direct_base[layer]+place*6;
        direct_info[layer][place].kind=static_cast<u8>(kind);
        if(kind==1){six[0]=q[0];six[1]=q[1];six[2]=q[2];six[3]=q[1];six[4]=q[2];six[5]=q[3];direct_info[layer][place].texture=bullet.animation.sprite->texture;direct_info[layer][place].flags=bullet.animation.flags;}
        else{   // not drawn: six vertices at one point inside the viewport (no area), so a run goes on over it
            AnmVertex point{};const auto& v=frame.inputs.viewport;point.position={static_cast<float>(v.x)+static_cast<float>(v.width)*.5f,static_cast<float>(v.y)+static_cast<float>(v.height)*.5f,0.f};point.reciprocal_w=1.f;
            for(u32 n=0;n<6;++n)six[n]=point;}
        return;
    }
#endif
    if(kind==1){frame_texture[j]=bullet.animation.sprite->texture;frame_flags[j]=bullet.animation.flags;}
    frame_kinds[j]=static_cast<u8>(kind);
    frame_posed[i]=posed;std::memcpy(frame_quads+i*4,q,sizeof q);
}
// Takes sprite updates below `limit` (stream positions); false when none is free.
inline bool take_animate(u32 limit,unsigned lane=0) noexcept {
    u32 c=load(frame.claim);
    for(;;){if(c>=limit)return false;const u32 take=limit-c<8u?limit-c:8u;
        if(__atomic_compare_exchange_n(&frame.claim,&c,c+take,false,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST)){
            // Direct mode: the quad follows at once (its place is fixed); otherwise the quads wait for the close.
            const bool quads=frame.direct&&frame.quads&&!load(frame.q_stop);
            for(u32 i=c;i<c+take;++i){if(frame_animate[i])frame_list[i]->animation.update_animate_only(*frame.animations);if(quads)frame_quad(i,lane);}
            __atomic_fetch_add(&frame.a_done,take,__ATOMIC_SEQ_CST);return true;}}
}
// The quads may start: the stream is closed and ordered, and every sprite update has finished.
inline bool quads_open() noexcept {return load(frame.ordered)&&load(frame.a_done)>=load(frame.total);}
inline bool take_quads(unsigned lane) noexcept {
    const u32 limit=load(frame.total);u32 c=load(frame.q_claim);
    for(;;){if(c>=limit)return false;const u32 take=limit-c<4u?limit-c:4u;
        if(__atomic_compare_exchange_n(&frame.q_claim,&c,c+take,false,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST)){
            if(!frame.direct&&frame.quads&&!load(frame.q_stop))for(u32 j=c;j<c+take;++j)frame_quad(j,lane);
            return true;}}
}
// Other lane work while the stream holds the helper threads (lane_work_run): lane 1 stays with
// the stream until the draw (or an abandon) releases it and runs such work when it is offered.
struct LaneWork {void(*fn)(void*,unsigned)=nullptr;void* context=nullptr;u32 active=0,inside=0;} lane_work;
void stream_work(void*,unsigned lane){   // a helper thread
    // Lane 2 shares its core with the renderer: it takes a bounded share and leaves.
    // It also takes other lane work that is offered (world sprites, items: short, and the calling
    // thread is waiting for it), until the stream is released; with no share at all it leaves at once.
    u32 budget=lane==2?th10_lane2_quota/4u:~0u;
    // (Tried 2026-12-11: lane 2 staying for offered work. Stage 6 of the Lunatic replay went from 145 to
    // 350 skipped draws: the renderer on the same core lost more than the game thread gained.)
    const bool stays=lane==1;
    for(;;){
        if(stays&&load(lane_work.active)){
            __atomic_fetch_add(&lane_work.inside,1u,__ATOMIC_SEQ_CST);
            if(load(lane_work.active))lane_work.fn(lane_work.context,lane);
            __atomic_fetch_sub(&lane_work.inside,1u,__ATOMIC_SEQ_CST);
        }
        const u32 closed=load(frame.closed),produced=load(frame.produced);   // closed first: then produced is final
        if(!budget){if(!stays||load(frame.release))return;th10_pair_idle(lane);continue;}
        if(take_animate(produced,lane)){--budget;continue;}
        if(closed&&quads_open()){
            if(take_quads(lane)){--budget;continue;}
            if(load(frame.release))return;
            if(lane!=1){budget=0;continue;}   // lane 2 has no more of the stream: other lane work only
        }
        th10_pair_idle(lane);
    }
}
void rate_guard() noexcept;
bool stream_open(EnemyBulletManager& manager,BulletFrameEnvironment& env) noexcept {
#if defined(TH10_UPDATE_PAIR) && TH10_UPDATE_PAIR
    // Last tick's count decides (this tick's is not known yet). Any rate (2026-12-12; it used to be 1 only,
    // and the slow motion after the last boss, with 1,400 bullets, was left to the calling thread): the
    // sprite updates read the shared rate, which only a VM with its own rate (0x20000000) changes, for the
    // time of its update on the calling thread; that update first lets the sprite updates in flight
    // finish (th10_rate_guard below), and no other is handed out until it has returned.
    u32 rate_bits;std::memcpy(&rate_bits,env.animations->rate,4);
#if !defined(__vita__)&&!defined(__PSP__)
    {static const char* peek=std::getenv("TH10_BULLET_PEEK");static const unsigned from=peek?unsigned(std::strtoul(peek,nullptr,0)):0;
        if(peek&&th10_current_tick()>=from&&th10_current_tick()<from+12){unsigned states[8]{},n=0;for(u32 i=0;i<2000;++i){const unsigned st=unsigned(manager.pool[i].state);if(st){++n;++states[st<8?st:7];}}
            std::fprintf(stderr,"bulletpeek tick=%u active_count=%d rate=%g live=%u states:1=%u 2=%u 3=%u 4=%u 5=%u 6=%u 7+=%u\n",th10_current_tick(),int(manager.active_count),double(*env.animations->rate),n,states[1],states[2],states[3],states[4],states[5],states[6],states[7]);}}
    {static const bool why=std::getenv("TH10_STREAM_WHY")!=nullptr;
        if(why&&(manager.active_count<TH10_DRAW_PAIR_MIN||rate_bits!=0x3f800000u)){unsigned states[8]{},n=0;for(u32 i=0;i<2000;++i){const unsigned st=unsigned(manager.pool[i].state);if(st){++n;++states[st<8?st:7];}}
            if(n>=200)std::fprintf(stderr,"streamwhy tick=%u active_count=%d rate=%g live=%u states:1=%u 2=%u 3=%u 4=%u 5=%u 6=%u 7+=%u\n",th10_current_tick(),int(manager.active_count),double(*env.animations->rate),n,states[1],states[2],states[3],states[4],states[5],states[6],states[7]);}}
#endif
    (void)rate_bits;if(manager.active_count<TH10_DRAW_PAIR_MIN)return false;
    frame.ready=false;frame.count=0;frame.animations=env.animations;
    frame.quads=frame.expected_valid&&th10_draw_hint;   // th10_draw_hint: the host's guess whether this tick will be drawn
    if(frame.quads){frame.inputs=frame.expected;std::memcpy(frame.scratch,frame.expected_scratch,sizeof(frame.scratch));}
    store(frame.produced,0);store(frame.closed,0);store(frame.claim,0);store(frame.q_stop,0);store(frame.release,0);frame.helpers=false;
    store(frame.a_done,0);store(frame.q_claim,0);store(frame.ordered,0);store(frame.total,0);
#if defined(TH10_BULLET_DIRECT) && TH10_BULLET_DIRECT
    for(u32 layer=0;layer<6;++layer){direct_last[layer]=direct_count[layer];direct_count[layer]=0;}
#endif
#if defined(TH10_BULLET_DIRECT) && TH10_BULLET_DIRECT
    frame.direct=true;
    // A list that had bullets last tick gets room for a whole list (2000 quads) in the renderer's frame
    // memory; the others, and all of them when there is no room, keep direct_six.
    for(u32 layer=0;layer<6;++layer){direct_base[layer]=direct_six[layer];
        if(frame.quads&&direct_last[layer])if(auto* staged=env.pair_stage(2000u))direct_base[layer]=staged;}
#else
    frame.direct=false;
#endif
    th10_rate_guard_fn=rate_guard;
    frame.open=frame.streaming=true;FRAME_STAT(0);return true;   // stream_start() brings the second thread in
#else
    (void)manager;(void)env;return false;
#endif
}
// See stream_open: AnmVm::update calls this (through th10_rate_guard) before a VM with its own rate changes the shared rate.
void rate_guard() noexcept {
#if !defined(__vita__)&&!defined(__PSP__)
    {static const bool why=std::getenv("TH10_STREAM_WHY")!=nullptr;if(why){struct Count{unsigned all=0,streaming=0;~Count(){std::fprintf(stderr,"rate guard calls=%u while streaming=%u\n",all,streaming);}};static Count count;++count.all;if(frame.streaming)++count.streaming;}}
#endif
    if(!frame.streaming)return;
    const u32 published=load(frame.produced);
    for(;;){if(take_animate(published))continue;if(load(frame.a_done)<published){relax();continue;}break;}
}
void stream_start() noexcept {th10_pair_start_n(stream_work,nullptr,2);frame.helpers=true;}
void stream_push(EnemyBulletManager& manager,EnemyBullet& bullet,bool animate) noexcept {
    const u32 n=frame.count;if(n>=2000)return;
    frame_list[n]=&bullet;frame_animate[n]=animate;frame_slot[&bullet-manager.pool]=static_cast<u16>(n);frame.count=n+1;
#if defined(TH10_BULLET_DIRECT) && TH10_BULLET_DIRECT
    {const u32 layer=static_cast<u32>(bullet.draw_layer)<6u?static_cast<u32>(bullet.draw_layer):0u;frame_layer[n]=static_cast<u8>(layer);frame_place[n]=static_cast<u16>(direct_count[layer]++);}
#endif
    if((n&7u)==7u)store(frame.produced,n+1);   // the helpers hear of them eight at a time (and of the rest at the close): a store with its barrier per bullet showed in the loop
}
void stream_close(EnemyBulletManager& manager) noexcept {
    const u32 count=frame.count;frame.streaming=false;store(frame.produced,count);store(frame.closed,1);
    // The six draw lists as positions in the stream.
    u32 at=0;for(u32 layer=0;layer<6;++layer){frame.layer_begin[layer]=at;for(auto* bullet=manager.draw_heads[layer];bullet&&at<2000;bullet=bullet->draw_next)frame.order[at++]=frame_slot[bullet-manager.pool];}
    frame.layer_begin[6]=at;
    if(at!=count)store(frame.q_stop,1);   // not the lists that were pushed (never seen): draw as before
#if defined(TH10_BULLET_DIRECT) && TH10_BULLET_DIRECT
    for(u32 layer=0;layer<6;++layer)if(frame.layer_begin[layer+1]-frame.layer_begin[layer]!=direct_count[layer])store(frame.q_stop,1);
#endif
    store(frame.total,count);store(frame.ordered,1);
}
// This thread takes what is left; then the second thread has returned and every sprite update is done.
void frame_finish() noexcept {
    for(;;){
        if(take_animate(frame.count))continue;
        if(load(frame.a_done)<frame.count){relax();continue;}   // a helper is inside its last sprite updates
        if(take_quads(0))continue;
        break;
    }
    store(frame.release,1);th10_pair_wait();frame.open=frame.helpers=false;
}
// The scratch quad as the serial draw leaves it after these quads: the last one written (a quad
// outside the viewport keeps the colour before it). A mode-2 draw writes the scratch itself.
// keyed: the stream's quads (pose already stored, texture and flags in frame_texture/frame_flags).
void emit_range(BulletFrameEnvironment& env,AnmVertex* scratch,EnemyBullet** list,const Posed* posed,const AnmVertex* quads,const u8* kinds,const u16* order,u32 count,bool keyed=false){
    i32 last=-1,colour=-1;
    for(u32 at=0;at<count;++at){const u32 i=order[at];if(!keyed)pose_apply(*list[i],posed[i]);const u32 kind=kinds[i];if(!kind)continue;
        if(kind==2){if(last>=0){std::memcpy(scratch,quads+last*4,4*sizeof(AnmVertex));if(kinds[last]==3&&colour>=0)for(u32 v=0;v<4;++v)scratch[v].color=quads[colour*4].color;last=-1;}
            env.pair_emit(list[i]->animation,quads+i*4,kind);colour=-1;continue;}
        if(kind==1){if(!keyed||!env.pair_emit_keyed(frame_texture[i],frame_flags[i],quads+i*4))env.pair_emit(list[i]->animation,quads+i*4,kind);colour=static_cast<i32>(i);}
        last=static_cast<i32>(i);}
    if(last>=0){const u32 saved=scratch[0].color;std::memcpy(scratch,quads+last*4,4*sizeof(AnmVertex));
        if(kinds[last]==3)for(u32 v=0;v<4;++v)scratch[v].color=colour>=0?quads[colour*4].color:saved;}
}
#if defined(TH10_BULLET_DIRECT) && TH10_BULLET_DIRECT
// emit_range for the direct layout: draw positions [begin,end) of one list. Runs of drawn quads
// with one texture and state go to the renderer as they lie in frame_six (a quad that is not
// drawn inside a run has no area); a mode-2 sprite ends the run and draws itself. The scratch quad
// is left as emit_range leaves it; the one quad that needs recomputing for that (a last quad
// outside the viewport) is prepared again here from the same inputs.
bool emit_direct(BulletFrameEnvironment& env,AnmVertex* scratch,u32 layer){
    const DirectInfo* info=direct_info[layer];const AnmVertex* sixes=direct_base[layer];
    const u32 count=direct_count[layer],begin=frame.layer_begin[layer];
    const auto quad_at=[&](u32 at,AnmVertex* q){
        if(info[at].kind==1){const auto* six=sixes+at*6;q[0]=six[0];q[1]=six[1];q[2]=six[2];q[3]=six[5];return;}
        auto& bullet=*frame_list[frame.order[begin+at]];std::memcpy(q,frame.scratch,4*sizeof(AnmVertex));prepare_posed(frame.inputs,bullet,pose_of(bullet),q,0);
    };
    // DIAGNOSTIC (vita-merge-blend.txt; wrong picture): a run goes on over a change of blend mode, to see what one-state bullets would buy.
    const u32 state_mask=th10_merge_blend?0x80000000u:0x80000030u;
    const auto same_state=[&](u32 a,u32 b){return info[a].texture==info[b].texture&&((info[a].flags^info[b].flags)&state_mask)==0;};
    i32 last=-1,colour=-1;u32 run=0,run_end=0;bool running=false;
    const auto flush_run=[&]{if(running){if(!env.pair_draw_run(info[run].texture,info[run].flags,sixes+run*6,run_end-run))return false;running=false;
#ifdef TH10_CHAIN_TIMING
        ++th10_draw_phase[2];
#endif
        }return true;};
    for(u32 at=0;at<count;++at){const u32 kind=info[at].kind;if(!kind)continue;
        if(kind==2){
            if(!flush_run())return false;
            if(last>=0){AnmVertex q[4];quad_at(static_cast<u32>(last),q);std::memcpy(scratch,q,sizeof q);if(info[last].kind==3&&colour>=0)for(u32 v=0;v<4;++v)scratch[v].color=sixes[colour*6].color;last=-1;}
            env.pair_emit(frame_list[frame.order[begin+at]]->animation,nullptr,2);colour=-1;continue;}
        if(kind==1){
#if !defined(__vita__)&&!defined(__PSP__)
            {static const bool debug=std::getenv("TH10_RUN_WHY")!=nullptr;if(debug&&running&&!same_state(run,at)){static unsigned why[3],n;
                if(info[run].texture!=info[at].texture)++why[0];else if((info[run].flags^info[at].flags)&0x30u)++why[1];else ++why[2];
                if(++n%20000==0){std::fprintf(stderr,"run breaks per 20000: texture=%u blend=%u filter=%u\n",why[0],why[1],why[2]);why[0]=why[1]=why[2]=0;}}}
#endif
            if(running&&!same_state(run,at)){if(!flush_run())return false;}
            if(!running){running=true;run=at;}
            run_end=at+1;colour=static_cast<i32>(at);}
        last=static_cast<i32>(at);}
    if(!flush_run())return false;
    if(last>=0){const u32 saved=scratch[0].color;AnmVertex q[4];quad_at(static_cast<u32>(last),q);std::memcpy(scratch,q,sizeof q);
        if(info[last].kind==3)for(u32 v=0;v<4;++v)scratch[v].color=colour>=0?sixes[colour*6].color:saved;}
    return true;
}
#endif
bool same_inputs(const QuadInputs& a,const AnmVertex* a_scratch,const QuadInputs& b,const AnmVertex* b_scratch) noexcept {
    if(std::memcmp(&a,&b,sizeof(QuadInputs)))return false;
    for(u32 v=0;v<4;++v)if(std::memcmp(&a_scratch[v].reciprocal_w,&b_scratch[v].reciprocal_w,sizeof(float)))return false;
    return true;
}
u16 identity_order[2000];bool identity_ready=false;
struct PairJob {EnemyBullet** list;u32 count;const QuadInputs* inputs;AnmVertex* quads;u8* kinds;const AnmVertex* scratch;Posed* posed;};
EnemyBullet* pair_list[2000];AnmVertex pair_quads[2000*4];u8 pair_kinds[2000];Posed pair_posed[2000];
void pair_lane(void* context,unsigned lane){
    auto& job=*static_cast<PairJob*>(context);const u32 half=job.count/2,begin=lane?half:0,end=lane?job.count:half;
    for(u32 i=begin;i<end;++i){job.posed[i]=pose_of(*job.list[i]);std::memcpy(job.quads+i*4,job.scratch,4*sizeof(AnmVertex));
        job.kinds[i]=static_cast<u8>(prepare_posed(*job.inputs,*job.list[i],job.posed[i],job.quads+i*4,lane));}
}
}
// fn(context,lane) on this thread (lane 0) and on lane 1; fn takes its work in pieces (atomic
// claims) and returns when none is left. Returns when every call has returned.
void lane_work_run(void(*fn)(void*,unsigned),void* context){
    if(frame.open&&frame.helpers){   // the stream has the helper threads: lane 1 picks this up between its own pieces
        lane_work.fn=fn;lane_work.context=context;store(lane_work.active,1);
        fn(context,0);
        store(lane_work.active,0);while(load(lane_work.inside))relax();
        return;
    }
    if(frame.open){fn(context,0);return;}   // a stream without helper threads
    th10_pair_run(fn,context);
}
// Work the helper threads start now and the caller joins later (the dialogue text queue): only when
// no stream holds them. Until lane_async_wait nothing else may start them: th10_pair_start_n first
// calls th10_text_flush() (Fonts.cpp), which finishes what is pending.
bool lane_async_ready(){return !frame.open;}
void lane_async_start(void(*fn)(void*,unsigned),void* context){th10_pair_start_n(fn,context,2);}
void lane_async_wait(){th10_pair_wait();}
// As lane_work_run, with both helper threads when the stream does not hold them.
void lane_work_run3(void(*fn)(void*,unsigned),void* context){
    if(frame.open){lane_work_run(fn,context);return;}
    th10_pair_start_n(fn,context,2);fn(context,0);th10_pair_wait();
}
void bullet_rate_write(const float* rate,float value) noexcept {if(frame.open&&std::memcmp(rate,&value,4))bullet_draw_frame_abandon();}
const char* bullet_guard_tag="";
void bullet_draw_frame_abandon() noexcept {
    frame.ready=false;if(!frame.open)return;
#if !defined(__vita__)&&!defined(__PSP__)
    {static const bool debug=std::getenv("TH10_GUARD_DEBUG")!=nullptr;if(debug)std::fprintf(stderr,"guard %s streaming=%d\n",bullet_guard_tag,int(frame.streaming));}
#endif
    FRAME_STAT(3);store(frame.q_stop,1);if(frame.streaming)return;   // inside the manager's update: its close ends the stream
    frame_finish();   // the quads are dropped; they wrote nothing to the bullets
}
#endif
#ifdef TH10_CHAIN_TIMING
extern "C" { unsigned th10_draw_phase[4]; unsigned long long th10_chain_clock(); }   // this tick: finish us, emit us, quads, bullets
#define DRAW_PHASE(slot,code) {const unsigned long long t0_=th10_chain_clock();code;th10_draw_phase[slot]+=unsigned(th10_chain_clock()-t0_);}
#else
#define DRAW_PHASE(slot,code) {code;}
#endif
i32 EnemyBulletManager::draw_layer(i32 layer,BulletFrameEnvironment& env){
#if defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR
    {QuadInputs now;AnmVertex* scratch=nullptr;bool asked=false;
        if(frame.open){   // the first list of this draw: are the quads the ones this draw would compute?
            DRAW_PHASE(0,frame_finish());
            const bool computed=frame.quads&&!load(frame.q_stop);scratch=env.pair_begin(now);asked=true;
            if(scratch){const bool same=computed&&same_inputs(now,scratch,frame.inputs,frame.scratch);frame.expected=now;std::memcpy(frame.expected_scratch,scratch,sizeof(frame.expected_scratch));frame.expected_valid=true;frame.ready=same;if(same)FRAME_STAT(1);else FRAME_STAT(2);
#if !defined(__vita__)&&!defined(__PSP__)
                {static const bool why=std::getenv("TH10_INPUTS_WHY")!=nullptr;if(why){
                    const auto& a=now;const auto& b=frame.inputs;
                    std::fprintf(stderr,"inputs tick=%u same=%d computed=%d count=%u viewport=%d view=%d scratch=%d\n",th10_current_tick(),int(same),int(computed),frame.count,int(!std::memcmp(&a.viewport,&b.viewport,sizeof a.viewport)),int(!std::memcmp(&a,&b,sizeof a)),int(!std::memcmp(scratch,frame.scratch,sizeof frame.scratch)));}}
#endif
            }
        }
        if(frame.ready){
            if(!asked)scratch=env.pair_begin(now);
            const u32 begin=frame.layer_begin[layer],end=frame.layer_begin[layer+1];
#if defined(TH10_BULLET_DIRECT) && TH10_BULLET_DIRECT
            if(frame.direct){DRAW_PHASE(1,emit_direct(env,scratch,static_cast<u32>(layer)));}else
#endif
            DRAW_PHASE(1,emit_range(env,scratch,frame_list,frame_posed,frame_quads,frame_kinds,frame.order+begin,end-begin,true));
#ifdef TH10_CHAIN_TIMING
            th10_draw_phase[3]+=end-begin;
#endif
            if(layer==5)frame.ready=false;
            return 1;
        }
        u32 count=0;for(auto* bullet=draw_heads[layer];bullet&&count<2000;bullet=bullet->draw_next)pair_list[count++]=bullet;
        if(!asked)scratch=env.pair_begin(now);
        if(scratch&&layer==0){frame.expected=now;std::memcpy(frame.expected_scratch,scratch,sizeof(frame.expected_scratch));frame.expected_valid=true;}
        if(scratch&&count>=TH10_DRAW_PAIR_MIN){
            PairJob job{pair_list,count,&now,pair_quads,pair_kinds,scratch,pair_posed};th10_pair_run(pair_lane,&job);
            if(!identity_ready){for(u32 i=0;i<2000;++i)identity_order[i]=static_cast<u16>(i);identity_ready=true;}
            emit_range(env,scratch,pair_list,pair_posed,pair_quads,pair_kinds,identity_order,count);
            return 1;
        }
    }
#endif
    for(auto* bullet=draw_heads[layer];bullet;bullet=bullet->draw_next){
        auto& vm=bullet->animation;const auto& point=bullet->motion.position;
        vm.script_position={Scalar::add(point.x,224.f),Scalar::add(point.y,16.f),point.z};
        if(vm.flags&0x8000000){vm.rotation.z=TH10_ADD_ANGLE_FLOAT(bullet->motion.angle,1.57079637050628662109375f);vm.flags|=4;}
        env.submit(vm);
    }
    return 1;
}
i32 EnemyBulletManager::draw(BulletFrameEnvironment& env){for(i32 layer=0;layer<6;layer++)draw_layer(layer,env);return 1;}
i32 EnemyBulletManager::tick(BulletFrameEnvironment& env){return env.controller_flags&&(*env.controller_flags&5)?1:update(env);}
i32 EnemyBulletManager::render(BulletFrameEnvironment& env){return env.controller_flags&&(*env.controller_flags&4)?1:draw(env);}
}
