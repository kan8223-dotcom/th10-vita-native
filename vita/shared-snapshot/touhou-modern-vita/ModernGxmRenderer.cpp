// Private modern adapter fork of the verified GxmRenderer.cpp (SHA256 2e5e0eb0...).
// Keep the shared TH06/TH07 core unchanged. Same GXP bytes and three proven
// fragment programs; the added variant only changes the vertex stream layout.
#include "ModernGxmRenderer.hpp"
#include "FrameBreakdown.hpp"
#include "VitaDrawPlan.hpp"
#if defined(TOUHOU_GPU_MASK_PLAN_PROBE) && TOUHOU_GPU_MASK_PLAN_PROBE
#include "hostref/PlanTrace.hpp"
#endif
#if defined(TH07_VITA)
#include "PositionUV.hpp"
#endif
#include "Platform.hpp"
#if defined(TH07_VITA) && !defined(TH07_HOSTREF)
#define touhou_vita_log th07_vita_log
#endif
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <map>
#include <set>
#include <string>
#include <vector>
#include <cstdarg>
// Stock library bytecode already linked by libvita2d. Never compile/patch it.
extern "C" const SceGxmProgram color_v_gxp_start;
#ifdef TOUHOU_VITA_TRACE_CLEANUP
extern "C" void touhou_vita_trace_fini(int active);
#endif

namespace {
// Title-specific profiling switches. Do not use these for GPU fences/timeouts.
inline uint64_t fineDrawClock() {
#if defined(TH07_VITA) && defined(TH07_COARSE_GXM_TIMING) && TH07_COARSE_GXM_TIMING
    return 0;
#elif defined(TH08_VITA) && defined(TH08_COARSE_GXM_TIMING) && TH08_COARSE_GXM_TIMING
    return 0;
#else
    return sceKernelGetProcessTimeWide();
#endif
}
void lifetimeNote(const char* format,...){
    if(FILE* out=std::fopen("ux0:data/gxm-cleanup.log","ab")){
        va_list args;va_start(args,format);std::vfprintf(out,format,args);va_end(args);
        std::fputc('\n',out);std::fflush(out);std::fclose(out);
    }
}
}

