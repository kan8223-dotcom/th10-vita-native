// Start-up steps of the Vita port, run once before the game's renderer exists:
//  1. th10.dat / thbgm.dat missing: a text screen naming them, START exits;
//  2. th10.exe present (optional): its icon becomes the LiveArea icon, once;
//  3. msgothic.ttc present (optional) and no th10_font32.bin yet: the text table
//     is made from it (native/psp_launcher/text_table.cpp, the bundled FreeType
//     2.14.1; the same bytes as tools/fonts/make_font_msgothic.py).
// Without step 3 the game draws its text from the Noto table inside the VPK.
#include "Startup.hpp"
#include "ExeIcon.hpp"
#include "Platform.hpp"
#include "../native/psp_launcher/text_table.hpp"

#include <psp2/ctrl.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include <vita2d.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifndef TH10_VITA_TITLEID
#error TH10_VITA_TITLEID must be defined by the build
#endif

namespace {
std::string data_path(const char* name){return std::string(touhou_vita_base())+"/"+name;}
bool exists(const std::string& path,SceOff* size=nullptr){
    SceIoStat st;std::memset(&st,0,sizeof(st));if(sceIoGetstat(path.c_str(),&st)<0)return false;if(size)*size=st.st_size;return true;
}
bool read_all(const std::string& path,std::vector<uint8_t>& out){
    const SceUID fd=sceIoOpen(path.c_str(),SCE_O_RDONLY,0);
    if(fd<0){touhou_vita_log("STARTUP read %s open rc=0x%08x\n",path.c_str(),unsigned(fd));return false;}
    const SceOff size=sceIoLseek(fd,0,SCE_SEEK_END);sceIoLseek(fd,0,SCE_SEEK_SET);
    bool ok=size>0&&size<64*1024*1024;
    if(ok){
        out.resize(size_t(size));size_t done=0;
        while(ok&&done<out.size()){
            const int got=sceIoRead(fd,out.data()+done,out.size()-done>1048576?1048576:out.size()-done);
            if(got<=0){touhou_vita_log("STARTUP read %s rc=0x%08x at %u\n",path.c_str(),unsigned(got),unsigned(done));ok=false;}else done+=size_t(got);
        }
    }
    sceIoClose(fd);return ok;
}
// Writes path.tmp, then replaces path. Returns the first failing rc (0 = ok).
int write_replace(const std::string& path,const void* data,size_t size){
    const std::string temp=path+".tmp";
    const SceUID fd=sceIoOpen(temp.c_str(),SCE_O_WRONLY|SCE_O_CREAT|SCE_O_TRUNC,0666);if(fd<0)return fd;
    size_t done=0;int rc=0;
    while(done<size){
        const int wrote=sceIoWrite(fd,static_cast<const uint8_t*>(data)+done,size-done>1048576?1048576:size-done);
        if(wrote<=0){rc=wrote<0?wrote:-1;break;}done+=size_t(wrote);
    }
    const int closed=sceIoClose(fd);if(rc==0&&closed<0)rc=closed;
    if(rc!=0){sceIoRemove(temp.c_str());return rc;}
    sceIoRemove(path.c_str());rc=sceIoRename(temp.c_str(),path.c_str());if(rc<0)sceIoRemove(temp.c_str());
    return rc<0?rc:0;
}

// ---- 1. data ----
// The text screen uses libvita2d (linked for the renderer) and the console's own
// PGF font, so it needs no file of ours. It is shown only on the way out.
void wait_start(){
    bool released=false;
    for(;;){
        SceCtrlData pad{};sceCtrlPeekBufferPositive(0,&pad,1);const bool down=(pad.buttons&SCE_CTRL_START)!=0;
        if(!down)released=true;else if(released)return;
        sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);sceKernelDelayThread(16*1000);
    }
}
void check_required_files(){
    static const char* const required[]{"th10.dat","thbgm.dat"};
    std::vector<std::string> missing;
    for(const char* name:required){SceOff size=0;if(!exists(data_path(name),&size)||size<=0)missing.push_back(name);}
    if(missing.empty()){touhou_vita_log("STARTUP data files present\n");return;}
    for(const std::string& name:missing)touhou_vita_log("STARTUP missing %s/%s\n",touhou_vita_base(),name.c_str());
    std::vector<std::string> text{"東方風神録のデータが見つかりません。","Touhou 10 game data was not found.","",
        std::string(touhou_vita_base())+"/ に置いてください / Copy into this folder:"};
    for(const std::string& name:missing)text.push_back("    "+name);
    text.push_back("");text.push_back("START で終了 / Press START to exit");
    touhou_vita_log_flush();
    if(vita2d_init()>0){
        vita2d_set_clear_color(RGBA8(0,0,0,255));vita2d_set_vblank_wait(1);
        if(vita2d_pgf* font=vita2d_load_default_pgf()){
            for(int frame=0;frame<2;++frame){   // both display buffers hold the text
                vita2d_start_drawing();vita2d_clear_screen();int y=80;
                for(const std::string& line:text){if(!line.empty())vita2d_pgf_draw_text(font,48,y,RGBA8(240,240,240,255),1.0f,line.c_str());y+=34;}
                vita2d_end_drawing();vita2d_swap_buffers();
            }
            vita2d_wait_rendering_done();wait_start();
        }
    }
    touhou_vita_log("MAIN EXIT result=missing-data\n");touhou_vita_log_flush();
    sceKernelExitProcess(0);
}

