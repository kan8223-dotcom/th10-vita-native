#pragma once
#include "../th10_web/cpp/platform/Application.hpp"
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <string>

// Diagnostic only. No floats are evaluated, quantized, or printed as decimals.
// Each named u32 is hashed as four little-endian bytes, independent of host ABI.
namespace th10::diagnostic {
struct RawTrace {
    FILE* file=nullptr;
    std::string fields;
    uint64_t hash=14695981039346656037ull;
    explicit RawTrace(const char* path) {if(path&&*path){file=std::fopen(path,"wb");if(!file){std::perror(path);std::abort();}}}
    ~RawTrace(){if(file)std::fclose(file);}
    void word(const char* name,uint32_t value){
        for(unsigned n=0;n<4;++n){hash^=(value>>(n*8))&255;hash*=1099511628211ull;}
        char b[128];::snprintf(b,sizeof b,"%s\"%s\":\"%08x\"",fields.empty()?"":",",name,unsigned(value));fields+=b;
    }
    void real(const char* name,const float& value){uint32_t bits;std::memcpy(&bits,&value,4);word(name,bits);}
    void tick(unsigned tick,const browser::Application& app,const Rng& random,const Rng& visual){
        if(!file)return;
        fields.clear();hash=14695981039346656037ull;
        const auto& game=app.state.game;
        word("startup_tick",tick);word("stage_frame",game.stage_frames);word("stage",game.stage);word("screen",app.value.screen);
        word("demo_index",app.state.demo_index);word("input.raw",app.input.player_profiles[0].input.raw);
        word("rng.seed",random.seed);word("rng.reserved",random.reserved);word("rng.calls",random.calls);
        word("visual_rng.seed",visual.seed);word("visual_rng.reserved",visual.reserved);word("visual_rng.calls",visual.calls);
        const auto* world=app.world;const auto* player=world?world->actors.player:nullptr;
        word("player.present",player!=nullptr);const Vec3 position=player?player->position:Vec3{};
        real("player.x",position.x);real("player.y",position.y);real("player.z",position.z);
        const auto* bullets=world?world->actors.bullets:nullptr;
        unsigned count=0;const EnemyBullet* first[32]{};unsigned slots[32]{};
        // pool[2000] is the permanent state=5 end sentinel, not a projectile.
        if(bullets)for(unsigned i=0;i<2000;++i)if(bullets->pool[i].state){if(count<32){first[count]=&bullets->pool[i];slots[count]=i;}++count;}
        word("bullets.count",count);
        word("bullets.sentinel_state",bullets?bullets->pool[2000].state:0);
        for(unsigned n=0;n<32;++n){const auto* b=first[n];char name[64];
            auto item=[&](const char* key,uint32_t value){::snprintf(name,sizeof name,"bullet.%02u.%s",n,key);word(name,value);};
            auto point=[&](const char* key,const float& value){uint32_t bits;std::memcpy(&bits,&value,4);item(key,bits);};
            item("present",b!=nullptr);item("slot",b?slots[n]:0);item("state",b?b->state:0);
            item("type",b?uint32_t(int32_t(b->sprite_type)):0);item("color",b?uint32_t(int32_t(b->color)):0);
            const Vec3 p=b?b->motion.position:Vec3{};point("x",p.x);point("y",p.y);point("z",p.z);
        }
        word("enemies.count",world&&world->actors.enemies?world->actors.enemies->count:0);
        word("score",game.score);word("score_units",game.score_units);
        if(std::fprintf(file,"{\"tick\":%u,\"hash\":\"%016llx\",\"fields\":{%s}}\n",tick,(unsigned long long)hash,fields.c_str())<0)std::abort();
        if(tick%60==0&&std::fflush(file))std::abort();
    }
};
}