namespace touhou::modernvita {
struct DepthBuffer {
    SceGxmDepthStencilSurface surface{};
    SceUID uid=0;
    void *memory=nullptr;
    uint32_t width=0,height=0;
};
struct Device::Impl {
    bool initialized = false, scene = false;
    std::string failure;
    SceGxmContext *ctx = nullptr;
    SceGxmShaderPatcher *patcher = nullptr;
    std::vector<uint32_t> vertexBytes, fragmentBytes;
    SceGxmShaderPatcherId vertexId = nullptr, fragmentId = nullptr;
    SceGxmVertexProgram *vertexProgram = nullptr;
    SceGxmVertexProgram *positionProgram = nullptr;
    SceGxmVertexProgram *colourProgram=nullptr,*uvProgram=nullptr,*colourUvProgram=nullptr;
    SceGxmVertexProgram *provenVertexProgram=nullptr;
    SceGxmShaderPatcherId barycentricId=nullptr;
    SceGxmVertexProgram* barycentricProgram=nullptr;
    const SceGxmProgramParameter* barycentricMatrix=nullptr;
    std::vector<uint32_t> rawBytes;SceGxmShaderPatcherId rawId=nullptr;SceGxmVertexProgram* rawProgram=nullptr;   // th10_sprite_v.gxp, when the package has it
    const SceGxmProgramParameter* rawView=nullptr;const float* rawViewValues=nullptr;
    bool prepareBarycentric(){
        if(barycentricProgram)return true;
        const auto* position=sceGxmProgramFindParameterByName(&color_v_gxp_start,"aPosition");
        const auto* colour=sceGxmProgramFindParameterByName(&color_v_gxp_start,"aColor");
        barycentricMatrix=sceGxmProgramFindParameterByName(&color_v_gxp_start,"wvp");
        if(!position||!colour||!barycentricMatrix)return fail("stock matrix shader parameters missing");
        if(!check(sceGxmShaderPatcherRegisterProgram(patcher,&color_v_gxp_start,&barycentricId),"register stock matrix vertex"))return false;
        const SceGxmVertexAttribute attributes[]={
            {0,0,SCE_GXM_ATTRIBUTE_FORMAT_F32,3,uint16_t(sceGxmProgramParameterGetResourceIndex(position))},
            {0,12,SCE_GXM_ATTRIBUTE_FORMAT_U8N,4,uint16_t(sceGxmProgramParameterGetResourceIndex(colour))}};
        const SceGxmVertexStream stream{sizeof(BarycentricVertex),SCE_GXM_INDEX_SOURCE_INDEX_16BIT};
        return check(sceGxmShaderPatcherCreateVertexProgram(patcher,barycentricId,attributes,2,&stream,1,&barycentricProgram),"stock matrix vertex layout");
    }
    std::vector<uint32_t> packedVertices;
    std::vector<BarycentricVertex> depthAssistedVertices;
    const SceGxmProgramParameter *params[4]{};
    // The proven programs (DrawState::Program Uniform, Diffuse, TextureTint), when the package has them.
    struct Proven { const char *file, *uniform; std::vector<uint32_t> bytes; SceGxmShaderPatcherId id = nullptr; const SceGxmProgramParameter *tint = nullptr; bool samples=true; uint32_t uniformBytes=0; };
    Proven proven[4] = {{"proven_uniform_f.gxp", "uClearColor"}, {"proven_diffuse_f.gxp", nullptr}, {"proven_tint_f.gxp", "tint"},
                        {"texmad_f.gxp", nullptr}};
    struct Fragment {
        std::vector<uint32_t> bytes;
        SceGxmShaderPatcherId id=nullptr;
        const SceGxmProgramParameter* factor=nullptr;
    } fragmentPrograms[touhou::fragment::kinds];
    std::map<uint64_t, SceGxmFragmentProgram *> fragments;   // (program << 32) | blend
    vita2d_texture *target = nullptr, *white = nullptr;
    DepthBuffer *depth = nullptr;
    float viewport[6] = {0, 0, 960, 544, 0, 1};
    bool useColourClip=false,colourClip=false;
    vita2d_texture* clipTarget=nullptr;unsigned clipRect[4]{};
    // One colour-surface description per (target, clip rectangle). sceGxmColorSurfaceSetClip on a
    // description that queued scenes still use waits for the GPU (13-27 ms on a heavy frame, twice
    // a frame when a game alternates playfield and full-screen viewports): each rectangle gets its
    // own copy instead, clipped once before any scene uses it, and scenes begin with that copy.
    std::map<std::array<uintptr_t,5>,SceGxmColorSurface> clipSurfaces;SceGxmColorSurface* sceneSurface=nullptr;
    SceGxmColorSurface* colourSurface(){return useColourClip&&target&&clipTarget==target&&sceneSurface?sceneSurface:&target->gxm_sfc;}
    Device::Statistics statistics;
    // Frame pipelining (2026-10-13): present() no longer waits for the GPU (it did, every
    // frame: CPU and GPU took turns, 40-50 fps on a Vita that runs the PSP's 60 easily). The
    // display scene of frame n ends with a fragment notification writing n into `fence`.
    // Vertex data goes to two rings used by alternate frames, a ring being reused only after
    // the frame that filled it completed; a texture last drawn in frame m can be written or
    // reused once the fence reads m. finish() still waits for everything (readbacks etc.).
    volatile unsigned int *fence = nullptr; uint32_t frameSerial = 1;   // the frame being built
    struct Ring { uint8_t *base = nullptr; SceUID uid = -1; uint32_t size = 0, used = 0, frame = 0; };
    Ring rings[2]; unsigned ring = 0;
    struct TintCache { uint32_t key[5]{};void* buffer=nullptr;uint64_t epoch=0; } tintCache[64];
    uint64_t uniformEpoch=1,uniformHits=0,uniformMisses=0;
    void rewindRing(){rings[ring].used=0;++uniformEpoch;}
    std::map<vita2d_texture *, uint32_t> lastUse;   // frame that last sampled or drew into it
    // Destroyed (non-target) textures kept for a createTexture of the same size: menus and
    // the title made, filled and destroyed a 1024x512 texture every frame.
    struct Cached { vita2d_texture *texture; uint32_t width, height, bytes, frame; };
    std::vector<Cached> textureCache; uint32_t cacheBytes = 0;
    static constexpr uint32_t cacheLimit = 16u << 20;
    // Storage replaced by a whole-texture upload while the GPU could still read it (text, menus):
    // the draws already recorded keep the old SceGxmTexture words, so the new pixels go to fresh
    // memory and the old block is reused for the next such upload once its frame has finished.
    struct Spare { SceUID uid; void *memory; uint32_t bytes, frame; };
    std::vector<Spare> spares; uint32_t spareBytes = 0;
    static constexpr uint32_t spareLimit = 8u << 20;
    void *allocateBlock(uint32_t bytes, bool cdram, SceUID &uid, bool zero) {
        const uint32_t alignment=cdram ? 256*1024 : 4096;
        const uint32_t allocation=(bytes+alignment-1)&~(alignment-1);
        SceUID block=sceKernelAllocMemBlock("touhou-gxm",cdram ? SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW : SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,allocation,nullptr);
        if (block<0) return nullptr;
        void *memory=nullptr;
        if (sceKernelGetMemBlockBase(block,&memory)<0 ||
            sceGxmMapMemory(memory,allocation,static_cast<SceGxmMemoryAttribFlags>(SCE_GXM_MEMORY_ATTRIB_READ|SCE_GXM_MEMORY_ATTRIB_WRITE))<0) {
            sceKernelFreeMemBlock(block); return nullptr;
        }
        uid=block; if (zero) memset(memory,0,allocation); return memory;
    }
    void freeBlock(SceUID uid, void *memory) { sceGxmUnmapMemory(memory); sceKernelFreeMemBlock(uid); }
    bool replaceStorage(vita2d_texture *t, uint32_t frame) {
        const uint32_t width = vita2d_texture_get_width(t), height = vita2d_texture_get_height(t);
        const uint32_t bytes = vita2d_texture_get_stride(t) * height;
        SceUID uid = -1; void *memory = nullptr;
        for (size_t i = 0; i < spares.size(); ++i) {
            if (spares[i].bytes != bytes || !idle(spares[i].frame)) continue;
            uid = spares[i].uid; memory = spares[i].memory; spareBytes -= bytes; spares.erase(spares.begin() + i); break;
        }
        if (!memory) memory = allocateBlock(bytes, true, uid, false);
        if (!memory) memory = allocateBlock(bytes, false, uid, false);
        if (!memory) return false;
        spares.push_back({t->data_UID, vita2d_texture_get_datap(t), bytes, frame}); spareBytes += bytes;
        t->data_UID = uid;
        sceGxmTextureInitLinear(&t->gxm_tex, memory, SCE_GXM_TEXTURE_FORMAT_A8B8G8R8, width, height, 0);
        ++statistics.replacedUploads;
        for (size_t i = 0; spareBytes > spareLimit && i < spares.size();) {
            if (!idle(spares[i].frame)) { ++i; continue; }
            freeBlock(spares[i].uid, spares[i].memory); spareBytes -= spares[i].bytes; spares.erase(spares.begin() + i);
        }
        return true;
    }
    bool submitted = false;
    bool idle(uint32_t frame) const { return !frame || int32_t(*fence - frame) >= 0; }
    void finishAll() {
        end();
        if (submitted) {
            touhou::breakdown::Scope scope(touhou::breakdown::GpuFence);
            const uint64_t start = sceKernelGetProcessTimeWide();
            sceGxmFinish(ctx); ++statistics.gpuWaits; submitted = false;
            noteWait(sceKernelGetProcessTimeWide() - start);
        }
        lastUse.clear(); for (auto &r : rings) r.frame = 0; for (auto &c : textureCache) c.frame = 0;
        for (auto &spare : spares) spare.frame = 0;
    }
    void noteWait(uint64_t us) {
        statistics.waitUs += us;
        if (us > statistics.longestWaitUs) statistics.longestWaitUs = us;
    }
    void waitFrame(uint32_t frame) {   // everything frame `frame` drew is done
        if (!frame || idle(frame)) return;
        if (frame >= frameSerial) { finishAll(); return; }   // the frame being built: end it here
        ++statistics.gpuWaits;
        touhou::breakdown::Scope scope(touhou::breakdown::GpuFence);
        const uint64_t start = sceKernelGetProcessTimeWide();
        for (unsigned spins = 0; !idle(frame); ++spins) {
            if (spins == 5000) { fenceTimeouts++; ++statistics.fenceTimeouts; noteWait(sceKernelGetProcessTimeWide() - start); finishAll(); return; }   // 0.5 s: never hang on a missing notification
            sceKernelDelayThread(100);
        }
        noteWait(sceKernelGetProcessTimeWide() - start);
    }
    unsigned fenceTimeouts = 0;
    void waitTexture(vita2d_texture *t) { auto it = lastUse.find(t); if (it != lastUse.end()) waitFrame(it->second); }
    void *transient(uint32_t bytes,uint32_t alignment=16) {
        Ring &r = rings[ring]; const uint32_t at = (r.used + alignment-1) & ~(alignment-1);
        if (!r.base || at + bytes > r.size) return nullptr;
        r.used = at + bytes; r.frame = frameSerial; return r.base + at;
    }
    void trimCache() {
        while (cacheBytes > cacheLimit && !textureCache.empty()) {
            const Cached oldest = textureCache.front(); textureCache.erase(textureCache.begin());
            waitFrame(oldest.frame); cacheBytes -= oldest.bytes; vita2d_free_texture(oldest.texture);
        }
    }
    bool fail(const char *what, int code = 0) {
        if (failure.empty()) { char message[256]; snprintf(message, sizeof(message), "%s (%08x)", what, unsigned(code)); failure = message; fprintf(stderr, "[vita GXM] %s\n", message); }
        return false;
    }
    bool check(int result, const char *what) { return result >= 0 || fail(what, result); }
    bool load(const std::string &path, std::vector<uint32_t> &data) {
        FILE *fp = fopen(path.c_str(), "rb");
        if (!fp) return fail(path.c_str());
        fseek(fp, 0, SEEK_END); const long bytes = ftell(fp); rewind(fp);
        if (bytes < 64 || bytes > 1024 * 1024) { fclose(fp); return fail("invalid GXP size"); }
        data.resize((bytes + 3) / 4);
        const bool read = fread(data.data(), 1, bytes, fp) == size_t(bytes); fclose(fp);
        return read && check(sceGxmProgramCheck(reinterpret_cast<SceGxmProgram *>(data.data())), "GXP program check");
    }
    void applyViewport() {
        const float *v = viewport;
        sceGxmSetViewport(ctx, v[0] + v[2] * .5f, v[2] * .5f,
                         v[1] + v[3] * .5f, -v[3] * .5f, v[4], v[5] - v[4]);
    }
    // What draw() last set in this scene: the multi-pass fog issues a few hundred draws a frame,
    // and setting all of it again for each one was most of the CPU cost.
    struct BoundState {
        bool programsAndModes = false;
        const SceGxmVertexProgram* vertex=nullptr;
        const SceGxmFragmentProgram *fragment = nullptr;
        const void* uniform=nullptr;
        int cull = -1, depthFunc = -1, depthWrite = -1;
        SceGxmTexture texture{}; bool textureSet = false;
    } bound;
    bool begin() {
        if (!initialized || !failure.empty()) return false;
        if (!scene) {
            // Do not call vita2d_start_drawing: it rewinds the transient stream
            // while previous scenes can still be reading it.
            if (target && depth) {
                if (!check(sceGxmBeginScene(ctx,0,target->gxm_rtgt,nullptr,nullptr,nullptr,
                    colourSurface(),&depth->surface),"begin shared-depth scene")) return false;
            } else if (target) {   // vita2d_start_drawing_advanced(target, 0) with the clipped description
                if (!check(sceGxmBeginScene(ctx,0,target->gxm_rtgt,nullptr,nullptr,nullptr,
                    colourSurface(),&target->gxm_sfd),"begin target scene")) return false;
            } else vita2d_start_drawing_advanced(target, 0);
            scene = true;
            submitted = true;
            if (target) lastUse[target] = frameSerial;
            ++statistics.scenes;
            bound = BoundState();   // set everything again in a new scene
            sceGxmSetRegionClip(ctx, SCE_GXM_REGION_CLIP_NONE, 0, 0, 0, 0);
            sceGxmSetFrontStencilFunc(ctx, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP,
                                     SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, 255, 255);
            sceGxmSetBackStencilFunc(ctx, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP,
                                    SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, 255, 255);
            applyViewport();
        }
        return true;
    }
    void end() {
        if (scene) {
            vita2d_end_drawing(); scene = false;
            // A texture update or target switch can split a game's frame into
            // multiple tile scenes. Preserve its depth rather than silently
            // clearing it at the next BeginScene.
            if (depth) sceGxmDepthStencilSurfaceSetForceLoadMode(&depth->surface, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_ENABLED);
            else if (target) sceGxmDepthStencilSurfaceSetForceLoadMode(&target->gxm_sfd, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_ENABLED);
        }
    }
    SceGxmFragmentProgram *fragment(const DrawState &s,bool barycentric=false,const touhou::fragment::State* special=nullptr,bool raw=false) {
        const unsigned index=special?unsigned(special->kind):0;
        if(special&&(index<1||index>touhou::fragment::kinds||!fragmentPrograms[index-1].id||barycentric)){
            fail("specialised fragment unavailable or incompatible vertex program");return nullptr;
        }
        const unsigned which = special?8+index:unsigned(s.program);
        if (!special&&which && !proven[which - 1].id) { fail("proven fragment program not in this package"); return nullptr; }
        SceGxmBlendInfo blend{};
        blend.colorMask = s.colorMask;
        blend.colorFunc = s.blend ? s.colorBlend : SCE_GXM_BLEND_FUNC_NONE;
        blend.alphaFunc = s.blend ? s.alphaBlend : SCE_GXM_BLEND_FUNC_NONE;
        blend.colorSrc = s.colorSrc; blend.colorDst = s.colorDst;
        blend.alphaSrc = s.alphaSrc; blend.alphaDst = s.alphaDst;
        uint32_t blendKey; memcpy(&blendKey, &blend, 4);
        const uint64_t key = (uint64_t(which) << 32) | blendKey | (barycentric?(uint64_t(1)<<63):0) | (raw?(uint64_t(1)<<62):0);
        auto found = fragments.find(key); if (found != fragments.end()) return found->second;
        SceGxmFragmentProgram *program = nullptr;
        const auto id=special?fragmentPrograms[index-1].id:which?proven[which-1].id:fragmentId;
        if (!check(sceGxmShaderPatcherCreateFragmentProgram(patcher, id,
            SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4, SCE_GXM_MULTISAMPLE_NONE, &blend,
            barycentric?&color_v_gxp_start:reinterpret_cast<const SceGxmProgram *>(raw?rawBytes.data():vertexBytes.data()), &program), "create fragment program")) return nullptr;
        fragments[key] = program; return program;
    }
};
Device::Device() : impl(new Impl) {}
Device::~Device() {
    lifetimeNote("Device dtor begin initialized=%u scene=%u submitted=%u fragments=%u",unsigned(impl->initialized),unsigned(impl->scene),unsigned(impl->submitted),unsigned(impl->fragments.size()));
    if (impl->initialized) {
        lifetimeNote("Device finish begin");
        finish();
        lifetimeNote("Device finish end; white texture free begin");
        for (auto &c : impl->textureCache) vita2d_free_texture(c.texture);
        impl->textureCache.clear();
        for (auto &spare : impl->spares) impl->freeBlock(spare.uid, spare.memory);
        impl->spares.clear();
        for (auto &r : impl->rings) if (r.base) { sceGxmUnmapMemory(r.base); sceKernelFreeMemBlock(r.uid); r.base = nullptr; }
        if (impl->white) vita2d_free_texture(impl->white);
        lifetimeNote("Device white texture free end; fragment release begin");
        for (auto &f : impl->fragments) {
            lifetimeNote("Device fragment release key=%016llx ptr=%p begin",static_cast<unsigned long long>(f.first),static_cast<void*>(f.second));
            const int rc=sceGxmShaderPatcherReleaseFragmentProgram(impl->patcher, f.second);
            lifetimeNote("Device fragment release key=%016llx end rc=%08x",static_cast<unsigned long long>(f.first),unsigned(rc));
        }
        lifetimeNote("Device vertex program release begin");
        if (impl->vertexProgram) sceGxmShaderPatcherReleaseVertexProgram(impl->patcher, impl->vertexProgram);
        if (impl->positionProgram) sceGxmShaderPatcherReleaseVertexProgram(impl->patcher,impl->positionProgram);
        if (impl->barycentricProgram) sceGxmShaderPatcherReleaseVertexProgram(impl->patcher,impl->barycentricProgram);
        for(auto* program:{impl->colourProgram,impl->uvProgram,impl->colourUvProgram,impl->provenVertexProgram})
            if(program)sceGxmShaderPatcherReleaseVertexProgram(impl->patcher,program);
        lifetimeNote("Device vertex program release end; unregister fragment begin");
        if (impl->fragmentId) sceGxmShaderPatcherUnregisterProgram(impl->patcher, impl->fragmentId);
        for (auto &p : impl->proven) if (p.id) sceGxmShaderPatcherUnregisterProgram(impl->patcher, p.id);
        for(auto& p:impl->fragmentPrograms)if(p.id)sceGxmShaderPatcherUnregisterProgram(impl->patcher,p.id);
        lifetimeNote("Device unregister fragment end; unregister vertex begin");
        if (impl->vertexId) sceGxmShaderPatcherUnregisterProgram(impl->patcher, impl->vertexId);
        if (impl->barycentricId) sceGxmShaderPatcherUnregisterProgram(impl->patcher,impl->barycentricId);
        lifetimeNote("Device unregister vertex end; vita2d_fini begin");
#ifdef TOUHOU_VITA_TRACE_CLEANUP
        touhou_vita_trace_fini(1);
#endif
        vita2d_fini();
#ifdef TOUHOU_VITA_TRACE_CLEANUP
        touhou_vita_trace_fini(0);
#endif
        lifetimeNote("Device vita2d_fini end");
    }
    delete impl;
    lifetimeNote("Device dtor end");
}
bool Device::initialize(const char *directory) {
    auto &d = *impl;
    if (d.initialized) return d.failure.empty();
    if (!d.load(std::string(directory) + "/draw_v.gxp", d.vertexBytes) ||
        !d.load(std::string(directory) + "/draw_f.gxp", d.fragmentBytes)) return false;
    if (vita2d_init_advanced(8 * 1024 * 1024) <= 0) return d.fail("vita2d initialize");
    d.initialized = true; d.ctx = vita2d_get_context(); d.patcher = vita2d_get_shader_patcher();
    vita2d_set_vblank_wait(1);
    auto *vp = reinterpret_cast<const SceGxmProgram *>(d.vertexBytes.data());
    auto *fp = reinterpret_cast<const SceGxmProgram *>(d.fragmentBytes.data());
    if (!d.check(sceGxmShaderPatcherRegisterProgram(d.patcher, vp, &d.vertexId), "register vertex") ||
        !d.check(sceGxmShaderPatcherRegisterProgram(d.patcher, fp, &d.fragmentId), "register fragment")) return false;
    const char *names[] = {"position", "diffuse", "uv", "specular", "fog"};
    const uint16_t offsets[] = {offsetof(Vertex,position),offsetof(Vertex,diffuse),offsetof(Vertex,uv),offsetof(Vertex,specular),offsetof(Vertex,fog)};
    const uint8_t components[] = {4,4,2,4,4};
    SceGxmVertexAttribute attributes[5]{};
    for (unsigned i = 0; i < 5; ++i) {
        const auto *p = sceGxmProgramFindParameterByName(vp, names[i]);
        if (!p) return d.fail(names[i]);
        attributes[i] = {0, offsets[i], SCE_GXM_ATTRIBUTE_FORMAT_F32, components[i], uint16_t(sceGxmProgramParameterGetResourceIndex(p))};
    }
    const SceGxmVertexStream stream{sizeof(Vertex), SCE_GXM_INDEX_SOURCE_INDEX_16BIT};
    if (!d.check(sceGxmShaderPatcherCreateVertexProgram(d.patcher, d.vertexId, attributes, 5, &stream, 1, &d.vertexProgram), "create vertex program")) return false;
    // Same registered/compiled draw_v program, not a new shader. Position is
    // fetched from a packed 16-byte record. Unused inputs alias that record,
    // so every input is initialized; Uniform consumes none of the varyings.
    const Layout layouts[]={Layout::Position,Layout::Colour,Layout::UV,Layout::ColourUV};
    SceGxmVertexProgram** programs[]={&d.positionProgram,&d.colourProgram,&d.uvProgram,&d.colourUvProgram};
    for(unsigned k=0;k<4;++k){
        const auto layout=layouts[k];for(auto& attribute:attributes)attribute.offset=0;
        if(layout==Layout::Colour||layout==Layout::ColourUV)attributes[1].offset=16;
        if(layout==Layout::UV||layout==Layout::ColourUV)attributes[2].offset=layout==Layout::UV?16:32;
        const SceGxmVertexStream compactStream{stride(layout),SCE_GXM_INDEX_SOURCE_INDEX_16BIT};
        if(!d.check(sceGxmShaderPatcherCreateVertexProgram(d.patcher,d.vertexId,attributes,5,&compactStream,1,programs[k]),"create compact vertex layout"))return false;
    }
#if defined(TH07_VITA)
    // The existing draw_v bytecode is unchanged. Specular aliases initialized
    // position words because none of the three allowed fragments reads it.
    const uint16_t provenOffsets[]={0,16,32,0,40};
    for(unsigned i=0;i<5;++i)attributes[i].offset=provenOffsets[i];
    const SceGxmVertexStream provenStream{sizeof(ProvenVertex),SCE_GXM_INDEX_SOURCE_INDEX_16BIT};
    if(!d.check(sceGxmShaderPatcherCreateVertexProgram(d.patcher,d.vertexId,attributes,5,&provenStream,1,&d.provenVertexProgram),"create proven 56-byte layout"))return false;
#endif
    const char *uniforms[] = {"factor", "operations", "arguments", "alphaTest"};
    for (unsigned i = 0; i < 4; ++i) {
        d.params[i] = sceGxmProgramFindParameterByName(fp, uniforms[i]);
        if (!d.params[i]) return d.fail(uniforms[i]);
    }
    // Optional: a package that ships shaders/proven_*.gxp can draw with them.
    for (auto &p : d.proven) {
        FILE *probe = fopen((std::string(directory) + "/" + p.file).c_str(), "rb"); if (!probe) continue; fclose(probe);
        if (!d.load(std::string(directory) + "/" + p.file, p.bytes)) return false;
        auto *program = reinterpret_cast<const SceGxmProgram *>(p.bytes.data());
        if (!d.check(sceGxmShaderPatcherRegisterProgram(d.patcher, program, &p.id), p.file)) return false;
        if (p.uniform && !(p.tint = sceGxmProgramFindParameterByName(program, p.uniform))) return d.fail(p.uniform);
        if(p.tint){const auto words=sceGxmProgramGetDefaultUniformBufferSize(program);if(words<=1024)p.uniformBytes=std::max(64u,words*4);}
        p.samples=false;
        for(unsigned i=0;i<sceGxmProgramGetParameterCount(program);++i)
            p.samples|=sceGxmProgramParameterGetCategory(sceGxmProgramGetParameter(program,i))==SCE_GXM_PARAMETER_CATEGORY_SAMPLER;
        touhou_vita_log("[Vita shader inputs] %s samples_texture=%d\n",p.file,int(p.samples));
    }
    d.fence = sceGxmGetNotificationRegion() + 64; *d.fence = 0;
    for (auto &r : d.rings) {
        r.size = 4u << 20; void *base = nullptr;
        #if defined(TOUHOU_CACHED_VERTEX_RING) && TOUHOU_CACHED_VERTEX_RING
        // Cached memory: the conversion writes every vertex here, and uncached writes cost about 4 ns a byte.
        r.uid = sceKernelAllocMemBlock("touhou-vertices", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, r.size, nullptr);
#else
        r.uid = sceKernelAllocMemBlock("touhou-vertices", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, r.size, nullptr);
#endif
        if (r.uid < 0 || sceKernelGetMemBlockBase(r.uid, &base) < 0 || sceGxmMapMemory(base, r.size, SCE_GXM_MEMORY_ATTRIB_READ) < 0) return d.fail("vertex ring", r.uid);
        r.base = static_cast<uint8_t *>(base);
    }
    d.white = createTexture(8, 8); if (!d.white) return false;
    std::array<uint32_t,64> white; white.fill(0xffffffff);
    return upload(d.white, white.data(), 32);
}
const char *Device::error() const { return impl->failure.c_str(); }
bool Device::initializeFragments(const char* directory){
    auto& d=*impl;if(!d.initialized)return d.fail("fragment initialization requires GXM device");
    for(unsigned i=0;i<touhou::fragment::kinds;++i){
        auto& p=d.fragmentPrograms[i];if(p.id)continue;
        const auto kind=touhou::fragment::Kind(i+1);
        if(!d.load(std::string(directory)+"/"+touhou::fragment::filename(kind),p.bytes))return false;
        const auto* code=reinterpret_cast<const SceGxmProgram*>(p.bytes.data());
        if(!d.check(sceGxmShaderPatcherRegisterProgram(d.patcher,code,&p.id),"register specialised fragment"))return false;
        if(kind==touhou::fragment::Kind::TextureFactorFogA4||kind==touhou::fragment::Kind::DiffuseA4||kind==touhou::fragment::Kind::TextureFactorFogBlend){
            p.factor=sceGxmProgramFindParameterByName(code,"factor");
            if(!p.factor)return d.fail("specialised fog factor uniform missing");
        }
        touhou_vita_log("[Vita fragment] registered=%s bytes=%u alpha_ge4=1 fog=%u\n",
            touhou::fragment::filename(kind),unsigned(p.bytes.size()*4),unsigned(kind==touhou::fragment::Kind::TextureFactorFogA4));
    }
    // The sprite vertex program is optional: a package without it converts sprites on the CPU as before.
    if(!d.rawProgram){const std::string path=std::string(directory)+"/th10_sprite_v.gxp";
        if(FILE* f=fopen(path.c_str(),"rb")){fclose(f);
            if(!d.load(path,d.rawBytes))return false;
            const auto* code=reinterpret_cast<const SceGxmProgram*>(d.rawBytes.data());
            if(!d.check(sceGxmShaderPatcherRegisterProgram(d.patcher,code,&d.rawId),"register sprite vertex"))return false;
            const auto* position=sceGxmProgramFindParameterByName(code,"position");const auto* diffuse=sceGxmProgramFindParameterByName(code,"diffuse");
            const auto* uv=sceGxmProgramFindParameterByName(code,"uv");d.rawView=sceGxmProgramFindParameterByName(code,"view");
            if(!position||!diffuse||!uv||!d.rawView)return d.fail("sprite vertex parameters missing");
            const SceGxmVertexAttribute attributes[]={
                {0,0,SCE_GXM_ATTRIBUTE_FORMAT_F32,4,uint16_t(sceGxmProgramParameterGetResourceIndex(position))},
                {0,16,SCE_GXM_ATTRIBUTE_FORMAT_U8N,4,uint16_t(sceGxmProgramParameterGetResourceIndex(diffuse))},
                {0,20,SCE_GXM_ATTRIBUTE_FORMAT_F32,2,uint16_t(sceGxmProgramParameterGetResourceIndex(uv))}};
            const SceGxmVertexStream stream{28,SCE_GXM_INDEX_SOURCE_INDEX_16BIT};
            if(!d.check(sceGxmShaderPatcherCreateVertexProgram(d.patcher,d.rawId,attributes,3,&stream,1,&d.rawProgram),"create sprite vertex layout"))return false;
            touhou_vita_log("[Vita fragment] sprite vertex program registered (28-byte game vertices)\n");
        }
    }
    return true;
}
bool Device::rawSpritesReady()const{return impl->rawProgram!=nullptr;}
bool Device::drawRawSprites(const void* staged,uint32_t vertices,vita2d_texture* texture,const DrawState& state,const touhou::fragment::State& fragment,const float* view){
    if(!vertices)return true;
    if(!staged||!impl->rawProgram||vertices>65535||vertices%3u||state.primitive!=SCE_GXM_PRIMITIVE_TRIANGLES||!view)return impl->fail("raw sprite draw invalid");
    static uint16_t* sequence=nullptr;
    if(!sequence){
        void* base=nullptr;const SceUID uid=sceKernelAllocMemBlock("touhou-list-indices",SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,256u<<10,nullptr);
        if(uid<0||sceKernelGetMemBlockBase(uid,&base)<0||sceGxmMapMemory(base,256u<<10,SCE_GXM_MEMORY_ATTRIB_READ)<0)return impl->fail("list indices",uid);
        auto* p=static_cast<uint16_t*>(base);for(uint32_t i=0;i<65536;++i)p[i]=uint16_t(i);
        sequence=p;
    }
    impl->rawViewValues=view;
    const bool ok=drawStream(staged,vertices,texture,state,Layout::RawSprite,nullptr,&fragment,sequence);
    impl->rawViewValues=nullptr;return ok;
}
bool Device::drawFragment(const Vertex* vertices,uint32_t count,vita2d_texture* texture,const DrawState& state,const touhou::fragment::State& fragment){
    if(!count)return true;
    if(!vertices||count>65535)return impl->fail("specialised fragment vertex count invalid");
    const auto* copy=stage(vertices,count);
    if(!copy){if(!finish())return false;impl->rewindRing();copy=stage(vertices,count);}
    if(!copy)return impl->fail("specialised fragment staging failed");
    return drawStream(copy,count,texture,state,Layout::Full,nullptr,&fragment);
}
void* Device::reserveBytes(uint32_t bytes){
    auto& d=*impl;if(!bytes)return nullptr;
    void* space=d.transient(bytes);
    if(!space){if(!finish())return nullptr;d.rewindRing();space=d.transient(bytes);}
    return space;
}
bool Device::drawFragmentSprites(const void* staged,uint32_t count,bool quads,vita2d_texture* texture,const DrawState& state,const touhou::fragment::State& fragment){
    if(!count)return true;
    if(!staged||count>65535||state.primitive!=SCE_GXM_PRIMITIVE_TRIANGLES||(quads&&count%4u))return impl->fail("specialised fragment sprite count invalid");
    if(!quads)return drawStream(staged,count,texture,state,Layout::ColourUV,nullptr,&fragment);
    static uint16_t* pattern=nullptr;
    if(!pattern){
        void* base=nullptr;const SceUID uid=sceKernelAllocMemBlock("touhou-quad-indices",SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,256u<<10,nullptr);
        if(uid<0||sceKernelGetMemBlockBase(uid,&base)<0||sceGxmMapMemory(base,256u<<10,SCE_GXM_MEMORY_ATTRIB_READ)<0)return impl->fail("quad indices",uid);
        auto* p=static_cast<uint16_t*>(base);
        for(uint32_t q=0;q<16384;++q){const uint16_t v=uint16_t(q*4);p[q*6]=v;p[q*6+1]=uint16_t(v+1);p[q*6+2]=uint16_t(v+2);p[q*6+3]=uint16_t(v+1);p[q*6+4]=uint16_t(v+2);p[q*6+5]=uint16_t(v+3);}
        pattern=p;
    }
    return drawStream(staged,count/4u*6u,texture,state,Layout::ColourUV,nullptr,&fragment,pattern);
}
bool Device::probeFragments(){
    auto* colour=createTexture(64,64,true);auto* z=createDepth(64,64,true);auto* tex=createTexture(8,8);
    if(!colour||!z||!tex)return false;
    Vertex v[4]{};const float xy[4][2]={{-1,1},{-1,-1},{1,1},{1,-1}};
    const float diffuse[]={.75f,.5f,1.f,1.f},fogRGB[]={.2f,.4f,.8f};
    for(unsigned i=0;i<4;++i){
        std::copy(xy[i],xy[i]+2,v[i].position);v[i].position[2]=.25f;v[i].position[3]=1;
        std::copy(diffuse,diffuse+4,v[i].diffuse);std::copy(fogRGB,fogRGB+3,v[i].fog);
        v[i].uv[0]=i>=2;v[i].uv[1]=i&1;v[i].fog[3]=1;
    }
    DrawState state;state.primitive=SCE_GXM_PRIMITIVE_TRIANGLE_STRIP;state.blend=false;state.depthWrite=true;
    state.depthFunc=SCE_GXM_DEPTH_FUNC_LESS;state.linear=false;
    const float clearColour[]={0,0,0,1};std::array<unsigned char,64*64*4> pixels{};
    const unsigned alphas[]={0,1,3,4,7,8,127,128,255};
    unsigned wrong=0,maxError=0,cases=0;bool ok=target(colour,z);viewport(0,0,64,64);
    for(unsigned kind=1;kind<=3&&ok;++kind)for(unsigned alpha:alphas)for(unsigned test=0;test<6&&ok;++test){
        const float multiplier=test==1?.5f:1.f;
        std::array<unsigned char,8*8*4> source{};
        for(unsigned i=0;i<64;++i){source[i*4]=128;source[i*4+1]=64;source[i*4+2]=192;source[i*4+3]=alpha;}
        ok=upload(tex,source.data(),8*4)&&clear(true,true,clearColour,1);
        touhou::fragment::State fragment;fragment.kind=touhou::fragment::Kind(kind);
        std::copy(diffuse,diffuse+4,fragment.factor);fragment.factor[3]=multiplier;
        if(kind==1){fragment.factor[0]=float(alpha)/255.f*multiplier;fragment.factor[1]=test==5?0:1;}
        for(unsigned i=0;i<4;++i){
            v[i].position[2]=.25f;std::copy(diffuse,diffuse+4,v[i].diffuse);
            v[i].diffuse[3]=kind==1?float(alpha)/255.f*multiplier:multiplier;
            if(kind==1&&test==5)v[i].diffuse[3]=i<2?0.f:8.f/255.f;
            v[i].fog[3]=test==2?-1.f:test==3?.25f:test==4?(i<2?-1.f:2.f):1.f;
        }
        touhou_vita_log("[Fragment probe] before_draw kind=%u alpha=%u test=%u\n",kind,alpha,test);
        ok=ok&&drawFragment(v,4,tex,state,fragment)&&finish();
        // Positive control: a rejected texel must NOT have written depth.
        // A known-good green quad behind it becomes visible only there.
        auto background=state;background.program=DrawState::Program::Diffuse;background.depthWrite=false;
        for(auto& q:v){q.position[2]=.5f;q.diffuse[0]=0;q.diffuse[1]=1;q.diffuse[2]=0;q.diffuse[3]=1;}
        ok=ok&&draw(v,4,nullptr,background)&&read(colour,pixels.data(),64*4);
        if(!ok)break;
        const float a=float(alpha)/255.f*multiplier;
        const bool accepted=std::floor(a*255.f+.5f)>=4;
        unsigned caseWrong=0;
        for(unsigned y=1;y<63;++y)for(unsigned x=1;x<63;++x){
            float expected[4]={0,1,0,1};
            const float pixelAlpha=kind==1&&test==5?(8.f/255.f)*(x+.5f)/64.f:a;
            const bool pixelAccepted=std::floor(pixelAlpha*255.f+.5f)>=4;
            if(pixelAccepted){
                for(unsigned c=0;c<3;++c)expected[c]=kind==1?diffuse[c]:(float(source[c])/255.f)*diffuse[c];
                expected[3]=pixelAlpha;
                if(kind==3){
                    const float f=test==2?0.f:test==3?.25f:test==4?std::min(1.f,std::max(0.f,-1.f+3.f*(x+.5f)/64.f)):1.f;
                    for(unsigned c=0;c<3;++c)expected[c]=fogRGB[c]+(expected[c]-fogRGB[c])*f;
                }
            }
            for(unsigned c=0;c<4;++c){
                const int e=int(std::floor(std::min(1.f,std::max(0.f,expected[c]))*255.f+.5f));
                const unsigned delta=unsigned(std::abs(int(pixels[(y*64+x)*4+c])-e));
                maxError=std::max(maxError,delta);caseWrong+=delta>1;
            }
        }
        wrong+=caseWrong;++cases;
        touhou_vita_log("[Fragment probe] case kind=%u alpha=%u test=%u accepted=%u wrong_gt1=%u\n",kind,alpha,test,accepted,caseWrong);
    }
    const bool clean=target(nullptr,nullptr);destroyTexture(tex);destroyDepth(z);destroyTexture(colour);
    touhou_vita_log("[Fragment probe] complete api_ok=%u cases=%u expected_cases=162 wrong_gt1=%u max_channel_error=%u alpha_rounding=8bit discard_depth_positive_control=1 passed=%u\n",
        ok&&clean,cases,wrong,maxError,ok&&clean&&cases==162&&!wrong);
    return ok&&clean&&cases==162&&!wrong;
}
void Device::enableColourClip(bool enabled){impl->useColourClip=enabled;impl->clipTarget=nullptr;impl->colourClip=false;}
bool Device::colourClipActive()const{return impl->useColourClip&&impl->colourClip&&impl->target;}
unsigned Device::probePixelClip(){
    // Read-only game-state probe using a disposable 64x64 target and the same
    // D16 depth format as these titles. No custom/mask-update shader is used.
    auto* t=createTexture(64,64,true);if(!t)return false;
    auto* z=createDepth(64,64,true);if(!z){destroyTexture(t);return false;}
    bool ok=target(t,z);viewport(0,0,64,64);
    const float black[]={0,0,0,1};ok=ok&&clear(true,true,black,1)&&finish();
    Vertex vertices[4]{};const float xy[4][2]={{-1,1},{-1,-1},{1,1},{1,-1}};
    for(int i=0;i<4;++i){vertices[i].position[0]=xy[i][0];vertices[i].position[1]=xy[i][1];vertices[i].position[2]=.25f;vertices[i].position[3]=1;}
    DrawState state;state.program=DrawState::Program::Uniform;state.primitive=SCE_GXM_PRIMITIVE_TRIANGLE_STRIP;
    state.blend=false;state.depthWrite=true;state.depthFunc=SCE_GXM_DEPTH_FUNC_ALWAYS;
    const float red[]={1,0,0,1};std::copy(red,red+4,state.tint);
    sceGxmColorSurfaceSetClip(&t->gxm_sfc,13,7,43,35);
    ok=ok&&draw(vertices,4,nullptr,state)&&finish();
    std::array<uint8_t,64*64*4> pixels{};ok=ok&&read(t,pixels.data(),64*4);
    unsigned colourWrong=0;
    if(ok)for(unsigned y=0;y<64;++y)for(unsigned x=0;x<64;++x){
        const auto* p=pixels.data()+(y*64+x)*4;const bool inside=x>=13&&x<=43&&y>=7&&y<=35;
        const bool red=p[0]==255&&p[1]==0&&p[2]==0,black=p[0]==0&&p[1]==0&&p[2]==0;
        colourWrong+=inside?!red:!black;
    }
    sceGxmColorSurfaceSetClip(&t->gxm_sfc,0,0,63,63);
    for(auto& vertex:vertices)vertex.position[2]=.5f;
    const float green[]={0,1,0,1};std::copy(green,green+4,state.tint);
    state.depthWrite=false;state.depthFunc=SCE_GXM_DEPTH_FUNC_LESS;
    ok=ok&&draw(vertices,4,nullptr,state);
    ok=ok&&read(t,pixels.data(),64*4);
    unsigned wrong=0,redPixels=0,greenPixels=0;
    if(ok)for(unsigned y=0;y<64;++y)for(unsigned x=0;x<64;++x){
        const auto* p=pixels.data()+(y*64+x)*4;
        const bool inside=x>=13&&x<=43&&y>=7&&y<=35;
        const bool red=p[0]==255&&p[1]==0&&p[2]==0,green=p[0]==0&&p[1]==255&&p[2]==0;
        redPixels+=red;greenPixels+=green;wrong+=inside?!red:!green;
    }
    touhou_vita_log("[Vita clip probe] colour_exact=%u colour_wrong=%u colour+depth_exact=%u wrong=%u red=%u green=%u (expected 899/3197)\n",ok&&!colourWrong,colourWrong,ok&&!wrong,wrong,redPixels,greenPixels);
    // Restore all attachments before destroying either probe resource.
    target(nullptr,nullptr);destroyDepth(z);destroyTexture(t);
    return ok?(!colourWrong?1u:0u)|(!wrong?2u:0u):0u;
}
bool Device::probeGpuMaskTransform(){
    // Diagnostic only: compare actual D16 bytes, no image/photograph output.
    // The baseline uses the existing CPU mask viewport clipper and pass-through
    // vertex program. The candidate uses unmodified stock color_v plus the
    // same proven Uniform fragment. Never enable this in a game from API names.
    auto* t=createTexture(128,128,true);if(!t)return false;
    auto* z=createDepth(128,128,true);if(!z){destroyTexture(t);return false;}
    std::vector<BarycentricVertex> weights;
    const auto add=[&](unsigned x,unsigned y){BarycentricVertex v{};v.weights[0]=x/16.f;v.weights[1]=y/16.f;v.weights[2]=1-v.weights[0]-v.weights[1];weights.push_back(v);};
    for(unsigned y=0;y<16;++y)for(unsigned x=0;x+y<16;++x){
        add(x,y);add(x+1,y);add(x,y+1);
        if(x+y+1<16){add(x+1,y);add(x+1,y+1);add(x,y+1);}
    }
    touhou::vitaplan::AlphaMask mask;const unsigned char alpha[]={255,0,0,255};
    mask.build(alpha,2,2,2,6,4,1);
    touhou::vitaplan::Planner baseline;
    std::vector<touhou::vitaplan::Vertex> transformed(weights.size());
    DrawState state;state.program=DrawState::Program::Uniform;state.blend=false;state.colorMask=0;
    state.depthWrite=true;state.depthFunc=SCE_GXM_DEPTH_FUNC_ALWAYS;state.cull=SCE_GXM_CULL_NONE;
    state.primitive=SCE_GXM_PRIMITIVE_TRIANGLES;
    const float black[]={0,0,0,1};bool ok=true,insideExact=true;
    unsigned clippedExact[3]={0,0,0};
    const SceGxmRegionClipMode modes[]={SCE_GXM_REGION_CLIP_NONE,SCE_GXM_REGION_CLIP_INSIDE,SCE_GXM_REGION_CLIP_OUTSIDE};
    const size_t depthBytes=128*128*2;std::vector<unsigned char> reference(depthBytes),candidate(depthBytes);
    for(unsigned test=0;test<40&&ok;++test){
        const bool crossing=test>=32;
        float source[3][4]={{-.8f,.8f,.1f,1},{.8f,.7f,.6f,1},{-.2f,-.8f,.3f,1}};
        if(test<4){source[0][0]=-.75f;source[0][1]=.75f;source[1][0]=.75f;source[1][1]=.5f;source[2][0]=-.25f;source[2][1]=-.75f;
            source[0][2]=source[1][2]=source[2][2]=.25f;}
        else for(unsigned k=0;k<3;++k){source[k][2]+=(test%7)*.0001231f;source[k][3]+=float((test+k)%5)*.09317f;}
        if(crossing){source[0][0]=-2.7f;source[0][1]=2.1f;source[1][0]=2.8f;source[1][1]=1.9f;source[2][1]=-3.1f;}
        if(test>=36)for(unsigned k=0;k<3;++k){source[k][2]=.25f;source[k][3]=1;}
        float matrix[16]{};for(unsigned k=0;k<3;++k)std::memcpy(matrix+k*4,source[k],16);
        for(size_t i=0;i<weights.size();++i){auto& v=transformed[i];
            for(unsigned c=0;c<4;++c){v.position[c]=weights[i].weights[0]*source[0][c]+weights[i].weights[1]*source[1][c]+weights[i].weights[2]*source[2][c];v.diffuse[c]=1;}
            v.uv[0]=v.uv[1]=.25f;v.fog[3]=1;
        }
        touhou::vitaplan::Input in;in.vertices=transformed.data();in.count=uint32_t(transformed.size());in.texture=true;
        in.depthMaskUser=&mask;in.depthMask=[](void* owner,uint8_t,uint32_t){return static_cast<const touhou::vitaplan::AlphaMask*>(owner);};in.alphaCompare=6;in.alphaRef=4;
        const bool built=baseline.buildMask(in);const auto n=built?baseline.arrayVertices(touhou::vitaplan::ArrayMask):0;
        touhou_vita_log("[GPU mask probe] case=%u before_cpu_reference input=%u clipped=%u\n",test,unsigned(weights.size()),n);
        ok=target(t,z);viewport(0,0,128,128);ok=ok&&clear(true,true,black,1);viewport(32,32,64,64);
        if(n)ok=ok&&drawPositions(baseline.maskPositions(),n,state);
        ok=ok&&finish();if(!ok)break;std::memcpy(reference.data(),z->memory,depthBytes);
        const unsigned firstMode=crossing?0:0,lastMode=crossing?3:1;
        for(unsigned mode=firstMode;mode<lastMode&&ok;++mode){
            touhou_vita_log("[GPU mask probe] case=%u before_gpu_transform mode=%u existing_stock_vertex=1\n",test,mode);
            ok=target(t,z);viewport(0,0,128,128);ok=ok&&clear(true,true,black,1);viewport(32,32,64,64);
            if(!impl->begin()){ok=false;break;}
            sceGxmSetRegionClip(impl->ctx,modes[mode],32,32,95,95);
            ok=ok&&drawBarycentricMask(weights.data(),uint32_t(weights.size()),matrix,state)&&finish();
            if(!ok)break;std::memcpy(candidate.data(),z->memory,depthBytes);
            unsigned wrong=0,worst=0,coverage=0;
            for(size_t k=0;k<depthBytes;k+=2){uint16_t a,b;std::memcpy(&a,reference.data()+k,2);std::memcpy(&b,candidate.data()+k,2);
                coverage+=(a==65535)!=(b==65535);
                if(a!=b){++wrong;worst=std::max(worst,unsigned(a>b?a-b:b-a));}}
            touhou_vita_log("[GPU mask probe] case=%u mode=%u d16_words_mismatch=%u max_d16_delta=%u coverage_mismatch=%u\n",test,mode,wrong,worst,coverage);
            if(crossing){if(!wrong)++clippedExact[mode];}else insideExact&=!wrong;
            if(crossing&&mode==1){
                // Isolate GPU clipping from stock-matrix arithmetic: submit
                // the exact CPU-projected positions, without CPU clipping.
                const auto gpuDepth=candidate;
                std::vector<Position> raw(transformed.size());
                for(size_t k=0;k<raw.size();++k)std::memcpy(raw[k].data(),transformed[k].position,16);
                ok=target(t,z);viewport(0,0,128,128);ok=ok&&clear(true,true,black,1);viewport(32,32,64,64);
                if(!impl->begin()){ok=false;break;}
                sceGxmSetRegionClip(impl->ctx,modes[mode],32,32,95,95);
                ok=ok&&drawPositions(raw.data(),uint32_t(raw.size()),state)&&finish();if(!ok)break;
                unsigned clipWrong=0,clipWorst=0,clipCoverage=0,transformWrong=0,transformWorst=0,transformCoverage=0;
                for(size_t k=0;k<depthBytes;k+=2){uint16_t a,b,c;std::memcpy(&a,reference.data()+k,2);std::memcpy(&b,static_cast<const unsigned char*>(z->memory)+k,2);std::memcpy(&c,gpuDepth.data()+k,2);
                    clipCoverage+=(a==65535)!=(b==65535);transformCoverage+=(b==65535)!=(c==65535);
                    if(a!=b){++clipWrong;clipWorst=std::max(clipWorst,unsigned(a>b?a-b:b-a));}
                    if(b!=c){++transformWrong;transformWorst=std::max(transformWorst,unsigned(b>c?b-c:c-b));}}
                touhou_vita_log("[GPU mask probe] case=%u isolate_clip_d16=%u max_clip_delta=%u clip_coverage=%u isolate_transform_d16=%u max_transform_delta=%u transform_coverage=%u\n",
                    test,clipWrong,clipWorst,clipCoverage,transformWrong,transformWorst,transformCoverage);
            }
        }
    }
    target(nullptr,nullptr);destroyDepth(z);destroyTexture(t);
    const bool passed=ok&&insideExact&&(clippedExact[0]==8||clippedExact[1]==8||clippedExact[2]==8);
    touhou_vita_log("[GPU mask probe] complete api_ok=%u inside_exact=%u clip_none_exact=%u clip_inside_exact=%u clip_outside_exact=%u passed=%u new_shader_bytes=0 images=0\n",
        ok,insideExact,clippedExact[0],clippedExact[1],clippedExact[2],passed);
    return passed;
}
#if defined(TOUHOU_GPU_MASK_PLAN_PROBE) && TOUHOU_GPU_MASK_PLAN_PROBE
bool Device::probeGpuMaskPlans(const char* manifest){
    // Numeric fixtures only. RGBA/D16 buffers stay in RAM; log differences,
    // never save or display an image, and never use these waits as FPS data.
    namespace plan=touhou::vitaplan;
    FILE* index=std::fopen(manifest,"rb");if(!index)return impl->fail("missing GPU numeric fixture manifest");
    auto* targetTexture=createTexture(640,480,true);auto* depthBuffer=createDepth(640,480,true);
    if(!targetTexture||!depthBuffer){std::fclose(index);destroyDepth(depthBuffer);destroyTexture(targetTexture);return false;}
    const SceGxmDepthFunc depths[]={SCE_GXM_DEPTH_FUNC_NEVER,SCE_GXM_DEPTH_FUNC_LESS,SCE_GXM_DEPTH_FUNC_EQUAL,SCE_GXM_DEPTH_FUNC_LESS_EQUAL,SCE_GXM_DEPTH_FUNC_GREATER,SCE_GXM_DEPTH_FUNC_NOT_EQUAL,SCE_GXM_DEPTH_FUNC_GREATER_EQUAL,SCE_GXM_DEPTH_FUNC_ALWAYS};
    const SceGxmBlendFactor factors[]={SCE_GXM_BLEND_FACTOR_ZERO,SCE_GXM_BLEND_FACTOR_ONE,SCE_GXM_BLEND_FACTOR_SRC_COLOR,SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,SCE_GXM_BLEND_FACTOR_SRC_ALPHA,SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,SCE_GXM_BLEND_FACTOR_DST_ALPHA,SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,SCE_GXM_BLEND_FACTOR_DST_COLOR,SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_COLOR,SCE_GXM_BLEND_FACTOR_SRC_ALPHA_SATURATE};
    const SceGxmBlendFunc equations[]={SCE_GXM_BLEND_FUNC_ADD,SCE_GXM_BLEND_FUNC_SUBTRACT,SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT,SCE_GXM_BLEND_FUNC_MIN,SCE_GXM_BLEND_FUNC_MAX};
    const SceGxmPrimitiveType primitives[]={SCE_GXM_PRIMITIVE_POINTS,SCE_GXM_PRIMITIVE_LINES,SCE_GXM_PRIMITIVE_LINES,SCE_GXM_PRIMITIVE_TRIANGLES,SCE_GXM_PRIMITIVE_TRIANGLE_STRIP,SCE_GXM_PRIMITIVE_TRIANGLE_FAN};
    const auto execute=[&](const plan::Planner& planner,const plan::Input& in,vita2d_texture* texture,bool masksOnly=false){
        for(const auto& pass:planner.passes){
            if(masksOnly&&pass.array!=plan::ArrayMask&&!pass.gpuMaskCommands)continue;
            DrawState s;s.program=pass.program==plan::Program::Uniform?DrawState::Program::Uniform:pass.program==plan::Program::Diffuse?DrawState::Program::Diffuse:DrawState::Program::TextureTint;
            s.primitive=primitives[unsigned(pass.topology)];s.depthFunc=in.depthTest?depths[in.depthCompare]:SCE_GXM_DEPTH_FUNC_ALWAYS;
            if(masksOnly)s.depthFunc=SCE_GXM_DEPTH_FUNC_ALWAYS;
            s.depthWrite=pass.depthWrite;s.blend=pass.blend.enable;
            s.colorSrc=factors[unsigned(pass.blend.src)];s.colorDst=factors[unsigned(pass.blend.dst)];s.alphaSrc=factors[unsigned(pass.blend.srcA)];s.alphaDst=factors[unsigned(pass.blend.dstA)];
            s.colorBlend=equations[unsigned(pass.blend.eq)];s.alphaBlend=equations[unsigned(pass.blend.eqA)];
            s.colorMask=(pass.mask&1?SCE_GXM_COLOR_MASK_R:0)|(pass.mask&2?SCE_GXM_COLOR_MASK_G:0)|(pass.mask&4?SCE_GXM_COLOR_MASK_B:0)|(pass.mask&8?SCE_GXM_COLOR_MASK_A:0);
            std::copy(pass.tint,pass.tint+4,s.tint);
            if(pass.gpuMaskCommands){
                for(unsigned k=pass.first;k<pass.first+pass.count;++k){const auto& command=planner.gpuMaskCommands[k];
                    for(unsigned first=command.first,left=command.count;left;){const unsigned n=std::min(left,48000u);
                        const bool ok=command.weights?drawBarycentricMask(command.weights->data()+first,n,command.matrix.data(),s,command.cpuDepth):drawPositions(planner.maskPositions()+first,n,s);
                        if(!ok)return false;first+=n;left-=n;
                    }
                }
            }else for(unsigned first=pass.first,left=pass.count;left;){const unsigned n=std::min(left,48000u);bool ok;
                if(pass.array==plan::ArrayMask)ok=drawPositions(planner.maskPositions()+first,n,s);
                else if(const auto* colours=planner.colourArray(pass.array))ok=drawColours(colours+first,n,s);
                else ok=draw(reinterpret_cast<const Vertex*>(planner.array(pass.array))+first,n,pass.texture?texture:nullptr,s);
                if(!ok)return false;first+=n;left-=n;
            }
        }
        return true;
    };
    struct Masks {
        const touhou::hostref::plantrace::Draw* draw=nullptr;std::map<unsigned,plan::AlphaMask> masks;
        static const plan::AlphaMask* get(void* p,uint8_t compare,uint32_t ref){
            auto& self=*static_cast<Masks*>(p);auto& m=self.masks[(unsigned(compare)<<16)|ref];
            if(!m.width)m.build(self.draw->alpha.data(),self.draw->width,self.draw->width,self.draw->height,compare,ref,1);
            return &m;
        }
    };
    std::vector<unsigned char> colourReference(640*480*4),colourCandidate(colourReference.size()),depthReference(640*480*2);
    char path[512];unsigned cases=0;uint64_t rgbaWrong=0,depthWrong=0,coverageWrong=0,gpuVertices=0,gpuDraws=0,isolatedDepthWrong=0,isolatedCoverageWrong=0;unsigned worstDepth=0,worstIsolatedDepth=0;
    bool ok=true,controlsValid=true;
    while(ok&&std::fscanf(index,"%511s",path)==1){
        touhou::hostref::plantrace::Draw fixture;std::string failure;
        if(!touhou::hostref::plantrace::read(path,fixture,failure)){ok=impl->fail(failure.c_str());break;}
        Masks masks;masks.draw=&fixture;auto in=fixture.input;in.vertices=fixture.vertices.data();
        if(!fixture.alpha.empty()){in.depthMask=Masks::get;in.depthMaskUser=&masks;}
        vita2d_texture* texture=nullptr;
        if(in.texture){const unsigned w=fixture.width?fixture.width:2,h=fixture.height?fixture.height:2;
            std::vector<unsigned char> rgba(w*h*4);for(unsigned k=0;k<w*h;++k){rgba[k*4]=unsigned(k*17+31);rgba[k*4+1]=unsigned(k*7+19);rgba[k*4+2]=unsigned(k*3+53);rgba[k*4+3]=fixture.alpha.empty()?255:fixture.alpha[k];}
            texture=createTexture(w,h);ok=texture&&upload(texture,rgba.data(),w*4);if(!ok)break;
        }
        plan::Planner cpu,gpu;in.gpuMaskTransform=false;const bool a=fixture.maskOnly?cpu.buildMask(in):cpu.build(in);
        in.gpuMaskTransform=true;const bool b=fixture.maskOnly?gpu.buildMask(in):gpu.build(in);
        if(a!=b){ok=impl->fail("numeric mask planner build result differs");destroyTexture(texture);break;}
        gpuVertices+=gpu.stats.maskGpuVertices;gpuDraws+=gpu.stats.maskGpuDraws;
        touhou_vita_log("[GPU mask real] case=%u frame=%u ordinal=%u mask_only=%u before_reference gpu_vertices=%llu gpu_draws=%llu\n",cases,fixture.frame,fixture.ordinal,fixture.maskOnly,gpu.stats.maskGpuVertices,gpu.stats.maskGpuDraws);
        const float clearColour[]={.13f,.27f,.41f,1};
        ok=target(targetTexture,depthBuffer);viewport(32,16,384,448);ok=ok&&clear(true,true,clearColour,1)&&(!a||execute(cpu,in,texture))&&finish()&&read(targetTexture,colourReference.data(),640*4);
        if(ok)std::memcpy(depthReference.data(),depthBuffer->memory,depthReference.size());
        ok=ok&&clear(true,true,clearColour,1)&&(!b||execute(gpu,in,texture))&&finish()&&read(targetTexture,colourCandidate.data(),640*4);
        unsigned wrong=0,dWrong=0,coverage=0,worst=0;
        if(ok){
            for(unsigned k=0;k<640*480;++k){wrong+=std::memcmp(colourReference.data()+k*4,colourCandidate.data()+k*4,4)!=0;
                uint16_t x,y;std::memcpy(&x,depthReference.data()+k*2,2);std::memcpy(&y,static_cast<const unsigned char*>(depthBuffer->memory)+k*2,2);
                coverage+=(x==65535)!=(y==65535);if(x!=y){++dWrong;worst=std::max(worst,unsigned(x>y?x-y:y-x));}}
            touhou_vita_log("[GPU mask real] case=%u frame=%u ordinal=%u rgba_pixels_mismatch=%u d16_words_mismatch=%u max_d16_delta=%u coverage_mismatch=%u\n",cases,fixture.frame,fixture.ordinal,wrong,dWrong,worst,coverage);
        }
        rgbaWrong+=wrong;depthWrong+=dWrong;coverageWrong+=coverage;worstDepth=std::max(worstDepth,worst);++cases;destroyTexture(texture);
        if(ok&&gpu.stats.maskGpuVertices){
            // Positive control: prove that masks actually wrote depth even
            // when the normal draw's depth test might hide rounding changes.
            ok=clear(true,true,clearColour,1)&&execute(cpu,in,nullptr,true)&&finish();
            if(ok)std::memcpy(depthReference.data(),depthBuffer->memory,depthReference.size());
            ok=ok&&clear(true,true,clearColour,1)&&execute(gpu,in,nullptr,true)&&finish();
            unsigned wrong=0,worst=0,coverage=0,referenceWritten=0,candidateWritten=0;
            if(ok)for(unsigned k=0;k<640*480;++k){uint16_t x,y;
                std::memcpy(&x,depthReference.data()+k*2,2);std::memcpy(&y,static_cast<const unsigned char*>(depthBuffer->memory)+k*2,2);
                referenceWritten+=x!=65535;candidateWritten+=y!=65535;coverage+=(x==65535)!=(y==65535);
                if(x!=y){++wrong;worst=std::max(worst,unsigned(x>y?x-y:y-x));}}
            if(ok&&(!referenceWritten||!candidateWritten))controlsValid=false;
            isolatedDepthWrong+=wrong;isolatedCoverageWrong+=coverage;worstIsolatedDepth=std::max(worstIsolatedDepth,worst);
            touhou_vita_log("[GPU mask real] case=%u isolated_always_d16_mismatch=%u max_isolated_delta=%u isolated_coverage_mismatch=%u reference_written=%u candidate_written=%u\n",cases-1,wrong,worst,coverage,referenceWritten,candidateWritten);
        }
    }
    std::fclose(index);target(nullptr,nullptr);destroyDepth(depthBuffer);destroyTexture(targetTexture);
    const bool passed=ok&&controlsValid&&cases&&gpuVertices&&!rgbaWrong&&!depthWrong&&!coverageWrong&&!isolatedDepthWrong&&!isolatedCoverageWrong;
    touhou_vita_log("[GPU mask real] complete api_ok=%u cases=%u gpu_vertices=%llu gpu_draws=%llu rgba_pixels_mismatch=%llu d16_words_mismatch=%llu max_d16_delta=%u coverage_mismatch=%llu isolated_always_d16_mismatch=%llu max_isolated_delta=%u isolated_coverage_mismatch=%llu positive_controls=%u strict_passed=%u viewport_x=32 viewport_y=16 viewport_w=384 viewport_h=448 images=0 performance_measurement=0\n",ok,cases,gpuVertices,gpuDraws,rgbaWrong,depthWrong,worstDepth,coverageWrong,isolatedDepthWrong,worstIsolatedDepth,isolatedCoverageWrong,controlsValid,passed);
    return passed;
}
#endif
Device::Statistics Device::statistics() const { return impl->statistics; }
std::array<uint64_t,2> Device::uniformCacheStats()const{return {impl->uniformHits,impl->uniformMisses};}
vita2d_texture *Device::createTexture(uint32_t width, uint32_t height, bool renderTarget) {
    if (!width || !height || width > 4096 || height > 4096) { impl->fail("invalid texture dimensions"); return nullptr; }
    if (!renderTarget) for (size_t i = 0; i < impl->textureCache.size(); ++i) {
        const auto c = impl->textureCache[i];
        if (c.width != width || c.height != height || !impl->idle(c.frame)) continue;
        impl->textureCache.erase(impl->textureCache.begin() + i); impl->cacheBytes -= c.bytes;
        memset(vita2d_texture_get_datap(c.texture), 0, c.bytes);   // a new texture reads as zero
        return c.texture;
    }
    // libvita2d's factory leaves optional handles uninitialized on non-RT and
    // failure paths. Own construction, retain its well-defined mapped cleanup.
    auto *t=static_cast<vita2d_texture *>(calloc(1,sizeof(vita2d_texture)));
    if (!t) { impl->fail("texture metadata allocation failed"); return nullptr; }
    auto allocate=[&](uint32_t bytes, bool cdram, SceUID &uid) -> void * { return impl->allocateBlock(bytes,cdram,uid,true); };
    const uint32_t pitch=((width+7)&~7u)*4;
    void *pixels=allocate(pitch*height,true,t->data_UID);
    if (!pixels) pixels=allocate(pitch*height,false,t->data_UID);
    if (!pixels) { free(t); impl->fail("texture memory allocation failed"); return nullptr; }
    auto failed=[&]() -> vita2d_texture * { vita2d_free_texture(t); return nullptr; };
    if (!impl->check(sceGxmTextureInitLinear(&t->gxm_tex,pixels,SCE_GXM_TEXTURE_FORMAT_A8B8G8R8,width,height,0),"initialize texture")) return failed();
    if (renderTarget) {
        if (!impl->check(sceGxmColorSurfaceInit(&t->gxm_sfc,SCE_GXM_COLOR_FORMAT_A8B8G8R8,
            SCE_GXM_COLOR_SURFACE_LINEAR,SCE_GXM_COLOR_SURFACE_SCALE_NONE,SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT,
            width,height,pitch/4,pixels),"initialize target stride")) return failed();
        const uint32_t depthWidth=(width+SCE_GXM_TILE_SIZEX-1)&~(SCE_GXM_TILE_SIZEX-1);
        const uint32_t depthHeight=(height+SCE_GXM_TILE_SIZEY-1)&~(SCE_GXM_TILE_SIZEY-1);
        // Depth in VRAM (CDRAM) like the colour: it is stored and loaded at every scene split.
        void *depth=allocate(depthWidth*depthHeight*4,true,t->depth_UID);
        if (!depth) depth=allocate(depthWidth*depthHeight*4,false,t->depth_UID);
        if (!depth) { impl->fail("depth allocation failed"); return failed(); }
        if (!impl->check(sceGxmDepthStencilSurfaceInit(&t->gxm_sfd,SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24,
            SCE_GXM_DEPTH_STENCIL_SURFACE_TILED,depthWidth,depth,nullptr),"initialize depth")) return failed();
        sceGxmDepthStencilSurfaceSetForceStoreMode(&t->gxm_sfd,SCE_GXM_DEPTH_STENCIL_FORCE_STORE_ENABLED);
        SceGxmRenderTargetParams target{};
        target.width=width;target.height=height;target.scenesPerFrame=1;
        target.multisampleMode=SCE_GXM_MULTISAMPLE_NONE;target.driverMemBlock=-1;
        if (!impl->check(sceGxmCreateRenderTarget(&target,&t->gxm_rtgt),"create render target")) return failed();
    }
    return t;
}
bool Device::upload(vita2d_texture *t, const void *rgba, uint32_t pitch, int x, int y, int w, int h) {
    if (!t || !rgba) return impl->fail("null texture upload");
    if (w < 0) w = vita2d_texture_get_width(t);
    if (h < 0) h = vita2d_texture_get_height(t);
    if (x < 0 || y < 0 || w < 0 || h < 0 || uint32_t(x+w)>vita2d_texture_get_width(t) || uint32_t(y+h)>vita2d_texture_get_height(t) || pitch < uint32_t(w*4)) return impl->fail("texture upload bounds");
    const auto use = impl->lastUse.find(t);
    if (use != impl->lastUse.end() && !impl->idle(use->second) && !t->gxm_rtgt && x == 0 && y == 0 &&
        uint32_t(w) == vita2d_texture_get_width(t) && uint32_t(h) == vita2d_texture_get_height(t) &&
        impl->replaceStorage(t, use->second))
        impl->lastUse.erase(use);
    impl->waitTexture(t); if (!impl->failure.empty()) return false;
    auto *destination = static_cast<uint8_t *>(vita2d_texture_get_datap(t));
    for (int row = 0; row < h; ++row) memcpy(destination + (y+row)*vita2d_texture_get_stride(t) + x*4, static_cast<const uint8_t *>(rgba) + row*pitch, w*4);
    impl->statistics.uploadBytes += uint64_t(w) * h * 4;
    return true;
}
void Device::destroyTexture(vita2d_texture *t) {
    if (!t) return;
    if(impl->clipTarget==t){impl->clipTarget=nullptr;impl->sceneSurface=nullptr;}
    for(auto it=impl->clipSurfaces.begin();it!=impl->clipSurfaces.end();)if(it->first[0]==reinterpret_cast<uintptr_t>(t))it=impl->clipSurfaces.erase(it);else ++it;
    if (impl->target == t) { impl->end(); impl->target = nullptr; }
    if (!t->gxm_rtgt && impl->initialized) {   // kept for reuse; freed when the cache is full
        auto it = impl->lastUse.find(t); const uint32_t frame = it == impl->lastUse.end() ? 0 : it->second;
        if (it != impl->lastUse.end()) impl->lastUse.erase(it);
        const uint32_t bytes = vita2d_texture_get_stride(t) * vita2d_texture_get_height(t);
        impl->textureCache.push_back({t, vita2d_texture_get_width(t), vita2d_texture_get_height(t), bytes, frame});
        impl->cacheBytes += bytes; impl->trimCache(); return;
    }
    impl->waitTexture(t); impl->lastUse.erase(t);
    vita2d_free_texture(t);
}
DepthBuffer *Device::createDepth(uint32_t width,uint32_t height,bool sixteenBit) {
    if (!width || !height || width>4096 || height>4096) { impl->fail("invalid depth dimensions"); return nullptr; }
    auto *d=new DepthBuffer;
    d->width=width;d->height=height;
    const uint32_t stride=(width+SCE_GXM_TILE_SIZEX-1)&~(SCE_GXM_TILE_SIZEX-1);
    const uint32_t rows=(height+SCE_GXM_TILE_SIZEY-1)&~(SCE_GXM_TILE_SIZEY-1);
    // VRAM (CDRAM, 256 KiB blocks) first, main memory if it is full.
    uint32_t size=(stride*rows*(sixteenBit?2:4)+256*1024-1)&~(256*1024-1u);
    d->uid=sceKernelAllocMemBlock("touhou-depth",SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,size,nullptr);
    if (d->uid<0) {
        size=(stride*rows*(sixteenBit?2:4)+4095)&~4095u;
        d->uid=sceKernelAllocMemBlock("touhou-depth",SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,size,nullptr);
    }
    if (d->uid<0 || sceKernelGetMemBlockBase(d->uid,&d->memory)<0) {
        if(d->uid>0)sceKernelFreeMemBlock(d->uid);
        delete d;impl->fail("shared depth allocation failed");return nullptr;
    }
    if (!impl->check(sceGxmMapMemory(d->memory,size,static_cast<SceGxmMemoryAttribFlags>(SCE_GXM_MEMORY_ATTRIB_READ|SCE_GXM_MEMORY_ATTRIB_WRITE)),"map shared depth")) {
        sceKernelFreeMemBlock(d->uid);delete d;return nullptr;
    }
    memset(d->memory,0,size);
    const auto format=sixteenBit ? SCE_GXM_DEPTH_STENCIL_FORMAT_D16 : SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24;
    if (!impl->check(sceGxmDepthStencilSurfaceInit(&d->surface,format,SCE_GXM_DEPTH_STENCIL_SURFACE_TILED,stride,d->memory,nullptr),"initialize shared depth")) {
        sceGxmUnmapMemory(d->memory);sceKernelFreeMemBlock(d->uid);delete d;return nullptr;
    }
    sceGxmDepthStencilSurfaceSetForceStoreMode(&d->surface,SCE_GXM_DEPTH_STENCIL_FORCE_STORE_ENABLED);
    return d;
}
void Device::destroyDepth(DepthBuffer *d) {
    if (!d)return;
    finish();if(impl->depth==d)impl->depth=nullptr;
    sceGxmUnmapMemory(d->memory);sceKernelFreeMemBlock(d->uid);delete d;
}
bool Device::target(vita2d_texture *t,DepthBuffer *depth) {
    if (t && !t->gxm_rtgt) return impl->fail("texture is not a render target");
    if (depth && (!t || depth->width<vita2d_texture_get_width(t) || depth->height<vita2d_texture_get_height(t))) return impl->fail("shared depth target size mismatch");
    if (impl->target != t || impl->depth != depth) { impl->end(); impl->target = t; impl->depth=depth; ++impl->statistics.targetSwitches; }
    return impl->failure.empty();
}
void Device::viewport(float x, float y, float width, float height, float minDepth, float maxDepth) {
    // Surface clip is an exact COLOUR-store rectangle on the measured Vita,
    // not a depth scissor. The planner may bypass its XY clip only for draws
    // whose colour passes do not write depth. Never infer depth clipping.
    if(impl->useColourClip&&impl->target){
        const unsigned w=vita2d_texture_get_width(impl->target),h=vita2d_texture_get_height(impl->target);
        const bool integral=std::isfinite(x)&&std::isfinite(y)&&std::isfinite(width)&&std::isfinite(height)&&
            x>=0&&y>=0&&width>0&&height>0&&x+width<=w&&y+height<=h&&
            std::floor(x)==x&&std::floor(y)==y&&std::floor(width)==width&&std::floor(height)==height;
        const unsigned rectangle[4]={integral?unsigned(x):0,integral?unsigned(y):0,
            integral?unsigned(x+width)-1:w-1,integral?unsigned(y+height)-1:h-1};
        if(impl->clipTarget!=impl->target||std::memcmp(impl->clipRect,rectangle,sizeof rectangle)){
            impl->end();
            const std::array<uintptr_t,5> key{reinterpret_cast<uintptr_t>(impl->target),rectangle[0],rectangle[1],rectangle[2],rectangle[3]};
            auto found=impl->clipSurfaces.find(key);
            if(found==impl->clipSurfaces.end()){
                SceGxmColorSurface clipped=impl->target->gxm_sfc;sceGxmColorSurfaceSetClip(&clipped,rectangle[0],rectangle[1],rectangle[2],rectangle[3]);
                found=impl->clipSurfaces.emplace(key,clipped).first;
            }
            impl->sceneSurface=&found->second;
            impl->clipTarget=impl->target;std::memcpy(impl->clipRect,rectangle,sizeof rectangle);
        }
        impl->colourClip=integral;
    }else impl->colourClip=false;
    const float values[] = {x,y,width,height,minDepth,maxDepth}; memcpy(impl->viewport, values, sizeof(values));
    if (impl->scene) impl->applyViewport();
}
const Vertex *Device::stage(const Vertex *vertices, uint32_t count) {
    auto &d = *impl;
    if (!vertices || !count || count > 65535) return nullptr;
    const uint64_t copyStartUs = fineDrawClock();
    auto *copy = static_cast<Vertex *>(d.transient(count * sizeof(Vertex)));
    if (!copy) return nullptr;
    memcpy(copy, vertices, count * sizeof(Vertex));
    const uint64_t spent = fineDrawClock() - copyStartUs;
    d.statistics.copyUs += spent; d.statistics.drawUs += spent;
    return copy;
}
Vertex *Device::reserve(uint32_t count) {
    auto &d = *impl;
    if (!count || count > 65535) return nullptr;
    auto *space = static_cast<Vertex *>(d.transient(count * sizeof(Vertex)));
    if (!space) { if (!finish()) return nullptr; d.rewindRing(); space = static_cast<Vertex *>(d.transient(count * sizeof(Vertex))); }
    return space;
}
bool Device::draw(const Vertex *vertices, uint32_t count, vita2d_texture *texture, const DrawState &state) {
    auto &d = *impl;
    if (!count) return true;
    if (!vertices || count > 65535) return d.fail("draw count exceeds 16-bit stream");
    const Vertex *copy = stage(vertices, count);
    if (!copy) { if (!finish()) return false; d.rewindRing(); copy = stage(vertices, count); }
    if (!copy) return d.fail("transient draw allocation failed");
    return drawStaged(copy, count, texture, state);
}
bool Device::drawStaged(const Vertex *copy, uint32_t count, vita2d_texture *texture, const DrawState &state) {
    return drawStream(copy,count,texture,state,Layout::Full);
}
const ProvenVertex* Device::stage(const ProvenVertex* vertices,uint32_t count){
    auto& d=*impl;if(!vertices||!count||count>65535)return nullptr;
    const auto start=fineDrawClock();
    auto* copy=static_cast<ProvenVertex*>(d.transient(count*sizeof(ProvenVertex)));
    if(!copy)return nullptr;
    std::memcpy(copy,vertices,count*sizeof(ProvenVertex));
    const auto elapsed=fineDrawClock()-start;
    d.statistics.copyUs+=elapsed;d.statistics.drawUs+=elapsed;return copy;
}
#if defined(TH07_VITA)
const void* Device::stageProvenUV(const ProvenVertex* vertices,uint32_t count){
    if(!vertices||!count||count>65535)return nullptr;
    auto& d=*impl;const auto start=fineDrawClock();
    const auto bytes=count*24;auto* copy=d.transient(bytes);if(!copy)return nullptr;
#if defined(TH07_DIRECT_UV_STAGING) && TH07_DIRECT_UV_STAGING
    th07_positionuv::pack(copy,vertices,count);
#else
    if(d.packedVertices.size()<bytes/4)d.packedVertices.resize(bytes/4);
    th07_positionuv::pack(d.packedVertices.data(),vertices,count);
    std::memcpy(copy,d.packedVertices.data(),bytes);
#endif
    const auto elapsed=fineDrawClock()-start;
    d.statistics.copyUs+=elapsed;d.statistics.drawUs+=elapsed;return copy;
}
#endif
bool Device::draw(const ProvenVertex* vertices,uint32_t count,vita2d_texture* texture,const DrawState& state){
    if(!count)return true;auto* copy=stage(vertices,count);
    if(!copy){if(!finish())return false;impl->rewindRing();copy=stage(vertices,count);}
    return copy?drawStaged(copy,count,texture,state):impl->fail("proven vertex staging failed");
}
bool Device::drawStaged(const ProvenVertex* vertices,uint32_t count,vita2d_texture* texture,const DrawState& state){
    if(!impl->provenVertexProgram||(state.program!=DrawState::Program::Uniform&&
       state.program!=DrawState::Program::Diffuse&&state.program!=DrawState::Program::TextureTint))
        return impl->fail("56-byte layout requires one of the three proven programs");
    return drawStream(vertices,count,texture,state,Layout::Proven);
}
const Position* Device::stagePositions(const Position* positions,uint32_t count){
    auto& d=*impl;if(!positions||!count||count>65535)return nullptr;
    const auto start=fineDrawClock();
    auto* copy=static_cast<Position*>(d.transient(count*sizeof(Position)));if(!copy)return nullptr;
    std::memcpy(copy,positions,count*sizeof(Position));
    const auto elapsed=fineDrawClock()-start;d.statistics.copyUs+=elapsed;d.statistics.drawUs+=elapsed;return copy;
}
bool Device::drawPositions(const Position* positions,uint32_t count,const DrawState& state){
    if(!count)return true;auto* copy=stagePositions(positions,count);
    if(!copy){if(!finish())return false;impl->rewindRing();copy=stagePositions(positions,count);}
    return copy?drawPositionsStaged(copy,count,state):impl->fail("compact-position staging failed");
}
bool Device::drawPositionsStaged(const Position* positions,uint32_t count,const DrawState& state){
    if(state.program!=DrawState::Program::Uniform||state.colorMask||state.blend||!state.depthWrite)
        return impl->fail("compact positions require uniform depth-only draw");
    return drawStream(positions,count,nullptr,state,Layout::Position);
}
bool Device::drawBarycentricMask(const BarycentricVertex* vertices,uint32_t count,const float matrix[16],const DrawState& state,uint8_t cpuDepth){
    if(!count)return true;
    if(!vertices||!matrix||count>65535||count%3||cpuDepth>2||state.program!=DrawState::Program::Uniform||state.colorMask||state.blend||!state.depthWrite)
        return impl->fail("stock matrix mask requires initialized coefficients, Uniform and depth-only triangles");
    if(!impl->prepareBarycentric())return false;
    float assistedMatrix[16]{};
    if(cpuDepth){
        if(matrix[3]!=1||matrix[7]!=1||matrix[11]!=1)return impl->fail("CPU depth assist requires certified constant W=1 sources");
        if(impl->depthAssistedVertices.size()<count)impl->depthAssistedVertices.resize(count);
        for(uint32_t k=0;k<count;++k)if(!touhou::vitaplan::depthAssistedVertex(vertices[k],matrix,impl->depthAssistedVertices[k],cpuDepth))
            return impl->fail("CPU depth assist rejected unsafe coefficient normalization");
        touhou::vitaplan::depthAssistedMatrix(matrix,assistedMatrix);
        vertices=impl->depthAssistedVertices.data();matrix=assistedMatrix;
    }
    auto* copy=impl->transient(count*sizeof(BarycentricVertex));
    if(!copy)return impl->fail("stock matrix mask ring allocation failed; no unsafe rewind");
    std::memcpy(copy,vertices,count*sizeof(BarycentricVertex));
    return drawStream(copy,count,nullptr,state,Layout::Barycentric,matrix);
}
const Colour* Device::stageColours(const Colour* vertices,uint32_t count){
    auto& d=*impl;if(!vertices||!count||count>65535)return nullptr;
    const auto start=fineDrawClock();
    auto* copy=static_cast<Colour*>(d.transient(count*sizeof(Colour)));if(!copy)return nullptr;
    std::memcpy(copy,vertices,count*sizeof(Colour));
    const auto elapsed=fineDrawClock()-start;d.statistics.copyUs+=elapsed;d.statistics.drawUs+=elapsed;return copy;
}
bool Device::drawColours(const Colour* vertices,uint32_t count,const DrawState& state){
    if(!count)return true;auto* copy=stageColours(vertices,count);
    if(!copy){if(!finish())return false;impl->rewindRing();copy=stageColours(vertices,count);}
    return copy?drawColoursStaged(copy,count,state):impl->fail("compact-colour staging failed");
}
bool Device::drawColoursStaged(const Colour* vertices,uint32_t count,const DrawState& state){
    if(state.program!=DrawState::Program::Diffuse&&state.program!=DrawState::Program::Uniform)
        return impl->fail("compact colour requires a sampler-free proven program");
    return drawStream(vertices,count,nullptr,state,Layout::Colour);
}
const void* Device::stageCompact(const Vertex* vertices,uint32_t count,Layout layout){
    if(layout==Layout::Full)return stage(vertices,count);
    if(layout==Layout::Proven)return nullptr; // only the typed 56-byte API may supply this layout
    if(!vertices||!count||count>65535)return nullptr;
    auto& d=*impl;const auto start=fineDrawClock();
    const unsigned size=stride(layout);auto* copy=d.transient(count*size);if(!copy)return nullptr;
    if(d.packedVertices.size()<count*size/4)d.packedVertices.resize(count*size/4);
    auto* packed=reinterpret_cast<uint8_t*>(d.packedVertices.data());
    const bool colour=layout==Layout::Colour||layout==Layout::ColourUV,uv=layout==Layout::UV||layout==Layout::ColourUV;
    for(uint32_t i=0;i<count;++i){
        auto* p=packed+i*size;std::memcpy(p,vertices[i].position,16);
        if(colour)std::memcpy(p+16,vertices[i].diffuse,16);
        if(uv)std::memcpy(p+(colour?32:16),vertices[i].uv,8);
    }
    std::memcpy(copy,packed,count*size);
    const auto elapsed=fineDrawClock()-start;d.statistics.copyUs+=elapsed;d.statistics.drawUs+=elapsed;return copy;
}
bool Device::drawCompact(const Vertex* vertices,uint32_t count,vita2d_texture* texture,const DrawState& state,Layout layout){
    if(!count)return true;auto* copy=stageCompact(vertices,count,layout);
    if(!copy){if(!finish())return false;impl->rewindRing();copy=stageCompact(vertices,count,layout);}
    return copy?drawCompactStaged(copy,count,texture,state,layout):impl->fail("compact attribute staging failed");
}
bool Device::drawCompactStaged(const void* vertices,uint32_t count,vita2d_texture* texture,const DrawState& state,Layout layout){
    if(layout==Layout::Proven)return impl->fail("use the typed proven-vertex staging API");
    const bool colour=layout==Layout::Full||layout==Layout::Colour||layout==Layout::ColourUV;
    const bool uv=layout==Layout::Full||layout==Layout::UV||layout==Layout::ColourUV;
    if((state.program==DrawState::Program::Diffuse&&!colour)||(state.program==DrawState::Program::TextureTint&&!uv)||
       state.program==DrawState::Program::Combine||state.program==DrawState::Program::TextureMad)
        return impl->fail("compact layout does not provide the proven program's inputs");
    return drawStream(vertices,count,texture,state,layout);
}
bool Device::drawStream(const void *copy, uint32_t count, vita2d_texture *texture, const DrawState &state,Layout layout,const float* matrix,const touhou::fragment::State* special,const uint16_t* indices) {
    auto &d = *impl;
    if (!count) return true;
    const uint64_t drawStartUs = fineDrawClock();
    struct Accumulate { Impl &d; uint64_t start; ~Accumulate() { d.statistics.drawUs += fineDrawClock() - start; } } accumulate{d, drawStartUs};
    const bool barycentric=layout==Layout::Barycentric;
    const bool raw=layout==Layout::RawSprite;
    auto *program = d.fragment(state,barycentric,special,raw); if (!program) return false;
    d.statistics.programUs += fineDrawClock() - drawStartUs;
    if (!d.begin()) return false;
    auto &b = d.bound;
    const auto* vertex=raw?d.rawProgram:barycentric?d.barycentricProgram:layout==Layout::Full?d.vertexProgram:layout==Layout::Proven?d.provenVertexProgram:layout==Layout::Position?d.positionProgram:
        layout==Layout::Colour?d.colourProgram:layout==Layout::UV?d.uvProgram:d.colourUvProgram;
    if(b.vertex!=vertex){sceGxmSetVertexProgram(d.ctx,vertex);b.vertex=vertex;}
    if(raw){
        void* uniform=nullptr;
        if(!d.rawViewValues||!d.check(sceGxmReserveVertexDefaultUniformBuffer(d.ctx,&uniform),"sprite view uniforms")||
           !d.check(sceGxmSetUniformDataF(uniform,d.rawView,0,4,d.rawViewValues),"set sprite view"))return false;
    }
    if(barycentric){
        void* uniform=nullptr;
        if(!matrix||!d.check(sceGxmReserveVertexDefaultUniformBuffer(d.ctx,&uniform),"stock matrix uniforms")||
           !d.check(sceGxmSetUniformDataF(uniform,d.barycentricMatrix,0,16,matrix),"set stock matrix"))return false;
    }
    if (!b.programsAndModes) {
        sceGxmSetTwoSidedEnable(d.ctx, SCE_GXM_TWO_SIDED_ENABLED);
        sceGxmSetFrontPolygonMode(d.ctx, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
        sceGxmSetBackPolygonMode(d.ctx, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
        b.programsAndModes = true;
    }
    const bool fragmentChanged=b.fragment!=program;
    if (fragmentChanged) { sceGxmSetFragmentProgram(d.ctx, program); b.fragment = program; }
    if (b.cull != int(state.cull)) { sceGxmSetCullMode(d.ctx, state.cull); b.cull = int(state.cull); }
    if (b.depthFunc != int(state.depthFunc)) {
        sceGxmSetFrontDepthFunc(d.ctx, state.depthFunc); sceGxmSetBackDepthFunc(d.ctx, state.depthFunc);
        b.depthFunc = int(state.depthFunc);
    }
    const auto write = state.depthWrite ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED;
    if (b.depthWrite != int(write)) {
        sceGxmSetFrontDepthWriteEnable(d.ctx, write); sceGxmSetBackDepthWriteEnable(d.ctx, write);
        b.depthWrite = int(write);
    }
    auto *bound = texture ? texture : d.white;
    const bool samples=special?special->kind!=touhou::fragment::Kind::DiffuseA4&&special->kind!=touhou::fragment::Kind::DiffuseBlend:
        state.program==DrawState::Program::Combine||d.proven[unsigned(state.program)-1].samples;
    if(samples){
    const auto address = [](int mode) { return mode == 0 ? SCE_GXM_TEXTURE_ADDR_REPEAT : mode == 1 ? SCE_GXM_TEXTURE_ADDR_MIRROR : SCE_GXM_TEXTURE_ADDR_CLAMP; };
    sceGxmTextureSetUAddrMode(&bound->gxm_tex, address(state.repeatU ? 0 : state.addressU));
    sceGxmTextureSetVAddrMode(&bound->gxm_tex, address(state.repeatV ? 0 : state.addressV));
    vita2d_texture_set_filters(bound, state.linear && state.linearMin ? SCE_GXM_TEXTURE_FILTER_LINEAR : SCE_GXM_TEXTURE_FILTER_POINT,
                              state.linear && state.linearMag ? SCE_GXM_TEXTURE_FILTER_LINEAR : SCE_GXM_TEXTURE_FILTER_POINT);
    // The texture words (address, format, sampler state) as they will be bound: the same words
    // as the previous draw in this scene need no new binding.
    if (!b.textureSet || memcmp(&b.texture, &bound->gxm_tex, sizeof(SceGxmTexture)) != 0) {
        if (!d.check(sceGxmSetFragmentTexture(d.ctx, 0, &bound->gxm_tex), "bind texture")) return false;
        b.texture = bound->gxm_tex; b.textureSet = true;
    }
    }
    void *buffer = nullptr;
    if(special){
        const auto* factor=d.fragmentPrograms[unsigned(special->kind)-1].factor;
        if(factor){
            if(!d.check(sceGxmReserveFragmentDefaultUniformBuffer(d.ctx,&buffer),"reserve specialised factor")||
               !d.check(sceGxmSetUniformDataF(buffer,factor,0,4,special->factor),"set specialised factor"))return false;
            b.uniform=buffer;
        }
    } else if (state.program == DrawState::Program::Combine) {
        if (!d.check(sceGxmReserveFragmentDefaultUniformBuffer(d.ctx, &buffer), "reserve uniforms")) return false;
        const float *values[] = {state.factor, state.operations, state.arguments, state.alphaTest};
        for (unsigned i = 0; i < 4; ++i) if (!d.check(sceGxmSetUniformDataF(buffer,d.params[i],0,4,values[i]), "set uniforms")) return false;
    } else if (const auto *tint = d.proven[unsigned(state.program) - 1].tint) {
        // Exact key, direct-mapped 64-slot cache. A collision only rebuilds the
        // value; every hit compares all bits. GPU storage belongs to this
        // frame's fenced vertex ring and is never overwritten in place.
        uint32_t key[5]={unsigned(state.program)};std::memcpy(key+1,state.tint,16);
        uint32_t hash=2166136261u;for(uint32_t part:key)hash=(hash^part)*16777619u;
        auto& cached=d.tintCache[hash>>26];
        if(cached.epoch==d.uniformEpoch&&!std::memcmp(cached.key,key,sizeof key)){
            buffer=cached.buffer;++d.uniformHits;
        }else{
            ++d.uniformMisses;const auto bytes=d.proven[unsigned(state.program)-1].uniformBytes;
            if(bytes)buffer=d.transient(bytes,64);
            if(buffer){
                std::memset(buffer,0,bytes);
                if(!d.check(sceGxmSetUniformDataF(buffer,tint,0,4,state.tint),"set cached tint"))return false;
                std::memcpy(cached.key,key,sizeof key);cached.buffer=buffer;cached.epoch=d.uniformEpoch;
            }else{
                // Never rewind a ring while the caller holds staged arrays.
                // The established SDK-owned ring remains the safe fallback.
                if(!d.check(sceGxmReserveFragmentDefaultUniformBuffer(d.ctx,&buffer),"reserve fallback tint"))return false;
                if(!d.check(sceGxmSetUniformDataF(buffer,tint,0,4,state.tint),"set fallback tint"))return false;
                b.uniform=buffer;
            }
        }
        if(fragmentChanged||b.uniform!=buffer){
            if(!d.check(sceGxmSetFragmentDefaultUniformBuffer(d.ctx,buffer),"bind cached tint"))return false;
            b.uniform=buffer;
        }
    }
    if (!d.check(sceGxmSetVertexStream(d.ctx, 0, copy), "vertex stream")) return false;
    if(samples)d.lastUse[bound] = d.frameSerial; if (d.target) d.lastUse[d.target] = d.frameSerial;
    d.submitted = true; ++d.statistics.draws;
    return d.check(sceGxmDraw(d.ctx, state.primitive, SCE_GXM_INDEX_FORMAT_U16, indices?indices:vita2d_get_linear_indices(), count), "draw");
}
bool Device::clear(bool color, bool depth, const float rgba[4], float z, int x, int y, int w, int h) {
    if (!color && !depth) return true;
    if (w < 0) w = targetWidth();
    if (h < 0) h = targetHeight();
    std::array<float,6> saved; std::copy(impl->viewport, impl->viewport+6, saved.begin());
    viewport(x,y,w,h);
    Vertex vertices[4]{};
    const float xy[4][2] = {{-1,1},{-1,-1},{1,1},{1,-1}};
    for (int i = 0; i < 4; ++i) { vertices[i].position[0]=xy[i][0]; vertices[i].position[1]=xy[i][1]; vertices[i].position[2]=z; vertices[i].position[3]=1; std::copy(rgba,rgba+4,vertices[i].diffuse); vertices[i].fog[3]=1; }
    DrawState state; state.primitive=SCE_GXM_PRIMITIVE_TRIANGLE_STRIP; state.blend=false; state.depthWrite=depth;
    state.colorMask=color ? SCE_GXM_COLOR_MASK_ALL : 0;
    state.operations[0]=state.operations[1]=1; state.operations[2]=state.arguments[0]=0;
    if (impl->proven[1].id) state.program=DrawState::Program::Diffuse;   // the clear color is in the vertices
    const bool ok=draw(vertices,4,nullptr,state);
    viewport(saved[0],saved[1],saved[2],saved[3],saved[4],saved[5]); return ok;
}
bool Device::finish() {
    if (!impl->initialized) return false;
    impl->finishAll();
    return impl->failure.empty();
}
bool Device::present() {
    if (impl->target) return impl->fail("present requires display target");
    auto &d = *impl;
    if (!d.scene && !d.begin()) return false;   // the display scene carries the frame's fence
    SceGxmNotification done{d.fence, d.frameSerial};
    if (!d.check(sceGxmEndScene(d.ctx, nullptr, &done), "end display scene")) return false;
    d.scene = false;
    vita2d_swap_buffers();
    ++d.frameSerial; ++d.statistics.frames;
    // The other ring was filled two frames ago: reuse it once that frame is done.
    d.ring ^= 1; auto &next = d.rings[d.ring]; d.waitFrame(next.frame); d.rewindRing(); next.frame = 0;
    return d.failure.empty();
}
bool Device::read(vita2d_texture *t, void *rgba, uint32_t pitch) {
    if (!rgba || !finish()) return false;
    ++impl->statistics.readbacks;
    const uint32_t width=t ? vita2d_texture_get_width(t) : 960, height=t ? vita2d_texture_get_height(t) : 544;
    if (pitch < width*4) return impl->fail("readback stride");
    const auto *src=static_cast<const uint8_t *>(t ? vita2d_texture_get_datap(t) : vita2d_get_current_fb());
    const uint32_t sourcePitch=t ? vita2d_texture_get_stride(t) : 960*4;
    for (uint32_t y=0;y<height;++y) memcpy(static_cast<uint8_t *>(rgba)+y*pitch,src+y*sourcePitch,width*4);
    return true;
}
uint32_t Device::targetWidth() const { return impl->target ? vita2d_texture_get_width(impl->target) : 960; }
uint32_t Device::targetHeight() const { return impl->target ? vita2d_texture_get_height(impl->target) : 544; }
}

