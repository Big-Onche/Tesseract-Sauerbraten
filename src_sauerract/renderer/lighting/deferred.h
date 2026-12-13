#ifndef SAUERRACT_DEFERRED_LIGHTING_H
#define SAUERRACT_DEFERRED_LIGHTING_H

#include "../../engine/engine.h"

void loaddeferredlightshaders();
void cleardeferredlightshaders();

// Per-view light collection and batching used by the raster shadow scheduler.
void resetlights();
void collectlights(bool deferlocals);
void packlights(bool deferlocals);
void marklightbatchalphashadow(ushort batch);
void batchlights();
void calctilesize();
void viewlightscissor();
extern int debuglightscissor;
extern int lighttilebatch, batchsunlight, lightpassesused;
extern int spotlights, nospeclights, smalphalights;

void renderlights(float bsx1 = -1, float bsy1 = -1, float bsx2 = 1, float bsy2 = 1, const uint *tilemask = NULL,
                  int stencilmask = 0, int msaapass = 0, bool transparent = false, GLuint probes = 0);
void shadeopaquelights();
void preparedeferredlightshaders();
namespace lightsphere
{
    void cleanup();
}

void setambientlightglobals();
void setdirectionallightglobals();

// Shared G-buffer and AO state is owned by renderer/renderlights.cpp.
extern int ao, aosun, aow, aoh, msaaedgedetect, hdrclear;
extern float aomin, aosunmin;
extern bool cortaoactive;
extern GLuint aotex[4];
GLuint deferredshadowoffset(bool multisampled, bool physical);
void resolvemsaadepth(int w = vieww, int h = viewh);

#endif