// ---- 2. icon ----
void install_icon(){
    const std::string marker=data_path("icon0-installed.txt");
    if(exists(marker))return;
    static const char* const names[]{"th10.exe","東方風神録.exe"};   // the executable keeps its own name in some installs
    std::string exe_path;
    for(const char* name:names)if(exists(data_path(name))){exe_path=data_path(name);break;}
    if(exe_path.empty()){touhou_vita_log("ICON th10.exe not in %s; keeping the bundled icon\n",touhou_vita_base());return;}
    std::vector<uint8_t> exe,rgba,png;exeicon::Icon icon;std::string error;bool indexed=false;
    if(!read_all(exe_path,exe)||!exeicon::ExtractLargest(exe.data(),exe.size(),icon,error)||
       !exeicon::Enlarge128(icon,rgba,error)||!exeicon::EncodePng(rgba,128,128,png,indexed,error)){
        touhou_vita_log("ICON extraction failed: %s; keeping the bundled icon\n",error.empty()?"read":error.c_str());
        const std::string note="failed: "+error+"\n";write_replace(marker,note.data(),note.size());return;
    }
    touhou_vita_log("ICON extracted from %s %ux%u %ubpp -> 128x128 %s PNG %u bytes\n",exe_path.c_str(),icon.width,icon.height,icon.bpp,indexed?"indexed":"RGBA",unsigned(png.size()));
    // The LiveArea reads the icon from ur0:appmeta (the copy in ux0:app is read-only).
    static const char target[]="ur0:appmeta/" TH10_VITA_TITLEID "/icon0.png";
    const int rc=write_replace(target,png.data(),png.size());
    touhou_vita_log("ICON write %s rc=0x%08x\n",target,unsigned(rc));
    char line[160];std::snprintf(line,sizeof(line),"%s rc=0x%08x\n",target,unsigned(rc));
    write_replace(marker,line,std::strlen(line));
}

// ---- 3. text table from the user's own MS Gothic ----
void build_text_table(){
    const std::string font=data_path("msgothic.ttc"),table=data_path("th10_font32.bin");
    if(!exists(font))return;
    if(exists(table)){touhou_vita_log("FONT msgothic.ttc present, th10_font32.bin already there; left alone\n");return;}
    std::vector<uint8_t> ttc;
    if(!read_all(font,ttc)){touhou_vita_log("FONT msgothic.ttc could not be read; using the bundled Noto table\n");return;}
    unsigned char* out=nullptr;size_t bytes=0;
    const uint64_t begin=touhou_vita_time_us();
    const int result=th10_text_table_build(ttc.data(),ttc.size(),&out,&bytes,nullptr);
    if(result!=TH10_TEXT_TABLE_OK){
        touhou_vita_log("FONT table from msgothic.ttc failed (%d: %s); using the bundled Noto table\n",result,
            result==TH10_TEXT_TABLE_NOT_MS_GOTHIC?"not MS Gothic":result==TH10_TEXT_TABLE_FREETYPE?"not a TrueType font":result==TH10_TEXT_TABLE_NO_MEMORY?"memory":"glyph");
        return;
    }
    const int rc=write_replace(table,out,bytes);std::free(out);
    touhou_vita_log("FONT th10_font32.bin made from msgothic.ttc: %u bytes in %u ms, write rc=0x%08x\n",unsigned(bytes),unsigned((touhou_vita_time_us()-begin)/1000),unsigned(rc));
}
}

void th10_vita_startup(){
    check_required_files();
    install_icon();
    build_text_table();
    touhou_vita_log_flush();
}
