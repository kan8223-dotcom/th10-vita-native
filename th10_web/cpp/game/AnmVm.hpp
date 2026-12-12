#pragma once
#include "Interpolation.hpp"
namespace th10 {
struct AnmEnvironment;
struct AnmFile;
struct AnmSprite;
struct AnmInstruction {
    std::int16_t opcode;
    u16 length;
    std::int16_t time;
    u16 references;
    template<class T> T argument(u32 index) const noexcept {T value;std::memcpy(&value,reinterpret_cast<const u8*>(this)+8+4*index,sizeof(T));return value;}
    bool is_reference(u32 index) const noexcept {return references&(1u<<(index&31));}
    AnmInstruction* next() noexcept {return reinterpret_cast<AnmInstruction*>(reinterpret_cast<u8*>(this)+length);}
};
static_assert(sizeof(AnmInstruction)==8);
struct AnmVm {
    u32 id;                                // 000
    ListNode<AnmVm> registry_node;          // 004
    ListNode<AnmVm> child_node;             // 010
    AnmVm* draw_next;
    u32 owner_tag;                          // 020, retained by initialize
    Vec3 rotation;                         // 024
    Vec3 angular_velocity;                 // 030
    Vec2 scale;                            // 03c
    Vec2 scale_velocity;                   // 044
    Vec2 sprite_size;                      // 04c
    Vec2 uv_offset;                        // 054
    Timer script_timer;                    // 05c
    u32 script_timer_flags;                // 06c
    Vec3Interpolator position_interpolation; // 070
    RgbInterpolator color_interpolation;  // 0bc
    AlphaInterpolator alpha_interpolation;// 108
    Vec3Interpolator rotation_interpolation; // 134
    Vec2Interpolator scale_interpolation; // 180
    RgbInterpolator color2_interpolation; // 1bc
    AlphaInterpolator alpha2_interpolation; // 208
    Vec2 uv_velocity;                      // 234
    Matrix4 sprite_matrix;                 // 23c
    Matrix4 transform_matrix;              // 27c
    Matrix4 uv_matrix;                     // 2bc
    u32 color;                             // 2fc, white after initialize
    u32 secondary_color;                   // 300
    std::int16_t pending_interrupt;        // 304
    u16 reserved_306;
    AnmFile* animation_file;                // 308
    i32 integer_variables[4];              // 30c
    float float_variables[4];              // 31c
    i32 extra_integer_variables[2];        // 32c
    Vec3 script_position;                  // 334
    Vec3 position;                         // 340, retained by initialize
    Vec3 child_position;                   // 34c
    void* geometry;                        // 358
    u32 flags;                             // 35c
    u32 reserved_360[2];
    Timer saved_timer;                     // 368
    u32 saved_timer_flags;                 // 378
    AnmInstruction* saved_instruction;     // 37c
    i32 sprite_frame;                      // 380
    std::int16_t sprite_index;              // 384
    u16 file_index;
    // Unused by the game (nothing reads or writes it). The world lanes keep a mark here (2026-12, Vita):
    // idle_mark when the last animate() found nothing to do but the script timer (no velocity, no UV
    // scroll, no interpolation). Whatever starts one of those clears it: an executed instruction,
    // start_script, and the two places outside the interpreter that write an interpolation.
    u16 reserved_388;
    static constexpr u16 idle_mark=0xa5a5;
    std::int16_t script_index;
    AnmInstruction* script_begin;          // 38c
    AnmInstruction* instruction;           // 390
    AnmSprite* sprite;                      // 394
    u32 update_callback,draw_callback;
    u8 text_settings[0x3ac-0x3a0];

    void clear() noexcept;
    void initialize() noexcept;
    void stop_interpolators() noexcept;
    i32 integer_variable(i32 value) const noexcept;
    Extended float_variable(float value,AnmEnvironment& environment) const noexcept;
    i32* integer_reference(u32 index,u16 references,i32* argument) noexcept;
    float* float_reference(u32 index,u16 references,float* argument) noexcept;
    i32 update(AnmEnvironment& environment);
#if defined(TH10_UPDATE_PAIR) && TH10_UPDATE_PAIR
    // Vita lane: true when update() would run no instruction this tick and so only animate the
    // sprite (no rate override, no interrupt, no ring geometry): that part reads the rate and the
    // camera delta and writes this VM only, so it may run later in the tick and on another thread.
    bool update_is_animate_only() const noexcept;
    void update_animate_only(AnmEnvironment& environment);
#endif
    void update_ring_geometry() noexcept;
#if defined(TH10_UPDATE_PAIR) && TH10_UPDATE_PAIR
    // What a lane may do with this VM of the manager's world list (AnmFrame.cpp): 0 nothing (the calling
    // thread updates it in list order), 1 update_animate_only, 2 the whole update(): every instruction due
    // this tick only reads the script's literals and writes this VM. camera_fixed: nothing moves the
    // camera delta while the lanes run, so a VM that follows the camera (0x2000) may be taken too.
    u32 world_lane_kind(bool camera_fixed) const noexcept;
    bool update_is_animate_only_world() const noexcept;
    void update_animate_only_world(AnmEnvironment& env);   // update_animate_only for the world lanes, with the idle mark   // as update_is_animate_only, ring sprites included (AnmFrame.cpp lanes)
#endif
};
static_assert(sizeof(AnmVm) == 0x3ac);
static_assert(offsetof(AnmVm, position) == 0x340);
static_assert(offsetof(AnmVm, sprite_index) == 0x384);
static_assert(offsetof(AnmVm, position_interpolation) == 0x70);
static_assert(offsetof(AnmVm, scale_interpolation) == 0x180);
static_assert(offsetof(AnmVm, color) == 0x2fc);
}
