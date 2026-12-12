#pragma once
#include <cstdint>
namespace touhou { namespace vitaaudio {
bool initialize();
int pcm(unsigned id,unsigned channels,unsigned bits,unsigned rate,const unsigned char* bytes,unsigned size);
int music(unsigned id,const char* path,unsigned start,unsigned intro,unsigned total,bool loop);
int position(unsigned id,unsigned bytes);
int pan(unsigned id,int hundredths_db);
int volume(unsigned id,int hundredths_db);
int play(unsigned id,bool loop);
int stop(unsigned id);
bool playing(unsigned id);
unsigned cursor(unsigned id);
void release(unsigned id);
void pump();
void pause(bool);
void shutdown();
// Diagnostic snapshot; call only on the simulation thread, which owns
// initialize/shutdown. Does not stop/restart or advance any voice.
void logStats();
}}
