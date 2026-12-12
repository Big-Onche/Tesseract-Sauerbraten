#ifndef SAUERRACT_VARENDER_H
#define SAUERRACT_VARENDER_H

#include "engine.h"

extern plane vfcP[5];
extern float vfcDfog;

static inline float vadist(vtxarray *va, const vec &p)
{
    return p.dist_to_bb(va->bbmin, va->bbmax);
}

#define VASORTSIZE 64

// Shared scratch for sequential camera and shadow visibility collection.
extern vtxarray *vasort[VASORTSIZE];

static inline void drawtris(GLsizei numindices, const GLvoid *indices, uint minvert, uint maxvert)
{
    glDrawRangeElements_(GL_TRIANGLES, minvert, maxvert, numindices, GL_UNSIGNED_SHORT, indices);
    glde++;
}

static inline void drawvatris(vtxarray *va, GLsizei numindices, int offset)
{
    glDrawRangeElements_(GL_TRIANGLES, va->minvert, va->maxvert, numindices, GL_UNSIGNED_INT, (uint *)0 + va->eoffset + offset);
    glde++;
}

static inline void rendermapmodel(extentity &e)
{
    int anim = ANIM_MAPMODEL|ANIM_LOOP, basetime = 0;
    if(e.flags&EF_ANIM) entities::animatemapmodel(e, anim, basetime);
    //rendermapmodel(e.attr1, anim, e.o, e.attr2, e.attr3, e.attr4, MDL_CULL_VFC | MDL_CULL_DIST, basetime, e.attr5 > 0 ? e.attr5/100.0f : 1.0f);
    rendermapmodel(e.attr2, anim, e.o, e.attr1, 0, 0, MDL_CULL_VFC | MDL_CULL_DIST, basetime, 1.0f, &e);
}

#endif
